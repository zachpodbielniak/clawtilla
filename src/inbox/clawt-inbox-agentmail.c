/*
 * clawt-inbox-agentmail.c - An inbox on AgentMail
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * Shapes read from AgentMail's published API reference
 * (docs.agentmail.to/openapi.json) as of 2026-11: a message carries
 * `message_id`, `thread_id`, `from` (`from_` in the SDKs), `to`,
 * `subject`, `preview`, `text`, `timestamp`, `labels` and
 * `attachments[].filename`; a listing carries `messages` and
 * `next_page_token`.  Both spellings of `from` are read, because the
 * push stream is documented in the SDKs' and the REST API in its own.
 */

#include "clawtilla.h"
#include "inbox/clawt-inbox-agentmail.h"
#include "clawt-http.h"

#include <string.h>

/* The page a poll reads, and how many pages it follows in a flood. */
#define POLL_PAGE      (50)
#define POLL_MAX_PAGES (5)

struct _ClawtInboxAgentmail {
	GObject           parent_instance;
	SoupSession      *session;
	gchar            *api_url;
	gchar            *ws_url;
	gchar            *address;
	gchar            *authorization;   /* "Bearer am_..." */
	gchar            *api_key;         /* for the push stream's query */
	ClawtInboxSocket *socket;
};

static void backend_iface_init(ClawtInboxBackendInterface *iface);

G_DEFINE_FINAL_TYPE_WITH_CODE(ClawtInboxAgentmail, clawt_inbox_agentmail,
                              G_TYPE_OBJECT,
                              G_IMPLEMENT_INTERFACE(CLAWT_TYPE_INBOX_BACKEND,
                                                    backend_iface_init))

static void
clawt_inbox_agentmail_dispose(
	GObject *object
){
	ClawtInboxAgentmail *self = CLAWT_INBOX_AGENTMAIL(object);

	g_clear_pointer(&self->socket, clawt_inbox_socket_free);
	g_clear_object(&self->session);

	G_OBJECT_CLASS(clawt_inbox_agentmail_parent_class)->dispose(object);
}

static void
clawt_inbox_agentmail_finalize(
	GObject *object
){
	ClawtInboxAgentmail *self = CLAWT_INBOX_AGENTMAIL(object);

	g_free(self->api_url);
	g_free(self->ws_url);
	g_free(self->address);
	/* the key's bytes are overwritten before they are freed */
	if (self->authorization != NULL)
		memset(self->authorization, 0, strlen(self->authorization));
	g_free(self->authorization);
	if (self->api_key != NULL)
		memset(self->api_key, 0, strlen(self->api_key));
	g_free(self->api_key);

	G_OBJECT_CLASS(clawt_inbox_agentmail_parent_class)->finalize(object);
}

static void
clawt_inbox_agentmail_class_init(
	ClawtInboxAgentmailClass *klass
){
	GObjectClass *object_class = G_OBJECT_CLASS(klass);

	object_class->dispose = clawt_inbox_agentmail_dispose;
	object_class->finalize = clawt_inbox_agentmail_finalize;
}

static void
clawt_inbox_agentmail_init(
	ClawtInboxAgentmail *self
){
	(void)self;
}

/* A base URL with no trailing slash, so joining never doubles one. */
static gchar *
strip_slash(
	const gchar *url
){
	gchar *copy = g_strdup(url != NULL ? url : "");
	gsize length = strlen(copy);

	while (length > 0 && copy[length - 1] == '/')
		copy[--length] = '\0';

	return copy;
}

ClawtInboxAgentmail *
clawt_inbox_agentmail_new(
	SoupSession *session,
	const gchar *api_url,
	const gchar *ws_url,
	const gchar *address,
	const gchar *api_key
){
	ClawtInboxAgentmail *self;

	g_return_val_if_fail(SOUP_IS_SESSION(session), NULL);
	g_return_val_if_fail(api_url != NULL && address != NULL, NULL);
	g_return_val_if_fail(api_key != NULL, NULL);

	self = g_object_new(CLAWT_TYPE_INBOX_AGENTMAIL, NULL);
	self->session = g_object_ref(session);
	self->api_url = strip_slash(api_url);
	self->ws_url = g_strdup(ws_url);
	self->address = g_ascii_strdown(address, -1);
	self->authorization = g_strconcat("Bearer ", api_key, NULL);
	self->api_key = g_strdup(api_key);

	return self;
}

void
clawt_inbox_agentmail_urls_for(
	const gchar  *region,
	const gchar  *override,
	gchar       **api_url,
	gchar       **ws_url
){
	g_return_if_fail(api_url != NULL && ws_url != NULL);

	if (override != NULL && *override != '\0') {
		g_autofree gchar *base = strip_slash(override);

		/* the same origin, over the matching WebSocket scheme */
		*api_url = g_strdup(base);
		if (g_str_has_prefix(base, "https://"))
			*ws_url = g_strconcat("wss://", base + strlen("https://"), "/", NULL);
		else if (g_str_has_prefix(base, "http://"))
			*ws_url = g_strconcat("ws://", base + strlen("http://"), "/", NULL);
		else
			*ws_url = NULL;
		return;
	}

	if (g_strcmp0(region, "eu") == 0) {
		*api_url = g_strdup(CLAWT_INBOX_AGENTMAIL_API_EU);
		*ws_url = g_strdup(CLAWT_INBOX_AGENTMAIL_WS_EU);
	} else {
		*api_url = g_strdup(CLAWT_INBOX_AGENTMAIL_API_US);
		*ws_url = g_strdup(CLAWT_INBOX_AGENTMAIL_WS_US);
	}
}

