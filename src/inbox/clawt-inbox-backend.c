/*
 * clawt-inbox-backend.c - One mail service an inbox lives on
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * The interface, the finish functions every backend shares, a bounded
 * JSON request, and the self-reconnecting push stream both services use.
 */

#include "clawtilla.h"
#include "inbox/clawt-inbox-backend.h"
#include "integration/clawt-mcp-http-client.h"
#include "clawt-http.h"

#include <string.h>

G_DEFINE_INTERFACE(ClawtInboxBackend, clawt_inbox_backend, G_TYPE_OBJECT)

static void
clawt_inbox_backend_default_init(
	ClawtInboxBackendInterface *iface
){
	(void)iface;
}

const gchar *
clawt_inbox_backend_get_address(
	ClawtInboxBackend *self
){
	g_return_val_if_fail(CLAWT_IS_INBOX_BACKEND(self), NULL);
	return CLAWT_INBOX_BACKEND_GET_IFACE(self)->get_address(self);
}

const gchar *
clawt_inbox_backend_get_service(
	ClawtInboxBackend *self
){
	g_return_val_if_fail(CLAWT_IS_INBOX_BACKEND(self), NULL);
	return CLAWT_INBOX_BACKEND_GET_IFACE(self)->get_service(self);
}

void
clawt_inbox_backend_list_async(
	ClawtInboxBackend     *self,
	const ClawtInboxQuery *query,
	GCancellable          *cancellable,
	GAsyncReadyCallback    callback,
	gpointer               user_data
){
	g_return_if_fail(CLAWT_IS_INBOX_BACKEND(self));
	g_return_if_fail(query != NULL);
	CLAWT_INBOX_BACKEND_GET_IFACE(self)->list_async(self, query, cancellable,
	                                                callback, user_data);
}

/*
 * A listing travels as a small struct: the messages and the next page's
 * cursor, so one GTask pointer carries both.
 */
typedef struct {
	GPtrArray *messages;
	gchar     *cursor;
} Listing;

static void
listing_free(
	gpointer data
){
	Listing *listing = data;

	g_clear_pointer(&listing->messages, g_ptr_array_unref);
	g_free(listing->cursor);
	g_free(listing);
}

void
clawt_inbox_backend_return_listing(
	GTask     *task,
	GPtrArray *messages,
	gchar     *cursor
){
	Listing *listing = g_new0(Listing, 1);

	listing->messages = messages;
	listing->cursor = cursor;
	g_task_return_pointer(task, listing, listing_free);
	g_object_unref(task);
}

static GPtrArray *
task_list_finish(
	ClawtInboxBackend  *self,
	GAsyncResult       *result,
	gchar             **next_cursor,
	GError            **error
){
	Listing *listing;
	GPtrArray *messages;

	(void)self;

	if (next_cursor != NULL)
		*next_cursor = NULL;

	listing = g_task_propagate_pointer(G_TASK(result), error);
	if (listing == NULL)
		return NULL;

	messages = g_steal_pointer(&listing->messages);
	if (next_cursor != NULL)
		*next_cursor = g_steal_pointer(&listing->cursor);
	listing_free(listing);

	return messages;
}

GPtrArray *
clawt_inbox_backend_list_finish(
	ClawtInboxBackend  *self,
	GAsyncResult       *result,
	gchar             **next_cursor,
	GError            **error
){
	g_return_val_if_fail(CLAWT_IS_INBOX_BACKEND(self), NULL);
	return CLAWT_INBOX_BACKEND_GET_IFACE(self)->list_finish(self, result,
	                                                        next_cursor, error);
}

void
clawt_inbox_backend_get_async(
	ClawtInboxBackend   *self,
	const gchar         *message_id,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
){
	g_return_if_fail(CLAWT_IS_INBOX_BACKEND(self));
	g_return_if_fail(message_id != NULL);
	CLAWT_INBOX_BACKEND_GET_IFACE(self)->get_async(self, message_id,
	                                               cancellable, callback,
	                                               user_data);
}

static ClawtInboxMessage *
task_get_finish(
	ClawtInboxBackend  *self,
	GAsyncResult       *result,
	GError            **error
){
	(void)self;
	return g_task_propagate_pointer(G_TASK(result), error);
}

ClawtInboxMessage *
clawt_inbox_backend_get_finish(
	ClawtInboxBackend  *self,
	GAsyncResult       *result,
	GError            **error
){
	g_return_val_if_fail(CLAWT_IS_INBOX_BACKEND(self), NULL);
	return CLAWT_INBOX_BACKEND_GET_IFACE(self)->get_finish(self, result, error);
}

