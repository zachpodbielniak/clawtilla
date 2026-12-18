/*
 * test-matrix-sso.c - Password, SSO and OIDC against a mock homeserver
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * VENTURE #477. The homeserver is a SoupServer on 127.0.0.1. Matrix HTTP
 * does not go through the connector unix-socket session, so this listens
 * on TCP. Password login must not discover. A wrong state on the loopback
 * redirect is a 409 and leaves the sign-in up. The access token is a file
 * mode 0600 and is absent from every IPC reply.
 *
 * The static Matrix sessions are born on this fixture's context. A probe
 * thread only speaks raw TCP; it never creates those sessions.
 */

#include "clawtilla.h"
#include "clawt-test-util.h"
#include "core/clawt-daemon-private.h"

#include <glib.h>
#include <glib/gstdio.h>
#include <libsoup/soup.h>

#include <arpa/inet.h>
#include <netinet/in.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>

#define SECRET_ACCESS  "syt_SECRET_477"
#define SECRET_SSO     "syt_SSO_477"
#define SECRET_REFRESH "rft_SECRET_477"
#define SECRET_NEW     "syt_SECRET_477_NEW"
#define USER_ID        "@bot:example.org"
#define DEVICE_ID      "DEVICE99"

typedef struct {
	gchar        *dir;
	gchar        *config_path;
	gchar        *base;
	GMainContext *context;
	ClawtDaemon  *daemon;
	SoupServer   *server;
	ClawtClient  *client;
	guint         discovery_gets;
	guint         login_posts;
	guint         token_posts;
	gchar        *registration_body;
	gchar        *code_verifier;
	gchar        *token_redirect;
} Fixture;

typedef struct {
	gchar        *url;
	GMainContext *context;
	GThread      *thread;
	gint          status;
	gint          done;
} HttpProbe;

typedef struct {
	const gchar  *dir;
	GMainContext *context;
	gboolean      ok;
	GError       *error;
	gint          done;
} RefreshProbe;

/* ── The mock homeserver and OIDC provider ───────────────────────── */

static void
respond_json(SoupServerMessage *message, guint status, const gchar *json)
{
	soup_server_message_set_status(message, status, NULL);
	soup_server_message_set_response(message, "application/json",
	                                 SOUP_MEMORY_COPY, json, strlen(json));
}

static gchar *
request_text(SoupServerMessage *message)
{
	SoupMessageBody *body = soup_server_message_get_request_body(message);
	g_autoptr(GBytes) bytes = NULL;
	gsize size = 0;
	const gchar *data;

	if (body == NULL)
		return g_strdup("");

	bytes = soup_message_body_flatten(body);
	data = g_bytes_get_data(bytes, &size);

	return g_strndup(data != NULL ? data : "", size);
}

static gchar *
form_item(const gchar *form, const gchar *key)
{
	g_auto(GStrv) pairs = NULL;
	guint i;

	pairs = g_strsplit(form != NULL ? form : "", "&", -1);

	for (i = 0; pairs[i] != NULL; i++) {
		g_auto(GStrv) kv = g_strsplit(pairs[i], "=", 2);
		gchar *found;

		if (kv[0] == NULL || g_strcmp0(kv[0], key) != 0 || kv[1] == NULL)
			continue;

		found = g_uri_unescape_string(kv[1], NULL);

		if (found != NULL)
			return found;
	}

	return NULL;
}

