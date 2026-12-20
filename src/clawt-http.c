/*
 * clawt-http.c - Outbound HTTP requests, and where they may be redirected
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 */

#include "clawtilla.h"
#include "clawt-http.h"

#include <string.h>

/*
 * The origin of a parsed URI, scheme://host[:port], and nothing after it.
 *
 * The path is left out on purpose: an ntfy topic is a capability, a
 * Gotify URL can be one, and a provider's redirect target may carry a
 * code in its query.  This string goes into a GError that reaches the
 * daemon log and, through a tool reply, an agent's transcript.
 */
static gchar *
uri_origin(
	GUri *uri
){
	const gchar *scheme;
	const gchar *host;

	scheme = g_uri_get_scheme(uri);
	host = g_uri_get_host(uri);

	/* g_uri_join() brackets an IPv6 literal, which a printf would not. */
	return g_uri_join(G_URI_FLAGS_NONE,
	                  scheme != NULL ? scheme : "http",
	                  NULL,
	                  host != NULL ? host : "",
	                  g_uri_get_port(uri),
	                  "",
	                  NULL,
	                  NULL);
}

SoupMessage *
clawt_http_message_new(
	const gchar          *method,
	const gchar          *url,
	ClawtHttpCredentials  credentials
){
	g_autoptr(SoupMessage) message = NULL;

	g_return_val_if_fail(method != NULL, NULL);
	g_return_val_if_fail(url != NULL, NULL);

	message = soup_message_new(method, url);

	if (message == NULL)
		return NULL;

	/*
	 * Set before anything else can touch the message, so no caller can
	 * add the credential first and the flag later -- or forget it.
	 */
	if (credentials == CLAWT_HTTP_CARRIES_CREDENTIALS)
		soup_message_add_flags(message, SOUP_MESSAGE_NO_REDIRECT);

	return (SoupMessage *)g_steal_pointer(&message);
}

SoupSession *
clawt_http_session_new_with_options(
	const gchar *first_property_name,
	...
){
	g_autoptr(SoupSession) session = NULL;
	va_list args;

	va_start(args, first_property_name);
	session = (SoupSession *)g_object_new_valist(SOUP_TYPE_SESSION,
	                                             first_property_name,
	                                             args);
	va_end(args);

	/*
	 * After construction, so no property list can put the timer back:
	 * the race it opens is libsoup's, and the abort it ends in takes
	 * every agent on the daemon with it.  See clawt-http.h.
	 */
	soup_session_set_idle_timeout(session, 0);

	return (SoupSession *)g_steal_pointer(&session);
}

SoupSession *
clawt_http_session_new(
	void
){
	return clawt_http_session_new_with_options(NULL, NULL);
}