void
clawt_inbox_backend_set_read_async(
	ClawtInboxBackend   *self,
	const gchar         *message_id,
	gboolean             read,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
){
	g_return_if_fail(CLAWT_IS_INBOX_BACKEND(self));
	g_return_if_fail(message_id != NULL);
	CLAWT_INBOX_BACKEND_GET_IFACE(self)->set_read_async(self, message_id, read,
	                                                    cancellable, callback,
	                                                    user_data);
}

static gboolean
task_set_read_finish(
	ClawtInboxBackend  *self,
	GAsyncResult       *result,
	GError            **error
){
	(void)self;
	return g_task_propagate_boolean(G_TASK(result), error);
}

gboolean
clawt_inbox_backend_set_read_finish(
	ClawtInboxBackend  *self,
	GAsyncResult       *result,
	GError            **error
){
	g_return_val_if_fail(CLAWT_IS_INBOX_BACKEND(self), FALSE);
	return CLAWT_INBOX_BACKEND_GET_IFACE(self)->set_read_finish(self, result,
	                                                            error);
}

void
clawt_inbox_backend_send_async(
	ClawtInboxBackend        *self,
	const ClawtInboxOutgoing *outgoing,
	GCancellable             *cancellable,
	GAsyncReadyCallback       callback,
	gpointer                  user_data
){
	g_return_if_fail(CLAWT_IS_INBOX_BACKEND(self));
	g_return_if_fail(outgoing != NULL);
	CLAWT_INBOX_BACKEND_GET_IFACE(self)->send_async(self, outgoing, cancellable,
	                                                callback, user_data);
}

static gchar *
task_send_finish(
	ClawtInboxBackend  *self,
	GAsyncResult       *result,
	GError            **error
){
	(void)self;
	return g_task_propagate_pointer(G_TASK(result), error);
}

gchar *
clawt_inbox_backend_send_finish(
	ClawtInboxBackend  *self,
	GAsyncResult       *result,
	GError            **error
){
	g_return_val_if_fail(CLAWT_IS_INBOX_BACKEND(self), NULL);
	return CLAWT_INBOX_BACKEND_GET_IFACE(self)->send_finish(self, result, error);
}

void
clawt_inbox_backend_poll_async(
	ClawtInboxBackend   *self,
	const gchar         *cursor,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
){
	g_return_if_fail(CLAWT_IS_INBOX_BACKEND(self));
	CLAWT_INBOX_BACKEND_GET_IFACE(self)->poll_async(self, cursor, cancellable,
	                                                callback, user_data);
}

GPtrArray *
clawt_inbox_backend_poll_finish(
	ClawtInboxBackend  *self,
	GAsyncResult       *result,
	gchar             **new_cursor,
	GError            **error
){
	g_return_val_if_fail(CLAWT_IS_INBOX_BACKEND(self), NULL);
	return CLAWT_INBOX_BACKEND_GET_IFACE(self)->poll_finish(self, result,
	                                                        new_cursor, error);
}

void
clawt_inbox_backend_iface_use_tasks(
	ClawtInboxBackendInterface *iface
){
	iface->list_finish = task_list_finish;
	iface->get_finish = task_get_finish;
	iface->set_read_finish = task_set_read_finish;
	iface->send_finish = task_send_finish;
	iface->poll_finish = task_list_finish;
}

gboolean
clawt_inbox_backend_watch(
	ClawtInboxBackend  *self,
	ClawtInboxPushFunc  func,
	gpointer            user_data
){
	ClawtInboxBackendInterface *iface;

	g_return_val_if_fail(CLAWT_IS_INBOX_BACKEND(self), FALSE);

	iface = CLAWT_INBOX_BACKEND_GET_IFACE(self);
	if (iface->watch == NULL)
		return FALSE;
	return iface->watch(self, func, user_data);
}

void
clawt_inbox_backend_unwatch(
	ClawtInboxBackend *self
){
	ClawtInboxBackendInterface *iface;

	g_return_if_fail(CLAWT_IS_INBOX_BACKEND(self));

	iface = CLAWT_INBOX_BACKEND_GET_IFACE(self);
	if (iface->unwatch != NULL)
		iface->unwatch(self);
}

gboolean
clawt_inbox_backend_is_streaming(
	ClawtInboxBackend *self
){
	ClawtInboxBackendInterface *iface;

	g_return_val_if_fail(CLAWT_IS_INBOX_BACKEND(self), FALSE);

	iface = CLAWT_INBOX_BACKEND_GET_IFACE(self);
	return iface->is_streaming != NULL && iface->is_streaming(self);
}

