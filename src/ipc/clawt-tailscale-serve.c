/*
 * clawt-tailscale-serve.c - Tailscale Serve, tailnet only, through the
 * LocalAPI
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 */

#include "clawtilla.h"
#include "clawt-http.h"
#include "ipc/clawt-tailscale.h"
#include "ipc/clawt-tailscale-serve.h"

#include <gio/gunixsocketaddress.h>
#include <json-glib/json-glib.h>
#include <libsoup/soup.h>
#include <string.h>

#define LOCALAPI_TIMEOUT_SECONDS (10)

/* without the peers: nothing here reads them, and it is asked often */
#define STATUS_PATH "/localapi/v0/status?peers=false"
#define LOCALAPI_HOST "http://local-tailscaled.sock"

/* ── The configuration, as data ───────────────────────────────────── */

gchar *
clawt_tailscale_serve_url(
	const gchar *host,
	guint        port
){
	g_return_val_if_fail(host != NULL, NULL);

	if (port == 443)
		return g_strdup_printf("https://%s", host);

	return g_strdup_printf("https://%s:%u", host, port);
}

/* An object member, made when @create and it is missing. */
static JsonObject *
member_object(
	JsonObject  *object,
	const gchar *name,
	gboolean     create
){
	JsonNode *node = json_object_get_member(object, name);

	if (node != NULL && JSON_NODE_HOLDS_OBJECT(node) &&
	    json_node_get_object(node) != NULL)
		return json_node_get_object(node);

	if (!create)
		return NULL;

	json_object_set_object_member(object, name, json_object_new());

	return json_object_get_object_member(object, name);
}

static gboolean
member_true(
	JsonObject  *object,
	const gchar *name
){
	JsonNode *node;

	if (object == NULL ||
	    (node = json_object_get_member(object, name)) == NULL ||
	    !JSON_NODE_HOLDS_VALUE(node) ||
	    json_node_get_value_type(node) != G_TYPE_BOOLEAN)
		return FALSE;

	return json_node_get_boolean(node);
}

static JsonNode *
parse_config(
	JsonParser   *parser,
	const gchar  *config,
	GError      **error
){
	JsonNode *root;

	/* tailscaled answers `{}` for no configuration; older ones `null`. */
	if (config == NULL || *config == '\0' || g_strcmp0(config, "null") == 0)
		config = "{}";

	if (!json_parser_load_from_data(parser, config, -1, error))
		return NULL;

	root = json_parser_get_root(parser);

	if (root == NULL || JSON_NODE_HOLDS_NULL(root)) {
		g_autoptr(JsonNode) empty = json_node_new(JSON_NODE_OBJECT);

		json_node_take_object(empty, json_object_new());
		return g_steal_pointer(&empty);
	}

	if (!JSON_NODE_HOLDS_OBJECT(root) || json_node_get_object(root) == NULL) {
		g_set_error_literal(error, CLAWT_ERROR, CLAWT_ERROR_PROTOCOL,
		                    "tailscaled's serve configuration is not a "
		                    "JSON object");
		return NULL;
	}

	return json_node_copy(root);
}

/*
 * Whether one configuration funnels @host_port.  Only a missing entry or
 * a plain false is "off": a shape this does not know is not a no.
 */
static gboolean
flag_funnels(
	JsonObject  *object,
	const gchar *host_port
){
	JsonNode *node = json_object_get_member(object, "AllowFunnel");
	JsonNode *flag;

	if (node == NULL || JSON_NODE_HOLDS_NULL(node))
		return FALSE;

	if (!JSON_NODE_HOLDS_OBJECT(node))
		return TRUE;

	flag = json_object_get_member(json_node_get_object(node), host_port);

	if (flag == NULL || JSON_NODE_HOLDS_NULL(flag))
		return FALSE;

	if (!JSON_NODE_HOLDS_VALUE(flag) ||
	    json_node_get_value_type(flag) != G_TYPE_BOOLEAN)
		return TRUE;

	return json_node_get_boolean(flag);
}