/* `<api>/v0/inboxes/<address>` and whatever follows. */
static gchar *
inbox_url(
	ClawtInboxAgentmail *self,
	const gchar         *rest
){
	g_autofree gchar *inbox = g_uri_escape_string(self->address, NULL, FALSE);

	return g_strconcat(self->api_url, "/v0/inboxes/", inbox,
	                   rest != NULL ? rest : "", NULL);
}

static gchar *
message_url(
	ClawtInboxAgentmail *self,
	const gchar         *message_id,
	const gchar         *rest
){
	g_autofree gchar *id = g_uri_escape_string(message_id, NULL, FALSE);
	g_autofree gchar *tail = g_strconcat("/messages/", id,
	                                     rest != NULL ? rest : "", NULL);

	return inbox_url(self, tail);
}

/* A member that is a string, or NULL. */
static const gchar *
string_member(
	JsonObject  *object,
	const gchar *name
){
	JsonNode *node = json_object_get_member(object, name);

	if (node == NULL || !JSON_NODE_HOLDS_VALUE(node) ||
	    json_node_get_value_type(node) != G_TYPE_STRING)
		return NULL;
	return json_node_get_string(node);
}

/* A string or an array of strings, joined: AgentMail sends either. */
static gchar *
addresses_member(
	JsonObject  *object,
	const gchar *name
){
	JsonNode *node = json_object_get_member(object, name);
	g_autoptr(GString) out = NULL;
	JsonArray *array;
	guint i;

	if (node == NULL)
		return NULL;
	if (JSON_NODE_HOLDS_VALUE(node) &&
	    json_node_get_value_type(node) == G_TYPE_STRING)
		return g_strdup(json_node_get_string(node));
	if (!JSON_NODE_HOLDS_ARRAY(node))
		return NULL;

	array = json_node_get_array(node);
	out = g_string_new(NULL);
	for (i = 0; i < json_array_get_length(array); i++) {
		JsonNode *element = json_array_get_element(array, i);

		if (!JSON_NODE_HOLDS_VALUE(element) ||
		    json_node_get_value_type(element) != G_TYPE_STRING)
			continue;
		if (out->len > 0)
			g_string_append(out, ", ");
		g_string_append(out, json_node_get_string(element));
	}

	return g_string_free(g_steal_pointer(&out), FALSE);
}

static gboolean
has_label(
	JsonObject  *object,
	const gchar *label
){
	JsonNode *node = json_object_get_member(object, "labels");
	JsonArray *labels;
	guint i;

	if (node == NULL || !JSON_NODE_HOLDS_ARRAY(node))
		return FALSE;

	labels = json_node_get_array(node);
	for (i = 0; i < json_array_get_length(labels); i++) {
		JsonNode *element = json_array_get_element(labels, i);

		if (JSON_NODE_HOLDS_VALUE(element) &&
		    json_node_get_value_type(element) == G_TYPE_STRING &&
		    g_strcmp0(json_node_get_string(element), label) == 0)
			return TRUE;
	}

	return FALSE;
}

ClawtInboxMessage *
clawt_inbox_agentmail_message_from_json(
	JsonObject  *object,
	const gchar *own_address
){
	ClawtInboxMessage *message;
	g_autofree gchar *to = NULL;
	g_autofree gchar *from = NULL;
	const gchar *id;
	const gchar *text;
	const gchar *when;
	JsonNode *attachments;

	g_return_val_if_fail(object != NULL, NULL);

	id = string_member(object, "message_id");
	if (id == NULL)
		return NULL;

	message = clawt_inbox_message_new(id);
	clawt_inbox_message_set_thread_id(message, string_member(object, "thread_id"));

	from = addresses_member(object, "from");
	if (from == NULL)
		from = addresses_member(object, "from_");
	clawt_inbox_message_set_from(message, from);

	to = addresses_member(object, "to");
	clawt_inbox_message_set_to(message, to);
	clawt_inbox_message_set_subject(message, string_member(object, "subject"));
	clawt_inbox_message_set_preview(message, string_member(object, "preview"));

	text = string_member(object, "text");
	if (text == NULL)
		text = string_member(object, "extracted_text");
	clawt_inbox_message_set_text(message, text);

	when = string_member(object, "timestamp");
	if (when == NULL)
		when = string_member(object, "created_at");
	clawt_inbox_message_set_received_at(message,
	                                    clawt_inbox_time_from_iso8601(when));

	/*
	 * Read is a label pair.  A message with neither is taken as read:
	 * an `unread` that is missing cannot start a turn, which is the safe
	 * way round to be wrong.
	 */
	clawt_inbox_message_set_unread(message, has_label(object, "unread"));

	clawt_inbox_message_set_outgoing(message,
		has_label(object, "sent") ||
		(own_address != NULL &&
		 clawt_inbox_message_get_from_address(message) != NULL &&
		 g_ascii_strcasecmp(own_address,
		                    clawt_inbox_message_get_from_address(message)) == 0));

	attachments = json_object_get_member(object, "attachments");
	if (attachments != NULL && JSON_NODE_HOLDS_ARRAY(attachments)) {
		JsonArray *array = json_node_get_array(attachments);
		guint i;

		for (i = 0; i < json_array_get_length(array); i++) {
			JsonNode *element = json_array_get_element(array, i);
			const gchar *name;

			if (!JSON_NODE_HOLDS_OBJECT(element))
				continue;
			name = string_member(json_node_get_object(element), "filename");
			if (name != NULL)
				clawt_inbox_message_add_attachment(message, name);
		}
	}

	return message;
}