/* ── A bounded JSON request ──────────────────────────────────────── */

/* Redirects followed for one request, all on the origin it was sent to. */
#define MAX_SAME_ORIGIN_HOPS (3)

typedef struct {
	SoupSession *session;
	SoupMessage *message;
	gchar       *method;
	gchar       *authorization;
	GBytes      *body;
	guint        hops;
} JsonCall;

static void
json_call_free(
	gpointer data
){
	JsonCall *call = data;

	g_clear_object(&call->session);
	g_clear_object(&call->message);
	g_free(call->method);
	if (call->authorization != NULL)
		memset(call->authorization, 0, strlen(call->authorization));
	g_free(call->authorization);
	g_clear_pointer(&call->body, g_bytes_unref);
	g_free(call);
}

static void on_json_sent(GObject *source, GAsyncResult *result, gpointer data);

/* A message for @url carrying everything the call carries. */
static SoupMessage *
json_message(
	JsonCall    *call,
	const gchar *method,
	const gchar *url,
	gboolean     with_body
){
	SoupMessage *message = clawt_http_message_new(method, url,
	                                              call->authorization != NULL
	                                              ? CLAWT_HTTP_CARRIES_CREDENTIALS
	                                              : CLAWT_HTTP_NO_CREDENTIALS);
	SoupMessageHeaders *headers;

	if (message == NULL)
		return NULL;

	headers = soup_message_get_request_headers(message);
	soup_message_headers_replace(headers, "Accept", "application/json");
	if (call->authorization != NULL)
		soup_message_headers_replace(headers, "Authorization",
		                             call->authorization);
	if (with_body && call->body != NULL)
		soup_message_set_request_body_from_bytes(message, "application/json",
		                                         call->body);
	return message;
}

/*
 * A redirect to the same scheme, host and port is followed, a few times
 * at most: a JMAP server answers /.well-known/jmap with one to its
 * session, and the credential is going nowhere it was not already sent.
 * Anywhere else is refused by clawt_http_check_redirect() as before.
 *
 * Returns: %TRUE when the request was sent again
 */
static gboolean
follow_same_origin(
	GTask    *task,
	JsonCall *call
){
	guint status = soup_message_get_status(call->message);
	const gchar *location;
	g_autoptr(GUri) next = NULL;
	g_autofree gchar *url = NULL;
	g_autoptr(SoupMessage) message = NULL;
	GUri *from;
	gboolean see_other;

	if (status != 301 && status != 302 && status != 303 && status != 307 &&
	    status != 308)
		return FALSE;
	if (call->hops >= MAX_SAME_ORIGIN_HOPS)
		return FALSE;

	location = soup_message_headers_get_one(
		soup_message_get_response_headers(call->message), "Location");
	if (location == NULL)
		return FALSE;

	from = soup_message_get_uri(call->message);
	next = g_uri_parse_relative(from, location, G_URI_FLAGS_ENCODED, NULL);
	if (next == NULL ||
	    g_strcmp0(g_uri_get_scheme(next), g_uri_get_scheme(from)) != 0 ||
	    g_ascii_strcasecmp(g_uri_get_host(next) != NULL ? g_uri_get_host(next) : "",
	                       g_uri_get_host(from) != NULL ? g_uri_get_host(from) : "") != 0 ||
	    g_uri_get_port(next) != g_uri_get_port(from))
		return FALSE;

	/* 303, and 301/302 for anything but GET, become a GET without a body */
	see_other = status == 303 ||
	            ((status == 301 || status == 302) &&
	             g_strcmp0(call->method, "GET") != 0);
	url = g_uri_to_string(next);
	message = json_message(call, see_other ? "GET" : call->method, url,
	                       !see_other);
	if (message == NULL)
		return FALSE;

	call->hops++;
	g_set_object(&call->message, message);
	clawt_mcp_http_send_bounded_async(call->session, call->message,
	                                  CLAWT_INBOX_MAX_RESPONSE_BYTES,
	                                  g_task_get_cancellable(task), on_json_sent,
	                                  task);
	return TRUE;
}

/*
 * The service's own reason, when it sent one in a shape we know --
 * `message`, `error` (string or object with `message`), `detail` or a
 * JMAP `description` -- cut to one line.  Never the raw body.
 */