/*
 * The whole configuration: `tailscale funnel PORT` without --bg runs in
 * the foreground and keeps its flag in a session of its own.
 */
static gboolean
object_funnels(
	JsonObject  *object,
	const gchar *host_port
){
	JsonNode *node = json_object_get_member(object, "Foreground");
	g_autoptr(GList) sessions = NULL;
	GList *l;

	if (flag_funnels(object, host_port))
		return TRUE;

	if (node == NULL || JSON_NODE_HOLDS_NULL(node))
		return FALSE;

	if (!JSON_NODE_HOLDS_OBJECT(node))
		return TRUE;

	sessions = json_object_get_values(json_node_get_object(node));

	for (l = sessions; l != NULL; l = l->next) {
		if (JSON_NODE_HOLDS_NULL((JsonNode *)l->data))
			continue;

		if (!JSON_NODE_HOLDS_OBJECT((JsonNode *)l->data) ||
		    flag_funnels(json_node_get_object(l->data), host_port))
			return TRUE;
	}

	return FALSE;
}

gboolean
clawt_tailscale_serve_config_funnels(
	const gchar *config,
	const gchar *host_port
){
	g_autoptr(JsonParser) parser = json_parser_new();
	g_autoptr(JsonNode) root = NULL;

	g_return_val_if_fail(host_port != NULL, TRUE);

	root = parse_config(parser, config, NULL);

	/* unreadable is "it did not say", and only "it said no" is safe */
	if (root == NULL)
		return TRUE;

	return object_funnels(json_node_get_object(root), host_port);
}

/* Whether any Web entry other than @except is on @port. */
static gboolean
port_has_other_web(
	JsonObject  *web,
	const gchar *except,
	guint        port
){
	g_autofree gchar *suffix = g_strdup_printf(":%u", port);
	g_autoptr(GList) names = NULL;
	GList *l;

	if (web == NULL)
		return FALSE;

	names = json_object_get_members(web);

	for (l = names; l != NULL; l = l->next)
		if (g_strcmp0(l->data, except) != 0 &&
		    g_str_has_suffix(l->data, suffix))
			return TRUE;

	return FALSE;
}

static const gchar *handler_proxy(JsonObject *handlers, const gchar *path);

/*
 * The name a handler of ours is under on @port, for when tailscaled would
 * not say which name this machine has.
 */
static gchar *
find_host(
	const gchar *config,
	guint        port,
	const gchar *target
){
	g_autofree gchar *suffix = g_strdup_printf(":%u", port);
	g_autoptr(JsonParser) parser = json_parser_new();
	g_autoptr(JsonNode) root = parse_config(parser, config, NULL);
	g_autoptr(GList) names = NULL;
	JsonObject *web;
	GList *l;

	if (root == NULL)
		return NULL;

	web = member_object(json_node_get_object(root), "Web", FALSE);
	names = (web != NULL) ? json_object_get_members(web) : NULL;

	for (l = names; l != NULL; l = l->next) {
		const gchar *name = l->data;
		JsonObject *entry = member_object(web, name, FALSE);

		if (entry != NULL && g_str_has_suffix(name, suffix) &&
		    g_strcmp0(handler_proxy(member_object(entry, "Handlers", FALSE),
		                            "/"), target) == 0)
			return g_strndup(name, strlen(name) - strlen(suffix));
	}

	return NULL;
}

static const gchar *
handler_proxy(
	JsonObject *handlers,
	const gchar *path
){
	JsonObject *handler = (handlers != NULL)
	                      ? member_object(handlers, path, FALSE) : NULL;

	if (handler == NULL || !json_object_has_member(handler, "Proxy"))
		return NULL;

	return json_object_get_string_member_with_default(handler, "Proxy",
	                                                  NULL);
}