/* Every message in a listing's `messages`, in the order sent. */
static GPtrArray *
messages_of(
	JsonNode    *root,
	const gchar *own_address
){
	GPtrArray *messages = g_ptr_array_new_with_free_func(
		(GDestroyNotify)clawt_inbox_message_unref);
	JsonNode *member;
	JsonArray *array;
	guint i;

	if (root == NULL || !JSON_NODE_HOLDS_OBJECT(root))
		return messages;

	member = json_object_get_member(json_node_get_object(root), "messages");
	if (member == NULL || !JSON_NODE_HOLDS_ARRAY(member))
		return messages;

	array = json_node_get_array(member);
	for (i = 0; i < json_array_get_length(array); i++) {
		JsonNode *element = json_array_get_element(array, i);
		ClawtInboxMessage *message;

		if (!JSON_NODE_HOLDS_OBJECT(element))
			continue;
		message = clawt_inbox_agentmail_message_from_json(
			json_node_get_object(element), own_address);
		if (message != NULL)
			g_ptr_array_add(messages, message);
	}

	return messages;
}

static gchar *
next_token_of(
	JsonNode *root
){
	if (root == NULL || !JSON_NODE_HOLDS_OBJECT(root))
		return NULL;
	return g_strdup(string_member(json_node_get_object(root),
	                              "next_page_token"));
}

/* ── list / search ───────────────────────────────────────────────── */

typedef struct {
	ClawtInboxQuery query;   /* strings below are owned copies */
	gchar          *from;
	gchar          *subject;
} ListCall;

static void
list_call_free(
	gpointer data
){
	ListCall *call = data;

	g_free(call->from);
	g_free(call->subject);
	g_free(call);
}

/* Whether @message passes the filters the API was not asked to apply. */
static gboolean
passes_filters(
	ListCall          *call,
	ClawtInboxMessage *message
){
	if (call->query.unread_only && !clawt_inbox_message_get_unread(message))
		return FALSE;

	if (call->query.since > 0 &&
	    clawt_inbox_message_get_received_at(message) < call->query.since)
		return FALSE;

	if (call->from != NULL) {
		g_autofree gchar *header = g_ascii_strdown(
			clawt_inbox_message_get_from(message) != NULL
			? clawt_inbox_message_get_from(message) : "", -1);

		if (strstr(header, call->from) == NULL)
			return FALSE;
	}

	if (call->subject != NULL) {
		g_autofree gchar *subject = g_utf8_casefold(
			clawt_inbox_message_get_subject(message) != NULL
			? clawt_inbox_message_get_subject(message) : "", -1);

		if (strstr(subject, call->subject) == NULL)
			return FALSE;
	}

	return TRUE;
}

static void
on_listed(
	GObject      *source,
	GAsyncResult *result,
	gpointer      data
){
	GTask *task = data;
	ClawtInboxAgentmail *self = g_task_get_source_object(task);
	ListCall *call = g_task_get_task_data(task);
	g_autoptr(GError) error = NULL;
	g_autoptr(JsonNode) root = NULL;
	g_autoptr(GPtrArray) page = NULL;
	GPtrArray *kept;
	guint i;

	(void)source;

	root = clawt_inbox_http_json_finish(result, NULL, &error);
	if (root == NULL) {
		g_task_return_error(task, g_steal_pointer(&error));
		g_object_unref(task);
		return;
	}

	page = messages_of(root, self->address);
	kept = g_ptr_array_new_with_free_func(
		(GDestroyNotify)clawt_inbox_message_unref);
	for (i = 0; i < page->len; i++) {
		ClawtInboxMessage *message = g_ptr_array_index(page, i);

		if (passes_filters(call, message))
			g_ptr_array_add(kept, clawt_inbox_message_ref(message));
	}

	clawt_inbox_backend_return_listing(task, kept, next_token_of(root));
}

static void
agentmail_list_async(
	ClawtInboxBackend     *backend,
	const ClawtInboxQuery *query,
	GCancellable          *cancellable,
	GAsyncReadyCallback    callback,
	gpointer               user_data
){
	ClawtInboxAgentmail *self = CLAWT_INBOX_AGENTMAIL(backend);
	GTask *task = g_task_new(self, cancellable, callback, user_data);
	ListCall *call = g_new0(ListCall, 1);
	g_autoptr(GString) url = NULL;
	g_autofree gchar *base = NULL;
	guint limit = query->limit == 0 ? 20 : MIN(query->limit, 100);

	call->query = *query;
	call->query.text = NULL;
	call->query.cursor = NULL;
	call->from = query->from != NULL ? g_ascii_strdown(query->from, -1) : NULL;
	call->subject = query->subject != NULL
		? g_utf8_casefold(query->subject, -1) : NULL;
	call->query.from = call->from;
	call->query.subject = call->subject;
	g_task_set_task_data(task, call, list_call_free);

	/* full text goes to the search endpoint; everything else is a listing */
	base = inbox_url(self, query->text != NULL ? "/messages/search"
	                                           : "/messages");
	url = g_string_new(base);
	g_string_append_printf(url, "?limit=%u", limit);

	if (query->text != NULL) {
		g_autofree gchar *q = g_uri_escape_string(query->text, NULL, FALSE);

		g_string_append_printf(url, "&q=%s", q);
	}
	if (query->unread_only)
		g_string_append(url, "&labels=unread");
	if (query->cursor != NULL) {
		g_autofree gchar *token = g_uri_escape_string(query->cursor, NULL, FALSE);

		g_string_append_printf(url, "&page_token=%s", token);
	}

	clawt_inbox_http_json_async(self->session, "GET", url->str,
	                            self->authorization, NULL, cancellable,
	                            on_listed, task);
}

