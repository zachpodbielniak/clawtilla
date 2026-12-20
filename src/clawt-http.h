/*
 * clawt-http.h - Outbound HTTP requests, and where they may be redirected
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * Private to the library: not in <clawtilla.h>, not scanned into the GIR.
 * Every SoupMessage clawtilla builds is made here, so the decision about
 * redirects is taken once rather than at each of a dozen call sites --
 * tests/test-http-constructors.sh fails the suite when a raw
 * soup_message_new() appears anywhere else under src/.
 */

#pragma once

#if !defined(CLAWT_INSIDE) && !defined(CLAWT_COMPILATION)
#error "Only <clawtilla.h> can be included directly."
#endif

#include <glib.h>
#include <gio/gio.h>
#include <libsoup/soup.h>

G_BEGIN_DECLS

/**
 * ClawtHttpCredentials:
 * @CLAWT_HTTP_CARRIES_CREDENTIALS: the request carries a credential -- an
 *   `Authorization` header, an API key header, a password, a client secret,
 *   a refresh or device code in its body -- so it is never redirected
 * @CLAWT_HTTP_NO_CREDENTIALS: the request carries nothing secret, so a
 *   redirect is followed as libsoup would by default
 *
 * What a request carries, which decides whether it may follow a redirect.
 *
 * libsoup follows a 3xx by default and keeps every request header it was
 * given, `Authorization` and `X-Gotify-Key` included; on a 307 or 308 it
 * sends the body again too.  So a bearer token, an OAuth client secret or
 * a Matrix password went to whatever host the first server named.  There
 * is deliberately no default: the caller says which it is.
 */
typedef enum {
	CLAWT_HTTP_CARRIES_CREDENTIALS = 0,
	CLAWT_HTTP_NO_CREDENTIALS
} ClawtHttpCredentials;

/**
 * clawt_http_message_new:
 * @method: the HTTP method
 * @url: the URL to send it to
 * @credentials: whether the request will carry a credential
 *
 * Creates a #SoupMessage, as soup_message_new() does, with redirects
 * refused when @credentials is %CLAWT_HTTP_CARRIES_CREDENTIALS.
 *
 * A refused redirect comes back from libsoup as an ordinary 3xx reply.
 * Finish the request with clawt_http_send_and_read_finish() or
 * clawt_http_send_and_read(), or call clawt_http_check_redirect(), to
 * turn that into an error naming where the server tried to send it.
 *
 * Returns: (transfer full) (nullable): the message, or %NULL when @url
 *   is not one libsoup can parse
 */
SoupMessage *
clawt_http_message_new(
	const gchar          *method,
	const gchar          *url,
	ClawtHttpCredentials  credentials
);

/**
 * clawt_http_session_new_with_options:
 * @first_property_name: the first #SoupSession property to set
 * @...: its value, then further name/value pairs, ending with %NULL
 *
 * Creates a #SoupSession, as soup_session_new_with_options() does, with
 * the connection idle timer switched off.  Every session clawtilla makes
 * comes from here or clawt_http_session_new();
 * tests/test-http-constructors.sh fails the suite on any other.
 *
 * libsoup 3.8's idle timer (soup-connection.c idle_timeout()) calls
 * soup_connection_disconnect() without asking whether the connection is
 * idle.  Taking a pooled connection re-arms the timer with
 * g_source_set_ready_time(-1), but GLib dispatches every source it found
 * ready in the same iteration regardless, so a request that picks up a
 * connection in the iteration its timer falls due has the connection
 * disconnected and finalized under it: the request hangs for ever, or,
 * when its headers were already read, libsoup aborts the process in
 * soup_message_io_get_response_istream() (VENTURE #396).  A poll whose
 * interval equals the 60-second default lands there routinely.
 *
 * With no timer the pool is pruned by libsoup's own check instead: a
 * connection the server closed is found unreadable-open when it is next
 * wanted and dropped then, and a request that loses the race with a
 * closing server is restarted by libsoup.  Any "idle-timeout" a caller
 * passes is overridden.
 *
 * Returns: (transfer full): the session
 */
SoupSession *
clawt_http_session_new_with_options(
	const gchar *first_property_name,
	...
) G_GNUC_NULL_TERMINATED;

/**
 * clawt_http_session_new:
 *
 * clawt_http_session_new_with_options() with no properties: libsoup's
 * defaults, less the idle timer.
 *
 * Returns: (transfer full): the session
 */