static gchar *
service_reason(
	JsonNode *root
){
	static const gchar *const names[] = { "message", "error", "detail",
	                                      "description", "name" };
	JsonObject *object;
	guint i;

	if (root == NULL || !JSON_NODE_HOLDS_OBJECT(root))
		return NULL;
	object = json_node_get_object(root);

	for (i = 0; i < G_N_ELEMENTS(names); i++) {
		JsonNode *member = json_object_get_member(object, names[i]);

		if (member == NULL)
			continue;
		if (JSON_NODE_HOLDS_VALUE(member) &&
		    json_node_get_value_type(member) == G_TYPE_STRING) {
			g_autofree gchar *line = g_strdup(json_node_get_string(member));
			gchar *p;

			for (p = line; *p != '\0'; p++) {
				if (*p == '\n' || *p == '\r')
					*p = ' ';
			}
			return clawt_inbox_truncate(line, 300, NULL);
		}
		if (JSON_NODE_HOLDS_OBJECT(member)) {
			gchar *nested = service_reason(member);

			if (nested != NULL)
				return nested;
		}
	}

	return NULL;
}

static void
on_json_sent(
	GObject      *source,
	GAsyncResult *result,
	gpointer      data
){
	GTask *task = data;
	JsonCall *call = g_task_get_task_data(task);
	g_autoptr(GError) error = NULL;
	g_autoptr(GBytes) body = NULL;
	g_autoptr(JsonParser) parser = NULL;
	JsonNode *root = NULL;
	const gchar *bytes;
	gsize length = 0;
	guint status;

	(void)source;

	body = clawt_mcp_http_send_bounded_finish(result, &error);

	/*
	 * Before the error: the bounded reader already calls a refused
	 * redirect a failure, and a same-origin one is the one this follows.
	 */
	if (follow_same_origin(task, call))
		return;

	if (body == NULL) {
		g_task_return_error(task, g_steal_pointer(&error));
		g_object_unref(task);
		return;
	}

	if (!clawt_http_check_redirect(call->message, &error)) {
		g_task_return_error(task, g_steal_pointer(&error));
		g_object_unref(task);
		return;
	}

	status = soup_message_get_status(call->message);

	/* Two statements: argument order is unspecified (see AGENTS.md). */
	bytes = g_bytes_get_data(body, &length);

	if (length > 0) {
		parser = json_parser_new();
		if (json_parser_load_from_data(parser, bytes, (gssize)length, NULL))
			root = json_parser_get_root(parser);
	}

	if (status < 200 || status >= 300) {
		g_autofree gchar *reason = service_reason(root);

		/* the status rides in the error's code so a caller can tell 404 */
		g_task_return_new_error(task, CLAWT_ERROR,
		                        status == 404 ? CLAWT_ERROR_NOT_FOUND
		                        : (status == 401 || status == 403)
		                          ? CLAWT_ERROR_PERMISSION_DENIED
		                          : CLAWT_ERROR_FAILED,
		                        "HTTP %u%s%s", status,
		                        reason != NULL ? ": " : "",
		                        reason != NULL ? reason : "");
		g_object_unref(task);
		return;
	}

	if (length > 0 && root == NULL) {
		g_task_return_new_error(task, CLAWT_ERROR, CLAWT_ERROR_FAILED,
		                        "the service answered HTTP %u with something "
		                        "that is not JSON", status);
		g_object_unref(task);
		return;
	}

	/* An empty 2xx is an empty object, never a node holding none. */
	if (root == NULL) {
		JsonNode *empty = json_node_new(JSON_NODE_OBJECT);

		json_node_take_object(empty, json_object_new());
		g_task_return_pointer(task, empty, (GDestroyNotify)json_node_unref);
	} else
		g_task_return_pointer(task, json_node_copy(root),
		                      (GDestroyNotify)json_node_unref);
	g_object_unref(task);
}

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
){
	GTask *task;
	JsonCall *call;

	g_return_if_fail(SOUP_IS_SESSION(session));
	g_return_if_fail(method != NULL && url != NULL);

	task = g_task_new(NULL, cancellable, callback, user_data);

	call = g_new0(JsonCall, 1);
	call->session = g_object_ref(session);
	call->method = g_strdup(method);
	call->authorization = g_strdup(authorization);
	if (body != NULL) {
		gchar *data = json_to_string(body, FALSE);
		gsize length = strlen(data);

		call->body = g_bytes_new_take(data, length);
	}
	call->message = json_message(call, method, url, TRUE);
	if (call->message == NULL) {
		json_call_free(call);
		g_task_return_new_error(task, CLAWT_ERROR, CLAWT_ERROR_INVALID_ARGUMENT,
		                        "not a URL the mail service can be reached at");
		g_object_unref(task);
		return;
	}
	g_task_set_task_data(task, call, json_call_free);

	/* the task data keeps the message alive until the finish reads it */
	clawt_mcp_http_send_bounded_async(session, call->message,
	                                  CLAWT_INBOX_MAX_RESPONSE_BYTES,
	                                  cancellable, on_json_sent, task);
}