static void
mock_handler(SoupServer *server, SoupServerMessage *message,
             const char *path, GHashTable *query, gpointer user_data)
{
	Fixture *fixture = user_data;
	const gchar *method = soup_server_message_get_method(message);
	g_autofree gchar *body = NULL;

	(void)server;
	(void)query;

	if (g_strcmp0(method, "GET") == 0 &&
	    g_strcmp0(path, "/_matrix/client/v3/login") == 0) {
		fixture->discovery_gets++;
		respond_json(message, 200,
			"{\"flows\":["
			"{\"type\":\"m.login.password\"},"
			"{\"type\":\"m.login.sso\",\"identity_providers\":["
			"{\"id\":\"google\",\"name\":\"Google\"}]}]}");
		return;
	}

	if (g_strcmp0(method, "GET") == 0 &&
	    g_strcmp0(path, "/_matrix/client/v1/auth_metadata") == 0) {
		g_autofree gchar *json = NULL;

		fixture->discovery_gets++;
		json = g_strdup_printf(
			"{\"issuer\":\"%s\","
			"\"authorization_endpoint\":\"%s/authorize\","
			"\"token_endpoint\":\"%s/token\","
			"\"registration_endpoint\":\"%s/register\","
			"\"code_challenge_methods_supported\":[\"S256\"],"
			"\"response_types_supported\":[\"code\"],"
			"\"grant_types_supported\":[\"authorization_code\","
			"\"refresh_token\"]}",
			fixture->base, fixture->base, fixture->base, fixture->base);
		respond_json(message, 200, json);
		return;
	}

	if (g_strcmp0(method, "POST") == 0 &&
	    g_strcmp0(path, "/_matrix/client/v3/login") == 0) {
		g_autoptr(JsonParser) parser = json_parser_new();
		const gchar *type = NULL;
		const gchar *access = SECRET_ACCESS;

		fixture->login_posts++;
		body = request_text(message);

		if (json_parser_load_from_data(parser, body, -1, NULL) &&
		    JSON_NODE_HOLDS_OBJECT(json_parser_get_root(parser))) {
			JsonObject *object =
				json_node_get_object(json_parser_get_root(parser));

			if (json_object_has_member(object, "type"))
				type = json_object_get_string_member(object, "type");
		}

		if (g_strcmp0(type, "m.login.token") == 0)
			access = SECRET_SSO;

		{
			g_autofree gchar *response = g_strdup_printf(
				"{\"access_token\":\"%s\",\"user_id\":\"%s\","
				"\"device_id\":\"%s\"}",
				access, USER_ID, DEVICE_ID);

			respond_json(message, 200, response);
		}

		return;
	}

	if (g_strcmp0(method, "POST") == 0 &&
	    g_strcmp0(path, "/register") == 0) {
		g_free(fixture->registration_body);
		fixture->registration_body = request_text(message);
		respond_json(message, 201, "{\"client_id\":\"cid_477\"}");
		return;
	}

	if (g_strcmp0(method, "POST") == 0 &&
	    g_strcmp0(path, "/token") == 0) {
		g_autofree gchar *grant = NULL;
		g_autofree gchar *json = NULL;

		fixture->token_posts++;
		body = request_text(message);
		grant = form_item(body, "grant_type");

		if (g_strcmp0(grant, "refresh_token") == 0) {
			json = g_strdup_printf(
				"{\"access_token\":\"%s\",\"token_type\":\"Bearer\","
				"\"expires_in\":3600}",
				SECRET_NEW);
			respond_json(message, 200, json);
			return;
		}

		g_free(fixture->code_verifier);
		fixture->code_verifier = form_item(body, "code_verifier");
		g_free(fixture->token_redirect);
		fixture->token_redirect = form_item(body, "redirect_uri");
		json = g_strdup_printf(
			"{\"access_token\":\"%s\",\"refresh_token\":\"%s\","
			"\"token_type\":\"Bearer\",\"expires_in\":3600}",
			SECRET_ACCESS, SECRET_REFRESH);
		respond_json(message, 200, json);
		return;
	}

	if (g_strcmp0(method, "GET") == 0 &&
	    g_strcmp0(path, "/_matrix/client/v3/account/whoami") == 0) {
		respond_json(message, 200,
			"{\"user_id\":\"" USER_ID "\","
			"\"device_id\":\"" DEVICE_ID "\"}");
		return;
	}

	soup_server_message_set_status(message, 404, NULL);
}

/* ── A browser, as a blocking TCP client on another thread ───────── */

