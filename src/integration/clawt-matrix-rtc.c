/*
 * clawt-matrix-rtc.c - What a homeserver has for calls
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * The library that calls (matrix-glib) is in the agent's own process and
 * says "no call server" when there is none.  This asks the same questions
 * from here, so that somebody setting a server up is told which of the
 * answers is missing before they have an agent to try it with.
 */

#include "clawtilla.h"
#include "clawt-http.h"

#include <string.h>

#include "integration/clawt-matrix-rtc.h"

#define ANSWER_SECONDS (15)
#define ANSWER_BYTES   (64 * 1024)

/* As matrix-glib looks (matrix-rtc-transport.c), and in that order. */
static const struct {
	const gchar *path;
	const gchar *list;
	gboolean     token;
} places[] = {
	{ "/_matrix/client/v1/rtc/transports", "transports", TRUE },
	{ "/_matrix/client/unstable/org.matrix.msc4143/rtc/transports",
	  "rtc_transports", TRUE },
	{ "/.well-known/matrix/client", "org.matrix.msc4143.rtc_foci", FALSE }
};

typedef struct {
	gchar       *base;
	gchar       *token;
	guint        place;
	SoupMessage *message;
	JsonObject  *report;
	gboolean     answered;   /* the homeserver, whatever it said */
	gchar       *why;        /* what it said when it did not */
} Check;

static void ask_next(GTask *task);

static void
check_free(gpointer data)
{
	Check *check = data;

	if (check->token != NULL)
		explicit_bzero(check->token, strlen(check->token));
	g_free(check->token);
	g_free(check->base);
	g_free(check->why);
	g_clear_object(&check->message);
	g_clear_pointer(&check->report, json_object_unref);
	g_free(check);
}

static SoupSession *
session(void)
{
	static SoupSession *only = NULL;

	if (only == NULL)
		only = clawt_http_session_new_with_options("timeout", ANSWER_SECONDS,
		                                           NULL);
	return only;
}

/* Takes @problem; none is a server that can hold calls. */
static void
finish(GTask *task, gchar *problem)
{
	Check *check = g_task_get_task_data(task);

	json_object_set_boolean_member(check->report, "ok", problem == NULL);
	if (problem != NULL)
		json_object_set_string_member(check->report, "problem", problem);
	g_free(problem);
	g_task_return_pointer(task, json_object_ref(check->report),
	                      (GDestroyNotify)json_object_unref);
	g_object_unref(task);
}

static gboolean
is_this_machine(const gchar *url)
{
	g_autoptr(GUri) uri = g_uri_parse(url, G_URI_FLAGS_NONE, NULL);
	const gchar *host = uri != NULL ? g_uri_get_host(uri) : NULL;
	ClawtNetAddressClass klass;

	return host != NULL &&
	       (g_ascii_strcasecmp(host, "localhost") == 0 ||
	        (clawt_net_address_classify_string(host, &klass) &&
	         klass == CLAWT_NET_ADDRESS_LOOPBACK));
}

gchar *
clawt_matrix_rtc_service_refusal(const gchar *homeserver, const gchar *service)
{
	g_autoptr(GUri) uri = NULL;

	g_return_val_if_fail(homeserver != NULL, NULL);
	g_return_val_if_fail(service != NULL, NULL);

	/*
	 * A server that is not ours names the address.  This machine is not
	 * where its calls are held, and it is not asked to be tried either.
	 */
	if (is_this_machine(service) && !is_this_machine(homeserver))
		return g_strdup_printf("the homeserver sends calls to %s, which is "
			"each caller's own machine: it has to be an address that callers "
			"can reach", service);
	if (clawt_matrix_cleartext_problem(service) != NULL)
		return g_strdup_printf("the homeserver sends calls to %s: that has "
			"to be https, because a token goes there", service);
	uri = g_uri_parse(service, G_URI_FLAGS_NONE, NULL);
	if (uri == NULL || g_uri_get_host(uri) == NULL ||
	    *g_uri_get_host(uri) == '\0' ||
	    (g_strcmp0(g_uri_get_scheme(uri), "https") != 0 &&
	     g_strcmp0(g_uri_get_scheme(uri), "http") != 0))
		return g_strdup_printf("the homeserver sends calls to %s, which is "
			"no web address", service);
	return NULL;
}

