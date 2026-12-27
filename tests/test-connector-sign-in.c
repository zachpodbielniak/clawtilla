/*
 * test-connector-sign-in.c - What a discovered sign-in asks for
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * A connector whose catalogue entry names a server and no endpoints signs
 * in by asking the server how (RFC 9728, 8414, 7591).  What it asks for
 * is the question here, end to end through the daemon: `connector.begin`
 * over the socket, discovery and registration against a mock server, and
 * the authorize URL in the reply.
 *
 * VENTURE #425: TubeAlfred's protected-resource metadata lists
 * `youtube.read` alone, its access tokens last an hour, and a refresh
 * token comes only with `offline_access`.  The catalogue entry names
 * both, and the sign-in used to ignore the entry and ask for the
 * server's list -- a token nothing could renew.
 *
 * Hermetic: the mock server listens on a unix socket, and the session the
 * sign-in uses is pointed at it (clawt_mcp_auth_set_session()), so the
 * `http://127.0.0.1/` URLs open no TCP connection; and the daemon is told
 * not to bind the redirect port (connector_redirect_unbound).
 */

#include "clawtilla.h"
#include "clawt-test-util.h"
#include "core/clawt-daemon-private.h"

#include <gio/gunixsocketaddress.h>
#include <glib.h>
#include <glib/gstdio.h>
#include <libsoup/soup.h>
#include <string.h>

/* The mock's own address, as every document names it. */
#define MOCK_ORIGIN "http://127.0.0.1"
#define MOCK_MCP    MOCK_ORIGIN "/mcp"

typedef struct {
	gchar        *dir;
	gchar        *config_path;
	GMainContext *context;
	ClawtDaemon  *daemon;
	SoupServer   *server;
	SoupSession  *session;
	GPtrArray    *registrations;   /* each POST /register body's scope */
	SoupServerMessage *renewal;    /* a POST /token, not yet answered */
	GPtrArray    *revocations;     /* each POST /revoke: auth, then body */
	guint         revoke_status;   /* what it answers, 0 for 200 */
	const gchar  *revoke_body;
} Fixture;

/* ── The mock authorization and resource server ──────────────────── */

static void
respond_json(
	SoupServerMessage *message,
	guint              status,
	const gchar       *json
){
	soup_server_message_set_status(message, status, NULL);
	soup_server_message_set_response(message, "application/json",
	                                 SOUP_MEMORY_COPY, json, strlen(json));
}

/*
 * TubeAlfred's shape, at a loopback origin: a protected resource naming
 * its authorization server and `youtube.read` alone, and a server that
 * registers public PKCE clients and offers `offline_access`.
 */
