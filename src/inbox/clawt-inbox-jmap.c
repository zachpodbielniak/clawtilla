/*
 * clawt-inbox-jmap.c - An inbox on a JMAP server (Stalwart)
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * Every operation runs behind the session: the first call fetches
 * `/.well-known/jmap`, then the mailboxes and identities in one request,
 * and any call arriving meanwhile waits in a queue rather than starting
 * a second discovery.  A request the server answers with `error` for
 * one method is an error naming the method and the JMAP error type.
 */

#include "clawtilla.h"
#include "inbox/clawt-inbox-jmap.h"
#include "clawt-http.h"

#include <string.h>

#define JMAP_CORE       "urn:ietf:params:jmap:core"
#define JMAP_MAIL       "urn:ietf:params:jmap:mail"
#define JMAP_SUBMISSION "urn:ietf:params:jmap:submission"
#define JMAP_WEBSOCKET  "urn:ietf:params:jmap:websocket"

/* The page a catch-up reads after the server forgot our state. */
#define CATCH_UP_PAGE    (50)
#define MAX_CHANGE_PAGES (5)

/*
 * How many ids one Email/get asks for when the session does not say.
 * RFC 8620 makes maxObjectsInGet a required core capability and suggests
 * a floor of 500, so this is only for a server that leaves it out.
 */
#define DEFAULT_MAX_OBJECTS_IN_GET (100)

/* What a listing asks for: enough to describe, nothing of the body. */
static const gchar *const LIST_PROPERTIES[] = {
	"id", "threadId", "mailboxIds", "keywords", "from", "to", "subject",
	"preview", "receivedAt", "attachments", NULL
};

typedef void (*ReadyFunc)(GTask *task);

typedef struct {
	GTask     *task;
	ReadyFunc  next;
} Waiter;

struct _ClawtInboxJmap {
	GObject           parent_instance;
	SoupSession      *session;
	gchar            *base_url;
	gchar            *address;
	gchar            *authorization;

	/* from discovery */
	gboolean          ready;
	gboolean          discovering;
	GQueue            waiters;          /* Waiter *, until discovery ends */
	gchar            *api_url;
	gchar            *ws_url;
	gchar            *account_id;
	gchar            *inbox_mailbox;
	gchar            *sent_mailbox;
	gchar            *identity_id;
	gchar            *session_state;
	guint             max_objects_in_get;

	ClawtInboxSocket *socket;
};

static void backend_iface_init(ClawtInboxBackendInterface *iface);

G_DEFINE_FINAL_TYPE_WITH_CODE(ClawtInboxJmap, clawt_inbox_jmap, G_TYPE_OBJECT,
                              G_IMPLEMENT_INTERFACE(CLAWT_TYPE_INBOX_BACKEND,
                                                    backend_iface_init))

static void
clawt_inbox_jmap_dispose(
	GObject *object
){
	ClawtInboxJmap *self = CLAWT_INBOX_JMAP(object);

	g_clear_pointer(&self->socket, clawt_inbox_socket_free);
	g_clear_object(&self->session);

	G_OBJECT_CLASS(clawt_inbox_jmap_parent_class)->dispose(object);
}

static void
clawt_inbox_jmap_finalize(
	GObject *object
){
	ClawtInboxJmap *self = CLAWT_INBOX_JMAP(object);

	g_free(self->base_url);
	g_free(self->address);
	if (self->authorization != NULL)
		memset(self->authorization, 0, strlen(self->authorization));
	g_free(self->authorization);
	g_free(self->api_url);
	g_free(self->ws_url);
	g_free(self->account_id);
	g_free(self->inbox_mailbox);
	g_free(self->sent_mailbox);
	g_free(self->identity_id);
	g_free(self->session_state);

	G_OBJECT_CLASS(clawt_inbox_jmap_parent_class)->finalize(object);
}

static void
clawt_inbox_jmap_class_init(
	ClawtInboxJmapClass *klass
){
	GObjectClass *object_class = G_OBJECT_CLASS(klass);

	object_class->dispose = clawt_inbox_jmap_dispose;
	object_class->finalize = clawt_inbox_jmap_finalize;
}

static void
clawt_inbox_jmap_init(
	ClawtInboxJmap *self
){
	g_queue_init(&self->waiters);
}

ClawtInboxJmap *
clawt_inbox_jmap_new(
	SoupSession *session,
	const gchar *base_url,
	const gchar *address,
	const gchar *authorization
){
	ClawtInboxJmap *self;
	gsize length;

	g_return_val_if_fail(SOUP_IS_SESSION(session), NULL);
	g_return_val_if_fail(base_url != NULL && address != NULL, NULL);
	g_return_val_if_fail(authorization != NULL, NULL);

	self = g_object_new(CLAWT_TYPE_INBOX_JMAP, NULL);
	self->session = g_object_ref(session);
	self->base_url = g_strdup(base_url);
	length = strlen(self->base_url);
	while (length > 0 && self->base_url[length - 1] == '/')
		self->base_url[--length] = '\0';
	self->address = g_ascii_strdown(address, -1);
	self->authorization = g_strdup(authorization);

	return self;
}

gchar *
clawt_inbox_jmap_authorization_for(
	const gchar *username,
	const gchar *secret
){
	g_autofree gchar *pair = NULL;
	g_autofree gchar *encoded = NULL;
	gchar *header;

	g_return_val_if_fail(secret != NULL, NULL);

	if (username == NULL || *username == '\0')
		return g_strconcat("Bearer ", secret, NULL);

	pair = g_strconcat(username, ":", secret, NULL);
	encoded = g_base64_encode((const guchar *)pair, strlen(pair));
	header = g_strconcat("Basic ", encoded, NULL);

	memset(pair, 0, strlen(pair));
	memset(encoded, 0, strlen(encoded));
	return header;
}

gchar *
clawt_inbox_jmap_rebase_url(
	const gchar *url,
	const gchar *base_url
){
	g_autoptr(GUri) advertised = NULL;
	g_autoptr(GUri) base = NULL;
	g_autoptr(GUri) result = NULL;
	const gchar *scheme;
	gboolean websocket;
	gboolean secure;

	if (url == NULL || base_url == NULL)
		return NULL;

	advertised = g_uri_parse(url, G_URI_FLAGS_ENCODED, NULL);
	base = g_uri_parse(base_url, G_URI_FLAGS_ENCODED, NULL);
	if (base == NULL)
		return NULL;

	/* a relative URL is relative to the base */
	if (advertised == NULL) {
		g_autoptr(GUri) joined = g_uri_parse_relative(base, url,
		                                               G_URI_FLAGS_ENCODED, NULL);

		return joined != NULL ? g_uri_to_string(joined) : NULL;
	}

	websocket = g_strcmp0(g_uri_get_scheme(advertised), "ws") == 0 ||
	            g_strcmp0(g_uri_get_scheme(advertised), "wss") == 0;
	secure = g_strcmp0(g_uri_get_scheme(base), "https") == 0;
	scheme = websocket ? (secure ? "wss" : "ws") : g_uri_get_scheme(base);

	result = g_uri_build(G_URI_FLAGS_ENCODED, scheme, NULL,
	                     g_uri_get_host(base), g_uri_get_port(base),
	                     g_uri_get_path(advertised), g_uri_get_query(advertised),
	                     NULL);
	return g_uri_to_string(result);
}

/* ── JSON helpers ────────────────────────────────────────────────── */

static const gchar *
string_member(
	JsonObject  *object,
	const gchar *name
){
	JsonNode *node = object != NULL ? json_object_get_member(object, name) : NULL;

	if (node == NULL || !JSON_NODE_HOLDS_VALUE(node) ||
	    json_node_get_value_type(node) != G_TYPE_STRING)
		return NULL;
	return json_node_get_string(node);
}

static JsonObject *
object_member(
	JsonObject  *object,
	const gchar *name
){
	JsonNode *node = object != NULL ? json_object_get_member(object, name) : NULL;

	if (node == NULL || !JSON_NODE_HOLDS_OBJECT(node))
		return NULL;
	return json_node_get_object(node);
}

static JsonArray *
array_member(
	JsonObject  *object,
	const gchar *name
){
	JsonNode *node = object != NULL ? json_object_get_member(object, name) : NULL;

	if (node == NULL || !JSON_NODE_HOLDS_ARRAY(node))
		return NULL;
	return json_node_get_array(node);
}

