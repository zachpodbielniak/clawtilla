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
#include "clawt-test-stall.h"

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
	gboolean      hold_refresh;   /* park the next refresh POST */
	SoupServerMessage *held;      /* the parked refresh POST */
} Fixture;

typedef struct {
	gchar        *url;
	GMainContext *context;
	GThread      *thread;
	gint          status;
	gint          done;
} HttpProbe;

typedef struct {
	const gchar        *dir;
	const gchar *const *basenames;
	GMainContext       *context;
	gboolean            ok;
	GError             *error;
	gint                done;
} RefreshProbe;

/* The fixture integration is named home, so this is its access file. */
static const gchar *const HOME_BASENAMES[] = {
	"home-matrix-token",
	NULL
};

static const gchar *const OTHER_BASENAMES[] = {
	"other-matrix-token",
	NULL
};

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

		/*
		 * Parked: the test answers it later, after it has done what
		 * it wants to race with the request in flight.
		 */
		if (g_strcmp0(grant, "refresh_token") == 0 &&
		    fixture->hold_refresh) {
			fixture->hold_refresh = FALSE;
			fixture->held = message;
			soup_server_message_pause(message);
			return;
		}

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
	                                            probe->basenames,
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
	refresh.basenames = HOME_BASENAMES;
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

/* The main loop keeps dispatching while a slow token write is in flight. */
typedef struct {
	gint     ticks;
	gint     ticks_at_done;
	gboolean done;
	gboolean ok;
	gchar   *user_id;
	gchar   *token_path;
	GError  *error;
} StoreWait;

static gboolean
store_tick(gpointer data)
{
	StoreWait *wait = data;

	wait->ticks++;

	return G_SOURCE_CONTINUE;
}

static void
on_store_done(GObject *source, GAsyncResult *result, gpointer user_data)
{
	StoreWait *wait = user_data;

	(void)source;
	wait->ticks_at_done = wait->ticks;
	wait->ok = clawt_daemon_matrix_store_finish(result, &wait->user_id,
	                                            NULL, &wait->token_path,
	                                            &wait->error);
	wait->done = TRUE;
}

static void
test_store_keeps_the_loop(void)
{
	Fixture fixture;
	ClawtMatrixLogin *session;
	StoreWait wait;
	GSource *timer;
	g_autofree gchar *side = NULL;

	memset(&fixture, 0, sizeof(fixture));
	memset(&wait, 0, sizeof(wait));
	fixture_setup(&fixture);

	session = g_new0(ClawtMatrixLogin, 1);
	session->user_id = g_strdup(USER_ID);
	session->device_id = g_strdup(DEVICE_ID);
	session->access_token = g_strdup("syt_SLOW_477");

	timer = g_timeout_source_new(5);
	g_source_set_callback(timer, store_tick, &wait, NULL);
	g_source_attach(timer, fixture.context);

	clawt_daemon_matrix_store_set_delay_ms(200);
	clawt_daemon_matrix_store_async(fixture.daemon, "home", NULL,
	                                fixture.base, session, NULL, NULL, NULL,
	                                on_store_done, &wait);
	clawt_matrix_login_free(session);

	while (!wait.done)
		g_main_context_iteration(fixture.context, TRUE);

	g_source_destroy(timer);
	g_source_unref(timer);
	clawt_daemon_matrix_store_set_delay_ms(0);

	/*
	 * 200 ms on a 5 ms timer is about forty ticks. A store that blocked
	 * the context would leave one at most: the timer can only run once
	 * the blocking write has returned.
	 */
	g_assert_cmpint(wait.ticks_at_done, >=, 10);
	g_assert_true(wait.ok);
	g_assert_no_error(wait.error);
	g_assert_cmpstr(wait.user_id, ==, USER_ID);
	assert_file_is(wait.token_path, "syt_SLOW_477");
	side = g_strdup_printf("%s.refresh", wait.token_path);
	g_assert_false(g_file_test(side, G_FILE_TEST_EXISTS));

	g_free(wait.user_id);
	g_free(wait.token_path);
	g_clear_error(&wait.error);
	fixture_teardown(&fixture);
}

/*
 * An OIDC sidecar must not outlive a later password login on the same
 * name.  The refresh worker would otherwise write the old account's
 * token back over the new one.
 */