/* ── get ─────────────────────────────────────────────────────────── */

static void
on_got(
	GObject      *source,
	GAsyncResult *result,
	gpointer      data
){
	GTask *task = data;
	ClawtInboxAgentmail *self = g_task_get_source_object(task);
	g_autoptr(GError) error = NULL;
	g_autoptr(JsonNode) root = NULL;
	ClawtInboxMessage *message = NULL;

	(void)source;

	root = clawt_inbox_http_json_finish(result, NULL, &error);
	if (root != NULL && JSON_NODE_HOLDS_OBJECT(root))
		message = clawt_inbox_agentmail_message_from_json(
			json_node_get_object(root), self->address);

	if (message == NULL) {
		if (error == NULL)
			error = g_error_new(CLAWT_ERROR, CLAWT_ERROR_FAILED,
			                    "AgentMail sent a message with no id");
		g_task_return_error(task, g_steal_pointer(&error));
	} else
		g_task_return_pointer(task, message,
		                      (GDestroyNotify)clawt_inbox_message_unref);
	g_object_unref(task);
}

static void
agentmail_get_async(
	ClawtInboxBackend   *backend,
	const gchar         *message_id,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
){
	ClawtInboxAgentmail *self = CLAWT_INBOX_AGENTMAIL(backend);
	GTask *task = g_task_new(self, cancellable, callback, user_data);
	g_autofree gchar *url = message_url(self, message_id, NULL);

	/* a GET changes no labels on AgentMail, so this is already a peek */
	clawt_inbox_http_json_async(self->session, "GET", url, self->authorization,
	                            NULL, cancellable, on_got, task);
}

/* ── set_read ────────────────────────────────────────────────────── */

static void
on_labelled(
	GObject      *source,
	GAsyncResult *result,
	gpointer      data
){
	GTask *task = data;
	g_autoptr(GError) error = NULL;
	g_autoptr(JsonNode) root = NULL;

	(void)source;

	root = clawt_inbox_http_json_finish(result, NULL, &error);
	if (root == NULL)
		g_task_return_error(task, g_steal_pointer(&error));
	else
		g_task_return_boolean(task, TRUE);
	g_object_unref(task);
}

/* `["a"]`, the shape both label lists take. */
static void
add_one_string_array(
	JsonBuilder *builder,
	const gchar *name,
	const gchar *value
){
	json_builder_set_member_name(builder, name);
	json_builder_begin_array(builder);
	json_builder_add_string_value(builder, value);
	json_builder_end_array(builder);
}

static void
agentmail_set_read_async(
	ClawtInboxBackend   *backend,
	const gchar         *message_id,
	gboolean             read,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
){
	ClawtInboxAgentmail *self = CLAWT_INBOX_AGENTMAIL(backend);
	GTask *task = g_task_new(self, cancellable, callback, user_data);
	g_autofree gchar *url = message_url(self, message_id, NULL);
	g_autoptr(JsonBuilder) builder = json_builder_new();
	g_autoptr(JsonNode) body = NULL;

	json_builder_begin_object(builder);
	add_one_string_array(builder, "add_labels", read ? "read" : "unread");
	add_one_string_array(builder, "remove_labels", read ? "unread" : "read");
	json_builder_end_object(builder);
	body = json_builder_get_root(builder);

	clawt_inbox_http_json_async(self->session, "PATCH", url, self->authorization,
	                            body, cancellable, on_labelled, task);
}

/* ── send / reply ────────────────────────────────────────────────── */

static void
on_sent(
	GObject      *source,
	GAsyncResult *result,
	gpointer      data
){
	GTask *task = data;
	g_autoptr(GError) error = NULL;
	g_autoptr(JsonNode) root = NULL;
	const gchar *id = NULL;

	(void)source;

	root = clawt_inbox_http_json_finish(result, NULL, &error);
	if (root == NULL) {
		g_task_return_error(task, g_steal_pointer(&error));
		g_object_unref(task);
		return;
	}

	if (JSON_NODE_HOLDS_OBJECT(root))
		id = string_member(json_node_get_object(root), "message_id");

	/* sent with no id said back is still sent */
	g_task_return_pointer(task, g_strdup(id != NULL ? id : ""), g_free);
	g_object_unref(task);
}

static void
add_string_array(
	JsonBuilder        *builder,
	const gchar        *name,
	const gchar *const *values
){
	guint i;

	if (values == NULL || values[0] == NULL)
		return;

	json_builder_set_member_name(builder, name);
	json_builder_begin_array(builder);
	for (i = 0; values[i] != NULL; i++)
		json_builder_add_string_value(builder, values[i]);
	json_builder_end_array(builder);
}