SoupSession *
clawt_http_session_new(void);

/**
 * clawt_http_redirect_refusal:
 * @requested_url: the URL the request was sent to
 * @status: the status the server answered with
 * @location: (nullable): the reply's `Location` header
 *
 * Decides whether a reply is a redirect a credentialed request must not
 * follow, and if it is, says so in words that name where it pointed.
 *
 * Pure: no message and no network, so the decision is testable as data.
 * Only the statuses libsoup would follow count (301, 302, 303, 307 and
 * 308); a 304 or a 300 is the caller's to judge.  A relative @location
 * is resolved against @requested_url.  Only the origin of the target is
 * named -- its path and query can carry a token of their own, and this
 * message ends up in logs and in front of an agent.
 *
 * Returns: (transfer full) (nullable): a %CLAWT_ERROR_PERMISSION_DENIED
 *   error when the reply is a redirect, or %NULL when it is not
 */
GError *
clawt_http_redirect_refusal(
	const gchar *requested_url,
	guint        status,
	const gchar *location
);

/**
 * clawt_http_check_redirect:
 * @message: a message whose reply has arrived
 * @error: (out) (optional): return location for a #GError
 *
 * Fails when @message refused a redirect and the server sent one.
 *
 * A message created with %CLAWT_HTTP_NO_CREDENTIALS has already followed
 * its redirects by the time this is called, so it always passes.
 *
 * Returns: %TRUE when the reply is not a refused redirect
 */
gboolean
clawt_http_check_redirect(
	SoupMessage  *message,
	GError      **error
);

/**
 * clawt_http_send_and_read_finish:
 * @session: the session the request was sent on
 * @result: the result passed to the callback
 * @error: (out) (optional): return location for a #GError
 *
 * soup_session_send_and_read_finish(), then clawt_http_check_redirect()
 * on the message the result belongs to.
 *
 * A refused redirect is an error here rather than a body, because every
 * caller reads a body as the answer: a token endpoint's 302 parsed into
 * "no access_token in the response", which sends the reader to the
 * provider instead of to the URL that is wrong.
 *
 * Returns: (transfer full) (nullable): the body, or %NULL on error
 */
GBytes *
clawt_http_send_and_read_finish(
	SoupSession   *session,
	GAsyncResult  *result,
	GError       **error
);

/**
 * ClawtHttpWipe:
 * @CLAWT_HTTP_WIPE_RESPONSE: a response body, when its last holder lets go
 * @CLAWT_HTTP_WIPE_GROWTH: a response buffer outgrown while it was read
 * @CLAWT_HTTP_WIPE_REQUEST: a request body (a form, a JSON login)
 * @CLAWT_HTTP_WIPE_REDIRECT_LINE: a loopback redirect's request line
 * @CLAWT_HTTP_WIPE_N: the number of kinds
 *
 * What a wipe was for.  Counted per kind, so a test can tell that the
 * copy it cares about was the one wiped.
 */
typedef enum {
	CLAWT_HTTP_WIPE_RESPONSE = 0,
	CLAWT_HTTP_WIPE_GROWTH,
	CLAWT_HTTP_WIPE_REQUEST,
	CLAWT_HTTP_WIPE_REDIRECT_LINE,
	CLAWT_HTTP_WIPE_N
} ClawtHttpWipe;

/**
 * clawt_http_wipe:
 * @data: (nullable): bytes that held a secret
 * @length: how many
 * @kind: what they were
 *
 * Zeroes @length bytes at @data in a way the compiler may not drop, and
 * counts it under @kind.  Does not free.
 */
void
clawt_http_wipe(
	gpointer      data,
	gsize         length,
	ClawtHttpWipe kind
);

/**
 * clawt_http_wipe_count:
 * @kind: a kind of wipe
 *
 * Returns: how many wipes of @kind this process has done
 */
guint
clawt_http_wipe_count(ClawtHttpWipe kind);

/**
 * clawt_http_secret_bytes_new_take:
 * @data: (transfer full) (nullable): a request body that carries a secret
 * @length: its length
 *
 * Wraps @data for soup_message_set_request_body_from_bytes(): the bytes
 * are wiped (%CLAWT_HTTP_WIPE_REQUEST) and freed when libsoup drops the
 * last reference, after the request is sent.
 *
 * Returns: (transfer full): the bytes
 */