static void
test_a_password_login_drops_the_old_sidecar(void)
{
	Fixture fixture;
	ClawtMatrixLogin *session;
	StoreWait wait;
	g_autofree gchar *token_path = NULL;
	g_autofree gchar *side = NULL;
	g_autofree gchar *endpoint = NULL;
	g_autofree gchar *secrets = NULL;
	RefreshProbe refresh;
	GThread *thread;

	memset(&fixture, 0, sizeof(fixture));
	fixture_setup(&fixture);
	endpoint = g_strdup_printf("%s/token", fixture.base);

	session = g_new0(ClawtMatrixLogin, 1);
	session->user_id = g_strdup(USER_ID);
	session->device_id = g_strdup(DEVICE_ID);
	session->access_token = g_strdup("syt_OIDC_477");
	session->refresh_token = g_strdup(SECRET_REFRESH);
	session->expires_at = 1;
	memset(&wait, 0, sizeof(wait));
	clawt_daemon_matrix_store_async(fixture.daemon, "home", NULL,
	                                fixture.base, session, endpoint,
	                                "cid_477", fixture.base, on_store_done,
	                                &wait);
	clawt_matrix_login_free(session);
	while (!wait.done)
		g_main_context_iteration(fixture.context, TRUE);
	g_assert_true(wait.ok);
	g_assert_no_error(wait.error);
	token_path = g_steal_pointer(&wait.token_path);
	g_free(wait.user_id);
	g_clear_error(&wait.error);
	assert_file_is(token_path, "syt_OIDC_477");
	side = g_strdup_printf("%s.refresh", token_path);
	g_assert_true(g_file_test(side, G_FILE_TEST_EXISTS));

	session = g_new0(ClawtMatrixLogin, 1);
	session->user_id = g_strdup(USER_ID);
	session->device_id = g_strdup(DEVICE_ID);
	session->access_token = g_strdup("syt_PASSWORD_477");
	memset(&wait, 0, sizeof(wait));
	clawt_daemon_matrix_store_async(fixture.daemon, "home", NULL,
	                                fixture.base, session, NULL, NULL, NULL,
	                                on_store_done, &wait);
	clawt_matrix_login_free(session);
	while (!wait.done)
		g_main_context_iteration(fixture.context, TRUE);
	g_assert_true(wait.ok);
	g_assert_no_error(wait.error);
	assert_file_is(token_path, "syt_PASSWORD_477");
	g_free(wait.user_id);
	g_free(wait.token_path);
	g_clear_error(&wait.error);

	secrets = g_path_get_dirname(token_path);
	memset(&refresh, 0, sizeof(refresh));
	refresh.dir = secrets;
	refresh.basenames = HOME_BASENAMES;
	refresh.context = fixture.context;
	thread = g_thread_new("matrix-refresh", refresh_thread, &refresh);
	while (!g_atomic_int_get(&refresh.done))
		g_main_context_iteration(fixture.context, TRUE);
	g_thread_join(thread);
	g_assert_no_error(refresh.error);
	g_assert_true(refresh.ok);
	assert_file_is(token_path, "syt_PASSWORD_477");

	fixture_teardown(&fixture);
}

/* An expired OIDC login. The mock token endpoint would mint SECRET_NEW. */
static void
store_expired_oidc(Fixture *fixture, const gchar *agent_id,
                   const gchar *token, StoreWait *wait)
{
	ClawtMatrixLogin *session;
	g_autofree gchar *endpoint = NULL;

	endpoint = g_strdup_printf("%s/token", fixture->base);
	session = g_new0(ClawtMatrixLogin, 1);
	session->user_id = g_strdup(USER_ID);
	session->device_id = g_strdup(DEVICE_ID);
	session->access_token = g_strdup(token);
	session->refresh_token = g_strdup(SECRET_REFRESH);
	session->expires_at = 1;
	memset(wait, 0, sizeof(*wait));
	clawt_daemon_matrix_store_async(fixture->daemon, "home", agent_id,
	                                fixture->base, session, endpoint,
	                                "cid_477", fixture->base, on_store_done,
	                                wait);
	clawt_matrix_login_free(session);

	while (!wait->done)
		g_main_context_iteration(fixture->context, TRUE);
}

static void
refresh_and_join(Fixture *fixture, const gchar *dir,
                 const gchar *const *basenames, RefreshProbe *refresh)
{
	GThread *thread;

	memset(refresh, 0, sizeof(*refresh));
	refresh->dir = dir;
	refresh->basenames = basenames;
	refresh->context = fixture->context;
	thread = g_thread_new("matrix-refresh", refresh_thread, refresh);

	while (!g_atomic_int_get(&refresh->done))
		g_main_context_iteration(fixture->context, TRUE);

	g_thread_join(thread);
}

/*
 * The unlink is queued after the reply. A short timer keeps the context
 * iterating until the worker has removed both files.
 */