/* `Name <a@b>, c@d` from a JMAP EmailAddress list. */
static gchar *
addresses_text(
	JsonArray *addresses
){
	g_autoptr(GString) out = g_string_new(NULL);
	guint i;

	if (addresses == NULL)
		return NULL;

	for (i = 0; i < json_array_get_length(addresses); i++) {
		JsonNode *element = json_array_get_element(addresses, i);
		JsonObject *address;
		const gchar *name;
		const gchar *email;

		if (!JSON_NODE_HOLDS_OBJECT(element))
			continue;
		address = json_node_get_object(element);
		name = string_member(address, "name");
		email = string_member(address, "email");
		if (email == NULL)
			continue;

		if (out->len > 0)
			g_string_append(out, ", ");
		if (name != NULL && *name != '\0') {
			/* quoted, so a name holding `<` or `,` stays a name */
			g_autofree gchar *quoted = g_strescape(name, NULL);

			g_string_append_printf(out, "\"%s\" <%s>", quoted, email);
		} else
			g_string_append(out, email);
	}

	return out->len > 0 ? g_string_free(g_steal_pointer(&out), FALSE) : NULL;
}

ClawtInboxMessage *
clawt_inbox_jmap_message_from_json(
	JsonObject  *object,
	const gchar *own_address,
	const gchar *sent_mailbox
){
	ClawtInboxMessage *message;
	g_autofree gchar *from = NULL;
	g_autofree gchar *to = NULL;
	JsonObject *keywords;
	JsonObject *mailboxes;
	JsonArray *attachments;
	const gchar *id;
	gboolean outgoing = FALSE;

	g_return_val_if_fail(object != NULL, NULL);

	id = string_member(object, "id");
	if (id == NULL)
		return NULL;

	message = clawt_inbox_message_new(id);
	clawt_inbox_message_set_thread_id(message, string_member(object, "threadId"));

	from = addresses_text(array_member(object, "from"));
	clawt_inbox_message_set_from(message, from);
	to = addresses_text(array_member(object, "to"));
	clawt_inbox_message_set_to(message, to);
	clawt_inbox_message_set_subject(message, string_member(object, "subject"));
	clawt_inbox_message_set_preview(message, string_member(object, "preview"));
	clawt_inbox_message_set_received_at(message,
		clawt_inbox_time_from_iso8601(string_member(object, "receivedAt")));

	/* unread is the absence of $seen */
	keywords = object_member(object, "keywords");
	clawt_inbox_message_set_unread(message,
		keywords == NULL || !json_object_has_member(keywords, "$seen"));

	mailboxes = object_member(object, "mailboxIds");
	if (sent_mailbox != NULL && mailboxes != NULL &&
	    json_object_has_member(mailboxes, sent_mailbox))
		outgoing = TRUE;
	if (own_address != NULL &&
	    clawt_inbox_message_get_from_address(message) != NULL &&
	    g_ascii_strcasecmp(own_address,
	                       clawt_inbox_message_get_from_address(message)) == 0)
		outgoing = TRUE;
	clawt_inbox_message_set_outgoing(message, outgoing);

	attachments = array_member(object, "attachments");
	if (attachments != NULL) {
		guint i;

		for (i = 0; i < json_array_get_length(attachments); i++) {
			JsonNode *element = json_array_get_element(attachments, i);
			const gchar *name;

			if (!JSON_NODE_HOLDS_OBJECT(element))
				continue;
			name = string_member(json_node_get_object(element), "name");
			clawt_inbox_message_add_attachment(message,
			                                   name != NULL ? name : "(unnamed)");
		}
	}

	return message;
}

/* ── Requests ────────────────────────────────────────────────────── */

/* Begins `[name, {accountId: ...,` -- the caller adds members and ends it. */
static void
begin_call(
	JsonBuilder    *builder,
	ClawtInboxJmap *self,
	const gchar    *name
){
	json_builder_begin_array(builder);
	json_builder_add_string_value(builder, name);
	json_builder_begin_object(builder);
	json_builder_set_member_name(builder, "accountId");
	json_builder_add_string_value(builder, self->account_id);
}

/* Ends the arguments and names the call. */
static void
end_call(
	JsonBuilder *builder,
	const gchar *call_id
){
	json_builder_end_object(builder);
	json_builder_add_string_value(builder, call_id);
	json_builder_end_array(builder);
}

static void
add_strings(
	JsonBuilder        *builder,
	const gchar        *name,
	const gchar *const *values
){
	guint i;

	json_builder_set_member_name(builder, name);
	json_builder_begin_array(builder);
	for (i = 0; values != NULL && values[i] != NULL; i++)
		json_builder_add_string_value(builder, values[i]);
	json_builder_end_array(builder);
}

/*
 * Wraps the method calls the builder holds (an open array) into a JMAP
 * request and sends it to the API.
 */
static void
send_request(
	ClawtInboxJmap      *self,
	JsonBuilder         *calls,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
){
	g_autoptr(JsonBuilder) request = json_builder_new();
	g_autoptr(JsonNode) method_calls = NULL;
	g_autoptr(JsonNode) body = NULL;
	static const gchar *const using[] = { JMAP_CORE, JMAP_MAIL, JMAP_SUBMISSION,
	                                      NULL };

	json_builder_end_array(calls);
	method_calls = json_builder_get_root(calls);

	json_builder_begin_object(request);
	add_strings(request, "using", using);
	json_builder_set_member_name(request, "methodCalls");
	json_builder_add_value(request, g_steal_pointer(&method_calls));
	json_builder_end_object(request);
	body = json_builder_get_root(request);

	clawt_inbox_http_json_async(self->session, "POST", self->api_url,
	                            self->authorization, body, cancellable,
	                            callback, user_data);
}

/*
 * The arguments of the response to @call_id, or an error: a JMAP
 * request can succeed as a whole and fail per method.
 */
static JsonObject *
response_for(
	JsonNode     *root,
	const gchar  *call_id,
	GError      **error
){
	JsonArray *responses;
	guint i;

	responses = root != NULL && JSON_NODE_HOLDS_OBJECT(root)
		? array_member(json_node_get_object(root), "methodResponses") : NULL;
	if (responses == NULL) {
		g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_FAILED,
		            "the mail server's reply had no methodResponses");
		return NULL;
	}

	for (i = 0; i < json_array_get_length(responses); i++) {
		JsonNode *element = json_array_get_element(responses, i);
		JsonArray *response;
		const gchar *name;
		JsonNode *arguments;

		if (!JSON_NODE_HOLDS_ARRAY(element))
			continue;
		response = json_node_get_array(element);
		if (json_array_get_length(response) < 3 ||
		    g_strcmp0(json_array_get_string_element(response, 2), call_id) != 0)
			continue;

		name = json_array_get_string_element(response, 0);
		arguments = json_array_get_element(response, 1);
		if (!JSON_NODE_HOLDS_OBJECT(arguments))
			break;

		if (g_strcmp0(name, "error") == 0) {
			JsonObject *problem = json_node_get_object(arguments);

			g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_FAILED,
			            "the mail server refused %s: %s%s%s", call_id,
			            string_member(problem, "type") != NULL
			            ? string_member(problem, "type") : "error",
			            string_member(problem, "description") != NULL ? " -- " : "",
			            string_member(problem, "description") != NULL
			            ? string_member(problem, "description") : "");
			return NULL;
		}
		return json_node_get_object(arguments);
	}

	g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_FAILED,
	            "the mail server did not answer %s", call_id);
	return NULL;
}

/* ── The session ─────────────────────────────────────────────────── */

/* Runs every queued operation, or fails them all with @error. */
static void
flush_waiters(
	ClawtInboxJmap *self,
	const GError   *error
){
	Waiter *waiter;

	self->discovering = FALSE;

	while ((waiter = g_queue_pop_head(&self->waiters)) != NULL) {
		if (error != NULL) {
			g_task_return_error(waiter->task, g_error_copy(error));
			g_object_unref(waiter->task);
		} else
			waiter->next(waiter->task);
		g_free(waiter);
	}
}