static void
mock_handler(
	SoupServer        *server,
	SoupServerMessage *message,
	const char        *path,
	GHashTable        *query,
	gpointer           user_data
){
	Fixture *fixture = user_data;

	(void)server;
	(void)query;

	if (g_strcmp0(path, "/.well-known/oauth-protected-resource/mcp") == 0 ||
	    g_strcmp0(path, "/.well-known/oauth-protected-resource") == 0) {
		respond_json(message, 200,
			"{\"resource\":\"" MOCK_MCP "\","
			"\"authorization_servers\":[\"" MOCK_ORIGIN "\"],"
			"\"bearer_methods_supported\":[\"header\"],"
			"\"scopes_supported\":[\"youtube.read\"]}");
		return;
	}

	/* A second MCP server at the same origin: what `url` is changed to. */
	if (g_strcmp0(path, "/.well-known/oauth-protected-resource/other") == 0) {
		respond_json(message, 200,
			"{\"resource\":\"" MOCK_ORIGIN "/other\","
			"\"authorization_servers\":[\"" MOCK_ORIGIN "\"]}");
		return;
	}

	if (g_strcmp0(path, "/.well-known/oauth-authorization-server") == 0) {
		respond_json(message, 200,
			"{\"issuer\":\"" MOCK_ORIGIN "\","
			"\"authorization_endpoint\":\"" MOCK_ORIGIN "/authorize\","
			"\"token_endpoint\":\"" MOCK_ORIGIN "/token\","
			"\"registration_endpoint\":\"" MOCK_ORIGIN "/register\","
			"\"revocation_endpoint\":\"" MOCK_ORIGIN "/revoke\","
			"\"scopes_supported\":[\"youtube.read\",\"offline_access\"],"
			"\"response_types_supported\":[\"code\"],"
			"\"grant_types_supported\":[\"authorization_code\","
			"\"refresh_token\"],"
			"\"token_endpoint_auth_methods_supported\":[\"none\"],"
			"\"code_challenge_methods_supported\":[\"S256\"]}");
		return;
	}

	if (g_strcmp0(path, "/register") == 0) {
		SoupMessageBody *body = soup_server_message_get_request_body(message);
		g_autoptr(GBytes) bytes = soup_message_body_flatten(body);
		g_autoptr(JsonParser) parser = json_parser_new();
		JsonObject *object;
		const gchar *scope = NULL;

		if (json_parser_load_from_data(parser,
		                               g_bytes_get_data(bytes, NULL),
		                               (gssize)g_bytes_get_size(bytes),
		                               NULL) &&
		    JSON_NODE_HOLDS_OBJECT(json_parser_get_root(parser))) {
			object = json_node_get_object(json_parser_get_root(parser));

			if (json_object_has_member(object, "scope"))
				scope = json_object_get_string_member(object, "scope");
		}

		/* "" stands for a registration that named no scope at all */
		g_ptr_array_add(fixture->registrations,
		                g_strdup(scope != NULL ? scope : ""));

		respond_json(message, 201,
			"{\"client_id\":\"cid-mock\","
			"\"token_endpoint_auth_method\":\"none\"}");
		return;
	}

	/* Held until the test answers it: what happens meanwhile is the test. */
	if (g_strcmp0(path, "/token") == 0) {
		g_assert_null(fixture->renewal);
		fixture->renewal = g_object_ref(message);
		soup_server_message_pause(message);
		return;
	}

	if (g_strcmp0(path, "/revoke") == 0) {
		g_autoptr(GBytes) bytes = soup_message_body_flatten(
			soup_server_message_get_request_body(message));
		const gchar *auth = soup_message_headers_get_one(
			soup_server_message_get_request_headers(message),
			"Authorization");

		g_ptr_array_add(fixture->revocations, g_strdup_printf(
			"%s %.*s", auth != NULL ? auth : "-",
			(gint)g_bytes_get_size(bytes),
			(const gchar *)g_bytes_get_data(bytes, NULL)));
		respond_json(message,
		             fixture->revoke_status != 0 ? fixture->revoke_status
		                                         : 200,
		             fixture->revoke_body != NULL ? fixture->revoke_body
		                                          : "{}");
		return;
	}

	soup_server_message_set_status(message, 404, NULL);
}

/* ── The daemon ──────────────────────────────────────────────────── */

static void
fixture_setup(
	Fixture *fixture
){
	g_autofree gchar *yaml = NULL;
	g_autofree gchar *mock_path = NULL;
	g_autoptr(GSocketAddress) address = NULL;
	g_autoptr(GError) error = NULL;

	fixture->dir = g_dir_make_tmp("clawt-sign-in-XXXXXX", NULL);
	fixture->config_path = g_build_filename(fixture->dir, "config.yaml",
	                                        NULL);
	fixture->registrations = g_ptr_array_new_with_free_func(g_free);
	fixture->revocations = g_ptr_array_new_with_free_func(g_free);

	/*
	 * Three connectors on one mock server: the TubeAlfred entry, the
	 * generic remote entry (no scopes of its own, so the server's
	 * apply), and the TubeAlfred entry with scopes of its own
	 * configured (which beat the entry's).
	 */
	yaml = g_strdup_printf(
		"daemon:\n  tailscale: false\n  state_dir: \"%s/state\"\n"
		"  socket: \"%s/d.sock\"\n  automation_dir: \"%s/pods\"\n"
		"secrets:\n  dir: \"%s/secrets\"\n"
		"skills:\n  dir: \"%s/skills\"\n  extra_dirs: []\n"
		"defaults:\n  workspace_root: \"%s/agents\"\n"
		"connectors:\n  dir: \"%s/connectors.d\"\n"
		"integrations:\n"
		"  - name: yt\n"
		"    type: connector\n"
		"    provider: tubealfred\n"
		"    url: " MOCK_MCP "\n"
		"  - name: plain\n"
		"    type: connector\n"
		"    provider: remote\n"
		"    url: " MOCK_MCP "\n"
		"  - name: narrow\n"
		"    type: connector\n"
		"    provider: tubealfred\n"
		"    url: " MOCK_MCP "\n"
		"    scopes: youtube.read\n",
		fixture->dir, fixture->dir, fixture->dir, fixture->dir,
		fixture->dir, fixture->dir, fixture->dir);
	g_assert_true(g_file_set_contents(fixture->config_path, yaml, -1,
	                                  &error));
	g_assert_no_error(error);

	/*
	 * Pushed for the whole fixture: the client below shares the
	 * daemon's context and pumps it while it waits, and the mock server
	 * and the session attach to the thread-default when they are made.
	 */
	fixture->context = g_main_context_new();
	g_main_context_push_thread_default(fixture->context);

	mock_path = g_build_filename(fixture->dir, "mock.sock", NULL);
	address = g_unix_socket_address_new(mock_path);
	fixture->server = soup_server_new(NULL, NULL);
	soup_server_add_handler(fixture->server, NULL, mock_handler, fixture,
	                        NULL);
	g_assert_true(soup_server_listen(fixture->server, address, 0, &error));
	g_assert_no_error(error);
	fixture->session = soup_session_new_with_options("remote-connectable",
	                                                 address, NULL);
	clawt_mcp_auth_set_session(fixture->session);
	clawt_oauth_set_session(fixture->session);

	fixture->daemon = clawt_daemon_new(fixture->config_path,
	                                   fixture->context);
	fixture->daemon->connector_redirect_unbound = TRUE;
	g_assert_true(clawt_daemon_start(fixture->daemon, &error));
	g_assert_no_error(error);
}

