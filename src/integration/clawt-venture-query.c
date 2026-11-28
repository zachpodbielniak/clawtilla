/*
 * clawt-venture-query.c - Count VENTURE records, as one agent
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * A count is one request: `GET /api/v1/TYPE?limit=1&FILTER...`, and the
 * answer's `total`, so a count of fifty thousand tickets moves one
 * record over the wire.  The change queue (`/api/v1/confirmations`) has
 * no total and is bounded by VENTURE itself (ai.confirmation_limit, 200
 * by default), so it is read whole and counted here.
 */

#include "clawtilla.h"
#include "clawt-http.h"
#include "integration/clawt-venture-query.h"

#include <libsoup/soup.h>
#include <string.h>

#define USER_AGENT "clawtilla-condition/" CLAWT_VERSION_STRING

/* How much of an answer is read, in bytes.  limit=1 is small. */
#define QUERY_BODY_CAP (1024 * 1024)

/* ── Shapes ──────────────────────────────────────────────────────── */

gboolean
clawt_venture_query_type_is_valid(
	const gchar *type
){
	const gchar *c;

	if (type == NULL || !g_ascii_islower(type[0]) || strlen(type) > 64)
		return FALSE;

	for (c = type; *c != '\0'; c++) {
		if (!g_ascii_islower(*c) && !g_ascii_isdigit(*c) && *c != '_')
			return FALSE;
	}

	return TRUE;
}

gboolean
clawt_venture_query_filter_key_is_valid(
	const gchar *key
){
	static const gchar *const reserved[] = {
		"limit", "offset", "order", "stage", "q", "search", "fields",
		"format", NULL
	};
	g_auto(GStrv) parts = NULL;
	guint i;

	if (key == NULL || *key == '\0')
		return FALSE;

	for (i = 0; reserved[i] != NULL; i++) {
		if (g_strcmp0(key, reserved[i]) == 0)
			return FALSE;
	}

	/* field, or field__op: at most one `__`, each side a plain name */
	parts = g_strsplit(key, "__", 3);

	if (g_strv_length(parts) > 2)
		return FALSE;

	for (i = 0; parts[i] != NULL; i++) {
		if (!clawt_venture_query_type_is_valid(parts[i]))
			return FALSE;
	}

	return TRUE;
}

/* ── The request ─────────────────────────────────────────────────── */

/* One `&key=value`, both percent-encoded. */
static void
append_param(
	GString     *url,
	const gchar *key,
	const gchar *value
){
	g_autofree gchar *k = g_uri_escape_string(key, NULL, FALSE);
	g_autofree gchar *v = g_uri_escape_string(value != NULL ? value : "",
	                                          NULL, FALSE);

	g_string_append_printf(url, "&%s=%s", k, v);
}

/* A filter value as VENTURE's query string spells it. */
static gchar *
filter_value(
	JsonNode *node
){
	if (node == NULL || !JSON_NODE_HOLDS_VALUE(node))
		return NULL;

	switch (json_node_get_value_type(node)) {
	case G_TYPE_STRING:
		return g_strdup(json_node_get_string(node));

	case G_TYPE_INT64:
		return g_strdup_printf("%" G_GINT64_FORMAT, json_node_get_int(node));

	case G_TYPE_BOOLEAN:
		return g_strdup(json_node_get_boolean(node) ? "true" : "false");

	case G_TYPE_DOUBLE: {
		gchar buffer[G_ASCII_DTOSTR_BUF_SIZE];

		return g_strdup(g_ascii_dtostr(buffer, sizeof(buffer),
		                               json_node_get_double(node)));
	}

	default:
		return NULL;
	}
}