GError *
clawt_http_redirect_refusal(
	const gchar *requested_url,
	guint        status,
	const gchar *location
){
	g_autoptr(GUri) requested = NULL;
	g_autoptr(GUri) target = NULL;
	g_autofree gchar *from = NULL;
	g_autofree gchar *to = NULL;

	/*
	 * Exactly the set libsoup's own redirect handler follows.  A 304 is
	 * a cache answer, and a 300 is never followed automatically, so
	 * neither is a redirect anybody's credential could ride.
	 */
	switch (status) {
	case SOUP_STATUS_MOVED_PERMANENTLY:
	case SOUP_STATUS_FOUND:
	case SOUP_STATUS_SEE_OTHER:
	case SOUP_STATUS_TEMPORARY_REDIRECT:
	case SOUP_STATUS_PERMANENT_REDIRECT:
		break;
	default:
		return NULL;
	}

	requested = requested_url != NULL
		? g_uri_parse(requested_url, G_URI_FLAGS_NONE, NULL)
		: NULL;
	from = requested != NULL ? uri_origin(requested) : g_strdup("the server");

	/* A relative Location is legal (RFC 9110) and common. */
	if (location != NULL && *location != '\0') {
		if (requested != NULL)
			target = g_uri_parse_relative(requested, location,
			                              G_URI_FLAGS_NONE, NULL);
		else
			target = g_uri_parse(location, G_URI_FLAGS_NONE, NULL);
	}

	if (target == NULL) {
		return g_error_new(CLAWT_ERROR, CLAWT_ERROR_PERMISSION_DENIED,
		                   "%s answered %u, a redirect to %s; clawtilla "
		                   "never sends a credential across a redirect, so "
		                   "the request was not repeated -- check the URL "
		                   "configured for it",
		                   from, status,
		                   location != NULL && *location != '\0'
		                   ? "an address that does not parse"
		                   : "nowhere (no Location header)");
	}

	to = uri_origin(target);

	/*
	 * Same origin still refuses: a trailing slash or a moved endpoint is
	 * the usual cause, and the fix -- the URL it names -- is the same.
	 * The path is safe to name here because it is the path the person
	 * should configure, on a host they already configured.
	 */
	if (g_strcmp0(from, to) == 0) {
		return g_error_new(CLAWT_ERROR, CLAWT_ERROR_PERMISSION_DENIED,
		                   "%s answered %u, a redirect to %s on the same "
		                   "server; clawtilla never sends a credential "
		                   "across a redirect, so the request was not "
		                   "repeated -- configure that path instead",
		                   from, status, g_uri_get_path(target));
	}

	return g_error_new(CLAWT_ERROR, CLAWT_ERROR_PERMISSION_DENIED,
	                   "%s answered %u, a redirect to %s; clawtilla never "
	                   "sends a credential across a redirect, so the "
	                   "request was not repeated -- if %s is where it "
	                   "should go, configure that address instead",
	                   from, status, to, to);
}

gboolean
clawt_http_check_redirect(
	SoupMessage  *message,
	GError      **error
){
	g_autofree gchar *requested_url = NULL;
	GError *refusal;

	g_return_val_if_fail(SOUP_IS_MESSAGE(message), FALSE);

	/*
	 * A message that may follow redirects already has; one that reached
	 * here with a 3xx anyway (more than libsoup's limit of them) is not
	 * this function's business.
	 */
	if ((soup_message_get_flags(message) & SOUP_MESSAGE_NO_REDIRECT) == 0)
		return TRUE;

	requested_url = g_uri_to_string(soup_message_get_uri(message));
	refusal = clawt_http_redirect_refusal(
		requested_url, soup_message_get_status(message),
		soup_message_headers_get_one(
			soup_message_get_response_headers(message), "Location"));

	if (refusal == NULL)
		return TRUE;

	g_propagate_error(error, refusal);
	return FALSE;
}

GBytes *
clawt_http_send_and_read_finish(
	SoupSession   *session,
	GAsyncResult  *result,
	GError       **error
){
	g_autoptr(GBytes) body = NULL;
	SoupMessage *message;

	g_return_val_if_fail(SOUP_IS_SESSION(session), NULL);

	/* The message the result belongs to, which callbacks never get handed. */
	message = soup_session_get_async_result_message(session, result);
	body = soup_session_send_and_read_finish(session, result, error);

	if (body == NULL)
		return NULL;

	if (message != NULL && !clawt_http_check_redirect(message, error))
		return NULL;

	return (GBytes *)g_steal_pointer(&body);
}

/* ── Wiping secrets ──────────────────────────────────────────────── */

/* How many wipes of each kind this process has done: for the tests. */
static gint wipe_counts[CLAWT_HTTP_WIPE_N];

void
clawt_http_wipe(
	gpointer      data,
	gsize         length,
	ClawtHttpWipe kind
){
	if (data != NULL && length > 0)
		memset((void *volatile)data, 0, length);

	if ((guint)kind < CLAWT_HTTP_WIPE_N)
		g_atomic_int_inc(&wipe_counts[kind]);
}