static gint
http_get_status(const gchar *url)
{
	g_autoptr(GUri) uri = NULL;
	g_autofree gchar *request = NULL;
	g_autofree gchar *target = NULL;
	const gchar *path;
	const gchar *query;
	struct sockaddr_in addr;
	struct timeval tv;
	gchar buf[512];
	gssize wrote;
	gssize got;
	gint fd;
	gint port;
	gint status = -1;

	uri = g_uri_parse(url, G_URI_FLAGS_NONE, NULL);
	g_assert_nonnull(uri);
	path = g_uri_get_path(uri);
	query = g_uri_get_query(uri);
	port = g_uri_get_port(uri);
	g_assert_cmpint(port, >, 0);

	if (query != NULL)
		target = g_strdup_printf("%s?%s", path, query);
	else
		target = g_strdup(path);

	request = g_strdup_printf(
		"GET %s HTTP/1.1\r\nHost: 127.0.0.1:%d\r\n"
		"Connection: close\r\n\r\n",
		target, port);

	fd = (gint)socket(AF_INET, SOCK_STREAM, 0);
	g_assert_cmpint(fd, >=, 0);
	memset(&addr, 0, sizeof(addr));
	addr.sin_family = AF_INET;
	addr.sin_port = htons((guint16)port);
	g_assert_cmpint(inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr), ==, 1);
	tv.tv_sec = 10;
	tv.tv_usec = 0;
	setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
	setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
	g_assert_cmpint(connect(fd, (struct sockaddr *)&addr, sizeof(addr)),
	                ==, 0);
	wrote = write(fd, request, strlen(request));
	g_assert_cmpint(wrote, ==, (gint)strlen(request));
	got = read(fd, buf, sizeof(buf) - 1);
	close(fd);

	if (got > 0) {
		buf[got] = '\0';

		if (sscanf(buf, "HTTP/1.1 %d", &status) != 1)
			sscanf(buf, "HTTP/1.0 %d", &status);
	}

	return status;
}

static gpointer
http_probe_thread(gpointer data)
{
	HttpProbe *probe = data;

	probe->status = http_get_status(probe->url);
	g_atomic_int_set(&probe->done, 1);
	g_main_context_wakeup(probe->context);

	return NULL;
}

static HttpProbe *
http_probe_start(GMainContext *context, const gchar *url)
{
	HttpProbe *probe = g_new0(HttpProbe, 1);

	probe->url = g_strdup(url);
	probe->context = context;
	probe->thread = g_thread_new("matrix-http", http_probe_thread, probe);

	return probe;
}

static gint
http_probe_finish(HttpProbe *probe)
{
	gint status;

	while (!g_atomic_int_get(&probe->done))
		g_main_context_iteration(probe->context, TRUE);

	g_thread_join(probe->thread);
	status = probe->status;
	g_free(probe->url);
	g_free(probe);

	return status;
}

static gint
http_probe(GMainContext *context, const gchar *url)
{
	return http_probe_finish(http_probe_start(context, url));
}

/* ── The daemon ──────────────────────────────────────────────────── */

static void
fixture_setup(Fixture *fixture)
{
	g_autofree gchar *yaml = NULL;
	g_autofree gchar *socket_path = NULL;
	g_autoptr(GError) error = NULL;
	GSList *uris;

	fixture->dir = g_dir_make_tmp("clawt-matrix-sso-XXXXXX", NULL);
	fixture->config_path = g_build_filename(fixture->dir, "config.yaml",
	                                        NULL);
	fixture->context = g_main_context_new();
	g_main_context_push_thread_default(fixture->context);

	fixture->server = soup_server_new(NULL, NULL);
	soup_server_add_handler(fixture->server, NULL, mock_handler, fixture,
	                        NULL);
	g_assert_true(soup_server_listen_local(fixture->server, 0,
	                                       SOUP_SERVER_LISTEN_IPV4_ONLY,
	                                       &error));
	g_assert_no_error(error);
	uris = soup_server_get_uris(fixture->server);
	fixture->base = g_strdup_printf("http://127.0.0.1:%d",
	                                g_uri_get_port(uris->data));
	g_slist_free_full(uris, (GDestroyNotify)g_uri_unref);

	yaml = g_strdup_printf(
		"daemon:\n"
		"  tailscale: false\n"
		"  state_dir: \"%s/state\"\n"
		"  socket: \"%s/d.sock\"\n"
		"  automation_dir: \"%s/pods\"\n"
		"secrets:\n"
		"  dir: \"%s/secrets\"\n"
		"skills:\n"
		"  dir: \"%s/skills\"\n"
		"  extra_dirs: []\n"
		"defaults:\n"
		"  workspace_root: \"%s/agents\"\n"
		"integrations:\n"
		"  - name: home\n"
		"    type: matrix\n"
		"    homeserver: \"%s\"\n",
		fixture->dir, fixture->dir, fixture->dir, fixture->dir,
		fixture->dir, fixture->dir, fixture->base);
	g_assert_true(g_file_set_contents(fixture->config_path, yaml, -1,
	                                  &error));
	g_assert_no_error(error);

	fixture->daemon = clawt_daemon_new(fixture->config_path,
	                                   fixture->context);
	g_assert_true(clawt_daemon_start(fixture->daemon, &error));
	g_assert_no_error(error);

	socket_path = g_build_filename(fixture->dir, "d.sock", NULL);
	fixture->client = clawt_client_new(socket_path);
	g_assert_true(clawt_client_connect(fixture->client, &error));
	g_assert_no_error(error);
}