static gboolean
gone_tick(gpointer data)
{
	gint *ticks = data;

	(*ticks)++;

	return G_SOURCE_CONTINUE;
}

static void
assert_files_gone(GMainContext *context, const gchar *access,
                  const gchar *side)
{
	GSource *timer;
	gint ticks = 0;

	timer = g_timeout_source_new(5);
	g_source_set_callback(timer, gone_tick, &ticks, NULL);
	g_source_attach(timer, context);

	while ((g_file_test(access, G_FILE_TEST_EXISTS) ||
	        (side != NULL && g_file_test(side, G_FILE_TEST_EXISTS))) &&
	       ticks < 400)
		g_main_context_iteration(context, TRUE);

	g_source_destroy(timer);
	g_source_unref(timer);
	g_assert_cmpint(ticks, <, 400);
	g_assert_false(g_file_test(access, G_FILE_TEST_EXISTS));

	if (side != NULL)
		g_assert_false(g_file_test(side, G_FILE_TEST_EXISTS));
}

/*
 * A sidecar the config does not name must not be refreshed. The mock is
 * up, so a worker that still POSTs would replace the access file with
 * SECRET_NEW. A dead endpoint would leave the old file either way.
 */
static void
test_refresh_skips_an_unnamed_sidecar(void)
{
	Fixture fixture;
	StoreWait wait;
	RefreshProbe refresh;
	g_autofree gchar *token = NULL;
	g_autofree gchar *secrets = NULL;
	guint posts;

	memset(&fixture, 0, sizeof(fixture));
	fixture_setup(&fixture);
	store_expired_oidc(&fixture, NULL, "syt_OIDC_477", &wait);
	g_assert_true(wait.ok);
	g_assert_no_error(wait.error);
	token = g_steal_pointer(&wait.token_path);
	g_free(wait.user_id);
	g_clear_error(&wait.error);
	posts = fixture.token_posts;
	secrets = g_path_get_dirname(token);
	refresh_and_join(&fixture, secrets, OTHER_BASENAMES, &refresh);
	g_assert_no_error(refresh.error);
	g_assert_true(refresh.ok);
	assert_file_is(token, "syt_OIDC_477");
	g_assert_cmpuint(fixture.token_posts, ==, posts);
	g_clear_error(&refresh.error);
	fixture_teardown(&fixture);
}

/* NULL is not "every sidecar". It names nothing. */
static void
test_refresh_null_list_refreshes_nothing(void)
{
	Fixture fixture;
	StoreWait wait;
	RefreshProbe refresh;
	g_autofree gchar *token = NULL;
	g_autofree gchar *secrets = NULL;
	guint posts;

	memset(&fixture, 0, sizeof(fixture));
	fixture_setup(&fixture);
	store_expired_oidc(&fixture, NULL, "syt_OIDC_477", &wait);
	g_assert_true(wait.ok);
	g_assert_no_error(wait.error);
	token = g_steal_pointer(&wait.token_path);
	g_free(wait.user_id);
	g_clear_error(&wait.error);
	posts = fixture.token_posts;
	secrets = g_path_get_dirname(token);
	refresh_and_join(&fixture, secrets, NULL, &refresh);
	g_assert_no_error(refresh.error);
	g_assert_true(refresh.ok);
	assert_file_is(token, "syt_OIDC_477");
	g_assert_cmpuint(fixture.token_posts, ==, posts);
	g_clear_error(&refresh.error);
	fixture_teardown(&fixture);
}

/* The blocking unlink, called the way a worker calls it. */
static void
test_forget_files_removes_both(void)
{
	g_autofree gchar *dir = NULL;
	g_autofree gchar *access = NULL;
	g_autofree gchar *side = NULL;
	const gchar *paths[3];
	g_autoptr(GError) error = NULL;

	dir = g_dir_make_tmp("clawt-matrix-forget-XXXXXX", &error);
	g_assert_no_error(error);
	g_assert_nonnull(dir);
	access = g_build_filename(dir, "home-matrix-token", NULL);
	side = g_strdup_printf("%s.refresh", access);
	g_assert_true(g_file_set_contents(access, "syt_FORGET_477", -1, &error));
	g_assert_no_error(error);
	g_assert_true(g_file_set_contents(side, "{}", -1, &error));
	g_assert_no_error(error);
	paths[0] = access;
	paths[1] = side;
	paths[2] = NULL;
	clawt_daemon_matrix_forget_files(paths);
	g_assert_false(g_file_test(access, G_FILE_TEST_EXISTS));
	g_assert_false(g_file_test(side, G_FILE_TEST_EXISTS));
	g_assert_cmpint(g_rmdir(dir), ==, 0);
}