gchar *
clawt_venture_query_url(
	const gchar *base,
	const gchar *type,
	JsonObject  *filter,
	const gchar *q,
	const gchar *created_before
){
	g_autoptr(GString) url = g_string_new(base != NULL ? base : "");
	g_autoptr(GList) keys = NULL;
	GList *link;

	while (url->len > 0 && url->str[url->len - 1] == '/')
		g_string_truncate(url, url->len - 1);

	if (g_strcmp0(type, CLAWT_VENTURE_QUERY_CONFIRMATIONS) == 0) {
		g_string_append(url, "/api/v1/confirmations");
		return g_string_free(g_steal_pointer(&url), FALSE);
	}

	g_string_append_printf(url, "/api/v1/%s?limit=1", type);

	/* sorted, so the same leaf is always the same URL */
	if (filter != NULL)
		keys = g_list_sort(json_object_get_members(filter),
		                   (GCompareFunc)g_strcmp0);

	for (link = keys; link != NULL; link = link->next) {
		g_autofree gchar *value = filter_value(
			json_object_get_member(filter, link->data));

		if (value != NULL)
			append_param(url, link->data, value);
	}

	if (created_before != NULL)
		append_param(url, "created_at__lt", created_before);

	if (q != NULL && *q != '\0')
		append_param(url, "q", q);

	return g_string_free(g_steal_pointer(&url), FALSE);
}

/* ── The answer ──────────────────────────────────────────────────── */

gboolean
clawt_venture_query_parse(
	const gchar  *type,
	const gchar  *body,
	gint64        older_than_seconds,
	gint64        now_unix,
	gint64       *out_count,
	GError      **error
){
	g_autoptr(JsonParser) parser = NULL;
	JsonNode *root;
	JsonObject *object;
	JsonNode *total;

	*out_count = 0;

	if (g_strcmp0(type, CLAWT_VENTURE_QUERY_CONFIRMATIONS) == 0) {
		g_autoptr(GPtrArray) cards = NULL;
		gint64 count = 0;
		guint i;

		g_autoptr(GTimeZone) utc = g_time_zone_new_utc();

		if (body == NULL) {
			g_set_error_literal(error, CLAWT_ERROR, CLAWT_ERROR_FAILED,
			                    "VENTURE sent no answer");
			return FALSE;
		}

		cards = clawt_venture_confirmations_parse(body, -1, error);

		if (cards == NULL)
			return FALSE;

		for (i = 0; i < cards->len; i++) {
			ClawtVentureConfirmation *card = g_ptr_array_index(cards, i);
			g_autoptr(GDateTime) made = NULL;

			if (g_strcmp0(card->state, "pending") != 0)
				continue;

			if (older_than_seconds > 0) {
				made = (card->created_at != NULL)
				       ? g_date_time_new_from_iso8601(card->created_at,
				                                               utc)
				       : NULL;

				/* unreadable is not old: it must not wake anybody */
				if (made == NULL ||
				    now_unix - g_date_time_to_unix(made) <
				        older_than_seconds)
					continue;
			}

			count++;
		}

		*out_count = count;
		return TRUE;
	}

	parser = json_parser_new();

	if (body == NULL || !json_parser_load_from_data(parser, body, -1, NULL) ||
	    (root = json_parser_get_root(parser)) == NULL ||
	    !JSON_NODE_HOLDS_OBJECT(root)) {
		g_set_error_literal(error, CLAWT_ERROR, CLAWT_ERROR_FAILED,
		                    "VENTURE's answer was not a JSON object");
		return FALSE;
	}

	object = json_node_get_object(root);
	total = json_object_has_member(object, "total")
	        ? json_object_get_member(object, "total") : NULL;

	if (total == NULL || !JSON_NODE_HOLDS_VALUE(total) ||
	    json_node_get_value_type(total) != G_TYPE_INT64 ||
	    json_node_get_int(total) < 0) {
		g_set_error_literal(error, CLAWT_ERROR, CLAWT_ERROR_FAILED,
		                    "VENTURE's answer had no total; it is older "
		                    "than the list API this leaf reads");
		return FALSE;
	}

	*out_count = json_node_get_int(total);
	return TRUE;
}