guint
clawt_http_wipe_count(ClawtHttpWipe kind)
{
	if ((guint)kind >= CLAWT_HTTP_WIPE_N)
		return 0;

	return (guint)g_atomic_int_get(&wipe_counts[kind]);
}

/* A buffer the caller gave away, wiped as @kind and freed on the last unref. */
typedef struct {
	gpointer      data;
	gsize         len;
	ClawtHttpWipe kind;
} WipedBuffer;

static void
wiped_buffer_free(gpointer user_data)
{
	WipedBuffer *buffer = user_data;

	clawt_http_wipe(buffer->data, buffer->len, buffer->kind);
	g_free(buffer->data);
	g_free(buffer);
}

static GBytes *
wiped_bytes_new_take(gpointer data, gsize length, ClawtHttpWipe kind)
{
	WipedBuffer *buffer = g_new0(WipedBuffer, 1);

	buffer->data = data;
	buffer->len = length;
	buffer->kind = kind;

	return g_bytes_new_with_free_func(data != NULL ? data : "", length,
	                                  wiped_buffer_free, buffer);
}

GBytes *
clawt_http_secret_bytes_new_take(
	gchar *data,
	gsize  length
){
	return wiped_bytes_new_take(data, data != NULL ? length : 0,
	                            CLAWT_HTTP_WIPE_REQUEST);
}

/* ── Bounded response bodies ─────────────────────────────────────── */

/* One read at a time; the last read asks only for what fits plus one. */
#define BOUNDED_CHUNK ((gsize)16384)

/*
 * BoundedRead:
 *
 * The state of one clawt_http_send_and_read_bounded_async(), kept as the
 * task data.  @buf is managed here rather than in a GByteArray: a
 * GByteArray grows by realloc(), which frees the old block -- part of a
 * token answer -- without wiping it.  Here a bigger block is allocated,
 * the bytes copied, and the old block wiped before it is freed.  @buf
 * never holds more than max_bytes + 1 bytes; the one byte past the limit
 * is how an undeclared body is known to be too large.
 */
typedef struct {
	SoupMessage  *message;
	GInputStream *stream;
	guint8       *buf;
	gsize         cap;
	gsize         filled;
	gsize         max_bytes;
	gint          io_priority;
	GError       *outcome_error;
	GBytes       *outcome_body;
} BoundedRead;

static void
bounded_read_free(gpointer data)
{
	BoundedRead *read = data;

	g_clear_object(&read->message);
	g_clear_object(&read->stream);
	g_clear_error(&read->outcome_error);
	g_clear_pointer(&read->outcome_body, g_bytes_unref);

	if (read->buf != NULL) {
		clawt_http_wipe(read->buf, read->cap, CLAWT_HTTP_WIPE_RESPONSE);
		g_free(read->buf);
	}

	g_free(read);
}

/*
 * Makes room for @want more bytes, up to max_bytes + 1 in all.  The old
 * block is wiped (CLAWT_HTTP_WIPE_GROWTH) before it is freed.
 */
static void
bounded_reserve(BoundedRead *read, gsize want)
{
	gsize need = read->filled + want;
	gsize cap;
	guint8 *bigger;

	if (need <= read->cap)
		return;

	cap = read->cap > 0 ? read->cap : BOUNDED_CHUNK;

	while (cap < need)
		cap *= 2;

	if (cap > read->max_bytes + 1)
		cap = read->max_bytes + 1;

	bigger = g_malloc(cap);

	if (read->buf != NULL) {
		memcpy(bigger, read->buf, read->filled);
		clawt_http_wipe(read->buf, read->cap, CLAWT_HTTP_WIPE_GROWTH);
		g_free(read->buf);
	}

	read->buf = bigger;
	read->cap = cap;
}