static void
on_mailboxes(
	GObject      *source,
	GAsyncResult *result,
	gpointer      data
){
	g_autoptr(ClawtInboxJmap) self = data;
	g_autoptr(GError) error = NULL;
	g_autoptr(JsonNode) root = NULL;
	JsonObject *mailboxes;
	JsonObject *identities;
	JsonArray *list;
	g_autofree gchar *inbox = NULL;
	g_autofree gchar *sent = NULL;
	g_autofree gchar *sender = NULL;
	guint i;

	(void)source;

	root = clawt_inbox_http_json_finish(result, NULL, &error);
	mailboxes = root != NULL ? response_for(root, "m", &error) : NULL;
	if (mailboxes == NULL) {
		g_prefix_error(&error, "reading the mailboxes: ");
		flush_waiters(self, error);
		return;
	}

	list = array_member(mailboxes, "list");
	for (i = 0; list != NULL && i < json_array_get_length(list); i++) {
		JsonNode *element = json_array_get_element(list, i);
		JsonObject *mailbox;
		const gchar *role;

		if (!JSON_NODE_HOLDS_OBJECT(element))
			continue;
		mailbox = json_node_get_object(element);
		role = string_member(mailbox, "role");
		if (g_strcmp0(role, "inbox") == 0 && inbox == NULL)
			inbox = g_strdup(string_member(mailbox, "id"));
		else if (g_strcmp0(role, "sent") == 0 && sent == NULL)
			sent = g_strdup(string_member(mailbox, "id"));
	}

	if (inbox == NULL) {
		g_set_error(&error, CLAWT_ERROR, CLAWT_ERROR_FAILED,
		            "the account %s has no mailbox with the inbox role",
		            self->address);
		flush_waiters(self, error);
		return;
	}

	/*
	 * The identity to send as: the one for our address, else the first.
	 * Missing is not fatal -- reading works without one -- so a send
	 * says so when it happens.
	 */
	identities = response_for(root, "i", NULL);
	list = array_member(identities, "list");
	for (i = 0; list != NULL && i < json_array_get_length(list); i++) {
		JsonNode *element = json_array_get_element(list, i);
		JsonObject *identity;
		const gchar *email;

		if (!JSON_NODE_HOLDS_OBJECT(element))
			continue;
		identity = json_node_get_object(element);
		email = string_member(identity, "email");
		if (sender == NULL ||
		    (email != NULL && g_ascii_strcasecmp(email, self->address) == 0)) {
			g_free(sender);
			sender = g_strdup(string_member(identity, "id"));
		}
	}

	/*
	 * All three at once, and only now: a call made before this discovery
	 * began may still be on its way, and reads them when it lands.
	 */
	g_free(self->inbox_mailbox);
	self->inbox_mailbox = g_steal_pointer(&inbox);
	g_free(self->sent_mailbox);
	self->sent_mailbox = g_steal_pointer(&sent);
	g_free(self->identity_id);
	self->identity_id = g_steal_pointer(&sender);
	self->ready = TRUE;
	flush_waiters(self, NULL);
}

static void
on_session(
	GObject      *source,
	GAsyncResult *result,
	gpointer      data
){
	ClawtInboxJmap *self = data;
	g_autoptr(GError) error = NULL;
	g_autoptr(JsonNode) root = NULL;
	g_autoptr(JsonBuilder) calls = NULL;
	static const gchar *const mailbox_properties[] = { "id", "role", NULL };
	static const gchar *const identity_properties[] = { "id", "email", NULL };
	g_autofree gchar *account_id = NULL;
	g_autofree gchar *api_url = NULL;
	JsonObject *session;
	JsonObject *accounts;
	JsonObject *capabilities;
	JsonObject *websocket;

	(void)source;

	root = clawt_inbox_http_json_finish(result, NULL, &error);
	if (root == NULL || !JSON_NODE_HOLDS_OBJECT(root)) {
		if (error == NULL)
			error = g_error_new(CLAWT_ERROR, CLAWT_ERROR_FAILED,
			                    "the JMAP session was not an object");
		g_prefix_error(&error, "reaching %s/.well-known/jmap: ", self->base_url);
		flush_waiters(self, error);
		g_object_unref(self);
		return;
	}

	session = json_node_get_object(root);
	accounts = object_member(session, "primaryAccounts");
	account_id = g_strdup(string_member(accounts, JMAP_MAIL));
	api_url = clawt_inbox_jmap_rebase_url(string_member(session, "apiUrl"),
	                                      self->base_url);

	if (account_id == NULL || api_url == NULL) {
		g_set_error(&error, CLAWT_ERROR, CLAWT_ERROR_FAILED,
		            "the JMAP session at %s names no mail account (is the "
		            "credential for %s right?)", self->base_url, self->address);
		flush_waiters(self, error);
		g_object_unref(self);
		return;
	}

	/*
	 * Replaced, never cleared: a call from before this discovery may
	 * still be on its way and goes on with what is here, and the
	 * mailboxes and the identity stay until on_mailboxes() has new ones.
	 */
	g_free(self->account_id);
	self->account_id = g_steal_pointer(&account_id);
	g_free(self->api_url);
	self->api_url = g_steal_pointer(&api_url);
	g_free(self->session_state);
	self->session_state = g_strdup(string_member(session, "state"));

	capabilities = object_member(session, "capabilities");
	websocket = object_member(capabilities, JMAP_WEBSOCKET);

	/*
	 * The most ids one Email/get may name.  A poll collects up to a
	 * thousand created ids, and a server that answers requestTooLarge
	 * to them answers it on every poll after, since the cursor does not
	 * move past a failed one: the inbox stopped waking its agent for
	 * good, with one warning per poll (VENTURE #867).
	 */
	{
		JsonObject *core = object_member(capabilities, JMAP_CORE);
		JsonNode *limit = core != NULL
			? json_object_get_member(core, "maxObjectsInGet") : NULL;
		gint64 most = (limit != NULL && JSON_NODE_HOLDS_VALUE(limit))
			? json_node_get_int(limit) : 0;

		self->max_objects_in_get = (most > 0 && most < G_MAXUINT)
			? (guint)most : DEFAULT_MAX_OBJECTS_IN_GET;
	}
	g_free(self->ws_url);
	self->ws_url = clawt_inbox_jmap_rebase_url(string_member(websocket, "url"),
	                                           self->base_url);

	calls = json_builder_new();
	json_builder_begin_array(calls);
	begin_call(calls, self, "Mailbox/get");
	add_strings(calls, "properties", mailbox_properties);
	end_call(calls, "m");
	begin_call(calls, self, "Identity/get");
	add_strings(calls, "properties", identity_properties);
	end_call(calls, "i");

	/* the reference taken for on_session passes to on_mailboxes */
	send_request(self, calls, NULL, on_mailboxes, self);
}

/*
 * Finishes an API call, and notices when the session it was made under
 * has gone.  Discovery used to happen once for the life of the account:
 * a credential rotated, an apiUrl moved or an account re-created left
 * every call failing against the old one until the daemon restarted
 * (VENTURE #907).  RFC 8620 has a client fetch the session again when a
 * response's sessionState differs from the session's, and an API that
 * answers 401, 403 or 404 is one this session no longer describes; both
 * clear `ready`, so the next operation discovers afresh.  The call that
 * noticed still fails -- it was made against the old session.
 */
static JsonNode *
api_finish(
	GTask         *task,
	GAsyncResult  *result,
	GError       **error
){
	ClawtInboxJmap *self = g_task_get_source_object(task);
	guint status = 0;
	JsonNode *root;
	const gchar *state;

	root = clawt_inbox_http_json_finish(result, &status, error);

	if (status == 401 || status == 403 || status == 404) {
		self->ready = FALSE;
		return root;
	}

	state = (root != NULL && JSON_NODE_HOLDS_OBJECT(root))
		? string_member(json_node_get_object(root), "sessionState") : NULL;
	if (state != NULL && self->session_state != NULL &&
	    g_strcmp0(state, self->session_state) != 0)
		self->ready = FALSE;

	return root;
}

/*
 * Runs @next once the session is known, discovering it first if it is
 * not.  The task's error path is the caller's: a discovery failure
 * answers it.
 */
static void
with_session(
	ClawtInboxJmap *self,
	GTask          *task,
	ReadyFunc       next
){
	Waiter *waiter;
	g_autofree gchar *url = NULL;

	if (self->ready) {
		next(task);
		return;
	}

	waiter = g_new0(Waiter, 1);
	waiter->task = task;
	waiter->next = next;
	g_queue_push_tail(&self->waiters, waiter);

	if (self->discovering)
		return;
	self->discovering = TRUE;

	url = g_strconcat(self->base_url, "/.well-known/jmap", NULL);
	clawt_inbox_http_json_async(self->session, "GET", url, self->authorization,
	                            NULL, NULL, on_session, g_object_ref(self));
}

/* ── list / search ───────────────────────────────────────────────── */