GBytes *
clawt_http_secret_bytes_new_take(
	gchar *data,
	gsize  length
);

/**
 * clawt_http_send_and_read_bounded_async:
 * @session: the session to send on
 * @message: the message to send
 * @max_bytes: the largest body accepted, after content decoding
 * @io_priority: the I/O priority of the request
 * @cancellable: (nullable): a #GCancellable
 * @callback: (scope async): called with @session as the source object
 * @user_data: (closure): data for @callback
 *
 * Sends @message and reads its body, never holding more than
 * @max_bytes + 1 bytes of it.  soup_session_send_and_read_async() reads
 * the whole body before anyone can look at its size, so a server that
 * answers with a gigabyte has had a gigabyte of memory before the
 * caller can refuse it.  Here a declared Content-Length over the limit
 * is refused at the headers, and a chunked or undeclared body is read
 * in pieces and refused at the first byte past the limit.  Either way
 * the stream is closed and the connection is not reused.
 *
 * A refused redirect is an error, the same as
 * clawt_http_send_and_read_finish().  The status is left on @message.
 */
void
clawt_http_send_and_read_bounded_async(
	SoupSession         *session,
	SoupMessage         *message,
	gsize                max_bytes,
	gint                 io_priority,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
);

/**
 * clawt_http_send_and_read_bounded_finish:
 * @result: the result passed to the callback
 * @error: (out) (optional): return location for a #GError
 *
 * Finishes clawt_http_send_and_read_bounded_async().  A body over the
 * limit is %CLAWT_ERROR_PROTOCOL; a refused redirect is
 * %CLAWT_ERROR_PERMISSION_DENIED.  The returned bytes are wiped when
 * they are freed, because a token endpoint's answer is a credential.
 *
 * Returns: (transfer full) (nullable): the body, or %NULL on error
 */
GBytes *
clawt_http_send_and_read_bounded_finish(
	GAsyncResult  *result,
	GError       **error
);

/**
 * clawt_http_send_and_read:
 * @session: the session to send on
 * @message: the message to send
 * @cancellable: (nullable): a #GCancellable
 * @error: (out) (optional): return location for a #GError
 *
 * The synchronous form of clawt_http_send_and_read_finish().
 *
 * Returns: (transfer full) (nullable): the body, or %NULL on error
 */
GBytes *
clawt_http_send_and_read(
	SoupSession   *session,
	SoupMessage   *message,
	GCancellable  *cancellable,
	GError       **error
);

/**
 * clawt_http_server_limit_bodies:
 * @server: a #SoupServer
 * @max_body_bytes: the largest request body it accepts
 *
 * Bounds every request body @server reads, *before* it is read: a
 * declared Content-Length over the limit is refused at the headers, and
 * a chunked body is refused at the chunk that crosses it, with a 413 and
 * a bounded drain so the sender sees the status rather than a reset.
 * libsoup's own accumulation is switched off; read what was accepted with
 * clawt_http_server_message_body().
 *
 * One copy, used by the webhook ingress and the federation listener --
 * two copies of a limit is how one of them stops being one.
 */
void clawt_http_server_limit_bodies(SoupServer *server,
                                    gsize       max_body_bytes);

/**
 * clawt_http_server_message_body:
 * @message: a request on a server set up with
 *   clawt_http_server_limit_bodies()
 *
 * Returns: (transfer none) (nullable): the accepted body, or %NULL when
 *   the request had none
 */
SoupMessageBody *clawt_http_server_message_body(SoupServerMessage *message);

/**
 * clawt_http_server_refuse:
 * @message: a request whose headers have arrived and whose body has not
 *   been read
 * @status: the HTTP status to answer with
 * @content_type: (nullable): the type of @body
 * @body: (nullable): a short body
 *
 * Answers @message without reading its body: setting a status while
 * libsoup reads a body does not stop the read, so the connection is
 * stolen, the answer written by hand, and what the sender still has in
 * flight drained for at most a second before the close.  Call it from a
 * `got-headers` handler to refuse a request before it costs memory.
 * Stealing can drop the last reference to @message: do not touch it
 * afterwards outside the signal emission that is holding it.
 */
void clawt_http_server_refuse(SoupServerMessage *message,
                              guint              status,
                              const gchar       *content_type,
                              const gchar       *body);

G_END_DECLS