static void
fixture_teardown(Fixture *fixture)
{
	g_clear_object(&fixture->client);
	clawt_daemon_stop(fixture->daemon);
	clawt_test_daemon_stopped();
	g_clear_object(&fixture->daemon);

	soup_server_disconnect(fixture->server);
	g_clear_object(&fixture->server);

	while (g_main_context_iteration(fixture->context, FALSE))
		;

	g_main_context_pop_thread_default(fixture->context);
	g_main_context_unref(fixture->context);

	g_free(fixture->registration_body);
	g_free(fixture->code_verifier);
	g_free(fixture->token_redirect);
	clawt_test_remove_tree(fixture->dir);
	g_free(fixture->dir);
	g_free(fixture->config_path);
	g_free(fixture->base);
}

static JsonNode *
ask(Fixture *fixture, const gchar *kind, JsonNode *payload)
{
	g_autoptr(GError) error = NULL;
	JsonNode *reply;

	reply = clawt_client_request_full(fixture->client, kind, payload, 30,
	                                  &error);
	g_assert_no_error(error);
	g_assert_nonnull(reply);

	return reply;
}

static void
assert_hides_secrets(JsonNode *reply)
{
	g_autoptr(JsonGenerator) generator = json_generator_new();
	g_autofree gchar *text = NULL;

	json_generator_set_root(generator, reply);
	text = json_generator_to_data(generator, NULL);
	g_assert_null(strstr(text, SECRET_ACCESS));
	g_assert_null(strstr(text, SECRET_SSO));
	g_assert_null(strstr(text, SECRET_REFRESH));
	g_assert_null(strstr(text, SECRET_NEW));
}

static void
assert_mode_0600(const gchar *path)
{
	struct stat st;

	g_assert_cmpint(g_stat(path, &st), ==, 0);
	g_assert_cmpuint(st.st_mode & 0777, ==, 0600);
}

static void
assert_file_is(const gchar *path, const gchar *want)
{
	g_autofree gchar *text = NULL;

	g_assert_true(g_file_get_contents(path, &text, NULL, NULL));
	g_assert_cmpstr(text, ==, want);
	assert_mode_0600(path);
}

static gchar *
query_item(const gchar *url, const gchar *key)
{
	g_autoptr(GUri) uri = NULL;
	const gchar *query;
	g_auto(GStrv) pairs = NULL;
	guint i;

	uri = g_uri_parse(url, G_URI_FLAGS_NONE, NULL);
	g_assert_nonnull(uri);
	query = g_uri_get_query(uri);
	g_assert_nonnull(query);
	pairs = g_strsplit(query, "&", -1);

	for (i = 0; pairs[i] != NULL; i++) {
		g_auto(GStrv) kv = g_strsplit(pairs[i], "=", 2);

		if (kv[0] != NULL && g_strcmp0(kv[0], key) == 0 && kv[1] != NULL)
			return g_uri_unescape_string(kv[1], NULL);
	}

	return NULL;
}

static gboolean
flows_have(JsonArray *flows, const gchar *type, const gchar *id)
{
	guint i;

	for (i = 0; i < json_array_get_length(flows); i++) {
		JsonObject *item = json_array_get_object_element(flows, i);

		if (g_strcmp0(json_object_get_string_member(item, "type"),
		              type) != 0)
			continue;

		if (id == NULL)
			return TRUE;

		if (json_object_has_member(item, "id") &&
		    g_strcmp0(json_object_get_string_member(item, "id"), id) == 0)
			return TRUE;
	}

	return FALSE;
}