gchar *
clawt_tailscale_serve_config_edit(
	const gchar  *config,
	const gchar  *host,
	guint         port,
	const gchar  *target,
	gboolean      add,
	gboolean     *changed,
	GError      **error
){
	g_autoptr(JsonParser) parser = json_parser_new();
	g_autoptr(JsonNode) root = NULL;
	g_autoptr(JsonGenerator) generator = NULL;
	g_autofree gchar *host_port = NULL;
	g_autofree gchar *port_key = NULL;
	JsonObject *object;
	JsonObject *tcp;
	JsonObject *web;
	JsonObject *entry;
	JsonObject *handlers;
	JsonObject *funnel;
	JsonObject *listener;
	const gchar *proxy;

	g_return_val_if_fail(host != NULL && *host != '\0', NULL);
	g_return_val_if_fail(target != NULL, NULL);
	g_return_val_if_fail(changed != NULL, NULL);

	*changed = FALSE;
	root = parse_config(parser, config, error);

	if (root == NULL)
		return NULL;

	object = json_node_get_object(root);
	host_port = g_strdup_printf("%s:%u", host, port);
	port_key = g_strdup_printf("%u", port);
	tcp = member_object(object, "TCP", FALSE);
	web = member_object(object, "Web", FALSE);
	funnel = member_object(object, "AllowFunnel", FALSE);
	entry = (web != NULL) ? member_object(web, host_port, FALSE) : NULL;
	handlers = (entry != NULL) ? member_object(entry, "Handlers", FALSE)
	                           : NULL;
	proxy = handler_proxy(handlers, "/");
	listener = (tcp != NULL) ? member_object(tcp, port_key, FALSE) : NULL;

	if (add) {
		g_autoptr(GList) paths = NULL;

		if (object_funnels(object, host_port)) {
			g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_PERMISSION_DENIED,
			            "Funnel is on for %s, which would put the "
			            "dashboard on the public internet; turn it off "
			            "(`tailscale funnel --https=%u off`) or choose "
			            "another broker.serve_port", host_port, port);
			return NULL;
		}

		/*
		 * The port is somebody's already: a raw TCP forward, plain http,
		 * or a handler that proxies somewhere else.  Taken over, theirs
		 * would stop working in silence.
		 */
		if (listener != NULL &&
		    (json_object_has_member(listener, "TCPForward") ||
		     !member_true(listener, "HTTPS"))) {
			g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_ALREADY_EXISTS,
			            "port %u is already served by tailscaled as "
			            "something other than https; choose another "
			            "broker.serve_port (`tailscale serve status` "
			            "shows it)", port);
			return NULL;
		}

		if (handlers != NULL)
			paths = json_object_get_members(handlers);

		if ((proxy != NULL && g_strcmp0(proxy, target) != 0) ||
		    (paths != NULL && (proxy == NULL || paths->next != NULL))) {
			g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_ALREADY_EXISTS,
			            "%s already serves something else; choose "
			            "another broker.serve_port (`tailscale serve "
			            "status` shows it)", host_port);
			return NULL;
		}

		if (listener != NULL && g_strcmp0(proxy, target) == 0)
			return json_to_string(root, FALSE);

		listener = member_object(member_object(object, "TCP", TRUE),
		                         port_key, TRUE);
		json_object_set_boolean_member(listener, "HTTPS", TRUE);
		entry = member_object(member_object(object, "Web", TRUE),
		                      host_port, TRUE);
		handlers = member_object(entry, "Handlers", TRUE);
		json_object_set_object_member(handlers, "/", json_object_new());
		json_object_set_string_member(
			json_object_get_object_member(handlers, "/"), "Proxy", target);
		*changed = TRUE;
	} else {
		/* Only ours: a root handler proxying to exactly @target. */
		if (g_strcmp0(proxy, target) != 0)
			return json_to_string(root, FALSE);

		json_object_remove_member(handlers, "/");

		if (json_object_get_size(handlers) == 0) {
			json_object_remove_member(web, host_port);

			if (funnel != NULL &&
			    json_object_has_member(funnel, host_port))
				json_object_remove_member(funnel, host_port);

			if (funnel != NULL && json_object_get_size(funnel) == 0)
				json_object_remove_member(object, "AllowFunnel");

			if (!port_has_other_web(web, host_port, port) &&
			    listener != NULL && !json_object_has_member(listener,
			                                                "TCPForward"))
				json_object_remove_member(tcp, port_key);

			if (tcp != NULL && json_object_get_size(tcp) == 0)
				json_object_remove_member(object, "TCP");

			if (json_object_get_size(web) == 0)
				json_object_remove_member(object, "Web");
		}

		*changed = TRUE;
	}

	generator = json_generator_new();
	json_generator_set_root(generator, root);

	return json_generator_to_data(generator, NULL);
}