static void
bounded_return(GTask *task, BoundedRead *read)
{
	if (read->outcome_error != NULL)
		g_task_return_error(task, g_steal_pointer(&read->outcome_error));
	else
		g_task_return_pointer(task, g_steal_pointer(&read->outcome_body),
		                      (GDestroyNotify)g_bytes_unref);
}

static void
on_bounded_closed(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	g_autoptr(GTask) task = user_data;

	g_input_stream_close_finish(G_INPUT_STREAM(source), result, NULL);
	bounded_return(task, g_task_get_task_data(task));
}

/*
 * Ends the read with @error or @body (both taken), after the stream is
 * closed.  Closing an unfinished body makes libsoup skip the rest and
 * drop the connection rather than drain it into one it would reuse.
 *
 * The answer waits for the close.  It used to be returned at once with
 * the close left running, and a caller on a context of its own -- the
 * Matrix refresh worker runs one per pass -- quit its loop on the answer
 * and dropped the context with libsoup's close task still attached to
 * it: context, source and task held each other, and every refresh pass
 * leaked them (LeakSanitizer named them in test-matrix-sso on every run).
 * Takes the task ref.
 */
static void
bounded_finish(GTask *task, BoundedRead *read, GError *error, GBytes *body)
{
	read->outcome_error = error;
	read->outcome_body = body;

	if (read->stream == NULL || g_input_stream_is_closed(read->stream)) {
		bounded_return(task, read);
		g_object_unref(task);
		return;
	}

	g_input_stream_close_async(read->stream, read->io_priority, NULL,
	                           on_bounded_closed, task);
}

/* Takes the task ref. */
static void
bounded_return_too_large(GTask *task, BoundedRead *read)
{
	bounded_finish(task, read,
	               g_error_new(CLAWT_ERROR, CLAWT_ERROR_PROTOCOL,
	                           "the response is larger than %" G_GSIZE_FORMAT
	                           " KiB, so it was not read",
	                           read->max_bytes / 1024),
	               NULL);
}

static void bounded_read_more(GTask *task);

/*
 * Each read lands in the tail of @buf.  Apart from libsoup's own
 * socket buffers, which this cannot reach, @buf is the only copy, and
 * it is handed over (wiped on the last unref) or wiped here.
 */
static void
on_bounded_bytes(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	g_autoptr(GTask) task = user_data;
	BoundedRead *read = g_task_get_task_data(task);
	GError *error = NULL;
	gssize got;
	gpointer body;
	gsize length;
	GBytes *whole;

	got = g_input_stream_read_finish(G_INPUT_STREAM(source), result, &error);

	if (got < 0) {
		bounded_finish(g_steal_pointer(&task), read, error, NULL);
		return;
	}

	read->filled += (gsize)got;

	/* End of the body: hand the block over; it is wiped on the last unref. */
	if (got == 0) {
		body = read->buf;
		length = read->cap;
		read->buf = NULL;
		read->cap = 0;
		whole = wiped_bytes_new_take(body, length, CLAWT_HTTP_WIPE_RESPONSE);

		/* The caller sees the body; the whole block is wiped with it. */
		bounded_finish(g_steal_pointer(&task), read, NULL,
		               g_bytes_new_from_bytes(whole, 0, read->filled));
		g_bytes_unref(whole);
		return;
	}

	if (read->filled > read->max_bytes) {
		bounded_return_too_large(g_steal_pointer(&task), read);
		return;
	}

	bounded_read_more(g_steal_pointer(&task));
}

/* Asks for no more than one byte past the limit. Takes the task ref. */
static void
bounded_read_more(GTask *task)
{
	BoundedRead *read = g_task_get_task_data(task);
	gsize want;

	want = read->max_bytes + 1 - read->filled;

	if (want > BOUNDED_CHUNK)
		want = BOUNDED_CHUNK;

	bounded_reserve(read, want);
	g_input_stream_read_async(read->stream, read->buf + read->filled, want,
	                          read->io_priority,
	                          g_task_get_cancellable(task),
	                          on_bounded_bytes, task);
}