static void
agentmail_send_async(
	ClawtInboxBackend        *backend,
	const ClawtInboxOutgoing *outgoing,
	GCancellable             *cancellable,
	GAsyncReadyCallback       callback,
	gpointer                  user_data
){
	ClawtInboxAgentmail *self = CLAWT_INBOX_AGENTMAIL(backend);
	GTask *task = g_task_new(self, cancellable, callback, user_data);
	g_autoptr(JsonBuilder) builder = json_builder_new();
	g_autoptr(JsonNode) body = NULL;
	g_autofree gchar *url = NULL;

	json_builder_begin_object(builder);
	add_string_array(builder, "to", outgoing->to);
	add_string_array(builder, "cc", outgoing->cc);
	if (outgoing->subject != NULL) {
		json_builder_set_member_name(builder, "subject");
		json_builder_add_string_value(builder, outgoing->subject);
	}
	json_builder_set_member_name(builder, "text");
	json_builder_add_string_value(builder,
	                              outgoing->text != NULL ? outgoing->text : "");
	json_builder_end_object(builder);
	body = json_builder_get_root(builder);

	if (outgoing->reply_to != NULL)
		url = message_url(self, outgoing->reply_to,
		                  outgoing->reply_all ? "/reply-all" : "/reply");
	else {
		if (outgoing->to == NULL || outgoing->to[0] == NULL) {
			g_task_return_new_error(task, CLAWT_ERROR,
			                        CLAWT_ERROR_INVALID_ARGUMENT,
			                        "a new message needs at least one recipient");
			g_object_unref(task);
			return;
		}
		url = inbox_url(self, "/messages/send");
	}

	clawt_inbox_http_json_async(self->session, "POST", url, self->authorization,
	                            body, cancellable, on_sent, task);
}

/* ── poll ────────────────────────────────────────────────────────── */

/*
 * A cursor that says a poll ran out of pages before it reached the last
 * one.  AgentMail lists newest first, so the messages between the page
 * budget's end and the old cursor were never returned by any later poll
 * either -- each starts again from the newest -- and the cursor had
 * already moved past them: an arrival beyond the 250th was lost for good
 * (VENTURE #907 item 1).  The resume cursor keeps the page token and
 * both ends of the gap, and the next poll pages on from there.
 *
 *   resume <TAB> newest seen <TAB> old cursor <TAB> page token
 */
#define RESUME_PREFIX "resume\t"

typedef struct {
	gint64     since;    /* the cursor: newest arrival already seen */
	gint64     newest;   /* the newest seen this poll */
	gboolean   first;    /* no cursor: only establish one */
	guint      pages;
	GPtrArray *found;    /* newer than @since, newest first */
	gchar     *resume;   /* the page token a resumed poll starts from */
	gchar     *next;     /* the token to resume from, when cut short */
} PollCall;

static void
poll_call_free(
	gpointer data
){
	PollCall *call = data;

	g_clear_pointer(&call->found, g_ptr_array_unref);
	g_free(call->resume);
	g_free(call->next);
	g_free(call);
}

static void poll_page(GTask *task, const gchar *token);

/*
 * When the service took @id in, from the listing's `created_at`; 0 when
 * the listing does not say.  `timestamp` is the message's own date, which
 * its sender writes.
 */
static gint64
created_at_of(
	JsonNode    *root,
	const gchar *id
){
	JsonArray *array;
	guint i;

	if (root == NULL || !JSON_NODE_HOLDS_OBJECT(root) ||
	    !json_object_has_member(json_node_get_object(root), "messages") ||
	    !JSON_NODE_HOLDS_ARRAY(json_object_get_member(
	        json_node_get_object(root), "messages")))
		return 0;

	array = json_object_get_array_member(json_node_get_object(root),
	                                     "messages");
	for (i = 0; i < json_array_get_length(array); i++) {
		JsonNode *element = json_array_get_element(array, i);

		if (JSON_NODE_HOLDS_OBJECT(element) &&
		    g_strcmp0(string_member(json_node_get_object(element),
		                            "message_id"), id) == 0)
			return clawt_inbox_time_from_iso8601(string_member(
				json_node_get_object(element), "created_at"));
	}
	return 0;
}

/* Finishes a poll: arrivals oldest first, and the new cursor. */
static void
poll_return(
	GTask *task
){
	PollCall *call = g_task_get_task_data(task);
	GPtrArray *arrivals = g_ptr_array_new_with_free_func(
		(GDestroyNotify)clawt_inbox_message_unref);
	gint64 cursor = MAX(call->newest, call->since);
	gchar *text;
	guint i;

	if (cursor <= 0)
		cursor = g_get_real_time();

	for (i = call->found->len; i > 0; i--)
		g_ptr_array_add(arrivals,
		                clawt_inbox_message_ref(g_ptr_array_index(call->found, i - 1)));

	if (call->next != NULL) {
		g_autofree gchar *newest = clawt_inbox_time_to_iso8601(cursor);
		g_autofree gchar *since = clawt_inbox_time_to_iso8601(call->since);

		text = g_strconcat(RESUME_PREFIX, newest, "\t", since, "\t",
		                   call->next, NULL);
	} else
		text = clawt_inbox_time_to_iso8601(cursor);

	clawt_inbox_backend_return_listing(g_object_ref(task), arrivals, text);
	g_object_unref(task);
}