static void
fixture_teardown(
	Fixture *fixture
){
	clawt_daemon_stop(fixture->daemon);
	clawt_test_daemon_stopped();
	g_clear_object(&fixture->daemon);

	clawt_mcp_auth_set_session(NULL);
	clawt_oauth_set_session(NULL);
	soup_server_disconnect(fixture->server);
	g_clear_object(&fixture->server);
	g_clear_object(&fixture->session);

	while (g_main_context_iteration(fixture->context, FALSE))
		;
	g_main_context_pop_thread_default(fixture->context);
	g_main_context_unref(fixture->context);

	g_ptr_array_unref(fixture->registrations);
	g_ptr_array_unref(fixture->revocations);
	clawt_test_remove_tree(fixture->dir);
	g_free(fixture->dir);
	g_free(fixture->config_path);
}

/*
 * `connector.begin` for @name, through the socket: the daemon answers it
 * later, after discovery and registration, so it is never asked through
 * clawt_daemon_handle_request().  Returns the `scope` the authorize URL
 * asks for, and leaves the registration it made as the last element of
 * the fixture's list.  The request's own 30-second limit is the
 * watchdog: a sign-in that never answers fails here, never hangs.
 */
static gchar *
begin_sign_in(
	Fixture     *fixture,
	const gchar *name
){
	g_autofree gchar *socket_path = g_build_filename(fixture->dir, "d.sock",
	                                                 NULL);
	g_autoptr(ClawtClient) client = clawt_client_new(socket_path);
	g_autoptr(JsonBuilder) builder = json_builder_new();
	g_autoptr(JsonNode) reply = NULL;
	g_autoptr(GError) error = NULL;
	g_autoptr(GUri) uri = NULL;
	g_autoptr(GHashTable) params = NULL;
	const gchar *url;

	g_assert_true(clawt_client_connect(client, &error));
	g_assert_no_error(error);

	json_builder_begin_object(builder);
	json_builder_set_member_name(builder, "name");
	json_builder_add_string_value(builder, name);
	json_builder_end_object(builder);

	reply = clawt_client_request_full(client, "connector.begin",
	                                  json_builder_get_root(builder), 30,
	                                  &error);
	g_assert_no_error(error);
	g_assert_nonnull(reply);

	g_assert_cmpstr(json_object_get_string_member(
		json_node_get_object(reply), "method"), ==, "pkce");
	url = json_object_get_string_member(json_node_get_object(reply),
	                                    "authorize_url");
	g_assert_nonnull(url);
	g_assert_true(g_str_has_prefix(url, MOCK_ORIGIN "/authorize?"));

	uri = g_uri_parse(url, G_URI_FLAGS_ENCODED_QUERY, &error);
	g_assert_no_error(error);
	params = g_uri_parse_params(g_uri_get_query(uri), -1, "&",
	                            G_URI_PARAMS_NONE, &error);
	g_assert_no_error(error);

	return g_strdup(g_hash_table_lookup(params, "scope"));
}

/* The scope of the registration @index (0-based, in arrival order). */
static const gchar *
registered_scope(
	Fixture *fixture,
	guint    index
){
	g_assert_cmpuint(fixture->registrations->len, >, index);

	return g_ptr_array_index(fixture->registrations, index);
}

/* ── The tests ───────────────────────────────────────────────────── */

/*
 * The catalogue entry's scopes are asked for, and registered for, over
 * the server's: `offline_access` is what makes the token renewable.
 */