/* VENTURE's own words for a refusal, when it sent any. */
static gchar *
refusal_message(
	const gchar *body
){
	g_autoptr(JsonParser) parser = json_parser_new();
	JsonNode *root;
	JsonObject *object;

	if (body == NULL || !json_parser_load_from_data(parser, body, -1, NULL))
		return NULL;

	root = json_parser_get_root(parser);

	if (root == NULL || !JSON_NODE_HOLDS_OBJECT(root))
		return NULL;

	object = json_node_get_object(root);

	if (json_object_has_member(object, "message") &&
	    JSON_NODE_HOLDS_VALUE(json_object_get_member(object, "message")))
		return g_strdup(json_object_get_string_member(object, "message"));

	if (json_object_has_member(object, "error") &&
	    JSON_NODE_HOLDS_VALUE(json_object_get_member(object, "error")))
		return g_strdup(json_object_get_string_member(object, "error"));

	return NULL;
}

gboolean
clawt_venture_query_count(
	const gchar   *base,
	const gchar   *token,
	const gchar   *type,
	JsonObject    *filter,
	const gchar   *q,
	gint64         older_than_seconds,
	gint64         now_unix,
	guint          timeout_seconds,
	GCancellable  *cancellable,
	gint64        *out_count,
	GError       **error
){
	g_autoptr(GMainContext) mine = NULL;
	g_autoptr(SoupSession) session = NULL;
	g_autoptr(SoupMessage) message = NULL;
	g_autoptr(GBytes) body = NULL;
	g_autoptr(GError) local = NULL;
	g_autofree gchar *created_before = NULL;
	g_autofree gchar *url = NULL;
	g_autofree gchar *bearer = NULL;
	g_autofree gchar *text = NULL;
	const gchar *data;
	gsize size = 0;
	guint status;

	*out_count = 0;

	if (token == NULL || *token == '\0') {
		g_set_error_literal(error, CLAWT_ERROR, CLAWT_ERROR_PERMISSION_DENIED,
		                    "there is no VENTURE token to read with");
		return FALSE;
	}

	/* a record's age is the server's to filter; a card's is ours */
	if (older_than_seconds > 0 &&
	    g_strcmp0(type, CLAWT_VENTURE_QUERY_CONFIRMATIONS) != 0) {
		g_autoptr(GDateTime) cut = g_date_time_new_from_unix_utc(
			now_unix - older_than_seconds);

		created_before = (cut != NULL) ? g_date_time_format_iso8601(cut)
		                               : NULL;
	}

	url = clawt_venture_query_url(base, type, filter, q, created_before);

	/*
	 * A context of our own.  The synchronous send runs a loop on the
	 * thread-default context, and a worker given none would otherwise
	 * iterate the process default -- the daemon's loop.
	 */
	mine = g_main_context_new();
	g_main_context_push_thread_default(mine);

	session = soup_session_new_with_options(
		"timeout", timeout_seconds,
		"idle-timeout", timeout_seconds,
		"user-agent", USER_AGENT,
		NULL);
	message = clawt_http_message_new("GET", url,
	                                 CLAWT_HTTP_CARRIES_CREDENTIALS);

	if (message == NULL) {
		g_main_context_pop_thread_default(mine);
		g_set_error_literal(error, CLAWT_ERROR, CLAWT_ERROR_CONFIG_INVALID,
		                    "the VENTURE server is not a URL clawtilla can "
		                    "dial");
		return FALSE;
	}

	bearer = g_strconcat("Bearer ", token, NULL);
	soup_message_headers_replace(soup_message_get_request_headers(message),
	                             "Authorization", bearer);
	soup_message_headers_replace(soup_message_get_request_headers(message),
	                             "Accept", "application/json");
	memset(bearer, 0, strlen(bearer));

	body = clawt_http_send_and_read(session, message, cancellable, &local);
	status = soup_message_get_status(message);
	g_main_context_pop_thread_default(mine);

	if (body == NULL) {
		g_propagate_prefixed_error(error, g_steal_pointer(&local),
		                           "VENTURE did not answer: ");
		return FALSE;
	}

	data = g_bytes_get_data(body, &size);

	if (size > QUERY_BODY_CAP)
		size = QUERY_BODY_CAP;

	text = g_strndup(data != NULL ? data : "", size);

	if (status != SOUP_STATUS_OK) {
		g_autofree gchar *said = refusal_message(text);

		g_set_error(error, CLAWT_ERROR,
		            (status == SOUP_STATUS_UNAUTHORIZED ||
		             status == SOUP_STATUS_FORBIDDEN)
		                ? CLAWT_ERROR_PERMISSION_DENIED : CLAWT_ERROR_FAILED,
		            "VENTURE answered %u%s%s", status,
		            said != NULL ? ": " : "", said != NULL ? said : "");
		return FALSE;
	}

	return clawt_venture_query_parse(type, text, older_than_seconds,
	                                 now_unix, out_count, error);
}