gchar *
clawt_tailscale_cert_name_from_status(
	const gchar  *body,
	gssize        length,
	GError      **error
){
	g_autoptr(JsonParser) parser = json_parser_new();
	g_autofree gchar *name = NULL;
	JsonNode *root;
	JsonNode *domains;
	guint i;

	name = clawt_tailscale_dns_name_from_status(body, length, error);

	if (name == NULL)
		return NULL;

	if (!json_parser_load_from_data(parser, body, length, error))
		return NULL;

	root = json_parser_get_root(parser);
	domains = json_object_get_member(json_node_get_object(root),
	                                 "CertDomains");

	if (domains != NULL && JSON_NODE_HOLDS_ARRAY(domains)) {
		JsonArray *array = json_node_get_array(domains);

		for (i = 0; i < json_array_get_length(array); i++) {
			const gchar *domain = json_array_get_string_element(array, i);

			if (domain != NULL && g_ascii_strcasecmp(domain, name) == 0)
				return g_steal_pointer(&name);
		}
	}

	g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_NOT_SUPPORTED,
	            "tailscaled cannot get a certificate for %s: enable HTTPS "
	            "certificates for the tailnet in the Tailscale admin "
	            "console (DNS page), then try again", name);

	return NULL;
}

/* ── Talking to tailscaled ────────────────────────────────────────── */

typedef enum {
	OP_ENSURE,
	OP_REMOVE,
	OP_CHECK
} ServeOp;

typedef struct {
	ServeOp       op;
	GMainContext *context;
	SoupSession  *session;
	guint         port;
	gchar        *target;
	gchar        *host;
	gchar        *host_port;
	gchar        *etag;
	gchar        *config;
	gchar        *url;
	guint         attempts;
	gboolean      changed;
	gboolean      funnel;

	/* set when ENSURE found Funnel on a handler of ours and took it down */
	GError       *refusal;

	/*
	 * set when ENSURE cannot be done whatever the configuration says: no
	 * certificate, or a status that could not be read.  Kept while the
	 * configuration is still read, for a handler of ours on a funnelled
	 * port has to come down whether or not a new one could go up.
	 */
	GError       *blocked;
} ServeJob;

static void
serve_job_free(
	ServeJob *job
){
	g_clear_pointer(&job->context, g_main_context_unref);
	g_clear_object(&job->session);
	g_free(job->target);
	g_free(job->host);
	g_free(job->host_port);
	g_free(job->etag);
	g_free(job->config);
	g_free(job->url);
	g_clear_error(&job->refusal);
	g_clear_error(&job->blocked);
	g_free(job);
}

static void read_config(GTask *task);
static void post_config(GTask *task, const gchar *body);