static void
test_the_entrys_scopes_are_asked_for(
	void
){
	Fixture fixture = { 0 };
	g_autofree gchar *scope = NULL;

	fixture_setup(&fixture);

	scope = begin_sign_in(&fixture, "yt");
	g_assert_cmpstr(scope, ==, "youtube.read offline_access");
	g_assert_cmpuint(fixture.registrations->len, ==, 1);
	g_assert_cmpstr(registered_scope(&fixture, 0), ==,
	                "youtube.read offline_access");

	fixture_teardown(&fixture);
}

/*
 * An entry with no scopes of its own -- the generic remote one -- still
 * asks for, and registers for, what the server publishes.
 */
static void
test_with_none_the_servers_scopes_apply(
	void
){
	Fixture fixture = { 0 };
	g_autofree gchar *scope = NULL;

	fixture_setup(&fixture);

	scope = begin_sign_in(&fixture, "plain");
	g_assert_cmpstr(scope, ==, "youtube.read");
	g_assert_cmpuint(fixture.registrations->len, ==, 1);
	g_assert_cmpstr(registered_scope(&fixture, 0), ==, "youtube.read");

	fixture_teardown(&fixture);
}

/* Scopes configured on the connector beat the entry's. */
static void
test_configured_scopes_beat_the_entrys(
	void
){
	Fixture fixture = { 0 };
	g_autofree gchar *scope = NULL;

	fixture_setup(&fixture);

	scope = begin_sign_in(&fixture, "narrow");
	g_assert_cmpstr(scope, ==, "youtube.read");
	g_assert_cmpuint(fixture.registrations->len, ==, 1);
	g_assert_cmpstr(registered_scope(&fixture, 0), ==, "youtube.read");

	fixture_teardown(&fixture);
}

/*
 * connector.await had no rule for a second waiter: it overwrote the
 * first, whose deferred reply was then never sent and whose pending --
 * a reference on its client -- leaked.  matrix's await refused a second
 * one; this one does now too (VENTURE #770).  The first waiter is ended
 * by its own cancellable, so nothing here waits for a person.
 */
static void
on_first_await(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	g_autoptr(JsonNode) reply = NULL;
	g_autoptr(GError) error = NULL;

	reply = clawt_client_request_finish(CLAWT_CLIENT(source), result,
	                                    &error);
	*(gboolean *)user_data = TRUE;
}

static void
test_a_second_waiter_is_refused(
	void
){
	Fixture fixture = { 0 };
	g_autofree gchar *socket_path = NULL;
	g_autoptr(ClawtClient) first = NULL;
	g_autoptr(ClawtClient) second = NULL;
	g_autoptr(GCancellable) cancellable = g_cancellable_new();
	g_autoptr(JsonNode) begun = NULL;
	g_autoptr(JsonNode) refused = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *await = NULL;
	gboolean first_done = FALSE;
	gint64 deadline;

	fixture_setup(&fixture);
	socket_path = g_build_filename(fixture.dir, "d.sock", NULL);
	first = clawt_client_new(socket_path);
	second = clawt_client_new(socket_path);
	g_assert_true(clawt_client_connect(first, &error));
	g_assert_no_error(error);
	g_assert_true(clawt_client_connect(second, &error));
	g_assert_no_error(error);

	begun = clawt_client_request_full(first, "connector.begin",
	                                  json_from_string("{\"name\":\"yt\"}",
	                                                   NULL), 30, &error);
	g_assert_no_error(error);
	await = g_strdup_printf("{\"flow\":\"%s\"}",
	                        json_object_get_string_member(
	                            json_node_get_object(begun), "flow"));

	clawt_client_request_async_full(first, "connector.await",
	                                json_from_string(await, NULL), 0,
	                                cancellable, on_first_await,
	                                &first_done);
	/* the first is waiting at the daemon before the second asks */
	deadline = g_get_monotonic_time() + G_USEC_PER_SEC / 2;
	while (g_get_monotonic_time() < deadline)
		g_main_context_iteration(fixture.context, FALSE);

	refused = clawt_client_request_full(second, "connector.await",
	                                    json_from_string(await, NULL), 10,
	                                    &error);
	g_assert_null(refused);
	g_assert_nonnull(error);
	g_assert_nonnull(strstr(error->message, "already waiting"));

	g_cancellable_cancel(cancellable);
	deadline = g_get_monotonic_time() + 10 * G_USEC_PER_SEC;
	while (!first_done && g_get_monotonic_time() < deadline)
		g_main_context_iteration(fixture.context, FALSE);
	g_assert_true(first_done);

	clawt_client_disconnect(first);
	clawt_client_disconnect(second);
	fixture_teardown(&fixture);
}