static void
on_poll_page(
	GObject      *source,
	GAsyncResult *result,
	gpointer      data
){
	GTask *task = data;
	ClawtInboxAgentmail *self = g_task_get_source_object(task);
	PollCall *call = g_task_get_task_data(task);
	g_autoptr(GError) error = NULL;
	g_autoptr(JsonNode) root = NULL;
	g_autoptr(GPtrArray) page = NULL;
	g_autofree gchar *token = NULL;
	gint64 now = g_get_real_time();
	gboolean reached_old = FALSE;
	gboolean any_new = FALSE;
	guint status = 0;
	guint i;

	(void)source;

	root = clawt_inbox_http_json_finish(result, &status, &error);
	if (root == NULL) {
		/*
		 * A page token the service no longer honours ends the resume
		 * rather than failing every poll after it: the gap is given up,
		 * said once, and polling goes on from the newest seen.
		 */
		if (call->resume != NULL && call->pages == 0 &&
		    status >= 400 && status < 500) {
			g_warning("inbox %s: could not page on from where the last "
			          "poll stopped (%s); messages in that gap are not "
			          "woken for", self->address, error->message);
			poll_return(task);
			return;
		}
		g_task_return_error(task, g_steal_pointer(&error));
		g_object_unref(task);
		return;
	}

	page = messages_of(root, self->address);
	call->pages++;

	for (i = 0; i < page->len; i++) {
		ClawtInboxMessage *message = g_ptr_array_index(page, i);
		gint64 dated = clawt_inbox_message_get_received_at(message);
		gint64 created = created_at_of(root,
		                               clawt_inbox_message_get_id(message));
		gint64 when = created > 0 ? created : dated;

		/*
		 * Never past now: a message dated next year moved the cursor
		 * there, and nothing that came after it was newer.  The first
		 * poll takes the later of its two times, or one future-dated
		 * message would put the cursor back at the day it came.
		 */
		call->newest = MAX(call->newest, MIN(when, now));
		if (call->first) {
			call->newest = MAX(call->newest, MIN(dated, now));
			continue;
		}

		/*
		 * Newest first: the first one at or before the cursor means the
		 * rest of this page, and every page after it, has been seen.
		 * Equal counts as seen; the store's dedupe covers a second
		 * message in the same microsecond.
		 *
		 * That holds for the time the listing is sorted by.  Judged by
		 * when it came, a message that was held up on its way stands
		 * among older ones, so the page is read to its end, and paging
		 * stops at one with nothing new in it.
		 */
		if (when > 0 && when <= call->since) {
			if (created > 0)
				continue;
			reached_old = TRUE;
			break;
		}
		any_new = TRUE;
		g_ptr_array_add(call->found, clawt_inbox_message_ref(message));
	}

	if (!any_new)
		reached_old = TRUE;

	token = next_token_of(root);
	if (!call->first && !reached_old && token != NULL) {
		if (call->pages < POLL_MAX_PAGES) {
			poll_page(task, token);
			return;
		}
		/* out of pages with the old cursor not reached: resume next time */
		call->next = g_steal_pointer(&token);
	}

	poll_return(task);
}

static void
poll_page(
	GTask       *task,
	const gchar *token
){
	ClawtInboxAgentmail *self = g_task_get_source_object(task);
	PollCall *call = g_task_get_task_data(task);
	g_autofree gchar *base = inbox_url(self, "/messages");
	g_autoptr(GString) url = g_string_new(base);

	g_string_append_printf(url, "?limit=%u", call->first ? 1 : POLL_PAGE);
	if (token != NULL) {
		g_autofree gchar *escaped = g_uri_escape_string(token, NULL, FALSE);

		g_string_append_printf(url, "&page_token=%s", escaped);
	}

	clawt_inbox_http_json_async(self->session, "GET", url->str,
	                            self->authorization, NULL,
	                            g_task_get_cancellable(task), on_poll_page, task);
}

/*
 * A kept cursor's time, never past now.  Before 0.102.0 one could be the
 * date a sender wrote, and a stored one still a year ahead went on hiding
 * every message until then.
 */
static gint64
cursor_time(
	const gchar *text
){
	return MIN(clawt_inbox_time_from_iso8601(text), g_get_real_time());
}

static void
agentmail_poll_async(
	ClawtInboxBackend   *backend,
	const gchar         *cursor,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
){
	ClawtInboxAgentmail *self = CLAWT_INBOX_AGENTMAIL(backend);
	GTask *task = g_task_new(self, cancellable, callback, user_data);
	PollCall *call = g_new0(PollCall, 1);

	call->found = g_ptr_array_new_with_free_func(
		(GDestroyNotify)clawt_inbox_message_unref);
	g_task_set_task_data(task, call, poll_call_free);

	/*
	 * A resumed poll pages on from the token, bounded by the old cursor,
	 * and finishes with the newest the interrupted poll had seen: what
	 * arrived meanwhile is newer than that and comes with the next poll.
	 */
	if (cursor != NULL && g_str_has_prefix(cursor, RESUME_PREFIX)) {
		g_auto(GStrv) parts = g_strsplit(cursor + strlen(RESUME_PREFIX),
		                                 "\t", 3);

		if (g_strv_length(parts) == 3 && *parts[2] != '\0') {
			call->newest = cursor_time(parts[0]);
			call->since = cursor_time(parts[1]);
			call->resume = g_strdup(parts[2]);
			call->first = call->since <= 0;
			poll_page(task, call->first ? NULL : call->resume);
			return;
		}
		cursor = NULL;
	}

	call->since = cursor_time(cursor);
	call->first = cursor == NULL || call->since <= 0;

	poll_page(task, NULL);
}

/* ── the push stream ─────────────────────────────────────────────── */