static void
on_service(GObject *source, GAsyncResult *result, gpointer user_data)
{
	GTask *task = user_data;
	Check *check = g_task_get_task_data(task);
	g_autoptr(GError) error = NULL;
	g_autoptr(GBytes) body = clawt_http_send_and_read_bounded_finish(
		result, &error);
	const gchar *service = json_object_get_string_member(check->report,
	                                                     "service");
	guint status = soup_message_get_status(check->message);

	(void)source;
	/* A redirect is refused, which is an answer too: said as one. */
	if (body == NULL && status == SOUP_STATUS_NONE) {
		finish(task, g_strdup_printf("the homeserver sends calls to %s, "
			"which does not answer: %s", service, error->message));
		return;
	}
	finish(task, status == SOUP_STATUS_OK ? NULL : g_strdup_printf(
		"the homeserver sends calls to %s, which answers %u to /healthz: "
		"that is not lk-jwt-service, or something in front of it is not set "
		"up for it", service, status));
}

/* The address in @entry, when it is of @type. */
static const gchar *
address_in(JsonNode *entry, const gchar *type, const gchar *member)
{
	JsonObject *transport;
	const gchar *url;

	if (entry == NULL || !JSON_NODE_HOLDS_OBJECT(entry))
		return NULL;
	transport = json_node_get_object(entry);
	if (g_strcmp0(clawt_ipc_payload_string(transport, "type"), type) != 0)
		return NULL;
	url = clawt_ipc_payload_string(transport, member);
	return url != NULL && *url != '\0' ? url : NULL;
}

/*
 * The service in @list that calls are asked for at, or %NULL.
 *
 * An `m.livekit` entry (MSC4195, where the homeserver hands out the tokens)
 * is for clients that join as MSC4354 says.  An agent joins as Element and
 * lattice do today, and cannot use one: @only_new is LiveKit's address when
 * that is all there is.
 */
static const gchar *
service_in(JsonNode *list, const gchar **only_new)
{
	JsonArray *array;
	guint i;

	*only_new = NULL;
	/* One that is not in a list has been seen, and is taken. */
	if (list != NULL && JSON_NODE_HOLDS_OBJECT(list))
		return address_in(list, "livekit", "livekit_service_url");
	if (list == NULL || !JSON_NODE_HOLDS_ARRAY(list))
		return NULL;
	array = json_node_get_array(list);
	for (i = 0; i < json_array_get_length(array); i++) {
		JsonNode *entry = json_array_get_element(array, i);
		const gchar *url = address_in(entry, "livekit",
		                              "livekit_service_url");

		if (url != NULL)
			return url;
		if (*only_new == NULL)
			*only_new = address_in(entry, "m.livekit", "url");
	}
	return NULL;
}

/* Whether the service named there is up, and is one a call can reach. */
static void
ask_service(GTask *task, const gchar *named)
{
	Check *check = g_task_get_task_data(task);
	g_autofree gchar *service = g_strndup(named, strlen(named) -
		(g_str_has_suffix(named, "/") ? 1 : 0));
	g_autofree gchar *url = g_strconcat(service, "/healthz", NULL);
	gchar *refusal = clawt_matrix_rtc_service_refusal(check->base, service);

	json_object_set_string_member(check->report, "service", service);
	json_object_set_string_member(check->report, "found",
	                              places[check->place].path);
	if (refusal != NULL) {
		finish(task, refusal);
		return;
	}
	g_clear_object(&check->message);
	check->message = clawt_http_message_new("GET", url,
	                                        CLAWT_HTTP_NO_CREDENTIALS);
	if (check->message == NULL) {
		finish(task, g_strdup_printf("the homeserver sends calls to %s, "
			"which is no web address", service));
		return;
	}
	/* Not after a redirect: it is asked about this address. */
	soup_message_add_flags(check->message, SOUP_MESSAGE_NO_REDIRECT);
	clawt_http_send_and_read_bounded_async(session(), check->message,
		ANSWER_BYTES, G_PRIORITY_DEFAULT, g_task_get_cancellable(task), on_service, task);
}