/* Signs "plain" in as far as knowing its provider, and gives it a grant. */
static void
give_plain_a_grant(
	Fixture *fixture
){
	g_autofree gchar *scope = begin_sign_in(fixture, "plain");
	g_autoptr(ClawtOauthToken) token = g_new0(ClawtOauthToken, 1);
	g_autoptr(GError) error = NULL;

	token->access_token = g_strdup("at-old");
	token->refresh_token = g_strdup("rt-old");
	g_assert_true(clawt_daemon_store_connector_token(fixture->daemon, "plain",
	                                                 token, &error));
	g_assert_no_error(error);
}

/* What is stored for "plain", or NULL. */
static gchar *
stored_for_plain(
	Fixture *fixture
){
	g_autoptr(ClawtOauthToken) token = clawt_daemon_connector_token(
		fixture->daemon,
		clawt_config_get_integration(fixture->daemon->config, "plain"),
		NULL);

	return token != NULL ? g_strdup(token->access_token) : NULL;
}

typedef struct {
	gboolean  done;
	JsonNode *reply;
	GError   *error;
} Late;

static void
on_late(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	Late *late = user_data;

	late->reply = clawt_client_request_finish(CLAWT_CLIENT(source), result,
	                                          &late->error);
	late->done = TRUE;
}

static void
pump_until(
	Fixture        *fixture,
	const gboolean *done
){
	gint64 deadline = g_get_monotonic_time() + 20 * G_USEC_PER_SEC;

	while (!*done && g_get_monotonic_time() < deadline)
		g_main_context_iteration(fixture->context, FALSE);
	g_assert_true(*done);
}

/*
 * A renewal is out, and @meanwhile happens to the credential before the
 * provider answers.  What is stored afterwards is what @meanwhile left.
 */
static gchar *
renewed_while(
	void (*meanwhile)(Fixture *fixture)
){
	Fixture fixture = { 0 };
	g_autofree gchar *socket_path = NULL;
	g_autoptr(ClawtClient) client = NULL;
	g_autoptr(GError) error = NULL;
	Late late = { 0 };
	gchar *stored;
	gint64 deadline;

	fixture_setup(&fixture);
	give_plain_a_grant(&fixture);

	socket_path = g_build_filename(fixture.dir, "d.sock", NULL);
	client = clawt_client_new(socket_path);
	g_assert_true(clawt_client_connect(client, &error));
	g_assert_no_error(error);
	clawt_client_request_async_full(client, "connector.refresh",
	                                json_from_string("{\"name\":\"plain\"}",
	                                                 NULL), 0, NULL, on_late,
	                                &late);
	deadline = g_get_monotonic_time() + 20 * G_USEC_PER_SEC;
	while (fixture.renewal == NULL && g_get_monotonic_time() < deadline)
		g_main_context_iteration(fixture.context, FALSE);
	g_assert_nonnull(fixture.renewal);

	if (meanwhile != NULL)
		meanwhile(&fixture);

	respond_json(fixture.renewal, 200,
	             "{\"access_token\":\"at-new\",\"refresh_token\":\"rt-new\","
	             "\"token_type\":\"bearer\",\"expires_in\":3600}");
	soup_server_message_unpause(fixture.renewal);
	pump_until(&fixture, &late.done);

	stored = stored_for_plain(&fixture);

	g_clear_error(&late.error);
	g_clear_pointer(&late.reply, json_node_unref);
	g_clear_object(&fixture.renewal);
	clawt_client_disconnect(client);
	fixture_teardown(&fixture);
	return stored;
}

static void
paste_a_key(
	Fixture *fixture
){
	g_autoptr(ClawtOauthToken) token = g_new0(ClawtOauthToken, 1);

	token->access_token = g_strdup("pasted");
	g_assert_true(clawt_daemon_store_connector_token(fixture->daemon, "plain",
	                                                 token, NULL));
}

static void
withdraw(
	Fixture *fixture
){
	g_assert_true(clawt_daemon_forget_connector_token(fixture->daemon,
	                                                  "plain", NULL));
}

/*
 * The answer to a renewal is about the credential it was asked for.
 * Stored regardless, it brought a revoked connector back and replaced a
 * key somebody had just pasted.
 */