static void
on_bounded_sent(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	g_autoptr(GTask) task = user_data;
	BoundedRead *read = g_task_get_task_data(task);
	SoupMessageHeaders *headers;
	GError *error = NULL;

	read->stream = soup_session_send_finish(SOUP_SESSION(source), result,
	                                        &error);

	if (read->stream == NULL) {
		g_task_return_error(task, error);
		return;
	}

	/* A refused redirect is never read as the answer. */
	if (!clawt_http_check_redirect(read->message, &error)) {
		bounded_finish(g_steal_pointer(&task), read, error, NULL);
		return;
	}

	/* A declared length over the limit is refused before any byte is read. */
	headers = soup_message_get_response_headers(read->message);

	if (headers != NULL &&
	    soup_message_headers_get_encoding(headers) ==
	        SOUP_ENCODING_CONTENT_LENGTH &&
	    (guint64)soup_message_headers_get_content_length(headers) >
	        (guint64)read->max_bytes) {
		bounded_return_too_large(g_steal_pointer(&task), read);
		return;
	}

	bounded_read_more(g_steal_pointer(&task));
}

void
clawt_http_send_and_read_bounded_async(
	SoupSession         *session,
	SoupMessage         *message,
	gsize                max_bytes,
	gint                 io_priority,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
){
	GTask *task;
	BoundedRead *read;

	g_return_if_fail(SOUP_IS_SESSION(session));
	g_return_if_fail(SOUP_IS_MESSAGE(message));

	task = g_task_new(session, cancellable, callback, user_data);
	g_task_set_source_tag(task, clawt_http_send_and_read_bounded_async);

	read = g_new0(BoundedRead, 1);
	read->message = g_object_ref(message);
	read->max_bytes = max_bytes;
	read->io_priority = io_priority;
	g_task_set_task_data(task, read, bounded_read_free);

	soup_session_send_async(session, message, io_priority, cancellable,
	                        on_bounded_sent, task);
}

GBytes *
clawt_http_send_and_read_bounded_finish(
	GAsyncResult  *result,
	GError       **error
){
	g_return_val_if_fail(G_IS_TASK(result), NULL);
	g_return_val_if_fail(g_task_get_source_tag(G_TASK(result)) ==
	                     clawt_http_send_and_read_bounded_async, NULL);

	return g_task_propagate_pointer(G_TASK(result), error);
}

GBytes *
clawt_http_send_and_read(
	SoupSession   *session,
	SoupMessage   *message,
	GCancellable  *cancellable,
	GError       **error
){
	g_autoptr(GBytes) body = NULL;

	g_return_val_if_fail(SOUP_IS_SESSION(session), NULL);
	g_return_val_if_fail(SOUP_IS_MESSAGE(message), NULL);

	body = soup_session_send_and_read(session, message, cancellable, error);

	if (body == NULL)
		return NULL;

	if (!clawt_http_check_redirect(message, error))
		return NULL;

	return (GBytes *)g_steal_pointer(&body);
}

/* ── Bounded request bodies, for any SoupServer here ─────────────── */

/*
 * RefusalClose:
 *
 * A rejected HTTP connection may already have more upload bytes queued
 * in TCP. Closing it with unread bytes sends RST and can hide the 413
 * from ordinary clients. Drain into a fixed buffer after replying, but
 * only for one second; an idle or endless sender cannot retain the
 * connection indefinitely. The same deadline also bounds the write.
 */
typedef struct {
	GIOStream *stream;
	GCancellable *cancellable;
	GSource *deadline;
	gchar *response;
	guchar buffer[8192];
} RefusalClose;

/**
 * on_refusal_closed:
 * @source: stolen connection
 * @result: completion of closing the connection
 * @user_data: owned rejection state
 *
 * Release every resource once the asynchronous close has finished.
 */