/* Sends one LocalAPI request on the job's context and session. */
static void
send(
	GTask               *task,
	const gchar         *method,
	const gchar         *path,
	const gchar         *body,
	GAsyncReadyCallback  callback
){
	ServeJob *job = g_task_get_task_data(task);
	g_autofree gchar *url = g_strconcat(LOCALAPI_HOST, path, NULL);
	SoupMessage *message;

	message = clawt_http_message_new(method, url, CLAWT_HTTP_NO_CREDENTIALS);

	if (body != NULL) {
		g_autoptr(GBytes) bytes = g_bytes_new(body, strlen(body));

		soup_message_set_request_body_from_bytes(message, "application/json",
		                                         bytes);
	}

	if (body != NULL && job->etag != NULL)
		soup_message_headers_replace(
			soup_message_get_request_headers(message), "If-Match",
			job->etag);

	g_object_set_data_full(G_OBJECT(task), "clawt-message", message,
	                       g_object_unref);

	if (job->context != NULL)
		g_main_context_push_thread_default(job->context);

	soup_session_send_and_read_async(job->session, message,
	                                 G_PRIORITY_DEFAULT,
	                                 g_task_get_cancellable(task),
	                                 callback, task);

	if (job->context != NULL)
		g_main_context_pop_thread_default(job->context);
}

/*
 * A handler of ours on a funnelled port that could not be taken down is
 * worse than the refusal alone, and has to say so: it is still public.
 * TRUE when that is what happened, with the task finished.
 */
static gboolean
takedown_failed(
	GTask       *task,
	const gchar *why
){
	ServeJob *job = g_task_get_task_data(task);

	if (job->refusal == NULL)
		return FALSE;

	g_task_return_new_error(
		task, CLAWT_ERROR, CLAWT_ERROR_PERMISSION_DENIED,
		"%s -- and the dashboard is STILL served there, because tailscaled "
		"would not take it down (%s): it is still public until you turn "
		"Funnel off", job->refusal->message, why);
	g_object_unref(task);

	return TRUE;
}

/* The reply's body, or the task finished with why there is none. */
static GBytes *
receive(
	GTask        *task,
	GAsyncResult *result,
	guint        *status
){
	SoupMessage *message = g_object_get_data(G_OBJECT(task),
	                                         "clawt-message");
	ServeJob *job = g_task_get_task_data(task);
	g_autoptr(GError) error = NULL;
	GBytes *body;

	body = clawt_http_send_and_read_finish(job->session, result, &error);

	if (body == NULL && takedown_failed(task, error->message))
		return NULL;

	if (body == NULL) {
		g_task_return_new_error(task, CLAWT_ERROR, CLAWT_ERROR_NOT_CONNECTED,
		                        "tailscaled did not answer at %s: %s",
		                        clawt_tailscale_get_socket_path(),
		                        error->message);
		g_object_unref(task);
		return NULL;
	}

	*status = soup_message_get_status(message);

	return body;
}

/* tailscaled's own words, for an error that says what it refused. */
static gchar *
body_text(
	GBytes *body
){
	g_autofree gchar *said = NULL;
	gsize length = 0;
	const gchar *data = g_bytes_get_data(body, &length);

	/* an empty body has no data at all, not an empty string */
	if (data == NULL)
		return g_strdup("no reason given");

	said = clawt_utf8_from_bytes(data, length);

	return g_strstrip(clawt_utf8_cap(said, 300));
}

static void
fail_status(
	GTask       *task,
	guint        status,
	GBytes      *body,
	const gchar *what
){
	g_autofree gchar *text = body_text(body);

	if (takedown_failed(task, text))
		return;

	if (status == SOUP_STATUS_FORBIDDEN) {
		g_task_return_new_error(
			task, CLAWT_ERROR, CLAWT_ERROR_PERMISSION_DENIED,
			"tailscaled refused to let the daemon's user %s (%s); make it "
			"the operator once with `sudo tailscale set --operator=%s`",
			what, text, g_get_user_name());
	} else {
		g_task_return_new_error(task, CLAWT_ERROR, CLAWT_ERROR_FAILED,
		                        "tailscaled answered %u to %s: %s", status,
		                        what, text);
	}

	g_object_unref(task);
}

static void
finish_ok(
	GTask *task
){
	ServeJob *job = g_task_get_task_data(task);

	if (job->refusal != NULL)
		g_task_return_error(task, g_steal_pointer(&job->refusal));
	else
		g_task_return_boolean(task, TRUE);

	g_object_unref(task);
}