static void
test_a_renewal_only_replaces_what_it_renews(
	void
){
	g_autofree gchar *renewed = renewed_while(NULL);
	g_autofree gchar *pasted = renewed_while(paste_a_key);
	g_autofree gchar *withdrawn = renewed_while(withdraw);

	g_assert_cmpstr(renewed, ==, "at-new");
	g_assert_cmpstr(pasted, ==, "pasted");
	g_assert_null(withdrawn);
}

static void
ask_to_renew_plain(
	ClawtClient *client,
	Late        *late
){
	clawt_client_request_async_full(client, "connector.refresh",
	                                json_from_string("{\"name\":\"plain\"}",
	                                                 NULL), 0, NULL, on_late,
	                                late);
}

/*
 * Two asks for one renewal are one request to the provider, answered to
 * both: a refresh token that rotates may be spent once, and a second use
 * can cost the grant.  (The mock refuses a second one while the first is
 * out.)  And a renewal that names no scope leaves the recorded one.
 */
static void
test_a_renewal_is_asked_for_once(
	void
){
	Fixture fixture = { 0 };
	g_autofree gchar *socket_path = NULL;
	g_autofree gchar *scope = NULL;
	g_autoptr(ClawtClient) first = NULL;
	g_autoptr(ClawtClient) second = NULL;
	g_autoptr(ClawtOauthToken) token = g_new0(ClawtOauthToken, 1);
	g_autoptr(ClawtOauthToken) stored = NULL;
	g_autoptr(GError) error = NULL;
	Late a = { 0 };
	Late b = { 0 };
	gint64 until;

	fixture_setup(&fixture);
	scope = begin_sign_in(&fixture, "plain");
	token->access_token = g_strdup("at-old");
	token->refresh_token = g_strdup("rt-old");
	token->scopes = g_strdup("youtube.read");
	g_assert_true(clawt_daemon_store_connector_token(fixture.daemon, "plain",
	                                                 token, &error));
	g_assert_no_error(error);

	socket_path = g_build_filename(fixture.dir, "d.sock", NULL);
	first = clawt_client_new(socket_path);
	second = clawt_client_new(socket_path);
	g_assert_true(clawt_client_connect(first, &error));
	g_assert_no_error(error);
	g_assert_true(clawt_client_connect(second, &error));
	g_assert_no_error(error);

	ask_to_renew_plain(first, &a);
	until = g_get_monotonic_time() + 20 * G_USEC_PER_SEC;
	while (fixture.renewal == NULL && g_get_monotonic_time() < until)
		g_main_context_iteration(fixture.context, FALSE);
	g_assert_nonnull(fixture.renewal);

	/* Long enough for the second to reach the provider if it is going to. */
	ask_to_renew_plain(second, &b);
	until = g_get_monotonic_time() + G_USEC_PER_SEC / 2;
	while (g_get_monotonic_time() < until)
		g_main_context_iteration(fixture.context, FALSE);

	respond_json(fixture.renewal, 200,
	             "{\"access_token\":\"at-new\",\"refresh_token\":\"rt-new\","
	             "\"token_type\":\"bearer\",\"expires_in\":3600}");
	soup_server_message_unpause(fixture.renewal);
	pump_until(&fixture, &a.done);
	pump_until(&fixture, &b.done);
	g_assert_no_error(a.error);
	g_assert_no_error(b.error);

	stored = clawt_daemon_connector_token(
		fixture.daemon,
		clawt_config_get_integration(fixture.daemon->config, "plain"),
		NULL);
	g_assert_nonnull(stored);
	g_assert_cmpstr(stored->access_token, ==, "at-new");
	g_assert_cmpstr(stored->scopes, ==, "youtube.read");

	/* Settled: the next one is a request of its own. */
	g_clear_object(&fixture.renewal);
	g_clear_pointer(&a.reply, json_node_unref);
	a.done = FALSE;
	ask_to_renew_plain(first, &a);
	until = g_get_monotonic_time() + 20 * G_USEC_PER_SEC;
	while (fixture.renewal == NULL && g_get_monotonic_time() < until)
		g_main_context_iteration(fixture.context, FALSE);
	g_assert_nonnull(fixture.renewal);
	respond_json(fixture.renewal, 200,
	             "{\"access_token\":\"at-3\",\"token_type\":\"bearer\"}");
	soup_server_message_unpause(fixture.renewal);
	pump_until(&fixture, &a.done);
	g_assert_no_error(a.error);

	g_clear_pointer(&a.reply, json_node_unref);
	g_clear_pointer(&b.reply, json_node_unref);
	g_clear_object(&fixture.renewal);
	clawt_client_disconnect(first);
	clawt_client_disconnect(second);
	fixture_teardown(&fixture);
}