JsonNode *
clawt_inbox_http_json_finish(
	GAsyncResult  *result,
	guint         *status,
	GError       **error
){
	GTask *task = G_TASK(result);
	JsonCall *call = g_task_get_task_data(task);

	if (status != NULL)
		*status = (call != NULL && call->message != NULL)
		          ? soup_message_get_status(call->message) : 0;

	return g_task_propagate_pointer(task, error);
}

/* ── Time ────────────────────────────────────────────────────────── */

gint64
clawt_inbox_time_from_iso8601(
	const gchar *text
){
	g_autoptr(GDateTime) time = NULL;
	g_autoptr(GTimeZone) utc = NULL;

	if (text == NULL || *text == '\0')
		return 0;

	utc = g_time_zone_new_utc();
	time = g_date_time_new_from_iso8601(text, utc);
	if (time == NULL)
		return 0;

	return g_date_time_to_unix_usec(time);
}

gchar *
clawt_inbox_time_to_iso8601(
	gint64 when
){
	g_autoptr(GDateTime) time = g_date_time_new_from_unix_utc_usec(when);

	if (time == NULL)
		return g_strdup("1970-01-01T00:00:00Z");

	return g_date_time_format(time, "%Y-%m-%dT%H:%M:%S.%fZ");
}

/* ── The push stream ─────────────────────────────────────────────── */

#define SOCKET_BACKOFF_MIN (5)
#define SOCKET_BACKOFF_MAX (300)
#define SOCKET_MAX_FRAME   (4 * 1024 * 1024)

struct _ClawtInboxSocket {
	SoupSession               *session;
	GMainContext              *context;
	GCancellable              *cancellable;
	gchar                     *protocol;
	ClawtInboxSocketOpenFunc   open;
	ClawtInboxSocketHelloFunc  hello;
	ClawtInboxSocketFrameFunc  frame;
	gpointer                   backend_data;
	ClawtInboxPushFunc         push;
	gpointer                   push_data;

	SoupWebsocketConnection   *connection;
	GSource                   *retry;
	guint                      backoff;
	gboolean                   connecting;
};

static void socket_connect(ClawtInboxSocket *self);

static gboolean
on_socket_retry(
	gpointer data
){
	ClawtInboxSocket *self = data;

	g_clear_pointer(&self->retry, g_source_unref);
	socket_connect(self);
	return G_SOURCE_REMOVE;
}

/*
 * Arms the next attempt on the socket's own context -- the one captured
 * when it was made, not whichever happens to be thread-default inside a
 * libsoup callback.
 */
static void
socket_schedule(
	ClawtInboxSocket *self
){
	if (self->retry != NULL || g_cancellable_is_cancelled(self->cancellable))
		return;

	self->backoff = self->backoff == 0
		? SOCKET_BACKOFF_MIN : MIN(self->backoff * 2, SOCKET_BACKOFF_MAX);

	self->retry = g_timeout_source_new_seconds(self->backoff);
	g_source_set_callback(self->retry, on_socket_retry, self, NULL);
	g_source_attach(self->retry, self->context);
}

static void
on_socket_frame(
	SoupWebsocketConnection *connection,
	gint                     type,
	GBytes                  *message,
	gpointer                 data
){
	ClawtInboxSocket *self = data;
	g_autofree gchar *text = NULL;
	const gchar *bytes;
	gsize length = 0;

	(void)connection;

	if (type != SOUP_WEBSOCKET_DATA_TEXT)
		return;

	bytes = g_bytes_get_data(message, &length);
	if (bytes == NULL || length == 0 || length > SOCKET_MAX_FRAME)
		return;

	/* a frame that opened is a stream that works: the back-off resets */
	self->backoff = 0;

	text = g_strndup(bytes, length);
	if (self->frame(text, self->backend_data) && self->push != NULL)
		self->push(self->push_data);
}