typedef struct {
	gboolean  unread_only;
	gchar    *from;
	gchar    *subject;
	gchar    *text;
	gint64    since;
	guint     limit;
	guint     position;
} ListCall;

static void
list_call_free(
	gpointer data
){
	ListCall *call = data;

	g_free(call->from);
	g_free(call->subject);
	g_free(call->text);
	g_free(call);
}

/* The listing's messages from the Email/get named @call_id. */
static GPtrArray *
emails_of(
	ClawtInboxJmap *self,
	JsonObject     *got
){
	GPtrArray *messages = g_ptr_array_new_with_free_func(
		(GDestroyNotify)clawt_inbox_message_unref);
	JsonArray *list = array_member(got, "list");
	guint i;

	for (i = 0; list != NULL && i < json_array_get_length(list); i++) {
		JsonNode *element = json_array_get_element(list, i);
		ClawtInboxMessage *message;

		if (!JSON_NODE_HOLDS_OBJECT(element))
			continue;
		message = clawt_inbox_jmap_message_from_json(
			json_node_get_object(element), self->address, self->sent_mailbox);
		if (message != NULL)
			g_ptr_array_add(messages, message);
	}

	return messages;
}

/* JMAP returns Email/get in the order the ids were asked for. */
static void
on_listed(
	GObject      *source,
	GAsyncResult *result,
	gpointer      data
){
	GTask *task = data;
	ClawtInboxJmap *self = g_task_get_source_object(task);
	ListCall *call = g_task_get_task_data(task);
	g_autoptr(GError) error = NULL;
	g_autoptr(JsonNode) root = NULL;
	JsonObject *query;
	JsonObject *got;
	JsonArray *ids;
	GPtrArray *messages;
	gchar *next = NULL;

	(void)source;

	root = api_finish(task, result, &error);
	query = root != NULL ? response_for(root, "q", &error) : NULL;
	got = query != NULL ? response_for(root, "g", &error) : NULL;
	if (got == NULL) {
		g_task_return_error(task, g_steal_pointer(&error));
		g_object_unref(task);
		return;
	}

	messages = emails_of(self, got);
	ids = array_member(query, "ids");
	if (ids != NULL && json_array_get_length(ids) >= call->limit)
		next = g_strdup_printf("%u", call->position + call->limit);

	clawt_inbox_backend_return_listing(task, messages, next);
}

/* A `{name: value}` filter condition, one of the AND's operands. */
static void
add_condition(
	JsonBuilder *builder,
	const gchar *name,
	const gchar *value
){
	json_builder_begin_object(builder);
	json_builder_set_member_name(builder, name);
	json_builder_add_string_value(builder, value);
	json_builder_end_object(builder);
}

static void
list_ready(
	GTask *task
){
	ClawtInboxJmap *self = g_task_get_source_object(task);
	ListCall *call = g_task_get_task_data(task);
	g_autoptr(JsonBuilder) calls = json_builder_new();

	json_builder_begin_array(calls);

	begin_call(calls, self, "Email/query");
	json_builder_set_member_name(calls, "filter");
	json_builder_begin_object(calls);
	json_builder_set_member_name(calls, "operator");
	json_builder_add_string_value(calls, "AND");
	json_builder_set_member_name(calls, "conditions");
	json_builder_begin_array(calls);
	/* a search covers every mailbox; a listing is the inbox */
	if (call->text == NULL)
		add_condition(calls, "inMailbox", self->inbox_mailbox);
	else
		add_condition(calls, "text", call->text);
	if (call->unread_only)
		add_condition(calls, "notKeyword", "$seen");
	if (call->from != NULL)
		add_condition(calls, "from", call->from);
	if (call->subject != NULL)
		add_condition(calls, "subject", call->subject);
	if (call->since > 0) {
		g_autofree gchar *after = clawt_inbox_time_to_iso8601(call->since);

		/* UTCDate has no fraction: cut at the dot */
		if (strchr(after, '.') != NULL)
			strcpy(strchr(after, '.'), "Z");
		add_condition(calls, "after", after);
	}
	json_builder_end_array(calls);
	json_builder_end_object(calls);
	json_builder_set_member_name(calls, "sort");
	json_builder_begin_array(calls);
	json_builder_begin_object(calls);
	json_builder_set_member_name(calls, "property");
	json_builder_add_string_value(calls, "receivedAt");
	json_builder_set_member_name(calls, "isAscending");
	json_builder_add_boolean_value(calls, FALSE);
	json_builder_end_object(calls);
	json_builder_end_array(calls);
	json_builder_set_member_name(calls, "position");
	json_builder_add_int_value(calls, call->position);
	json_builder_set_member_name(calls, "limit");
	json_builder_add_int_value(calls, call->limit);
	end_call(calls, "q");

	begin_call(calls, self, "Email/get");
	json_builder_set_member_name(calls, "#ids");
	json_builder_begin_object(calls);
	json_builder_set_member_name(calls, "resultOf");
	json_builder_add_string_value(calls, "q");
	json_builder_set_member_name(calls, "name");
	json_builder_add_string_value(calls, "Email/query");
	json_builder_set_member_name(calls, "path");
	json_builder_add_string_value(calls, "/ids");
	json_builder_end_object(calls);
	add_strings(calls, "properties", LIST_PROPERTIES);
	end_call(calls, "g");

	send_request(self, calls, g_task_get_cancellable(task), on_listed, task);
}

static void
jmap_list_async(
	ClawtInboxBackend     *backend,
	const ClawtInboxQuery *query,
	GCancellable          *cancellable,
	GAsyncReadyCallback    callback,
	gpointer               user_data
){
	ClawtInboxJmap *self = CLAWT_INBOX_JMAP(backend);
	GTask *task = g_task_new(self, cancellable, callback, user_data);
	ListCall *call = g_new0(ListCall, 1);

	call->unread_only = query->unread_only;
	call->from = g_strdup(query->from);
	call->subject = g_strdup(query->subject);
	call->text = g_strdup(query->text);
	call->since = query->since;
	call->limit = query->limit == 0 ? 20 : MIN(query->limit, 100);
	call->position = query->cursor != NULL
		? (guint)g_ascii_strtoull(query->cursor, NULL, 10) : 0;
	g_task_set_task_data(task, call, list_call_free);

	with_session(self, task, list_ready);
}

/* ── get ─────────────────────────────────────────────────────────── */

static void
on_got(
	GObject      *source,
	GAsyncResult *result,
	gpointer      data
){
	GTask *task = data;
	ClawtInboxJmap *self = g_task_get_source_object(task);
	g_autoptr(GError) error = NULL;
	g_autoptr(JsonNode) root = NULL;
	g_autoptr(GString) text = NULL;
	JsonObject *got;
	JsonObject *email;
	JsonObject *values;
	JsonArray *list;
	JsonArray *parts;
	ClawtInboxMessage *message;
	guint i;

	(void)source;

	root = api_finish(task, result, &error);
	got = root != NULL ? response_for(root, "g", &error) : NULL;
	list = array_member(got, "list");
	if (got != NULL && (list == NULL || json_array_get_length(list) == 0 ||
	                    !JSON_NODE_HOLDS_OBJECT(json_array_get_element(list, 0))))
		g_set_error(&error, CLAWT_ERROR, CLAWT_ERROR_NOT_FOUND,
		            "there is no such message in this inbox");
	if (error != NULL) {
		g_task_return_error(task, g_steal_pointer(&error));
		g_object_unref(task);
		return;
	}

	email = json_array_get_object_element(list, 0);
	message = clawt_inbox_jmap_message_from_json(email, self->address,
	                                             self->sent_mailbox);

	/* the text parts, in order, from the values the server inlined */
	values = object_member(email, "bodyValues");
	parts = array_member(email, "textBody");
	text = g_string_new(NULL);
	for (i = 0; parts != NULL && i < json_array_get_length(parts); i++) {
		JsonNode *element = json_array_get_element(parts, i);
		const gchar *part_id;
		JsonObject *value;

		if (!JSON_NODE_HOLDS_OBJECT(element))
			continue;
		part_id = string_member(json_node_get_object(element), "partId");
		value = part_id != NULL ? object_member(values, part_id) : NULL;
		if (string_member(value, "value") == NULL)
			continue;
		if (text->len > 0)
			g_string_append(text, "\n");
		g_string_append(text, string_member(value, "value"));
	}
	if (text->len > 0)
		clawt_inbox_message_set_text(message, text->str);

	g_task_return_pointer(task, message, (GDestroyNotify)clawt_inbox_message_unref);
	g_object_unref(task);
}