static void
on_place(GObject *source, GAsyncResult *result, gpointer user_data)
{
	GTask *task = user_data;
	Check *check = g_task_get_task_data(task);
	g_autoptr(GError) error = NULL;
	g_autoptr(GBytes) body = clawt_http_send_and_read_bounded_finish(
		result, &error);
	g_autoptr(JsonObject) answer = NULL;
	const gchar *service = NULL;
	const gchar *only_new = NULL;

	(void)source;

	if (g_error_matches(error, G_IO_ERROR, G_IO_ERROR_CANCELLED)) {
		g_task_return_error(task, g_steal_pointer(&error));
		g_object_unref(task);
		return;
	}
	if (body == NULL) {
		g_free(check->why);
		check->why = g_strdup(error->message);
	} else {
		check->answered = TRUE;
		if (soup_message_get_status(check->message) == SOUP_STATUS_OK)
			answer = clawt_call_media_parse_json(body);
	}
	if (answer != NULL)
		service = service_in(json_object_get_member(answer,
			places[check->place].list), &only_new);
	if (service != NULL) {
		ask_service(task, service);
		return;
	}
	/* The client stops at the first place that names anything, so this does. */
	if (only_new != NULL) {
		json_object_set_string_member(check->report, "found",
		                              places[check->place].path);
		finish(task, g_strdup_printf("the homeserver names only an "
			"m.livekit call server (%s), which agents, lattice and older "
			"versions of Element cannot use: %s has to list one of type "
			"livekit as well, with the address of lk-jwt-service as its "
			"livekit_service_url", only_new, places[check->place].path));
		return;
	}
	check->place++;
	ask_next(task);
}

static void
ask_next(GTask *task)
{
	Check *check = g_task_get_task_data(task);
	g_autofree gchar *url = NULL;

	while (check->place < G_N_ELEMENTS(places) &&
	       places[check->place].token && check->token == NULL)
		check->place++;
	if (check->place == G_N_ELEMENTS(places)) {
		finish(task, check->answered
			? g_strdup_printf("the homeserver names no call server: "
				"%s/.well-known/matrix/client has to have "
				"org.matrix.msc4143.rtc_foci with the address of "
				"lk-jwt-service in it", check->base)
			: g_strdup_printf("the homeserver does not answer: %s",
				check->why != NULL ? check->why : "no reason given"));
		return;
	}
	url = g_strconcat(check->base, places[check->place].path, NULL);
	g_clear_object(&check->message);
	check->message = clawt_http_message_new("GET", url,
		places[check->place].token ? CLAWT_HTTP_CARRIES_CREDENTIALS
		                           : CLAWT_HTTP_NO_CREDENTIALS);
	if (places[check->place].token) {
		g_autofree gchar *bearer = g_strconcat("Bearer ", check->token, NULL);

		soup_message_headers_replace(
			soup_message_get_request_headers(check->message),
			"Authorization", bearer);
		explicit_bzero(bearer, strlen(bearer));
	}
	clawt_http_send_and_read_bounded_async(session(), check->message,
		ANSWER_BYTES, G_PRIORITY_DEFAULT, g_task_get_cancellable(task), on_place, task);
}

void
clawt_matrix_rtc_check_async(const gchar *homeserver,
                             const gchar *access_token,
                             GCancellable *cancellable,
                             GAsyncReadyCallback callback, gpointer user_data)
{
	GTask *task = g_task_new(NULL, cancellable, callback, user_data);
	const gchar *problem = clawt_matrix_cleartext_problem(homeserver);
	Check *check = g_new0(Check, 1);

	g_task_set_source_tag(task, clawt_matrix_rtc_check_async);
	g_task_set_task_data(task, check, check_free);
	check->base = problem == NULL ? clawt_matrix_base_url(homeserver) : NULL;
	check->report = json_object_new();
	if (check->base == NULL) {
		if (problem != NULL)
			g_task_return_new_error_literal(task, CLAWT_ERROR,
				CLAWT_ERROR_INVALID_ARGUMENT, problem);
		else
			g_task_return_new_error(task, CLAWT_ERROR,
				CLAWT_ERROR_INVALID_ARGUMENT,
				"'%s' is not a homeserver address",
				homeserver != NULL ? homeserver : "");
		g_object_unref(task);
		return;
	}
	if (access_token != NULL && *access_token != '\0')
		check->token = g_strdup(access_token);
	ask_next(task);
}

JsonObject *
clawt_matrix_rtc_check_finish(GAsyncResult *result, GError **error)
{
	g_return_val_if_fail(g_task_is_valid(result, NULL), NULL);

	return g_task_propagate_pointer(G_TASK(result), error);
}