/*
 * What discovery found belongs to the URL it was found for: a connector
 * pointed at another server is discovered again before it signs in.
 */
static void
test_a_changed_url_is_discovered_again(
	void
){
	Fixture fixture = { 0 };
	g_autofree gchar *before = NULL;
	g_autofree gchar *after = NULL;
	g_autofree gchar *path = NULL;
	g_autoptr(ClawtMcpAuthMetadata) metadata = NULL;

	fixture_setup(&fixture);
	before = begin_sign_in(&fixture, "plain");
	g_assert_true(clawt_integration_config_set_string(
		clawt_config_get_integration(fixture.daemon->config, "plain"),
		NULL, "url", MOCK_ORIGIN "/other"));
	after = begin_sign_in(&fixture, "plain");

	path = clawt_daemon_connector_auth_path(fixture.daemon, "plain");
	g_assert_true(clawt_mcp_auth_load(path, &metadata, NULL, NULL));
	g_assert_nonnull(metadata);
	g_assert_cmpstr(metadata->resource, ==, MOCK_ORIGIN "/other");

	fixture_teardown(&fixture);
}

/* What connector.discover answers for "plain". */
static JsonNode *
discover_plain(
	Fixture *fixture
){
	g_autofree gchar *socket_path = g_build_filename(fixture->dir, "d.sock",
	                                                 NULL);
	g_autoptr(ClawtClient) client = clawt_client_new(socket_path);
	g_autoptr(GError) error = NULL;
	JsonNode *reply;

	g_assert_true(clawt_client_connect(client, &error));
	g_assert_no_error(error);
	reply = clawt_client_request_full(client, "connector.discover",
	                                  json_from_string("{\"name\":\"plain\"}",
	                                                   NULL), 30, &error);
	g_assert_no_error(error);
	clawt_client_disconnect(client);

	return reply;
}

/*
 * A server that did not answer is not one that publishes no sign-in: the
 * second takes a token, the first most likely has its address wrong.
 */
static void
test_no_answer_is_not_no_sign_in(
	void
){
	Fixture fixture = { 0 };
	g_autoptr(JsonNode) none = NULL;
	g_autoptr(JsonNode) gone = NULL;
	g_autofree gchar *none_note = NULL;
	g_autofree gchar *gone_note = NULL;

	fixture_setup(&fixture);

	/* It answers 404 to everything under a host nobody mocks. */
	soup_server_remove_handler(fixture.server, NULL);
	none = discover_plain(&fixture);
	none_note = clawt_connector_no_sign_in_note(none);
	g_assert_false(json_object_get_boolean_member(
		json_node_get_object(none), "sign_in"));
	g_assert_true(json_object_get_boolean_member(
		json_node_get_object(none), "reached"));
	g_assert_nonnull(strstr(none_note, "paste a token"));

	soup_server_disconnect(fixture.server);
	gone = discover_plain(&fixture);
	gone_note = clawt_connector_no_sign_in_note(gone);
	g_assert_false(json_object_get_boolean_member(
		json_node_get_object(gone), "sign_in"));
	g_assert_false(json_object_get_boolean_member(
		json_node_get_object(gone), "reached"));
	g_assert_null(strstr(gone_note, "token"));
	g_assert_nonnull(strstr(gone_note, "Check its URL"));

	fixture_teardown(&fixture);
}

/* What each answer of connector.revoke is told a person as. */
static void
test_what_a_revocation_says(
	void
){
	static const struct {
		const gchar *reply;
		const gchar *says;
	} cases[] = {
		{ "{\"told_provider\":true}", "the provider was told" },
		{ "{\"told_provider\":false,\"held\":false}", "nothing to withdraw" },
		{ "{\"told_provider\":false,\"held\":true,"
		  "\"note\":\"it said no\"}", "Forgotten here: it said no." },
		/* an older daemon's */
		{ "{\"told_provider\":false}", "withdraw it in the provider" },
	};
	guint i;

	for (i = 0; i < G_N_ELEMENTS(cases); i++) {
		g_autoptr(JsonNode) reply = json_from_string(cases[i].reply, NULL);
		g_autofree gchar *said = clawt_connector_revoked_text(reply);

		g_assert_nonnull(strstr(said, cases[i].says));
	}
}