static SoupMessage *
socket_open(
	gpointer data
){
	ClawtInboxAgentmail *self = data;
	g_autofree gchar *key = NULL;
	g_autofree gchar *url = NULL;
	SoupMessage *message;

	if (self->ws_url == NULL)
		return NULL;

	/*
	 * The stream takes the key as `api_key` in the query (AgentMail's
	 * documented form) and the header is sent as well; the request is
	 * credentialed either way, so it is never redirected.
	 */
	key = g_uri_escape_string(self->api_key, NULL, FALSE);
	url = g_strconcat(self->ws_url, strchr(self->ws_url, '?') != NULL ? "&" : "?",
	                  "api_key=", key, NULL);
	message = clawt_http_message_new("GET", url, CLAWT_HTTP_CARRIES_CREDENTIALS);
	if (message != NULL)
		soup_message_headers_replace(soup_message_get_request_headers(message),
		                             "Authorization", self->authorization);
	return message;
}

static gchar *
socket_hello(
	gpointer data
){
	ClawtInboxAgentmail *self = data;
	g_autoptr(JsonBuilder) builder = json_builder_new();
	g_autoptr(JsonNode) root = NULL;

	json_builder_begin_object(builder);
	json_builder_set_member_name(builder, "type");
	json_builder_add_string_value(builder, "subscribe");
	add_one_string_array(builder, "inbox_ids", self->address);
	add_one_string_array(builder, "event_types", "message.received");
	json_builder_end_object(builder);
	root = json_builder_get_root(builder);

	return json_to_string(root, FALSE);
}

static gboolean
socket_frame(
	const gchar *text,
	gpointer     data
){
	g_autoptr(JsonParser) parser = json_parser_new();
	JsonObject *object;
	const gchar *type;
	const gchar *event;

	(void)data;

	if (!json_parser_load_from_data(parser, text, -1, NULL))
		return FALSE;
	if (!JSON_NODE_HOLDS_OBJECT(json_parser_get_root(parser)))
		return FALSE;

	object = json_node_get_object(json_parser_get_root(parser));
	type = string_member(object, "type");
	event = string_member(object, "event_type");

	if (g_strcmp0(type, "error") == 0) {
		g_warning("inbox: AgentMail's push stream refused the subscription: %s",
		          string_member(object, "message") != NULL
		          ? string_member(object, "message") : "no reason given");
		return FALSE;
	}

	/* `message.received` and its spam/blocked kin are all arrivals */
	return g_strcmp0(type, "event") == 0 && event != NULL &&
	       g_str_has_prefix(event, "message.received");
}

static gboolean
agentmail_watch(
	ClawtInboxBackend  *backend,
	ClawtInboxPushFunc  func,
	gpointer            user_data
){
	ClawtInboxAgentmail *self = CLAWT_INBOX_AGENTMAIL(backend);

	if (self->ws_url == NULL)
		return FALSE;

	g_clear_pointer(&self->socket, clawt_inbox_socket_free);
	self->socket = clawt_inbox_socket_new(self->session, NULL, socket_open,
	                                      socket_hello, socket_frame, self,
	                                      func, user_data);
	return TRUE;
}

static void
agentmail_unwatch(
	ClawtInboxBackend *backend
){
	ClawtInboxAgentmail *self = CLAWT_INBOX_AGENTMAIL(backend);

	g_clear_pointer(&self->socket, clawt_inbox_socket_free);
}

static gboolean
agentmail_is_streaming(
	ClawtInboxBackend *backend
){
	return clawt_inbox_socket_is_open(CLAWT_INBOX_AGENTMAIL(backend)->socket);
}

static const gchar *
agentmail_get_address(
	ClawtInboxBackend *backend
){
	return CLAWT_INBOX_AGENTMAIL(backend)->address;
}

static const gchar *
agentmail_get_service(
	ClawtInboxBackend *backend
){
	(void)backend;
	return "agentmail";
}

static void
backend_iface_init(
	ClawtInboxBackendInterface *iface
){
	clawt_inbox_backend_iface_use_tasks(iface);
	iface->get_address = agentmail_get_address;
	iface->get_service = agentmail_get_service;
	iface->list_async = agentmail_list_async;
	iface->get_async = agentmail_get_async;
	iface->set_read_async = agentmail_set_read_async;
	iface->send_async = agentmail_send_async;
	iface->poll_async = agentmail_poll_async;
	iface->watch = agentmail_watch;
	iface->unwatch = agentmail_unwatch;
	iface->is_streaming = agentmail_is_streaming;
}

/* ── provisioning ────────────────────────────────────────────────── */

typedef struct {
	SoupSession *session;
	gchar       *api_url;
	gchar       *authorization;
	gchar       *key_name;
	gchar       *address;
	gchar       *api_key;
} Provision;

static void
provision_free(
	gpointer data
){
	Provision *provision = data;

	g_clear_object(&provision->session);
	g_free(provision->api_url);
	if (provision->authorization != NULL)
		memset(provision->authorization, 0, strlen(provision->authorization));
	g_free(provision->authorization);
	g_free(provision->key_name);
	g_free(provision->address);
	if (provision->api_key != NULL)
		memset(provision->api_key, 0, strlen(provision->api_key));
	g_free(provision->api_key);
	g_free(provision);
}