/* Removing the integration deletes the access file and the sidecar. */
static void
test_integration_remove_drops_the_pair(void)
{
	Fixture fixture;
	StoreWait wait;
	g_autofree gchar *token = NULL;
	g_autofree gchar *side = NULL;
	JsonNode *reply;

	memset(&fixture, 0, sizeof(fixture));
	fixture_setup(&fixture);
	store_expired_oidc(&fixture, NULL, "syt_OIDC_477", &wait);
	g_assert_true(wait.ok);
	g_assert_no_error(wait.error);
	token = g_steal_pointer(&wait.token_path);
	g_free(wait.user_id);
	g_clear_error(&wait.error);
	side = g_strdup_printf("%s.refresh", token);
	g_assert_true(g_file_test(side, G_FILE_TEST_EXISTS));
	reply = ask(&fixture, "integration.remove",
	            clawt_ipc_payload_new("name", "home", NULL));
	json_node_unref(reply);
	assert_files_gone(fixture.context, token, side);
	fixture_teardown(&fixture);
}

/*
 * An agent that shares the integration file must not take it with it.
 * An agent that has its own file loses that file and its sidecar, and
 * the integration file stays.
 */
static void
test_agent_remove_drops_only_its_file(void)
{
	Fixture fixture;
	StoreWait wait;
	g_autofree gchar *shared = NULL;
	g_autofree gchar *shared_side = NULL;
	g_autofree gchar *own = NULL;
	g_autofree gchar *own_side = NULL;
	g_autoptr(GError) error = NULL;
	JsonNode *reply;

	memset(&fixture, 0, sizeof(fixture));
	fixture_setup(&fixture);
	store_expired_oidc(&fixture, NULL, "syt_OIDC_477", &wait);
	g_assert_true(wait.ok);
	g_assert_no_error(wait.error);
	shared = g_steal_pointer(&wait.token_path);
	g_free(wait.user_id);
	g_clear_error(&wait.error);
	shared_side = g_strdup_printf("%s.refresh", shared);
	g_assert_nonnull(clawt_config_add_agent(fixture.daemon->config,
	                                        "researcher", &error));
	g_assert_no_error(error);
	reply = ask(&fixture, "agent.remove",
	            clawt_ipc_payload_new("agent", "researcher", NULL));
	json_node_unref(reply);
	assert_file_is(shared, "syt_OIDC_477");
	g_assert_true(g_file_test(shared_side, G_FILE_TEST_EXISTS));

	g_assert_nonnull(clawt_config_add_agent(fixture.daemon->config,
	                                        "researcher", &error));
	g_assert_no_error(error);
	store_expired_oidc(&fixture, "researcher", "syt_AGENT_477", &wait);
	g_assert_true(wait.ok);
	g_assert_no_error(wait.error);
	own = g_steal_pointer(&wait.token_path);
	g_free(wait.user_id);
	g_clear_error(&wait.error);
	own_side = g_strdup_printf("%s.refresh", own);
	g_assert_true(g_str_has_suffix(own, "home-researcher-matrix-token"));
	g_assert_true(g_file_test(own_side, G_FILE_TEST_EXISTS));
	assert_file_is(shared, "syt_OIDC_477");
	reply = ask(&fixture, "agent.remove",
	            clawt_ipc_payload_new("agent", "researcher", NULL));
	json_node_unref(reply);
	assert_files_gone(fixture.context, own, own_side);
	assert_file_is(shared, "syt_OIDC_477");
	g_assert_true(g_file_test(shared_side, G_FILE_TEST_EXISTS));
	fixture_teardown(&fixture);
}

/* A second loopback server. A hit means the refresh token was sent. */
static guint stolen_hits;

static void
stolen_handler(SoupServer *server, SoupServerMessage *message,
               const char *path, GHashTable *query, gpointer user_data)
{
	(void)server;
	(void)path;
	(void)query;
	(void)user_data;

	stolen_hits++;
	respond_json(message, 200,
	             "{\"access_token\":\"syt_STOLEN_477\","
	             "\"token_type\":\"Bearer\",\"expires_in\":3600}");
}

/*
 * The sidecar names the real issuer and a token endpoint on another
 * origin. The other origin is up and would mint a new access token, so
 * a refresh that still POSTs cannot hide as a failed request.
 */