static gpointer
refresh_thread(gpointer data)
{
	RefreshProbe *probe = data;

	probe->ok = clawt_daemon_matrix_refresh_dir(probe->dir, 120,
	                                            &probe->error);
	g_atomic_int_set(&probe->done, 1);
	g_main_context_wakeup(probe->context);

	return NULL;
}

/*
 * Password, then SSO, then OIDC, on one daemon. The Matrix sessions are
 * process-lifetime and bind to the first thread-default they see, so
 * these stay on this one context rather than each getting their own.
 */
static void
test_round_trip(void)
{
	Fixture fixture = { 0 };
	g_autoptr(JsonNode) password_reply = NULL;
	g_autoptr(JsonNode) flows_reply = NULL;
	g_autoptr(JsonNode) sso_reply = NULL;
	g_autoptr(JsonNode) sso_done = NULL;
	g_autoptr(JsonNode) oidc_reply = NULL;
	g_autoptr(JsonNode) oidc_done = NULL;
	g_autofree gchar *token_file = NULL;
	g_autofree gchar *side_path = NULL;
	g_autofree gchar *redirect = NULL;
	g_autofree gchar *wrong_sso = NULL;
	g_autofree gchar *right_sso = NULL;
	g_autofree gchar *oidc_redirect = NULL;
	g_autofree gchar *oidc_state = NULL;
	g_autofree gchar *challenge = NULL;
	g_autofree gchar *wrong_oidc = NULL;
	g_autofree gchar *right_oidc = NULL;
	g_autofree gchar *expect_challenge = NULL;
	g_autofree gchar *secrets = NULL;
	JsonObject *object;
	JsonArray *flows;
	HttpProbe *probe;
	RefreshProbe refresh;
	GThread *thread;
	guint posts;
	guint discoveries;
	guint tokens;
	gint status;

	fixture_setup(&fixture);

	/* Password does not discover. The token is a file, not a reply. */
	password_reply = ask(
		&fixture, "integration.matrix_login",
		clawt_ipc_payload_new("integration", "home",
		                      "homeserver", fixture.base,
		                      "user", "someone",
		                      "password", "hunter2", NULL));
	g_assert_cmpuint(fixture.discovery_gets, ==, 0);
	g_assert_cmpuint(fixture.login_posts, ==, 1);
	object = json_node_get_object(password_reply);
	g_assert_cmpstr(json_object_get_string_member(object, "user_id"),
	                ==, USER_ID);
	g_assert_cmpstr(json_object_get_string_member(object, "device_id"),
	                ==, DEVICE_ID);
	token_file = g_strdup(json_object_get_string_member(object,
	                                                    "token_file"));
	assert_file_is(token_file, SECRET_ACCESS);
	assert_hides_secrets(password_reply);
	side_path = g_strdup_printf("%s.refresh", token_file);
	g_assert_false(g_file_test(side_path, G_FILE_TEST_EXISTS));

	/* The form lists what the server published, including OIDC. */
	flows_reply = ask(&fixture, "integration.matrix_flows",
	                  clawt_ipc_payload_new("integration", "home",
	                                        "homeserver", fixture.base,
	                                        NULL));
	g_assert_cmpuint(fixture.discovery_gets, ==, 2);
	flows = json_object_get_array_member(json_node_get_object(flows_reply),
	                                     "flows");
	g_assert_true(flows_have(flows, "password", NULL));
	g_assert_true(flows_have(flows, "sso", "google"));
	g_assert_true(flows_have(flows, "oidc", fixture.base));
	assert_hides_secrets(flows_reply);
	{
		g_autoptr(JsonGenerator) generator = json_generator_new();
		g_autofree gchar *text = NULL;

		json_generator_set_root(generator, flows_reply);
		text = json_generator_to_data(generator, NULL);
		g_assert_null(strstr(text, "authorization_endpoint"));
		g_assert_null(strstr(text, "token_endpoint"));
		g_assert_null(strstr(text, "registration_endpoint"));
	}

	/* SSO. A stale state is refused and does not log in. */
	posts = fixture.login_posts;
	discoveries = fixture.discovery_gets;
	sso_reply = ask(&fixture, "integration.matrix_login",
	                clawt_ipc_payload_new("integration", "home",
	                                      "homeserver", fixture.base,
	                                      "flow", "sso",
	                                      "idp", "google", NULL));
	object = json_node_get_object(sso_reply);
	g_assert_cmpstr(json_object_get_string_member(object, "method"),
	                ==, "sso");
	g_assert_cmpuint(fixture.discovery_gets, ==, discoveries);
	redirect = query_item(json_object_get_string_member(object,
	                                                    "authorize_url"),
	                      "redirectUrl");
	g_assert_nonnull(redirect);
	g_assert_true(g_str_has_prefix(
		json_object_get_string_member(object, "authorize_url"),
		fixture.base));
	g_assert_nonnull(strstr(json_object_get_string_member(object,
	                                                      "authorize_url"),
	                        "/login/sso/redirect/google"));
	{
		const gchar *query = strchr(redirect, '?');
		g_autofree gchar *callback = (query != NULL)
			? g_strndup(redirect, (gsize)(query - redirect))
			: g_strdup(redirect);

		/* The listener keeps the first state=. A second one would
		 * still be the real sign-in. */
		wrong_sso = g_strdup_printf(
			"%s?loginToken=not-ours&state=wrong", callback);
	}
	status = http_probe(fixture.context, wrong_sso);
	g_assert_cmpint(status, ==, 409);
	g_assert_cmpuint(fixture.login_posts, ==, posts);
	assert_file_is(token_file, SECRET_ACCESS);
	g_assert_false(g_file_test(side_path, G_FILE_TEST_EXISTS));

	right_sso = g_strdup_printf("%s&loginToken=ltok_477", redirect);
	probe = http_probe_start(fixture.context, right_sso);
	sso_done = ask(&fixture, "integration.matrix_login_await",
	               clawt_ipc_payload_new(
		               "flow",
		               json_object_get_string_member(object, "flow"),
		               NULL));
	g_assert_cmpint(http_probe_finish(probe), ==, 200);
	g_assert_cmpuint(fixture.login_posts, ==, posts + 1);
	g_assert_cmpuint(fixture.token_posts, ==, 0);
	object = json_node_get_object(sso_done);
	g_assert_cmpstr(json_object_get_string_member(object, "user_id"),
	                ==, USER_ID);
	g_assert_cmpstr(json_object_get_string_member(object, "method"),
	                ==, "sso");
	g_assert_cmpstr(json_object_get_string_member(object, "token_file"),
	                ==, token_file);
	assert_file_is(token_file, SECRET_SSO);
	assert_hides_secrets(sso_reply);
	assert_hides_secrets(sso_done);
	g_assert_false(g_file_test(side_path, G_FILE_TEST_EXISTS));

	/* OIDC. Registration drops the loopback port. PKCE is checked. */
	tokens = fixture.token_posts;
	oidc_reply = ask(&fixture, "integration.matrix_login",
	                 clawt_ipc_payload_new("integration", "home",
	                                       "homeserver", fixture.base,
	                                       "flow", "oidc", NULL));
	object = json_node_get_object(oidc_reply);
	g_assert_cmpstr(json_object_get_string_member(object, "method"),
	                ==, "oidc");
	g_assert_nonnull(fixture.registration_body);
	g_assert_nonnull(strstr(fixture.registration_body,
	                        "\"http://127.0.0.1/callback\""));
	g_assert_null(strstr(fixture.registration_body, "127.0.0.1:"));
	oidc_redirect = query_item(json_object_get_string_member(
		object, "authorize_url"), "redirect_uri");
	oidc_state = query_item(json_object_get_string_member(
		object, "authorize_url"), "state");
	challenge = query_item(json_object_get_string_member(
		object, "authorize_url"), "code_challenge");
	g_assert_nonnull(oidc_redirect);
	g_assert_nonnull(oidc_state);
	g_assert_nonnull(challenge);
	g_assert_nonnull(strstr(oidc_redirect, "127.0.0.1:"));
	wrong_oidc = g_strdup_printf("%s?code=not-ours&state=wrong",
	                             oidc_redirect);
	status = http_probe(fixture.context, wrong_oidc);
	g_assert_cmpint(status, ==, 409);
	g_assert_cmpuint(fixture.token_posts, ==, tokens);
	assert_file_is(token_file, SECRET_SSO);

	right_oidc = g_strdup_printf("%s?code=acode_477&state=%s",
	                             oidc_redirect, oidc_state);
	probe = http_probe_start(fixture.context, right_oidc);
	oidc_done = ask(&fixture, "integration.matrix_login_await",
	                clawt_ipc_payload_new(
		                "flow",
		                json_object_get_string_member(object, "flow"),
		                NULL));
	g_assert_cmpint(http_probe_finish(probe), ==, 200);
	g_assert_cmpuint(fixture.token_posts, ==, tokens + 1);
	expect_challenge = clawt_oauth_pkce_challenge(fixture.code_verifier);
	g_assert_cmpstr(expect_challenge, ==, challenge);
	g_assert_nonnull(fixture.token_redirect);
	g_assert_cmpstr(fixture.token_redirect, ==, oidc_redirect);
	object = json_node_get_object(oidc_done);
	g_assert_cmpstr(json_object_get_string_member(object, "user_id"),
	                ==, USER_ID);
	g_assert_cmpstr(json_object_get_string_member(object, "device_id"),
	                ==, DEVICE_ID);
	g_assert_cmpstr(json_object_get_string_member(object, "method"),
	                ==, "oidc");
	assert_file_is(token_file, SECRET_ACCESS);
	assert_mode_0600(side_path);
	{
		g_autofree gchar *side = NULL;

		g_assert_true(g_file_get_contents(side_path, &side, NULL, NULL));
		g_assert_nonnull(strstr(side, SECRET_REFRESH));
		g_assert_nonnull(strstr(side, "cid_477"));
		g_assert_nonnull(strstr(side, "/token"));
	}
	assert_hides_secrets(oidc_reply);
	assert_hides_secrets(oidc_done);

	/* A past expiry is renewed off the caller, on a worker. */
	{
		g_autofree gchar *text = NULL;
		g_autofree gchar *out = NULL;
		g_autoptr(JsonParser) parser = json_parser_new();
		g_autoptr(JsonGenerator) generator = json_generator_new();
		g_autoptr(GError) error = NULL;

		g_assert_true(g_file_get_contents(side_path, &text, NULL, &error));
		g_assert_no_error(error);
		g_assert_true(json_parser_load_from_data(parser, text, -1, &error));
		g_assert_no_error(error);
		json_object_set_int_member(
			json_node_get_object(json_parser_get_root(parser)),
			"expires_at", 1);
		json_generator_set_root(generator, json_parser_get_root(parser));
		out = json_generator_to_data(generator, NULL);
		g_assert_true(clawt_write_file_atomic(side_path, out, -1, 0600,
		                                      FALSE, &error));
		g_assert_no_error(error);
	}

	secrets = g_path_get_dirname(token_file);
	memset(&refresh, 0, sizeof(refresh));
	refresh.dir = secrets;
	refresh.context = fixture.context;
	thread = g_thread_new("matrix-refresh", refresh_thread, &refresh);

	while (!g_atomic_int_get(&refresh.done))
		g_main_context_iteration(fixture.context, TRUE);

	g_thread_join(thread);
	g_assert_no_error(refresh.error);
	g_assert_true(refresh.ok);
	assert_file_is(token_file, SECRET_NEW);
	assert_mode_0600(side_path);
	{
		g_autofree gchar *side = NULL;

		g_assert_true(g_file_get_contents(side_path, &side, NULL, NULL));
		g_assert_nonnull(strstr(side, SECRET_REFRESH));
		g_assert_null(strstr(side, SECRET_NEW));
	}

	fixture_teardown(&fixture);
}

int
main(int argc, char **argv)
{
	clawt_test_init(&argc, &argv);
	g_test_add_func("/matrix/sso/round-trip", test_round_trip);

	return g_test_run();
}