static void
on_posted(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	GTask *task = user_data;
	ServeJob *job = g_task_get_task_data(task);
	g_autoptr(GBytes) body = NULL;
	guint status = 0;

	body = receive(task, result, &status);

	if (body == NULL)
		return;

	/*
	 * Somebody changed it between our read and our write.  Read again
	 * and redo the edit against theirs, once; a second collision is a
	 * person editing it right now, and they win.
	 */
	if (status == SOUP_STATUS_PRECONDITION_FAILED && job->attempts < 2) {
		read_config(task);
		return;
	}

	if (!SOUP_STATUS_IS_SUCCESSFUL(status)) {
		fail_status(task, status, body, "change its serve configuration");
		return;
	}

	job->changed = TRUE;
	finish_ok(task);
}

static void
post_config(
	GTask       *task,
	const gchar *body
){
	send(task, "POST", "/localapi/v0/serve-config", body, on_posted);
}

static void
on_config_read(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	GTask *task = user_data;
	ServeJob *job = g_task_get_task_data(task);
	SoupMessage *message = g_object_get_data(G_OBJECT(task),
	                                         "clawt-message");
	g_autoptr(GBytes) body = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *edited = NULL;
	gsize length = 0;
	const gchar *data;
	gboolean changed = FALSE;
	guint status = 0;

	body = receive(task, result, &status);

	if (body == NULL)
		return;

	if (!SOUP_STATUS_IS_SUCCESSFUL(status)) {
		fail_status(task, status, body, "read its serve configuration");
		return;
	}

	g_free(job->etag);
	job->etag = g_strdup(soup_message_headers_get_one(
		soup_message_get_response_headers(message), "Etag"));
	data = g_bytes_get_data(body, &length);
	g_free(job->config);
	job->config = g_strndup(data, length);

	if (job->blocked != NULL && job->host == NULL) {
		job->host = find_host(job->config, job->port, job->target);

		if (job->host != NULL)
			job->host_port = g_strdup_printf("%s:%u", job->host, job->port);
	}

	job->funnel = job->host_port != NULL &&
	              clawt_tailscale_serve_config_funnels(job->config,
	                                                   job->host_port);

	/* unreadable is an error, never an answer */
	{
		g_autoptr(JsonParser) parser = json_parser_new();
		g_autoptr(JsonNode) root = parse_config(parser, job->config, &error);

		if (root == NULL) {
			g_task_return_new_error(
				task, CLAWT_ERROR, CLAWT_ERROR_PROTOCOL,
				"tailscaled's serve configuration could not be read, so "
				"whether Funnel is on is unknown: %s", error->message);
			g_object_unref(task);
			return;
		}
	}

	if (job->op == OP_CHECK) {
		finish_ok(task);
		return;
	}

	/* Nothing can go up, and nothing of ours is on the internet. */
	if (job->blocked != NULL && !job->funnel) {
		g_task_return_error(task, g_steal_pointer(&job->blocked));
		g_object_unref(task);
		return;
	}

	edited = clawt_tailscale_serve_config_edit(
		job->config, job->host, job->port, job->target,
		job->op == OP_ENSURE, &changed, &error);

	/*
	 * Funnel on the port: refused -- and when the handler there is ours,
	 * taken down before the refusal is reported, so the dashboard is not
	 * on the internet while somebody reads why.
	 */
	if (edited == NULL && job->op == OP_ENSURE && job->funnel) {
		g_autoptr(GError) unused = NULL;
		gboolean ours = FALSE;

		job->refusal = g_steal_pointer(&error);
		edited = clawt_tailscale_serve_config_edit(
			job->config, job->host, job->port, job->target, FALSE, &ours,
			&unused);

		if (edited != NULL && ours) {
			post_config(task, edited);
			return;
		}

		finish_ok(task);
		return;
	}

	if (edited == NULL) {
		g_task_return_error(task, g_steal_pointer(&error));
		g_object_unref(task);
		return;
	}

	if (!changed) {
		finish_ok(task);
		return;
	}

	post_config(task, edited);
}