/* connector.revoke for "plain"; whether the reply says the provider knows. */
static gboolean
revoke_plain(
	Fixture  *fixture,
	gboolean *held
){
	g_autofree gchar *socket_path = g_build_filename(fixture->dir, "d.sock",
	                                                 NULL);
	g_autoptr(ClawtClient) client = clawt_client_new(socket_path);
	g_autoptr(JsonNode) reply = NULL;
	g_autoptr(GError) error = NULL;
	gboolean told;

	g_assert_true(clawt_client_connect(client, &error));
	g_assert_no_error(error);
	reply = clawt_client_request_full(client, "connector.revoke",
	                                  json_from_string("{\"name\":\"plain\"}",
	                                                   NULL), 30, &error);
	g_assert_no_error(error);
	told = json_object_get_boolean_member(json_node_get_object(reply),
	                                      "told_provider");
	if (held != NULL)
		*held = json_object_get_boolean_member_with_default(
			json_node_get_object(reply), "held", TRUE);
	clawt_client_disconnect(client);
	return told;
}

/*
 * The whole grant goes back, the refresh token first, and a refusal is
 * reported as one: a 400 used to read as "withdrawn" while the provider
 * went on honouring the token.
 */
static void
test_a_revocation_is_the_whole_grant(
	void
){
	gboolean held = TRUE;
	Fixture fixture = { 0 };

	fixture_setup(&fixture);

	/* Nobody has signed in: nothing is left for a person to withdraw. */
	g_assert_false(revoke_plain(&fixture, &held));
	g_assert_false(held);

	give_plain_a_grant(&fixture);
	g_assert_true(revoke_plain(&fixture, &held));
	g_assert_true(held);
	g_assert_cmpuint(fixture.revocations->len, ==, 2);
	g_assert_nonnull(strstr(g_ptr_array_index(fixture.revocations, 0),
	                        "token=rt-old"));
	g_assert_nonnull(strstr(g_ptr_array_index(fixture.revocations, 1),
	                        "token=at-old"));

	give_plain_a_grant(&fixture);
	fixture.revoke_status = 400;
	fixture.revoke_body = "{\"error\":\"unsupported_token_type\"}";
	g_assert_false(revoke_plain(&fixture, NULL));

	fixture_teardown(&fixture);
}

static void
on_revoked(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	(void)source;
	g_assert_true(clawt_oauth_revoke_finish(result, NULL));
	*(gboolean *)user_data = TRUE;
}

/* A provider that wants the client in a header is given it there. */
static void
test_a_revocation_can_use_basic(
	void
){
	Fixture fixture = { 0 };
	gboolean done = FALSE;
	const gchar *sent;

	fixture_setup(&fixture);
	clawt_oauth_revoke_grant_async(MOCK_ORIGIN "/revoke", "cid", "shh", TRUE,
	                               NULL, "at", NULL, on_revoked, &done);
	pump_until(&fixture, &done);
	g_assert_cmpuint(fixture.revocations->len, ==, 1);
	sent = g_ptr_array_index(fixture.revocations, 0);
	g_assert_true(g_str_has_prefix(sent, "Basic Y2lkOnNoaA=="));
	g_assert_null(strstr(sent, "client_secret"));

	fixture_teardown(&fixture);
}

int
main(
	int    argc,
	char **argv
){
	clawt_test_init(&argc, &argv);

	g_test_add_func("/connector-sign-in/a-second-waiter-is-refused",
	                test_a_second_waiter_is_refused);
	g_test_add_func("/connector-sign-in/the-entrys-scopes-are-asked-for",
	                test_the_entrys_scopes_are_asked_for);
	g_test_add_func("/connector-sign-in/with-none-the-servers-scopes-apply",
	                test_with_none_the_servers_scopes_apply);
	g_test_add_func("/connector-sign-in/configured-scopes-beat-the-entrys",
	                test_configured_scopes_beat_the_entrys);

	g_test_add_func("/connector-sign-in/a-renewal-only-replaces-what-it-renews",
	                test_a_renewal_only_replaces_what_it_renews);
	g_test_add_func("/connector-sign-in/a-renewal-is-asked-for-once",
	                test_a_renewal_is_asked_for_once);
	g_test_add_func("/connector-sign-in/a-changed-url-is-discovered-again",
	                test_a_changed_url_is_discovered_again);
	g_test_add_func("/connector-sign-in/no-answer-is-not-no-sign-in",
	                test_no_answer_is_not_no_sign_in);
	g_test_add_func("/connector-sign-in/a-revocation-is-the-whole-grant",
	                test_a_revocation_is_the_whole_grant);
	g_test_add_func("/connector-sign-in/what-a-revocation-says",
	                test_what_a_revocation_says);
	g_test_add_func("/connector-sign-in/a-revocation-can-use-basic",
	                test_a_revocation_can_use_basic);

	return g_test_run();
}