static void
get_ready(
	GTask *task
){
	ClawtInboxJmap *self = g_task_get_source_object(task);
	const gchar *id = g_task_get_task_data(task);
	g_autoptr(JsonBuilder) calls = json_builder_new();
	const gchar *ids[2] = { id, NULL };
	static const gchar *const extra[] = { "bodyValues", "textBody", NULL };
	guint i;

	json_builder_begin_array(calls);
	begin_call(calls, self, "Email/get");
	add_strings(calls, "ids", ids);
	json_builder_set_member_name(calls, "properties");
	json_builder_begin_array(calls);
	for (i = 0; LIST_PROPERTIES[i] != NULL; i++)
		json_builder_add_string_value(calls, LIST_PROPERTIES[i]);
	for (i = 0; extra[i] != NULL; i++)
		json_builder_add_string_value(calls, extra[i]);
	json_builder_end_array(calls);
	json_builder_set_member_name(calls, "fetchTextBodyValues");
	json_builder_add_boolean_value(calls, TRUE);
	json_builder_set_member_name(calls, "maxBodyValueBytes");
	json_builder_add_int_value(calls, CLAWT_INBOX_MAX_BODY_BYTES);
	end_call(calls, "g");

	/* Email/get never sets $seen: reading the body is already a peek */
	send_request(self, calls, g_task_get_cancellable(task), on_got, task);
}

static void
jmap_get_async(
	ClawtInboxBackend   *backend,
	const gchar         *message_id,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
){
	ClawtInboxJmap *self = CLAWT_INBOX_JMAP(backend);
	GTask *task = g_task_new(self, cancellable, callback, user_data);

	g_task_set_task_data(task, g_strdup(message_id), g_free);
	with_session(self, task, get_ready);
}

/* ── set_read ────────────────────────────────────────────────────── */

typedef struct {
	gchar    *id;
	gboolean  read;
} ReadCall;

static void
read_call_free(
	gpointer data
){
	ReadCall *call = data;

	g_free(call->id);
	g_free(call);
}

static void
on_read_set(
	GObject      *source,
	GAsyncResult *result,
	gpointer      data
){
	GTask *task = data;
	ReadCall *call = g_task_get_task_data(task);
	g_autoptr(GError) error = NULL;
	g_autoptr(JsonNode) root = NULL;
	JsonObject *set;
	JsonObject *refused;

	(void)source;

	root = api_finish(task, result, &error);
	set = root != NULL ? response_for(root, "s", &error) : NULL;
	if (set == NULL) {
		g_task_return_error(task, g_steal_pointer(&error));
		g_object_unref(task);
		return;
	}

	refused = object_member(object_member(set, "notUpdated"), call->id);
	if (refused != NULL) {
		g_task_return_new_error(task, CLAWT_ERROR,
		                        g_strcmp0(string_member(refused, "type"),
		                                  "notFound") == 0
		                        ? CLAWT_ERROR_NOT_FOUND : CLAWT_ERROR_FAILED,
		                        "the mail server did not change it: %s",
		                        string_member(refused, "type") != NULL
		                        ? string_member(refused, "type") : "refused");
		g_object_unref(task);
		return;
	}

	g_task_return_boolean(task, TRUE);
	g_object_unref(task);
}

static void
read_ready(
	GTask *task
){
	ClawtInboxJmap *self = g_task_get_source_object(task);
	ReadCall *call = g_task_get_task_data(task);
	g_autoptr(JsonBuilder) calls = json_builder_new();

	json_builder_begin_array(calls);
	begin_call(calls, self, "Email/set");
	json_builder_set_member_name(calls, "update");
	json_builder_begin_object(calls);
	json_builder_set_member_name(calls, call->id);
	json_builder_begin_object(calls);
	json_builder_set_member_name(calls, "keywords/$seen");
	if (call->read)
		json_builder_add_boolean_value(calls, TRUE);
	else
		json_builder_add_null_value(calls);
	json_builder_end_object(calls);
	json_builder_end_object(calls);
	end_call(calls, "s");

	send_request(self, calls, g_task_get_cancellable(task), on_read_set, task);
}

static void
jmap_set_read_async(
	ClawtInboxBackend   *backend,
	const gchar         *message_id,
	gboolean             read,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
){
	ClawtInboxJmap *self = CLAWT_INBOX_JMAP(backend);
	GTask *task = g_task_new(self, cancellable, callback, user_data);
	ReadCall *call = g_new0(ReadCall, 1);

	call->id = g_strdup(message_id);
	call->read = read;
	g_task_set_task_data(task, call, read_call_free);
	with_session(self, task, read_ready);
}

/* ── send / reply ────────────────────────────────────────────────── */

typedef struct {
	GStrv     to;
	GStrv     cc;
	gchar    *subject;
	gchar    *text;
	gchar    *reply_to;
	gboolean  reply_all;
	/* from the original, for a reply */
	gchar    *in_reply_to;
	GStrv     references;
} SendCall;

static void
send_call_free(
	gpointer data
){
	SendCall *call = data;

	g_strfreev(call->to);
	g_strfreev(call->cc);
	g_free(call->subject);
	g_free(call->text);
	g_free(call->reply_to);
	g_free(call->in_reply_to);
	g_strfreev(call->references);
	g_free(call);
}

static void
add_address_list(
	JsonBuilder        *builder,
	const gchar        *name,
	const gchar *const *addresses
){
	guint i;

	if (addresses == NULL || addresses[0] == NULL)
		return;

	json_builder_set_member_name(builder, name);
	json_builder_begin_array(builder);
	for (i = 0; addresses[i] != NULL; i++) {
		g_autofree gchar *email = clawt_inbox_address_parse(addresses[i]);

		json_builder_begin_object(builder);
		json_builder_set_member_name(builder, "email");
		json_builder_add_string_value(builder,
		                              email != NULL ? email : addresses[i]);
		json_builder_end_object(builder);
	}
	json_builder_end_array(builder);
}

static void
on_submitted(
	GObject      *source,
	GAsyncResult *result,
	gpointer      data
){
	GTask *task = data;
	g_autoptr(GError) error = NULL;
	g_autoptr(JsonNode) root = NULL;
	JsonObject *set;
	JsonObject *created;
	JsonObject *refused;

	(void)source;

	root = api_finish(task, result, &error);
	set = root != NULL ? response_for(root, "e", &error) : NULL;
	if (set == NULL) {
		g_task_return_error(task, g_steal_pointer(&error));
		g_object_unref(task);
		return;
	}

	refused = object_member(object_member(set, "notCreated"), "draft");
	if (refused != NULL) {
		g_task_return_new_error(task, CLAWT_ERROR, CLAWT_ERROR_FAILED,
		                        "the mail server would not store the message: %s%s%s",
		                        string_member(refused, "type") != NULL
		                        ? string_member(refused, "type") : "refused",
		                        string_member(refused, "description") != NULL ? " -- " : "",
		                        string_member(refused, "description") != NULL
		                        ? string_member(refused, "description") : "");
		g_object_unref(task);
		return;
	}

	/* stored is not sent: the submission has to have been accepted too */
	if (response_for(root, "x", &error) == NULL) {
		g_task_return_error(task, g_steal_pointer(&error));
		g_object_unref(task);
		return;
	}
	refused = object_member(object_member(response_for(root, "x", NULL),
	                                       "notCreated"), "send");
	if (refused != NULL) {
		g_task_return_new_error(task, CLAWT_ERROR, CLAWT_ERROR_FAILED,
		                        "the mail server stored the message but would "
		                        "not send it: %s%s%s",
		                        string_member(refused, "type") != NULL
		                        ? string_member(refused, "type") : "refused",
		                        string_member(refused, "description") != NULL ? " -- " : "",
		                        string_member(refused, "description") != NULL
		                        ? string_member(refused, "description") : "");
		g_object_unref(task);
		return;
	}

	created = object_member(object_member(set, "created"), "draft");
	g_task_return_pointer(task,
	                      g_strdup(string_member(created, "id") != NULL
	                               ? string_member(created, "id") : ""),
	                      g_free);
	g_object_unref(task);
}