static void
read_config(
	GTask *task
){
	ServeJob *job = g_task_get_task_data(task);

	job->attempts++;

	/* a second read judges afresh */
	g_clear_error(&job->refusal);
	send(task, "GET", "/localapi/v0/serve-config", NULL, on_config_read);
}

/*
 * Whether @host is a name this machine answers to: its MagicDNS name, or
 * another it can get a certificate for.
 */
static gboolean
status_names(
	const gchar  *body,
	gssize        length,
	const gchar  *host,
	GError      **error
){
	g_autoptr(JsonParser) parser = json_parser_new();
	g_autofree gchar *name = clawt_tailscale_dns_name_from_status(
		body, length, error);
	JsonNode *domains;
	guint i;

	if (name == NULL)
		return FALSE;

	if (g_ascii_strcasecmp(name, host) == 0)
		return TRUE;

	if (!json_parser_load_from_data(parser, body, length, error))
		return FALSE;

	domains = json_object_get_member(
		json_node_get_object(json_parser_get_root(parser)), "CertDomains");

	if (domains != NULL && JSON_NODE_HOLDS_ARRAY(domains)) {
		JsonArray *array = json_node_get_array(domains);

		for (i = 0; i < json_array_get_length(array); i++) {
			const gchar *domain = json_array_get_string_element(array, i);

			if (domain != NULL && g_ascii_strcasecmp(domain, host) == 0)
				return TRUE;
		}
	}

	g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_NOT_SUPPORTED,
	            "%s is not this machine (%s), and whether Funnel is on there "
	            "cannot be checked from here; name this machine, or a "
	            "domain of your own", host, name);

	return FALSE;
}

static void
on_status(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	GTask *task = user_data;
	ServeJob *job = g_task_get_task_data(task);
	g_autoptr(GBytes) body = NULL;
	g_autoptr(GError) error = NULL;
	gsize length = 0;
	const gchar *data;
	guint status = 0;

	body = receive(task, result, &status);

	if (body == NULL)
		return;

	if (!SOUP_STATUS_IS_SUCCESSFUL(status)) {
		if (job->op != OP_ENSURE) {
			fail_status(task, status, body, "read its status");
			return;
		}

		{
			g_autofree gchar *text = body_text(body);

			job->blocked = g_error_new(
				CLAWT_ERROR, CLAWT_ERROR_FAILED,
				"tailscaled answered %u to read its status: %s", status,
				text);
		}

		read_config(task);
		return;
	}

	data = g_bytes_get_data(body, &length);

	if (data == NULL)
		data = "";

	/*
	 * A check is of this machine's own configuration, so a name that is
	 * another machine's has no answer here -- and "not funnelled" read
	 * out of the wrong machine's configuration is not one.
	 */
	if (job->op == OP_CHECK) {
		gchar *colon = strrchr(job->host_port, ':');
		g_autofree gchar *host = g_strndup(
			job->host_port, (gsize)(colon - job->host_port));

		if (!status_names(data, (gssize)length, host, &error)) {
			g_task_return_error(task, g_steal_pointer(&error));
			g_object_unref(task);
			return;
		}

		read_config(task);
		return;
	}

	/*
	 * Enabling needs a certificate for the name; taking ours back needs
	 * only the name, and must work on a tailnet whose HTTPS was switched
	 * off since.
	 */
	if (job->op == OP_ENSURE)
		job->host = clawt_tailscale_cert_name_from_status(
			data, (gssize)length, &job->blocked);

	if (job->host == NULL)
		job->host = clawt_tailscale_dns_name_from_status(
			data, (gssize)length,
			job->op == OP_ENSURE ? NULL : &error);

	if (job->host == NULL && job->op != OP_ENSURE) {
		g_task_return_error(task, g_steal_pointer(&error));
		g_object_unref(task);
		return;
	}

	if (job->host != NULL) {
		job->host_port = g_strdup_printf("%s:%u", job->host, job->port);
		job->url = clawt_tailscale_serve_url(job->host, job->port);
	}

	read_config(task);
}