static void
on_key_made(
	GObject      *source,
	GAsyncResult *result,
	gpointer      data
){
	GTask *task = data;
	Provision *provision = g_task_get_task_data(task);
	g_autoptr(GError) error = NULL;
	g_autoptr(JsonNode) root = NULL;
	const gchar *key = NULL;

	(void)source;

	root = clawt_inbox_http_json_finish(result, NULL, &error);
	if (root != NULL && JSON_NODE_HOLDS_OBJECT(root))
		key = string_member(json_node_get_object(root), "api_key");

	if (key == NULL) {
		/*
		 * The inbox exists by now and has no key; say which, so the
		 * remedy is a key for that inbox rather than a second inbox.
		 */
		g_task_return_new_error(task, CLAWT_ERROR, CLAWT_ERROR_FAILED,
		                        "AgentMail made the inbox %s but not a key for "
		                        "it: %s", provision->address,
		                        error != NULL ? error->message
		                                      : "its reply had no api_key");
		g_object_unref(task);
		return;
	}

	provision->api_key = g_strdup(key);
	g_task_return_boolean(task, TRUE);
	g_object_unref(task);
}

static void
on_inbox_made(
	GObject      *source,
	GAsyncResult *result,
	gpointer      data
){
	GTask *task = data;
	Provision *provision = g_task_get_task_data(task);
	g_autoptr(GError) error = NULL;
	g_autoptr(JsonNode) root = NULL;
	g_autoptr(JsonBuilder) builder = json_builder_new();
	g_autoptr(JsonNode) body = NULL;
	g_autofree gchar *inbox = NULL;
	g_autofree gchar *url = NULL;
	const gchar *address = NULL;
	JsonObject *object;

	(void)source;

	root = clawt_inbox_http_json_finish(result, NULL, &error);
	if (root == NULL) {
		g_prefix_error(&error, "AgentMail did not make the inbox: ");
		g_task_return_error(task, g_steal_pointer(&error));
		g_object_unref(task);
		return;
	}

	if (JSON_NODE_HOLDS_OBJECT(root)) {
		object = json_node_get_object(root);
		address = string_member(object, "email");
		if (address == NULL)
			address = string_member(object, "inbox_id");
	}
	if (address == NULL) {
		g_task_return_new_error(task, CLAWT_ERROR, CLAWT_ERROR_FAILED,
		                        "AgentMail made an inbox and did not say its "
		                        "address");
		g_object_unref(task);
		return;
	}
	provision->address = g_ascii_strdown(address, -1);

	/* a key for this inbox only, and only what an agent needs */
	json_builder_begin_object(builder);
	json_builder_set_member_name(builder, "name");
	json_builder_add_string_value(builder, provision->key_name);
	json_builder_set_member_name(builder, "permissions");
	json_builder_begin_array(builder);
	json_builder_add_string_value(builder, "message_read");
	json_builder_add_string_value(builder, "message_update");
	json_builder_add_string_value(builder, "message_send");
	json_builder_end_array(builder);
	json_builder_end_object(builder);
	body = json_builder_get_root(builder);

	inbox = g_uri_escape_string(provision->address, NULL, FALSE);
	url = g_strconcat(provision->api_url, "/v0/inboxes/", inbox, "/api-keys",
	                  NULL);
	clawt_inbox_http_json_async(provision->session, "POST", url,
	                            provision->authorization, body,
	                            g_task_get_cancellable(task), on_key_made, task);
}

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
){
	GTask *task;
	Provision *provision;
	g_autoptr(JsonBuilder) builder = NULL;
	g_autoptr(JsonNode) body = NULL;
	g_autofree gchar *url = NULL;

	g_return_if_fail(SOUP_IS_SESSION(session));
	g_return_if_fail(api_url != NULL && admin_key != NULL && key_name != NULL);

	task = g_task_new(NULL, cancellable, callback, user_data);
	provision = g_new0(Provision, 1);
	builder = json_builder_new();
	provision->session = g_object_ref(session);
	provision->api_url = strip_slash(api_url);
	provision->authorization = g_strconcat("Bearer ", admin_key, NULL);
	provision->key_name = g_strdup(key_name);
	g_task_set_task_data(task, provision, provision_free);

	json_builder_begin_object(builder);
	if (username != NULL && *username != '\0') {
		json_builder_set_member_name(builder, "username");
		json_builder_add_string_value(builder, username);
	}
	if (domain != NULL && *domain != '\0') {
		json_builder_set_member_name(builder, "domain");
		json_builder_add_string_value(builder, domain);
	}
	if (display_name != NULL && *display_name != '\0') {
		json_builder_set_member_name(builder, "display_name");
		json_builder_add_string_value(builder, display_name);
	}
	json_builder_end_object(builder);
	body = json_builder_get_root(builder);

	url = g_strconcat(provision->api_url, "/v0/inboxes", NULL);
	clawt_inbox_http_json_async(session, "POST", url, provision->authorization,
	                            body, cancellable, on_inbox_made, task);
}

gboolean
clawt_inbox_agentmail_provision_finish(
	GAsyncResult  *result,
	gchar        **address,
	gchar        **api_key,
	GError       **error
){
	Provision *provision;

	g_return_val_if_fail(address != NULL && api_key != NULL, FALSE);

	*address = NULL;
	*api_key = NULL;

	if (!g_task_propagate_boolean(G_TASK(result), error))
		return FALSE;

	provision = g_task_get_task_data(G_TASK(result));
	*address = g_strdup(provision->address);
	*api_key = g_strdup(provision->api_key);

	return TRUE;
}