static void
on_refusal_closed(GObject *source, GAsyncResult *result, gpointer user_data)
{
	RefusalClose *state = user_data;

	g_io_stream_close_finish(G_IO_STREAM(source), result, NULL);
	g_object_unref(state->stream);
	g_object_unref(state->cancellable);
	g_free(state->response);
	g_free(state);
}

/**
 * close_refusal:
 * @state: owned rejection state
 *
 * Stop the deadline before closing. Do not pass its cancelled token to
 * close: the descriptor must actually close even after a timeout.
 */
static void
close_refusal(RefusalClose *state)
{
	g_source_destroy(state->deadline);
	g_source_unref(state->deadline);
	g_io_stream_close_async(state->stream, G_PRIORITY_DEFAULT, NULL,
		on_refusal_closed, state);
}

/**
 * on_refusal_drained:
 * @source: rejected connection's input stream
 * @result: completion of discarding one bounded buffer
 * @user_data: owned rejection state
 *
 * Discard only while the grace period remains. The peer normally closes
 * after reading 413; otherwise cancellation ends the read at the deadline.
 */
static void
on_refusal_drained(GObject *source, GAsyncResult *result, gpointer user_data)
{
	RefusalClose *state = user_data;
	gssize count;

	count = g_input_stream_read_finish(G_INPUT_STREAM(source), result, NULL);
	if (count <= 0 || g_cancellable_is_cancelled(state->cancellable)) {
		close_refusal(state);
		return;
	}
	g_input_stream_read_async(G_INPUT_STREAM(source), state->buffer,
		sizeof(state->buffer), G_PRIORITY_DEFAULT, state->cancellable,
		on_refusal_drained, state);
}

/**
 * on_refusal_written:
 * @source: output stream of the rejected connection
 * @result: completion of writing the fixed HTTP response
 * @user_data: owned rejection state
 *
 * Let in-flight upload bytes drain after writing the response so that
 * closing the socket does not replace a usable HTTP error with TCP RST.
 */
static void
on_refusal_written(GObject *source, GAsyncResult *result, gpointer user_data)
{
	RefusalClose *state = user_data;

	if (!g_output_stream_write_all_finish(G_OUTPUT_STREAM(source), result,
		NULL, NULL)) {
		close_refusal(state);
		return;
	}
	g_input_stream_read_async(g_io_stream_get_input_stream(state->stream),
		state->buffer, sizeof(state->buffer), G_PRIORITY_DEFAULT,
		state->cancellable, on_refusal_drained, state);
}

/**
 * on_refusal_deadline:
 * @user_data: rejection state with an outstanding write or read
 *
 * Bound cleanup even if the sender neither finishes uploading nor closes.
 *
 * Returns: %G_SOURCE_REMOVE after cancelling the outstanding operation
 */
static gboolean
on_refusal_deadline(gpointer user_data)
{
	RefusalClose *state = user_data;

	g_cancellable_cancel(state->cancellable);
	return G_SOURCE_REMOVE;
}

void
clawt_http_server_refuse(
	SoupServerMessage *message,
	guint              status,
	const gchar       *content_type,
	const gchar       *body
){
	GIOStream *stream;
	RefusalClose *state;
	const gchar *phrase;
	gsize length;

	g_return_if_fail(SOUP_IS_SERVER_MESSAGE(message));

	stream = soup_server_message_steal_connection(message);
	if (stream == NULL)
		return;

	/* RFC 9110's name; libsoup still says "Request Entity Too Large". */
	phrase = (status == 413) ? "Content Too Large"
	                         : soup_status_get_phrase(status);
	length = (body != NULL) ? strlen(body) : 0;

	state = g_new0(RefusalClose, 1);
	state->stream = stream;
	state->cancellable = g_cancellable_new();
	state->response = g_strdup_printf(
		"HTTP/1.1 %u %s\r\n"
		"Connection: close\r\n"
		"%s%s%s"
		"Content-Length: %" G_GSIZE_FORMAT "\r\n\r\n%s",
		status, (phrase != NULL) ? phrase : "Refused",
		(length > 0 && content_type != NULL) ? "Content-Type: " : "",
		(length > 0 && content_type != NULL) ? content_type : "",
		(length > 0 && content_type != NULL) ? "\r\n" : "",
		length, (body != NULL) ? body : "");
	state->deadline = g_timeout_source_new(1000);
	g_source_set_callback(state->deadline, on_refusal_deadline, state, NULL);
	g_source_attach(state->deadline, g_main_context_get_thread_default());
	g_output_stream_write_all_async(g_io_stream_get_output_stream(stream),
		state->response, strlen(state->response), G_PRIORITY_DEFAULT,
		state->cancellable, on_refusal_written, state);
}