static void
submit(
	GTask *task
){
	ClawtInboxJmap *self = g_task_get_source_object(task);
	SendCall *call = g_task_get_task_data(task);
	g_autoptr(JsonBuilder) calls = json_builder_new();
	const gchar *from[2] = { self->address, NULL };

	if (self->identity_id == NULL) {
		g_task_return_new_error(task, CLAWT_ERROR, CLAWT_ERROR_FAILED,
		                        "the account %s has no identity to send as; "
		                        "give it one on the mail server", self->address);
		g_object_unref(task);
		return;
	}
	if (call->to == NULL || call->to[0] == NULL) {
		g_task_return_new_error(task, CLAWT_ERROR, CLAWT_ERROR_INVALID_ARGUMENT,
		                        "a message needs at least one recipient");
		g_object_unref(task);
		return;
	}

	json_builder_begin_array(calls);

	/* the message, stored in Sent and already read */
	begin_call(calls, self, "Email/set");
	json_builder_set_member_name(calls, "create");
	json_builder_begin_object(calls);
	json_builder_set_member_name(calls, "draft");
	json_builder_begin_object(calls);
	json_builder_set_member_name(calls, "mailboxIds");
	json_builder_begin_object(calls);
	json_builder_set_member_name(calls, self->sent_mailbox != NULL
	                             ? self->sent_mailbox : self->inbox_mailbox);
	json_builder_add_boolean_value(calls, TRUE);
	json_builder_end_object(calls);
	json_builder_set_member_name(calls, "keywords");
	json_builder_begin_object(calls);
	json_builder_set_member_name(calls, "$seen");
	json_builder_add_boolean_value(calls, TRUE);
	json_builder_end_object(calls);
	add_address_list(calls, "from", from);
	add_address_list(calls, "to", (const gchar *const *)call->to);
	add_address_list(calls, "cc", (const gchar *const *)call->cc);
	json_builder_set_member_name(calls, "subject");
	json_builder_add_string_value(calls, call->subject != NULL ? call->subject : "");
	if (call->in_reply_to != NULL) {
		const gchar *one[2] = { call->in_reply_to, NULL };

		add_strings(calls, "inReplyTo", one);
		if (call->references != NULL)
			add_strings(calls, "references", (const gchar *const *)call->references);
	}
	json_builder_set_member_name(calls, "bodyValues");
	json_builder_begin_object(calls);
	json_builder_set_member_name(calls, "body");
	json_builder_begin_object(calls);
	json_builder_set_member_name(calls, "value");
	json_builder_add_string_value(calls, call->text != NULL ? call->text : "");
	json_builder_end_object(calls);
	json_builder_end_object(calls);
	json_builder_set_member_name(calls, "textBody");
	json_builder_begin_array(calls);
	json_builder_begin_object(calls);
	json_builder_set_member_name(calls, "partId");
	json_builder_add_string_value(calls, "body");
	json_builder_set_member_name(calls, "type");
	json_builder_add_string_value(calls, "text/plain");
	json_builder_end_object(calls);
	json_builder_end_array(calls);
	json_builder_end_object(calls);
	json_builder_end_object(calls);
	end_call(calls, "e");

	/* and its submission, which is what actually sends it */
	begin_call(calls, self, "EmailSubmission/set");
	json_builder_set_member_name(calls, "create");
	json_builder_begin_object(calls);
	json_builder_set_member_name(calls, "send");
	json_builder_begin_object(calls);
	json_builder_set_member_name(calls, "identityId");
	json_builder_add_string_value(calls, self->identity_id);
	json_builder_set_member_name(calls, "emailId");
	json_builder_add_string_value(calls, "#draft");
	json_builder_end_object(calls);
	json_builder_end_object(calls);
	end_call(calls, "x");

	send_request(self, calls, g_task_get_cancellable(task), on_submitted, task);
}

/* Every address in a JMAP address list, as plain strings. */
static void
collect_addresses(
	GPtrArray   *into,
	JsonArray   *addresses,
	const gchar *skip
){
	guint i;

	for (i = 0; addresses != NULL && i < json_array_get_length(addresses); i++) {
		JsonNode *element = json_array_get_element(addresses, i);
		const gchar *email;

		if (!JSON_NODE_HOLDS_OBJECT(element))
			continue;
		email = string_member(json_node_get_object(element), "email");
		if (email == NULL || (skip != NULL && g_ascii_strcasecmp(email, skip) == 0))
			continue;
		g_ptr_array_add(into, g_strdup(email));
	}
}

static GStrv
strings_of(
	JsonArray *array
){
	GPtrArray *out = g_ptr_array_new();
	guint i;

	for (i = 0; array != NULL && i < json_array_get_length(array); i++) {
		JsonNode *element = json_array_get_element(array, i);

		if (JSON_NODE_HOLDS_VALUE(element) &&
		    json_node_get_value_type(element) == G_TYPE_STRING)
			g_ptr_array_add(out, g_strdup(json_node_get_string(element)));
	}
	g_ptr_array_add(out, NULL);

	return (GStrv)g_ptr_array_free(out, FALSE);
}

/* The original arrived: fill in a reply's recipients, subject, threading. */
static void
on_original(
	GObject      *source,
	GAsyncResult *result,
	gpointer      data
){
	GTask *task = data;
	ClawtInboxJmap *self = g_task_get_source_object(task);
	SendCall *call = g_task_get_task_data(task);
	g_autoptr(GError) error = NULL;
	g_autoptr(JsonNode) root = NULL;
	JsonObject *got;
	JsonObject *original;
	JsonArray *list;
	JsonArray *ids;
	const gchar *subject;

	(void)source;

	root = api_finish(task, result, &error);
	got = root != NULL ? response_for(root, "o", &error) : NULL;
	list = array_member(got, "list");
	if (got != NULL && (list == NULL || json_array_get_length(list) == 0))
		g_set_error(&error, CLAWT_ERROR, CLAWT_ERROR_NOT_FOUND,
		            "there is no message %s to reply to", call->reply_to);
	if (error != NULL) {
		g_task_return_error(task, g_steal_pointer(&error));
		g_object_unref(task);
		return;
	}

	original = json_array_get_object_element(list, 0);

	if (call->to == NULL) {
		GPtrArray *to = g_ptr_array_new_with_free_func(g_free);
		JsonArray *reply_to = array_member(original, "replyTo");

		/* Reply-To wins over From, as every mail client does it */
		collect_addresses(to, reply_to != NULL && json_array_get_length(reply_to) > 0
		                  ? reply_to : array_member(original, "from"), NULL);
		if (call->reply_all)
			collect_addresses(to, array_member(original, "to"), self->address);
		g_ptr_array_add(to, NULL);
		call->to = (GStrv)g_ptr_array_free(to, FALSE);
	}
	if (call->reply_all && call->cc == NULL) {
		GPtrArray *cc = g_ptr_array_new_with_free_func(g_free);

		collect_addresses(cc, array_member(original, "cc"), self->address);
		g_ptr_array_add(cc, NULL);
		call->cc = (GStrv)g_ptr_array_free(cc, FALSE);
	}

	subject = string_member(original, "subject");
	if (call->subject == NULL)
		call->subject = (subject != NULL &&
		                 g_ascii_strncasecmp(subject, "re:", 3) == 0)
			? g_strdup(subject)
			: g_strconcat("Re: ", subject != NULL ? subject : "", NULL);

	ids = array_member(original, "messageId");
	if (ids != NULL && json_array_get_length(ids) > 0) {
		g_autoptr(GPtrArray) references = g_ptr_array_new();
		g_auto(GStrv) earlier = strings_of(array_member(original, "references"));
		guint i;

		call->in_reply_to = g_strdup(json_array_get_string_element(ids, 0));
		for (i = 0; earlier != NULL && earlier[i] != NULL; i++)
			g_ptr_array_add(references, g_strdup(earlier[i]));
		g_ptr_array_add(references, g_strdup(call->in_reply_to));
		g_ptr_array_add(references, NULL);
		call->references = (GStrv)g_ptr_array_free(g_steal_pointer(&references),
		                                           FALSE);
	}

	submit(task);
}

static void
send_ready(
	GTask *task
){
	ClawtInboxJmap *self = g_task_get_source_object(task);
	SendCall *call = g_task_get_task_data(task);
	g_autoptr(JsonBuilder) calls = NULL;
	const gchar *ids[2] = { NULL, NULL };
	static const gchar *const properties[] = {
		"messageId", "references", "from", "to", "cc", "replyTo", "subject", NULL
	};

	if (call->reply_to == NULL) {
		submit(task);
		return;
	}

	ids[0] = call->reply_to;
	calls = json_builder_new();
	json_builder_begin_array(calls);
	begin_call(calls, self, "Email/get");
	add_strings(calls, "ids", ids);
	add_strings(calls, "properties", properties);
	end_call(calls, "o");

	send_request(self, calls, g_task_get_cancellable(task), on_original, task);
}