static void
on_socket_closed(
	SoupWebsocketConnection *connection,
	gpointer                 data
){
	ClawtInboxSocket *self = data;

	if (self->connection != connection)
		return;

	g_signal_handlers_disconnect_by_data(connection, self);
	g_clear_object(&self->connection);

	/*
	 * Mail may have arrived while the stream was down: one push now
	 * makes the service poll, so the gap costs nothing.
	 */
	if (self->push != NULL && !g_cancellable_is_cancelled(self->cancellable))
		self->push(self->push_data);
	socket_schedule(self);
}

static void
on_socket_open(
	GObject      *source,
	GAsyncResult *result,
	gpointer      data
){
	ClawtInboxSocket *self = data;
	g_autoptr(GError) error = NULL;
	SoupWebsocketConnection *connection;
	g_autofree gchar *hello = NULL;

	connection = soup_session_websocket_connect_finish(SOUP_SESSION(source),
	                                                   result, &error);
	if (g_error_matches(error, G_IO_ERROR, G_IO_ERROR_CANCELLED))
		return;   /* freed: @self may be gone, touch nothing */

	self->connecting = FALSE;

	if (connection == NULL) {
		g_debug("inbox: no push stream yet: %s", error->message);
		socket_schedule(self);
		return;
	}

	self->connection = connection;
	soup_websocket_connection_set_keepalive_interval(connection, 30);
	soup_websocket_connection_set_max_incoming_payload_size(connection,
	                                                        SOCKET_MAX_FRAME);
	g_signal_connect(connection, "message", G_CALLBACK(on_socket_frame), self);
	g_signal_connect(connection, "closed", G_CALLBACK(on_socket_closed), self);

	if (self->hello != NULL)
		hello = self->hello(self->backend_data);
	if (hello != NULL)
		soup_websocket_connection_send_text(connection, hello);
}

static void
socket_connect(
	ClawtInboxSocket *self
){
	g_autoptr(SoupMessage) message = NULL;
	const gchar *protocols[2] = { NULL, NULL };

	if (self->connection != NULL || self->connecting ||
	    g_cancellable_is_cancelled(self->cancellable))
		return;

	message = self->open(self->backend_data);
	if (message == NULL) {
		socket_schedule(self);
		return;
	}

	protocols[0] = self->protocol;
	self->connecting = TRUE;

	g_main_context_push_thread_default(self->context);
	soup_session_websocket_connect_async(self->session, message, NULL,
	                                     self->protocol != NULL
	                                     ? (gchar **)protocols : NULL,
	                                     G_PRIORITY_DEFAULT, self->cancellable,
	                                     on_socket_open, self);
	g_main_context_pop_thread_default(self->context);
}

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
){
	ClawtInboxSocket *self;

	g_return_val_if_fail(SOUP_IS_SESSION(session), NULL);
	g_return_val_if_fail(open != NULL && frame != NULL, NULL);

	self = g_new0(ClawtInboxSocket, 1);
	self->session = g_object_ref(session);
	self->context = g_main_context_ref_thread_default();
	self->cancellable = g_cancellable_new();
	self->protocol = g_strdup(protocol);
	self->open = open;
	self->hello = hello;
	self->frame = frame;
	self->backend_data = backend_data;
	self->push = push;
	self->push_data = push_data;

	socket_connect(self);

	return self;
}

gboolean
clawt_inbox_socket_is_open(
	ClawtInboxSocket *self
){
	return self != NULL && self->connection != NULL &&
	       soup_websocket_connection_get_state(self->connection) ==
	       SOUP_WEBSOCKET_STATE_OPEN;
}

void
clawt_inbox_socket_free(
	ClawtInboxSocket *self
){
	if (self == NULL)
		return;

	/*
	 * Cancel first, so a connect in flight finishes as cancelled and
	 * on_socket_open() touches nothing; then the stream and the timer.
	 */
	g_cancellable_cancel(self->cancellable);

	if (self->retry != NULL) {
		g_source_destroy(self->retry);
		g_clear_pointer(&self->retry, g_source_unref);
	}

	if (self->connection != NULL) {
		g_signal_handlers_disconnect_by_data(self->connection, self);
		if (soup_websocket_connection_get_state(self->connection) ==
		    SOUP_WEBSOCKET_STATE_OPEN)
			soup_websocket_connection_close(self->connection,
			                                SOUP_WEBSOCKET_CLOSE_NORMAL, NULL);
		g_clear_object(&self->connection);
	}

	g_clear_object(&self->cancellable);
	g_clear_object(&self->session);
	g_clear_pointer(&self->context, g_main_context_unref);
	g_free(self->protocol);
	g_free(self);
}