/*
 * refuse_oversized_body:
 * @message: request that exceeded the configured cap
 *
 * Setting a status while libsoup is reading a body does not interrupt
 * that read, so the connection is stolen and answered 413 by hand.
 */
static void
refuse_oversized_body(SoupServerMessage *message)
{
	clawt_http_server_refuse(message, 413, NULL, NULL);
}

/*
 * on_got_chunk:
 * @message: request owning the bounded body buffer
 * @chunk: newly received decoded body bytes
 * @user_data: ingress defining the byte limit
 *
 * libsoup's automatic accumulation is disabled before any body arrives.
 * Only retain a chunk if the total fits, using subtraction to avoid
 * overflowing the byte count on hostile input.
 */
static void
on_got_chunk(SoupServerMessage *message, GBytes *chunk, gpointer user_data)
{
	gsize max_body_bytes = GPOINTER_TO_SIZE(user_data);
	SoupMessageBody *body = g_object_get_data(G_OBJECT(message),
		"clawt-bounded-body");
	gsize length = g_bytes_get_size(chunk);

	if (length > max_body_bytes - (gsize)body->length) {
		refuse_oversized_body(message);
		return;
	}
	soup_message_body_append_bytes(body, chunk);
}

/*
 * on_got_headers:
 * @message: request whose headers have just arrived
 * @user_data: ingress defining the byte limit
 *
 * Refuse a declared oversized body before reading it. Other requests
 * use a separately owned, bounded buffer populated by on_got_chunk().
 */
static void
on_got_headers(SoupServerMessage *message, gpointer user_data)
{
	gsize max_body_bytes = GPOINTER_TO_SIZE(user_data);
	SoupMessageHeaders *headers =
		soup_server_message_get_request_headers(message);
	goffset declared = soup_message_headers_get_content_length(headers);

	soup_message_body_set_accumulate(
		soup_server_message_get_request_body(message), FALSE);
	if (declared > 0 && (guint64)declared > max_body_bytes) {
		refuse_oversized_body(message);
		return;
	}
	g_object_set_data_full(G_OBJECT(message), "clawt-bounded-body",
		soup_message_body_new(), (GDestroyNotify)soup_message_body_unref);
	g_signal_connect(message, "got-chunk", G_CALLBACK(on_got_chunk), user_data);
}

static void
on_request_started(SoupServer        *server,
                   SoupServerMessage *message,
                   gpointer           user_data)
{
    (void)server;

    g_signal_connect(message, "got-headers", G_CALLBACK(on_got_headers),
                     user_data);
}


void
clawt_http_server_limit_bodies(
	SoupServer *server,
	gsize       max_body_bytes
){
	g_return_if_fail(SOUP_IS_SERVER(server));

	g_signal_connect(server, "request-started", G_CALLBACK(on_request_started),
		GSIZE_TO_POINTER(max_body_bytes));
}

SoupMessageBody *
clawt_http_server_message_body(
	SoupServerMessage *message
){
	return g_object_get_data(G_OBJECT(message), "clawt-bounded-body");
}