static GTask *
job_start(
	GMainContext        *context,
	ServeOp              op,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
){
	g_autoptr(GSocketAddress) address = NULL;
	ServeJob *job;
	GTask *task;

	/* pushed before the task and the session: both bind to it */
	if (context != NULL)
		g_main_context_push_thread_default(context);

	task = g_task_new(NULL, cancellable, callback, user_data);
	g_task_set_source_tag(task, job_start);
	job = g_new0(ServeJob, 1);
	job->op = op;
	job->context = (context != NULL) ? g_main_context_ref(context) : NULL;
	g_task_set_task_data(task, job, (GDestroyNotify)serve_job_free);

	if (g_file_test(clawt_tailscale_get_socket_path(), G_FILE_TEST_EXISTS)) {
		address = g_unix_socket_address_new(
			clawt_tailscale_get_socket_path());
		job->session = clawt_http_session_new_with_options(
			"remote-connectable", address,
			"timeout", LOCALAPI_TIMEOUT_SECONDS, NULL);
	}

	if (context != NULL)
		g_main_context_pop_thread_default(context);

	return task;
}

/* Ends a task whose tailscaled is not there; TRUE when it did. */
static gboolean
job_missing(
	GTask *task
){
	ServeJob *job = g_task_get_task_data(task);

	if (job->session != NULL)
		return FALSE;

	g_task_return_new_error(task, CLAWT_ERROR, CLAWT_ERROR_NOT_FOUND,
	                        "tailscaled is not running here (%s is "
	                        "missing); install Tailscale and run `tailscale "
	                        "up`, or set daemon.tailscale_socket",
	                        clawt_tailscale_get_socket_path());
	g_object_unref(task);

	return TRUE;
}

void
clawt_tailscale_serve_async(
	GMainContext        *context,
	guint                port,
	const gchar         *target,
	gboolean             enable,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
){
	GTask *task;
	ServeJob *job;

	g_return_if_fail(target != NULL);
	g_return_if_fail(port > 0 && port < 65536);

	task = job_start(context, enable ? OP_ENSURE : OP_REMOVE, cancellable,
	                 callback, user_data);
	job = g_task_get_task_data(task);
	job->port = port;
	job->target = g_strdup(target);

	if (job_missing(task))
		return;

	send(task, "GET", STATUS_PATH, NULL, on_status);
}

gboolean
clawt_tailscale_serve_finish(
	GAsyncResult  *result,
	gchar        **url,
	gboolean      *changed,
	GError       **error
){
	ServeJob *job;

	g_return_val_if_fail(g_task_is_valid(result, NULL), FALSE);

	job = g_task_get_task_data(G_TASK(result));

	if (changed != NULL)
		*changed = job->changed;

	if (url != NULL)
		*url = NULL;

	if (!g_task_propagate_boolean(G_TASK(result), error))
		return FALSE;

	if (url != NULL && job->op == OP_ENSURE)
		*url = g_strdup(job->url);

	return TRUE;
}

void
clawt_tailscale_funnel_check_async(
	GMainContext        *context,
	const gchar         *host_port,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
){
	GTask *task;
	ServeJob *job;

	g_return_if_fail(host_port != NULL);

	task = job_start(context, OP_CHECK, cancellable, callback, user_data);
	job = g_task_get_task_data(task);
	job->host_port = g_strdup(host_port);

	if (job_missing(task))
		return;

	send(task, "GET", STATUS_PATH, NULL, on_status);
}

gboolean
clawt_tailscale_funnel_check_finish(
	GAsyncResult  *result,
	gboolean      *funnel,
	GError       **error
){
	ServeJob *job;

	g_return_val_if_fail(g_task_is_valid(result, NULL), FALSE);

	job = g_task_get_task_data(G_TASK(result));

	if (!g_task_propagate_boolean(G_TASK(result), error))
		return FALSE;

	if (funnel != NULL)
		*funnel = job->funnel;

	return TRUE;
}