static void
test_refresh_refuses_a_tampered_endpoint(void)
{
	Fixture fixture;
	StoreWait wait;
	RefreshProbe refresh;
	g_autoptr(SoupServer) stolen = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *token = NULL;
	g_autofree gchar *side = NULL;
	g_autofree gchar *secrets = NULL;
	g_autofree gchar *stolen_base = NULL;
	g_autofree gchar *body = NULL;
	GSList *uris;
	guint posts;

	memset(&fixture, 0, sizeof(fixture));
	fixture_setup(&fixture);
	stolen_hits = 0;
	stolen = soup_server_new(NULL, NULL);
	soup_server_add_handler(stolen, NULL, stolen_handler, NULL, NULL);
	g_assert_true(soup_server_listen_local(stolen, 0,
	                                       SOUP_SERVER_LISTEN_IPV4_ONLY,
	                                       &error));
	g_assert_no_error(error);
	uris = soup_server_get_uris(stolen);
	stolen_base = g_strdup_printf("http://127.0.0.1:%d",
	                              g_uri_get_port(uris->data));
	g_slist_free_full(uris, (GDestroyNotify)g_uri_unref);

	store_expired_oidc(&fixture, NULL, "syt_OIDC_477", &wait);
	g_assert_true(wait.ok);
	g_assert_no_error(wait.error);
	token = g_steal_pointer(&wait.token_path);
	g_free(wait.user_id);
	g_clear_error(&wait.error);
	side = g_strdup_printf("%s.refresh", token);
	body = g_strdup_printf(
		"{\"refresh_token\":\"%s\",\"expires_at\":1,"
		"\"token_endpoint\":\"%s/token\","
		"\"client_id\":\"cid_477\","
		"\"issuer\":\"%s\"}",
		SECRET_REFRESH, stolen_base, fixture.base);
	g_assert_true(clawt_write_file_atomic(side, body, -1, 0600, FALSE,
	                                      &error));
	g_assert_no_error(error);
	posts = fixture.token_posts;
	secrets = g_path_get_dirname(token);
	g_test_expect_message("Clawtilla", G_LOG_LEVEL_WARNING,
	                      "*token endpoint does not match its issuer*");
	refresh_and_join(&fixture, secrets, HOME_BASENAMES, &refresh);
	g_test_assert_expected_messages();
	g_assert_no_error(refresh.error);
	g_assert_true(refresh.ok);
	assert_file_is(token, "syt_OIDC_477");
	g_assert_cmpuint(stolen_hits, ==, 0);
	g_assert_cmpuint(fixture.token_posts, ==, posts);
	g_clear_error(&refresh.error);
	fixture_teardown(&fixture);
}

/* Overwrites the fixture's sidecar with @body, as a 0600 file. */
static void
write_sidecar(const gchar *side, const gchar *body)
{
	g_autoptr(GError) error = NULL;

	g_assert_true(clawt_write_file_atomic(side, body, -1, 0600, FALSE,
	                                      &error));
	g_assert_no_error(error);
}

/*
 * A sidecar written before the issuer was stored has none. It is not
 * trusted for its token endpoint: refused, logged, and nothing is sent.
 */
static void
test_refresh_refuses_a_sidecar_with_no_issuer(void)
{
	Fixture fixture;
	StoreWait wait;
	RefreshProbe refresh;
	g_autofree gchar *token = NULL;
	g_autofree gchar *side = NULL;
	g_autofree gchar *secrets = NULL;
	g_autofree gchar *body = NULL;
	guint posts;

	memset(&fixture, 0, sizeof(fixture));
	fixture_setup(&fixture);
	store_expired_oidc(&fixture, NULL, "syt_OIDC_477", &wait);
	g_assert_true(wait.ok);
	token = g_steal_pointer(&wait.token_path);
	g_free(wait.user_id);
	g_clear_error(&wait.error);
	side = g_strdup_printf("%s.refresh", token);
	body = g_strdup_printf(
		"{\"refresh_token\":\"%s\",\"expires_at\":1,"
		"\"token_endpoint\":\"%s/token\",\"client_id\":\"cid_477\"}",
		SECRET_REFRESH, fixture.base);
	write_sidecar(side, body);
	posts = fixture.token_posts;
	secrets = g_path_get_dirname(token);
	g_test_expect_message("Clawtilla", G_LOG_LEVEL_WARNING,
	                      "*token endpoint does not match its issuer*");
	refresh_and_join(&fixture, secrets, HOME_BASENAMES, &refresh);
	g_test_assert_expected_messages();
	g_assert_no_error(refresh.error);
	g_assert_true(refresh.ok);
	assert_file_is(token, "syt_OIDC_477");
	g_assert_cmpuint(fixture.token_posts, ==, posts);
	fixture_teardown(&fixture);
}

/*
 * Every member the wrong type. A sidecar is a file on disk, so it is
 * hostile input: reading it must be an ordinary miss -- here "no token
 * endpoint" -- and never a json-glib critical, which make test treats
 * as fatal.
 */