static void
jmap_send_async(
	ClawtInboxBackend        *backend,
	const ClawtInboxOutgoing *outgoing,
	GCancellable             *cancellable,
	GAsyncReadyCallback       callback,
	gpointer                  user_data
){
	ClawtInboxJmap *self = CLAWT_INBOX_JMAP(backend);
	GTask *task = g_task_new(self, cancellable, callback, user_data);
	SendCall *call = g_new0(SendCall, 1);

	call->to = outgoing->to != NULL ? g_strdupv((GStrv)outgoing->to) : NULL;
	call->cc = outgoing->cc != NULL ? g_strdupv((GStrv)outgoing->cc) : NULL;
	call->subject = g_strdup(outgoing->subject);
	call->text = g_strdup(outgoing->text);
	call->reply_to = g_strdup(outgoing->reply_to);
	call->reply_all = outgoing->reply_all;
	g_task_set_task_data(task, call, send_call_free);

	with_session(self, task, send_ready);
}

/* ── poll ────────────────────────────────────────────────────────── */

typedef struct {
	gchar     *since;
	gchar     *state;
	guint      pages;
	GPtrArray *created;    /* gchar *, ids */
	guint      fetched;    /* how many of @created have been asked for */
	GPtrArray *arrivals;   /* ClawtInboxMessage *, gathered batch by batch */
} PollCall;

static void
poll_call_free(
	gpointer data
){
	PollCall *call = data;

	g_free(call->since);
	g_free(call->state);
	g_clear_pointer(&call->created, g_ptr_array_unref);
	g_clear_pointer(&call->arrivals, g_ptr_array_unref);
	g_free(call);
}

static void poll_changes(GTask *task);
static void fetch_created(GTask *task);

/* The new messages, fetched: keep the ones in the inbox, oldest first. */
static void
on_poll_fetched(
	GObject      *source,
	GAsyncResult *result,
	gpointer      data
){
	GTask *task = data;
	ClawtInboxJmap *self = g_task_get_source_object(task);
	PollCall *call = g_task_get_task_data(task);
	g_autoptr(GError) error = NULL;
	g_autoptr(JsonNode) root = NULL;
	GPtrArray *arrivals;
	JsonObject *got;
	JsonArray *list;
	guint i;

	(void)source;

	root = api_finish(task, result, &error);
	got = root != NULL ? response_for(root, "g", &error) : NULL;
	if (got == NULL) {
		g_task_return_error(task, g_steal_pointer(&error));
		g_object_unref(task);
		return;
	}

	arrivals = call->arrivals;
	list = array_member(got, "list");

	/* only what landed in the inbox: a filed or sent message is not news */
	for (i = 0; list != NULL && i < json_array_get_length(list); i++) {
		JsonNode *element = json_array_get_element(list, i);
		JsonObject *mailboxes;
		ClawtInboxMessage *message;

		if (!JSON_NODE_HOLDS_OBJECT(element))
			continue;
		mailboxes = object_member(json_node_get_object(element), "mailboxIds");
		if (mailboxes == NULL ||
		    !json_object_has_member(mailboxes, self->inbox_mailbox))
			continue;
		message = clawt_inbox_jmap_message_from_json(
			json_node_get_object(element), self->address, self->sent_mailbox);
		if (message != NULL)
			g_ptr_array_add(arrivals, message);
	}

	/* the next batch, if there is one */
	if (call->fetched < call->created->len) {
		fetch_created(task);
		return;
	}

	/* oldest first, by arrival: an insertion sort over a short list */
	for (i = 1; i < arrivals->len; i++) {
		guint b;

		for (b = i; b > 0; b--) {
			ClawtInboxMessage *x = g_ptr_array_index(arrivals, b - 1);
			ClawtInboxMessage *y = g_ptr_array_index(arrivals, b);

			if (clawt_inbox_message_get_received_at(x) <=
			    clawt_inbox_message_get_received_at(y))
				break;
			arrivals->pdata[b - 1] = y;
			arrivals->pdata[b] = x;
		}
	}

	call->arrivals = NULL;
	clawt_inbox_backend_return_listing(task, arrivals, g_strdup(call->state));
}

static void
fetch_created(
	GTask *task
){
	ClawtInboxJmap *self = g_task_get_source_object(task);
	PollCall *call = g_task_get_task_data(task);
	g_autoptr(JsonBuilder) calls = NULL;

	if (call->created->len == 0) {
		clawt_inbox_backend_return_listing(
			g_object_ref(task),
			g_ptr_array_new_with_free_func((GDestroyNotify)clawt_inbox_message_unref),
			g_strdup(call->state));
		g_object_unref(task);
		return;
	}

	if (call->arrivals == NULL)
		call->arrivals = g_ptr_array_new_with_free_func(
			(GDestroyNotify)clawt_inbox_message_unref);

	/*
	 * At most maxObjectsInGet ids per request, in as many requests as
	 * it takes; on_poll_fetched() asks for the next batch and returns
	 * the listing after the last.
	 */
	{
		guint batch = MIN(call->created->len - call->fetched,
		                  self->max_objects_in_get > 0
		                  ? self->max_objects_in_get
		                  : DEFAULT_MAX_OBJECTS_IN_GET);
		g_autofree const gchar **ids = g_new0(const gchar *, batch + 1);
		guint i;

		for (i = 0; i < batch; i++)
			ids[i] = g_ptr_array_index(call->created, call->fetched + i);
		call->fetched += batch;

		calls = json_builder_new();
		json_builder_begin_array(calls);
		begin_call(calls, self, "Email/get");
		add_strings(calls, "ids", ids);
		add_strings(calls, "properties", LIST_PROPERTIES);
		end_call(calls, "g");
	}

	send_request(self, calls, g_task_get_cancellable(task), on_poll_fetched, task);
}

/*
 * The server no longer remembers our state.  Catch up from a listing of
 * the newest messages instead -- the store's dedupe drops whatever was
 * already seen -- and keep the state the server gives now.
 */
static void
on_catch_up(
	GObject      *source,
	GAsyncResult *result,
	gpointer      data
){
	GTask *task = data;
	PollCall *call = g_task_get_task_data(task);
	g_autoptr(GError) error = NULL;
	g_autoptr(JsonNode) root = NULL;
	JsonObject *query;
	JsonObject *state;
	JsonArray *ids;
	guint i;

	(void)source;

	root = api_finish(task, result, &error);
	query = root != NULL ? response_for(root, "q", &error) : NULL;
	state = query != NULL ? response_for(root, "s", &error) : NULL;
	if (state == NULL) {
		g_task_return_error(task, g_steal_pointer(&error));
		g_object_unref(task);
		return;
	}

	g_free(call->state);
	call->state = g_strdup(string_member(state, "state"));
	ids = array_member(query, "ids");
	for (i = 0; ids != NULL && i < json_array_get_length(ids); i++)
		g_ptr_array_add(call->created,
		                g_strdup(json_array_get_string_element(ids, i)));

	fetch_created(task);
}

static void
catch_up(
	GTask *task
){
	ClawtInboxJmap *self = g_task_get_source_object(task);
	g_autoptr(JsonBuilder) calls = json_builder_new();
	const gchar *none[1] = { NULL };

	json_builder_begin_array(calls);
	begin_call(calls, self, "Email/query");
	json_builder_set_member_name(calls, "filter");
	json_builder_begin_object(calls);
	json_builder_set_member_name(calls, "inMailbox");
	json_builder_add_string_value(calls, self->inbox_mailbox);
	json_builder_end_object(calls);
	json_builder_set_member_name(calls, "sort");
	json_builder_begin_array(calls);
	json_builder_begin_object(calls);
	json_builder_set_member_name(calls, "property");
	json_builder_add_string_value(calls, "receivedAt");
	json_builder_set_member_name(calls, "isAscending");
	json_builder_add_boolean_value(calls, FALSE);
	json_builder_end_object(calls);
	json_builder_end_array(calls);
	json_builder_set_member_name(calls, "limit");
	json_builder_add_int_value(calls, CATCH_UP_PAGE);
	end_call(calls, "q");
	begin_call(calls, self, "Email/get");
	add_strings(calls, "ids", none);
	end_call(calls, "s");

	send_request(self, calls, g_task_get_cancellable(task), on_catch_up, task);
}