/* ── Whose account ───────────────────────────────────────────────── */

gboolean
clawt_venture_query_account(
	ClawtConfig  *config,
	const gchar  *agent_id,
	const gchar  *connector,
	gchar       **out_base,
	gchar       **out_token,
	GError      **error
){
	ClawtAgentConfig *agent;
	g_autoptr(GPtrArray) bindings = NULL;
	g_autoptr(GPtrArray) catalog = NULL;
	g_autofree gchar *overlay_dir = NULL;
	gboolean found = FALSE;
	guint i;

	*out_base = NULL;
	*out_token = NULL;

	agent = (config != NULL && agent_id != NULL)
	        ? clawt_config_get_agent(config, agent_id) : NULL;

	if (agent == NULL) {
		g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_NOT_FOUND,
		            "there is no agent called %s",
		            agent_id != NULL ? agent_id : "(none)");
		return FALSE;
	}

	overlay_dir = clawt_config_get_path_value(config, "connectors.dir");
	catalog = clawt_connector_catalog_load(overlay_dir, NULL);
	bindings = clawt_integration_resolve_for_agent(config, agent);

	for (i = 0; bindings != NULL && i < bindings->len; i++) {
		ClawtIntegrationBinding *binding = g_ptr_array_index(bindings, i);
		const ClawtConnectorInfo *info;
		const gchar *token_file;
		g_autoptr(ClawtOauthToken) token = NULL;

		if (g_strcmp0(clawt_integration_binding_get_info(binding)->id,
		              "connector") != 0)
			continue;

		info = clawt_connector_catalog_find(
			catalog,
			clawt_integration_binding_get_string(binding, "provider"));

		if (info == NULL || g_strcmp0(info->id, "venture") != 0)
			continue;

		if (connector != NULL &&
		    g_strcmp0(clawt_integration_binding_get_name(binding),
		              connector) != 0)
			continue;

		found = TRUE;

		/*
		 * The binding's own token_file: the credential the agent's
		 * venture tools are started with.  service_token_file is the
		 * operator's and is not looked at.
		 */
		token_file = clawt_integration_binding_get_string(binding,
		                                                  "token_file");
		token = (token_file != NULL)
		        ? clawt_oauth_token_load(token_file, NULL) : NULL;

		if (token == NULL || token->access_token == NULL ||
		    *token->access_token == '\0') {
			g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_PERMISSION_DENIED,
			            "%s's venture connector '%s' has no token yet",
			            agent_id,
			            clawt_integration_binding_get_name(binding));
			return FALSE;
		}

		*out_base = clawt_connector_resolve_url(
			info, "",
			clawt_integration_binding_get_string(binding, "instance"));

		if (*out_base == NULL) {
			g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_CONFIG_INVALID,
			            "%s's venture connector '%s' names no server",
			            agent_id,
			            clawt_integration_binding_get_name(binding));
			return FALSE;
		}

		*out_token = g_strdup(token->access_token);
		return TRUE;
	}

	if (connector != NULL && !found)
		g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_NOT_FOUND,
		            "%s has no venture connector called %s", agent_id,
		            connector);
	else
		g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_NOT_FOUND,
		            "%s has no venture connector, so a venture leaf has no "
		            "account to read as", agent_id);

	return FALSE;
}