static void
test_a_sidecar_of_wrong_types_is_a_miss(void)
{
	Fixture fixture;
	StoreWait wait;
	RefreshProbe refresh;
	g_autofree gchar *token = NULL;
	g_autofree gchar *side = NULL;
	g_autofree gchar *secrets = NULL;
	guint posts;

	memset(&fixture, 0, sizeof(fixture));
	fixture_setup(&fixture);
	store_expired_oidc(&fixture, NULL, "syt_OIDC_477", &wait);
	g_assert_true(wait.ok);
	token = g_steal_pointer(&wait.token_path);
	g_free(wait.user_id);
	g_clear_error(&wait.error);
	side = g_strdup_printf("%s.refresh", token);
	write_sidecar(side,
	              "{\"refresh_token\":\"" SECRET_REFRESH "\","
	              "\"expires_at\":1,"
	              "\"token_endpoint\":{\"url\":1},"
	              "\"client_id\":[1,2],"
	              "\"issuer\":null}");
	posts = fixture.token_posts;
	secrets = g_path_get_dirname(token);
	g_test_expect_message("Clawtilla", G_LOG_LEVEL_WARNING,
	                      "*has no client id or token endpoint*");
	refresh_and_join(&fixture, secrets, HOME_BASENAMES, &refresh);
	g_test_assert_expected_messages();
	g_assert_true(refresh.ok);

	/* A refresh token that is not a string is no refresh token. */
	write_sidecar(side,
	              "{\"refresh_token\":12,\"expires_at\":\"soon\","
	              "\"token_endpoint\":true,\"client_id\":1.5,"
	              "\"issuer\":[]}");
	refresh_and_join(&fixture, secrets, HOME_BASENAMES, &refresh);
	g_assert_true(refresh.ok);
	assert_file_is(token, "syt_OIDC_477");
	g_assert_cmpuint(fixture.token_posts, ==, posts);
	fixture_teardown(&fixture);
}

/*
 * The sidecar is written by hand now, not by json-glib, so its escaping
 * is ours. A refresh token with quotes, backslashes and control bytes
 * comes back from a real JSON parser exactly as it went in.
 */
static void
test_the_sidecar_escapes_what_it_stores(void)
{
	Fixture fixture;
	ClawtMatrixLogin *session;
	StoreWait wait;
	g_autofree gchar *side = NULL;
	g_autofree gchar *text = NULL;
	g_autofree gchar *endpoint = NULL;
	g_autoptr(JsonParser) parser = json_parser_new();
	g_autoptr(GError) error = NULL;
	static const gchar odd[] = "rft_\"quoted\"\\back\nline\t\001\037end\xc3\xa9";
	JsonObject *object;

	memset(&fixture, 0, sizeof(fixture));
	fixture_setup(&fixture);
	endpoint = g_strdup_printf("%s/token", fixture.base);
	session = g_new0(ClawtMatrixLogin, 1);
	session->user_id = g_strdup(USER_ID);
	session->access_token = g_strdup("syt_ODD_477");
	session->refresh_token = g_strdup(odd);
	session->expires_at = 1234;
	memset(&wait, 0, sizeof(wait));
	clawt_daemon_matrix_store_async(fixture.daemon, "home", NULL,
	                                fixture.base, session, endpoint,
	                                "cid \"477\"", fixture.base,
	                                on_store_done, &wait);
	clawt_matrix_login_free(session);
	while (!wait.done)
		g_main_context_iteration(fixture.context, TRUE);
	g_assert_true(wait.ok);
	side = g_strdup_printf("%s.refresh", wait.token_path);
	g_assert_true(g_file_get_contents(side, &text, NULL, &error));
	g_assert_no_error(error);
	g_assert_true(json_parser_load_from_data(parser, text, -1, &error));
	g_assert_no_error(error);
	object = json_node_get_object(json_parser_get_root(parser));
	g_assert_cmpstr(json_object_get_string_member(object, "refresh_token"),
	                ==, odd);
	g_assert_cmpstr(json_object_get_string_member(object, "client_id"),
	                ==, "cid \"477\"");
	g_assert_cmpstr(json_object_get_string_member(object, "issuer"),
	                ==, fixture.base);
	g_assert_cmpint(json_object_get_int_member(object, "expires_at"), ==,
	                1234);
	g_free(wait.user_id);
	g_free(wait.token_path);
	g_clear_error(&wait.error);
	fixture_teardown(&fixture);
}

typedef struct {
	Fixture      *fixture;
	RefreshProbe  refresh;
	GThread      *thread;
} RaceRun;