static void
on_changes(
	GObject      *source,
	GAsyncResult *result,
	gpointer      data
){
	GTask *task = data;
	PollCall *call = g_task_get_task_data(task);
	g_autoptr(GError) error = NULL;
	g_autoptr(JsonNode) root = NULL;
	JsonObject *changes;
	JsonArray *created;
	JsonNode *more;
	guint i;

	(void)source;

	root = api_finish(task, result, &error);
	changes = root != NULL ? response_for(root, "c", &error) : NULL;
	if (changes == NULL) {
		/*
		 * RFC 8620 5.2: the state is too old to diff from.  A server
		 * handed one it never issued may call that invalidArguments
		 * instead -- the state is the only argument here that is not
		 * ours to get right -- and asking again with the same one was
		 * the same refusal at every poll for ever.
		 */
		if (error != NULL &&
		    (strstr(error->message, "cannotCalculateChanges") != NULL ||
		     strstr(error->message, "refused c: invalidArguments") != NULL)) {
			catch_up(task);
			return;
		}
		g_task_return_error(task, g_steal_pointer(&error));
		g_object_unref(task);
		return;
	}

	created = array_member(changes, "created");
	for (i = 0; created != NULL && i < json_array_get_length(created); i++)
		g_ptr_array_add(call->created,
		                g_strdup(json_array_get_string_element(created, i)));

	g_free(call->state);
	call->state = g_strdup(string_member(changes, "newState"));
	call->pages++;

	more = json_object_get_member(changes, "hasMoreChanges");
	if (more != NULL && JSON_NODE_HOLDS_VALUE(more) && json_node_get_boolean(more) &&
	    call->state != NULL && call->pages < MAX_CHANGE_PAGES) {
		g_free(call->since);
		call->since = g_strdup(call->state);
		poll_changes(task);
		return;
	}

	fetch_created(task);
}

/* The first poll: the server's state, and nothing else. */
static void
on_first_state(
	GObject      *source,
	GAsyncResult *result,
	gpointer      data
){
	GTask *task = data;
	g_autoptr(GError) error = NULL;
	g_autoptr(JsonNode) root = NULL;
	JsonObject *state;

	(void)source;

	root = api_finish(task, result, &error);
	state = root != NULL ? response_for(root, "s", &error) : NULL;
	if (state == NULL || string_member(state, "state") == NULL) {
		if (error == NULL)
			error = g_error_new(CLAWT_ERROR, CLAWT_ERROR_FAILED,
			                    "the mail server sent no Email state");
		g_task_return_error(task, g_steal_pointer(&error));
		g_object_unref(task);
		return;
	}

	clawt_inbox_backend_return_listing(
		task,
		g_ptr_array_new_with_free_func((GDestroyNotify)clawt_inbox_message_unref),
		g_strdup(string_member(state, "state")));
}

static void
poll_changes(
	GTask *task
){
	ClawtInboxJmap *self = g_task_get_source_object(task);
	PollCall *call = g_task_get_task_data(task);
	g_autoptr(JsonBuilder) calls = json_builder_new();

	json_builder_begin_array(calls);

	if (call->since == NULL) {
		const gchar *none[1] = { NULL };

		begin_call(calls, self, "Email/get");
		add_strings(calls, "ids", none);
		end_call(calls, "s");
		send_request(self, calls, g_task_get_cancellable(task), on_first_state,
		             task);
		return;
	}

	begin_call(calls, self, "Email/changes");
	json_builder_set_member_name(calls, "sinceState");
	json_builder_add_string_value(calls, call->since);
	json_builder_set_member_name(calls, "maxChanges");
	json_builder_add_int_value(calls, 200);
	end_call(calls, "c");

	send_request(self, calls, g_task_get_cancellable(task), on_changes, task);
}

static void
jmap_poll_async(
	ClawtInboxBackend   *backend,
	const gchar         *cursor,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
){
	ClawtInboxJmap *self = CLAWT_INBOX_JMAP(backend);
	GTask *task = g_task_new(self, cancellable, callback, user_data);
	PollCall *call = g_new0(PollCall, 1);

	call->since = g_strdup(cursor);
	call->created = g_ptr_array_new_with_free_func(g_free);
	g_task_set_task_data(task, call, poll_call_free);

	with_session(self, task, poll_changes);
}

/* ── the push stream ─────────────────────────────────────────────── */

static SoupMessage *
socket_open(
	gpointer data
){
	ClawtInboxJmap *self = data;
	SoupMessage *message;

	/* until discovery has run there is no URL; the socket retries */
	if (self->ws_url == NULL)
		return NULL;

	message = clawt_http_message_new("GET", self->ws_url,
	                                 CLAWT_HTTP_CARRIES_CREDENTIALS);
	if (message != NULL)
		soup_message_headers_replace(soup_message_get_request_headers(message),
		                             "Authorization", self->authorization);
	return message;
}

static gchar *
socket_hello(
	gpointer data
){
	(void)data;

	/* RFC 8887 section 4.3.5: push for Email changes on this connection */
	return g_strdup("{\"@type\":\"WebSocketPushEnable\",\"dataTypes\":[\"Email\"]}");
}

static gboolean
socket_frame(
	const gchar *text,
	gpointer     data
){
	g_autoptr(JsonParser) parser = json_parser_new();
	JsonObject *object;
	JsonObject *changed;
	GList *accounts;
	GList *l;
	gboolean email = FALSE;

	(void)data;

	if (!json_parser_load_from_data(parser, text, -1, NULL) ||
	    !JSON_NODE_HOLDS_OBJECT(json_parser_get_root(parser)))
		return FALSE;

	object = json_node_get_object(json_parser_get_root(parser));
	if (g_strcmp0(string_member(object, "@type"), "StateChange") != 0)
		return FALSE;

	/* a change to Email in any account this credential sees */
	changed = object_member(object, "changed");
	accounts = changed != NULL ? json_object_get_members(changed) : NULL;
	for (l = accounts; l != NULL && !email; l = l->next) {
		JsonObject *types = object_member(changed, l->data);

		if (types != NULL && json_object_has_member(types, "Email"))
			email = TRUE;
	}
	g_list_free(accounts);

	return email;
}

/* Discovery for the stream alone: nothing waits on its answer. */
static void
on_watch_ready(
	GTask *task
){
	g_task_return_boolean(task, TRUE);
	g_object_unref(task);
}

static gboolean
jmap_watch(
	ClawtInboxBackend  *backend,
	ClawtInboxPushFunc  func,
	gpointer            user_data
){
	ClawtInboxJmap *self = CLAWT_INBOX_JMAP(backend);

	g_clear_pointer(&self->socket, clawt_inbox_socket_free);

	/* the socket retries until discovery has found the URL */
	if (!self->ready)
		with_session(self, g_task_new(self, NULL, NULL, NULL), on_watch_ready);

	self->socket = clawt_inbox_socket_new(self->session, "jmap", socket_open,
	                                      socket_hello, socket_frame, self,
	                                      func, user_data);
	return TRUE;
}

static void
jmap_unwatch(
	ClawtInboxBackend *backend
){
	ClawtInboxJmap *self = CLAWT_INBOX_JMAP(backend);

	g_clear_pointer(&self->socket, clawt_inbox_socket_free);
}

static gboolean
jmap_is_streaming(
	ClawtInboxBackend *backend
){
	return clawt_inbox_socket_is_open(CLAWT_INBOX_JMAP(backend)->socket);
}

static const gchar *
jmap_get_address(
	ClawtInboxBackend *backend
){
	return CLAWT_INBOX_JMAP(backend)->address;
}

static const gchar *
jmap_get_service(
	ClawtInboxBackend *backend
){
	(void)backend;
	return "stalwart";
}

static void
backend_iface_init(
	ClawtInboxBackendInterface *iface
){
	clawt_inbox_backend_iface_use_tasks(iface);
	iface->get_address = jmap_get_address;
	iface->get_service = jmap_get_service;
	iface->list_async = jmap_list_async;
	iface->get_async = jmap_get_async;
	iface->set_read_async = jmap_set_read_async;
	iface->send_async = jmap_send_async;
	iface->poll_async = jmap_poll_async;
	iface->watch = jmap_watch;
	iface->unwatch = jmap_unwatch;
	iface->is_streaming = jmap_is_streaming;
}