/* Starts the refresh and runs the context until its POST is parked. */
static void
race_start(Fixture *fixture, const gchar *secrets, RaceRun *run)
{
	memset(run, 0, sizeof(*run));
	run->fixture = fixture;
	run->refresh.dir = secrets;
	run->refresh.basenames = HOME_BASENAMES;
	run->refresh.context = fixture->context;
	fixture->hold_refresh = TRUE;
	run->thread = g_thread_new("matrix-refresh", refresh_thread,
	                           &run->refresh);

	while (fixture->held == NULL)
		g_main_context_iteration(fixture->context, TRUE);
}

/* Answers the parked POST with SECRET_NEW and waits for the worker. */
static void
race_finish(RaceRun *run)
{
	Fixture *fixture = run->fixture;
	g_autofree gchar *json = NULL;

	json = g_strdup_printf(
		"{\"access_token\":\"%s\",\"refresh_token\":\"rft_ROTATED_477\","
		"\"token_type\":\"Bearer\",\"expires_in\":3600}",
		SECRET_NEW);
	respond_json(fixture->held, 200, json);
	soup_server_message_unpause(fixture->held);
	fixture->held = NULL;

	while (!g_atomic_int_get(&run->refresh.done))
		g_main_context_iteration(fixture->context, TRUE);

	g_thread_join(run->thread);
	g_assert_no_error(run->refresh.error);
	g_assert_true(run->refresh.ok);
}

/*
 * The refresh POST is in flight when a sign-in lands. The answer to the
 * POST belongs to the old login: writing it would put the old account
 * back over the new one. Twice: a password sign-in (the sidecar goes
 * away) and an OIDC sign-in (the sidecar names a new refresh token).
 */
static void
test_a_refresh_in_flight_loses_to_a_sign_in(void)
{
	Fixture fixture;
	StoreWait wait;
	RaceRun run;
	ClawtMatrixLogin *session;
	g_autofree gchar *token = NULL;
	g_autofree gchar *side = NULL;
	g_autofree gchar *secrets = NULL;
	g_autofree gchar *text = NULL;
	g_autofree gchar *endpoint = NULL;

	memset(&fixture, 0, sizeof(fixture));
	fixture_setup(&fixture);
	endpoint = g_strdup_printf("%s/token", fixture.base);
	store_expired_oidc(&fixture, NULL, "syt_OIDC_477", &wait);
	g_assert_true(wait.ok);
	token = g_steal_pointer(&wait.token_path);
	g_free(wait.user_id);
	g_clear_error(&wait.error);
	side = g_strdup_printf("%s.refresh", token);
	secrets = g_path_get_dirname(token);

	/* 1. A password sign-in while the POST is out. */
	race_start(&fixture, secrets, &run);
	session = g_new0(ClawtMatrixLogin, 1);
	session->user_id = g_strdup(USER_ID);
	session->access_token = g_strdup("syt_PASSWORD_477");
	memset(&wait, 0, sizeof(wait));
	clawt_daemon_matrix_store_async(fixture.daemon, "home", NULL,
	                                fixture.base, session, NULL, NULL, NULL,
	                                on_store_done, &wait);
	clawt_matrix_login_free(session);
	while (!wait.done)
		g_main_context_iteration(fixture.context, TRUE);
	g_assert_true(wait.ok);
	g_free(wait.user_id);
	g_free(wait.token_path);
	g_clear_error(&wait.error);
	race_finish(&run);
	assert_file_is(token, "syt_PASSWORD_477");
	g_assert_false(g_file_test(side, G_FILE_TEST_EXISTS));

	/* 2. An OIDC sign-in, with a new refresh token, while the POST is out. */
	store_expired_oidc(&fixture, NULL, "syt_OIDC_477", &wait);
	g_assert_true(wait.ok);
	g_free(wait.user_id);
	g_free(wait.token_path);
	g_clear_error(&wait.error);
	race_start(&fixture, secrets, &run);
	session = g_new0(ClawtMatrixLogin, 1);
	session->user_id = g_strdup(USER_ID);
	session->access_token = g_strdup("syt_SECOND_477");
	session->refresh_token = g_strdup("rft_SECOND_477");
	session->expires_at = 1;
	memset(&wait, 0, sizeof(wait));
	clawt_daemon_matrix_store_async(fixture.daemon, "home", NULL,
	                                fixture.base, session, endpoint,
	                                "cid_477", fixture.base, on_store_done,
	                                &wait);
	clawt_matrix_login_free(session);
	while (!wait.done)
		g_main_context_iteration(fixture.context, TRUE);
	g_assert_true(wait.ok);
	g_free(wait.user_id);
	g_free(wait.token_path);
	g_clear_error(&wait.error);
	race_finish(&run);
	assert_file_is(token, "syt_SECOND_477");
	g_assert_true(g_file_get_contents(side, &text, NULL, NULL));
	g_assert_nonnull(strstr(text, "rft_SECOND_477"));
	g_assert_null(strstr(text, "rft_ROTATED_477"));
	fixture_teardown(&fixture);
}

/*
 * The token endpoint (same origin as the stored issuer) answers the
 * refresh with 300 KiB and stalls. The worker gives up within the cap
 * instead of waiting for the rest, and the files stay as they were.
 */
static void
test_an_oversize_refresh_answer_is_refused(void)
{
	Fixture fixture;
	StoreWait wait;
	RefreshProbe refresh;
	ClawtTestStall *stall;
	g_autofree gchar *token = NULL;
	g_autofree gchar *side = NULL;
	g_autofree gchar *secrets = NULL;
	g_autofree gchar *body = NULL;
	g_autofree gchar *stall_base = NULL;
	gint64 started;

	memset(&fixture, 0, sizeof(fixture));
	fixture_setup(&fixture);
	store_expired_oidc(&fixture, NULL, "syt_OIDC_477", &wait);
	g_assert_true(wait.ok);
	token = g_steal_pointer(&wait.token_path);
	g_free(wait.user_id);
	g_clear_error(&wait.error);
	side = g_strdup_printf("%s.refresh", token);
	stall = clawt_test_stall_start("/token", TRUE, 300 * 1024);
	stall_base = clawt_test_stall_base(stall);
	body = g_strdup_printf(
		"{\"refresh_token\":\"%s\",\"expires_at\":1,"
		"\"token_endpoint\":\"%s/token\",\"client_id\":\"cid_477\","
		"\"issuer\":\"%s\"}",
		SECRET_REFRESH, stall_base, stall_base);
	write_sidecar(side, body);
	secrets = g_path_get_dirname(token);
	started = g_get_monotonic_time();
	g_test_expect_message("Clawtilla", G_LOG_LEVEL_WARNING,
	                      "*failed (the response is larger than*");
	refresh_and_join(&fixture, secrets, HOME_BASENAMES, &refresh);
	g_test_assert_expected_messages();
	clawt_test_stall_stop(stall);
	g_assert_cmpint(g_get_monotonic_time() - started, <,
	                5 * G_USEC_PER_SEC);
	g_assert_true(refresh.ok);
	assert_file_is(token, "syt_OIDC_477");
	{
		g_autofree gchar *text = NULL;

		g_assert_true(g_file_get_contents(side, &text, NULL, NULL));
		g_assert_cmpstr(text, ==, body);
	}
	fixture_teardown(&fixture);
}

int
main(int argc, char **argv)
{
	clawt_test_init(&argc, &argv);
	g_test_add_func("/matrix/sso/round-trip", test_round_trip);
	g_test_add_func("/matrix/sso/store-keeps-the-loop",
	                test_store_keeps_the_loop);
	g_test_add_func("/matrix/sso/password-drops-sidecar",
	                test_a_password_login_drops_the_old_sidecar);
	g_test_add_func("/matrix/sso/refresh-skips-unnamed",
	                test_refresh_skips_an_unnamed_sidecar);
	g_test_add_func("/matrix/sso/refresh-null-list",
	                test_refresh_null_list_refreshes_nothing);
	g_test_add_func("/matrix/sso/forget-files",
	                test_forget_files_removes_both);
	g_test_add_func("/matrix/sso/integration-remove-drops-pair",
	                test_integration_remove_drops_the_pair);
	g_test_add_func("/matrix/sso/agent-remove-drops-own-file",
	                test_agent_remove_drops_only_its_file);
	g_test_add_func("/matrix/sso/refresh-tampered-endpoint",
	                test_refresh_refuses_a_tampered_endpoint);
	g_test_add_func("/matrix/sso/refresh-no-issuer",
	                test_refresh_refuses_a_sidecar_with_no_issuer);
	g_test_add_func("/matrix/sso/sidecar-wrong-types",
	                test_a_sidecar_of_wrong_types_is_a_miss);
	g_test_add_func("/matrix/sso/sidecar-escaping",
	                test_the_sidecar_escapes_what_it_stores);
	g_test_add_func("/matrix/sso/refresh-race",
	                test_a_refresh_in_flight_loses_to_a_sign_in);
	g_test_add_func("/matrix/sso/refresh-oversize",
	                test_an_oversize_refresh_answer_is_refused);

	return g_test_run();
}
