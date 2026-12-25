/*
 * test-secret-doors.c - No door waits on the loop for its secret
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * Every place in the daemon that needs a credential of its own, one row
 * each: a request, a tool, a timer.  Each credential is a program that
 * waits, for up to five seconds, for a file that a timer on the daemon's
 * own loop makes after 300 ms.  A door that waits on that loop holds the
 * timer back and the program gives up, so a secret that reached the other
 * end at all is one the loop ran under; and the ticks of a timer that has
 * nothing to do with any of it are counted.
 *
 * And once more with a program that fails: the door says that, and sends
 * nothing without the secret it was told to use.
 *
 * A trigger's signature check needs a listener, and is in
 * test-webhook-ingress.c.
 *
 * Hermetic: the providers are one mock server on a unix socket.  The two
 * whose client makes its own session are pointed at a loopback port that
 * nothing listens on.
 */

#include "clawtilla.h"
#include "clawt-test-util.h"
#include "core/clawt-daemon-private.h"

#include <gio/gunixsocketaddress.h>
#include <glib/gstdio.h>
#include <libsoup/soup.h>
#include <string.h>

#define SECRET "s3cret-value"

/* A sign-in nobody ever approves. */
#define DEVICE_CODE \
	"{\"device_code\":\"dc\",\"user_code\":\"AB-CD\"," \
	"\"verification_uri\":\"https://provider.example/device\"," \
	"\"expires_in\":900,\"interval\":1}"
#define PENDING "{\"error\":\"authorization_pending\"}"

typedef struct _Fixture Fixture;

struct _Fixture {
	gchar          *dir;
	gchar          *release;
	GMainContext   *context;
	ClawtDaemon    *daemon;
	SoupServer     *server;
	SoupSession    *session;
	ClawtClient    *client;
	GString        *seen;      /* what reached the mock: auth, then body */
	guint           ticks;
	gboolean        done;
	gchar          *text;      /* the answer, or the refusal */
	GLogLevelFlags  fatal;
	guint           handler;
	gboolean        device;      /* the mock knows the device grant */
	guint           polls;       /* and was asked this often about one */
	void          (*at_device)(Fixture *fixture);
};

typedef struct {
	const gchar *name;
	void       (*open)(Fixture *fixture);
	gboolean     reaches_mock;  /* else judged by the answer alone */
	gboolean     says_so;       /* a failure is in its answer */
} Door;

/* ── The other end ───────────────────────────────────────────────── */

static void
mock_handler(
	SoupServer        *server,
	SoupServerMessage *message,
	const char        *path,
	GHashTable        *query,
	gpointer           user_data
){
	Fixture *fixture = user_data;
	g_autoptr(GBytes) body = soup_message_body_flatten(
		soup_server_message_get_request_body(message));
	const gchar *auth = soup_message_headers_get_one(
		soup_server_message_get_request_headers(message), "Authorization");

	(void)server;
	(void)query;

	g_string_append_printf(fixture->seen, "%s: ", path);

	/* Basic, unwrapped: the value is what is looked for. */
	if (auth != NULL && g_str_has_prefix(auth, "Basic ")) {
		gsize length = 0;
		g_autofree guchar *plain = g_base64_decode(auth + strlen("Basic "),
		                                           &length);

		g_string_append_len(fixture->seen, (const gchar *)plain,
		                    (gssize)length);
	} else if (auth != NULL)
		g_string_append(fixture->seen, auth);

	g_string_append_printf(fixture->seen, " %.*s\n",
	                       (gint)g_bytes_get_size(body),
	                       (const gchar *)g_bytes_get_data(body, NULL));

	if (fixture->device && g_str_equal(path, "/device")) {
		if (fixture->at_device != NULL)
			fixture->at_device(fixture);
		soup_server_message_set_status(message, 200, NULL);
		soup_server_message_set_response(message, "application/json",
		                                 SOUP_MEMORY_STATIC, DEVICE_CODE,
		                                 strlen(DEVICE_CODE));
		return;
	}
	if (fixture->device && g_str_equal(path, "/token")) {
		fixture->polls++;
		soup_server_message_set_status(message, 400, NULL);
		soup_server_message_set_response(message, "application/json",
		                                 SOUP_MEMORY_STATIC, PENDING,
		                                 strlen(PENDING));
		return;
	}

	soup_server_message_set_status(message, 400, NULL);
	soup_server_message_set_response(message, "application/json",
	                                 SOUP_MEMORY_STATIC,
	                                 "{\"error\":\"mock\"}", 16);
}

static SoupSession *
mock_session(
	ClawtDaemon *daemon
){
	return g_object_ref(g_object_get_data(G_OBJECT(daemon), "mock-session"));
}

/* ── The daemon ──────────────────────────────────────────────────── */

static void
quiet(
	const gchar    *domain,
	GLogLevelFlags  level,
	const gchar    *message,
	gpointer        user_data
){
	(void)domain;
	(void)level;
	(void)user_data;

	g_test_message("%s", message);
	g_assert_null(strstr(message, SECRET));
}

static void
setup(
	Fixture  *fixture,
	gboolean  works
){
	g_autoptr(GError) error = NULL;
	g_autoptr(GSocketAddress) address = NULL;
	g_autofree gchar *script = NULL;
	g_autofree gchar *text = NULL;
	g_autofree gchar *path = NULL;
	g_autofree gchar *yaml = NULL;
	g_autofree gchar *overlay = NULL;
	g_autofree gchar *mock = NULL;
	g_autofree gchar *socket = NULL;

	memset(fixture, 0, sizeof(*fixture));
	fixture->dir = g_dir_make_tmp("clawt-doors-XXXXXX", NULL);
	fixture->release = g_build_filename(fixture->dir, "release", NULL);
	fixture->seen = g_string_new(NULL);

	script = g_build_filename(fixture->dir, "secret", NULL);
	text = works
		? g_strdup_printf("#!/bin/sh\ni=0\n"
		                  "while [ ! -e '%s' ]; do\n"
		                  "    [ $i -lt 50 ] || exit 1\n"
		                  "    sleep 0.1; i=$((i + 1))\ndone\n"
		                  "echo " SECRET "\n", fixture->release)
		: g_strdup("#!/bin/sh\nexit 1\n");
	g_assert_true(g_file_set_contents(script, text, -1, NULL));
	g_assert_cmpint(g_chmod(script, 0755), ==, 0);

	overlay = g_build_filename(fixture->dir, "connectors.d", NULL);
	g_assert_cmpint(g_mkdir(overlay, 0700), ==, 0);
	path = g_build_filename(overlay, "mock.yaml", NULL);
	g_assert_true(g_file_set_contents(path,
		"connectors:\n"
		"  - id: mock\n    name: Mock\n    summary: A mock\n"
		"    category: Test\n    auth: device\n"
		"    auth_url: http://127.0.0.1/device\n"
		"    token_url: http://127.0.0.1/token\n"
		"    revoke_url: http://127.0.0.1/revoke\n"
		"    server_url: http://127.0.0.1/mcp\n", -1, NULL));
	g_free(path);

	path = g_build_filename(fixture->dir, "config.yaml", NULL);
	yaml = g_strdup_printf(
		"daemon:\n  tailscale: false\n  state_dir: \"%s/state\"\n"
		"  socket: \"%s/d.sock\"\n  automation_dir: \"%s/pods\"\n"
		"secrets:\n  dir: \"%s/secrets\"\n"
		"skills:\n  dir: \"%s/skills\"\n  extra_dirs: []\n"
		"defaults:\n  workspace_root: \"%s/agents\"\n"
		"connectors:\n  dir: \"%s\"\n"
		"mailserver:\n  mode: external\n  url: http://127.0.0.1\n"
		"  domain: agents.test\n  admin: {command: \"%s\"}\n"
		"integrations:\n"
		"  - name: forge\n    type: connector\n    provider: mock\n"
		"    client_id: cid\n    client_secret: {command: \"%s\"}\n"
		"  - name: post\n    type: agentmail\n    scope: selected\n"
		"    agents: [alpha]\n    url: http://127.0.0.1\n"
		"    admin_token: {command: \"%s\"}\n"
		"  - name: letters\n    type: stalwart\n    scope: selected\n"
		"    agents: [alpha]\n"
		"  - name: find\n    type: libresearch\n    scope: selected\n"
		"    agents: [alpha]\n    url: http://127.0.0.1:1\n"
		"    token: {command: \"%s\"}\n"
		"  - name: me\n    type: meshy\n    scope: selected\n"
		"    agents: [alpha]\n    url: http://127.0.0.1:1\n"
		"    token: {command: \"%s\"}\n"
		"agents:\n"
		"  - id: alpha\n    computer:\n      type: none\n"
		"    runtime:\n      autostart: false\n",
		fixture->dir, fixture->dir, fixture->dir, fixture->dir, fixture->dir,
		fixture->dir, overlay, script, script, script, script, script);
	g_assert_true(g_file_set_contents(path, yaml, -1, NULL));

	/* An inbox not provisioned yet warns, and so does a failed secret. */
	fixture->fatal = g_log_set_always_fatal(G_LOG_FATAL_MASK);
	fixture->handler = g_log_set_handler("Clawtilla", G_LOG_LEVEL_WARNING,
	                                     quiet, NULL);

	fixture->context = g_main_context_new();
	g_main_context_push_thread_default(fixture->context);

	mock = g_build_filename(fixture->dir, "mock.sock", NULL);
	address = g_unix_socket_address_new(mock);
	fixture->server = soup_server_new(NULL, NULL);
	soup_server_add_handler(fixture->server, NULL, mock_handler, fixture,
	                        NULL);
	g_assert_true(soup_server_listen(fixture->server, address, 0, &error));
	g_assert_no_error(error);
	fixture->session = soup_session_new_with_options("remote-connectable",
	                                                 address, NULL);
	clawt_oauth_set_session(fixture->session);

	fixture->daemon = clawt_daemon_new(path, fixture->context);
	g_object_set_data(G_OBJECT(fixture->daemon), "mock-session",
	                  fixture->session);
	fixture->daemon->inbox_session_factory = mock_session;
	g_assert_true(clawt_daemon_start(fixture->daemon, &error));
	g_assert_no_error(error);

	socket = g_build_filename(fixture->dir, "d.sock", NULL);
	fixture->client = clawt_client_new(socket);
	g_assert_true(clawt_client_connect(fixture->client, &error));
	g_assert_no_error(error);
}

static void
teardown(
	Fixture *fixture
){
	clawt_client_disconnect(fixture->client);
	g_clear_object(&fixture->client);
	clawt_daemon_stop(fixture->daemon);
	clawt_test_daemon_stopped();
	g_clear_object(&fixture->daemon);
	clawt_oauth_set_session(NULL);
	soup_server_disconnect(fixture->server);
	g_clear_object(&fixture->server);
	g_clear_object(&fixture->session);

	while (g_main_context_iteration(fixture->context, FALSE))
		;
	g_main_context_pop_thread_default(fixture->context);
	g_main_context_unref(fixture->context);

	g_log_remove_handler("Clawtilla", fixture->handler);
	g_log_set_always_fatal(fixture->fatal);
	clawt_test_remove_tree(fixture->dir);
	g_string_free(fixture->seen, TRUE);
	g_free(fixture->dir);
	g_free(fixture->release);
	g_free(fixture->text);
}

/* ── The doors ───────────────────────────────────────────────────── */

static void
on_reply(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	Fixture *fixture = user_data;
	g_autoptr(GError) error = NULL;
	g_autoptr(JsonNode) reply = clawt_client_request_finish(
		CLAWT_CLIENT(source), result, &error);

	fixture->text = reply != NULL ? json_to_string(reply, FALSE)
	                              : g_strdup(error->message);
	fixture->done = TRUE;
}

static void
request(
	Fixture     *fixture,
	const gchar *kind,
	const gchar *payload
){
	clawt_client_request_async(fixture->client, kind,
	                           json_from_string(payload, NULL), NULL,
	                           on_reply, fixture);
}

/* A credential to renew, or to withdraw. */
static void
give_a_grant(
	Fixture *fixture
){
	g_autoptr(ClawtOauthToken) token = g_new0(ClawtOauthToken, 1);
	g_autoptr(GError) error = NULL;

	token->access_token = g_strdup("at");
	token->refresh_token = g_strdup("rt");
	token->expires_at = 1;
	g_assert_true(clawt_daemon_store_connector_token(fixture->daemon, "forge",
	                                                 token, &error));
	g_assert_no_error(error);
}

static void
open_begin(
	Fixture *fixture
){
	request(fixture, "connector.begin", "{\"name\":\"forge\"}");
}

static void
open_refresh(
	Fixture *fixture
){
	give_a_grant(fixture);
	request(fixture, "connector.refresh", "{\"name\":\"forge\"}");
}

static void
open_revoke(
	Fixture *fixture
){
	give_a_grant(fixture);
	request(fixture, "connector.revoke", "{\"name\":\"forge\"}");
}

/* The minute's renewal, which nobody is waiting on: over when it is sent. */
static gboolean
renewal_is_over(
	gpointer user_data
){
	Fixture *fixture = user_data;
	g_autofree gchar *script = g_build_filename(fixture->dir, "secret", NULL);
	g_autoptr(ClawtSecretRef) own = clawt_secret_ref_new(
		CLAWT_SECRET_BACKEND_COMMAND, script);

	if (fixture->seen->len == 0 &&
	    clawt_secret_cache_is_asking(fixture->daemon->secrets, own))
		return G_SOURCE_CONTINUE;
	if (fixture->seen->len == 0 &&
	    g_hash_table_size(fixture->daemon->connector_renewals) > 0)
		return G_SOURCE_CONTINUE;

	fixture->text = g_strdup("");
	fixture->done = TRUE;
	return G_SOURCE_REMOVE;
}

static void
open_renewal_timer(
	Fixture *fixture
){
	GSource *over = g_timeout_source_new(20);

	give_a_grant(fixture);
	g_source_set_ready_time(fixture->daemon->connector_refresh, 0);
	while (fixture->daemon->secrets == NULL)
		g_main_context_iteration(fixture->context, TRUE);

	g_source_set_callback(over, renewal_is_over, fixture, NULL);
	g_source_attach(over, fixture->context);
	g_source_unref(over);
}

static void
open_mailserver_dns(
	Fixture *fixture
){
	request(fixture, "mailserver.dns", "{}");
}

static void
open_provision_agentmail(
	Fixture *fixture
){
	request(fixture, "inbox.provision",
	        "{\"agent\":\"alpha\",\"integration\":\"post\"}");
}

static void
open_provision_stalwart(
	Fixture *fixture
){
	request(fixture, "inbox.provision",
	        "{\"agent\":\"alpha\",\"integration\":\"letters\"}");
}

static void
on_called(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	Fixture *fixture = user_data;
	g_autoptr(JsonNode) response = clawt_mcp_tools_call_finish(
		CLAWT_MCP_TOOLS(source), result);

	fixture->text = json_to_string(response, FALSE);
	fixture->done = TRUE;
}

static void
call(
	Fixture     *fixture,
	const gchar *tool,
	const gchar *arguments
){
	g_autofree gchar *json = g_strdup_printf(
		"{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"tools/call\","
		"\"params\":{\"name\":\"%s\",\"arguments\":%s}}", tool, arguments);
	g_autoptr(JsonNode) frame = json_from_string(json, NULL);

	/* The list is asked for all day: it never runs the program. */
	g_assert_true(clawt_mcp_tools_is_permitted(fixture->daemon->mcp_tools,
	                                           "alpha", tool));
	clawt_mcp_tools_call_async(fixture->daemon->mcp_tools, "alpha", NULL,
	                           frame, on_called, fixture);
}

static void
open_web_search(
	Fixture *fixture
){
	call(fixture, "clawtilla_web_search", "{\"query\":\"x\"}");
}

static void
open_media(
	Fixture *fixture
){
	call(fixture, "clawtilla_meshy_balance", "{}");
}

/* The office's, lent by the first agent that has one. */
static void
on_office_key(
	ClawtDaemon *daemon,
	gboolean     stopped,
	gpointer     user_data
){
	Fixture *fixture = user_data;
	g_autoptr(GError) error = NULL;
	g_autoptr(AiMediaGenerator) client = NULL;

	g_assert_false(stopped);
	client = clawt_daemon_media_office_client(daemon, "meshy", &error);
	fixture->text = g_strdup(client != NULL ? "a client" : error->message);
	fixture->done = TRUE;
}

static void
open_office(
	Fixture *fixture
){
	g_autoptr(GError) error = NULL;

	/* The question before the spending does not wait either. */
	g_assert_true(clawt_daemon_media_office_check(fixture->daemon, "meshy",
	                                              &error));
	g_assert_no_error(error);
	g_assert_true(clawt_daemon_media_office_wait(fixture->daemon, "meshy",
	                                             on_office_key, fixture));
}

static const Door doors[] = {
	{ "connector-begin",             open_begin,               FALSE, TRUE },
	{ "connector-refresh",           open_refresh,             TRUE,  TRUE },
	{ "connector-revoke",            open_revoke,              TRUE,  FALSE },
	{ "connector-renewal-timer",     open_renewal_timer,       TRUE,  FALSE },
	{ "mailserver-dns",              open_mailserver_dns,      TRUE,  TRUE },
	{ "inbox-provision-agentmail",   open_provision_agentmail, TRUE,  TRUE },
	{ "inbox-provision-stalwart",    open_provision_stalwart,  TRUE,  TRUE },
	{ "web-search",                  open_web_search,          FALSE, TRUE },
	{ "media-tool",                  open_media,               FALSE, TRUE },
	{ "office-media-key",            open_office,              FALSE, TRUE }
};

/* ── Both ways ───────────────────────────────────────────────────── */

static gboolean
let_it_answer(
	gpointer user_data
){
	Fixture *fixture = user_data;

	g_assert_true(g_file_set_contents(fixture->release, "", -1, NULL));
	return G_SOURCE_REMOVE;
}

static gboolean
tick(
	gpointer user_data
){
	((Fixture *)user_data)->ticks++;
	return G_SOURCE_CONTINUE;
}

static gboolean
on_watchdog(
	gpointer user_data
){
	g_error("%s never answered", ((const Door *)user_data)->name);
	return G_SOURCE_REMOVE;
}

static GSource *
every(
	Fixture     *fixture,
	guint        ms,
	GSourceFunc  func,
	gpointer     data
){
	GSource *source = g_timeout_source_new(ms);

	g_source_set_callback(source, func, data, NULL);
	g_source_attach(source, fixture->context);
	return source;
}

/* Opens @door and turns the loop until it is answered. */
static void
go_through(
	Fixture    *fixture,
	const Door *door
){
	GSource *sources[3];
	guint i;

	sources[0] = every(fixture, 300, let_it_answer, fixture);
	sources[1] = every(fixture, 20, tick, fixture);
	sources[2] = every(fixture, 30000, on_watchdog, (gpointer)door);

	door->open(fixture);
	while (!fixture->done)
		g_main_context_iteration(fixture->context, TRUE);

	for (i = 0; i < G_N_ELEMENTS(sources); i++) {
		g_source_destroy(sources[i]);
		g_source_unref(sources[i]);
	}
	g_test_message("%s: %u ticks; %s; %s", door->name, fixture->ticks,
	               fixture->text, fixture->seen->str);
}

static void
test_the_loop_runs_meanwhile(
	gconstpointer data
){
	const Door *door = data;
	Fixture fixture;

	setup(&fixture, TRUE);
	go_through(&fixture, door);

	/* The program waited 300 ms for this loop, which ran meanwhile. */
	g_assert_cmpuint(fixture.ticks, >=, 5);
	g_assert_null(strstr(fixture.text, "exited non-zero"));
	g_assert_null(strstr(fixture.text, SECRET));
	if (door->reaches_mock)
		g_assert_nonnull(strstr(fixture.seen->str, SECRET));

	teardown(&fixture);
}

static void
test_a_failure_is_said(
	gconstpointer data
){
	const Door *door = data;
	Fixture fixture;

	setup(&fixture, FALSE);
	go_through(&fixture, door);

	if (door->says_so)
		g_assert_nonnull(strstr(fixture.text, "exited non-zero"));

	/*
	 * Nothing goes out without the secret it was told to use, but a
	 * withdrawal: what it withdraws is gone from here already.
	 */
	if (door->open == open_revoke)
		g_assert_nonnull(strstr(fixture.text, "\"forgotten\":true"));
	else
		g_assert_cmpstr(fixture.seen->str, ==, "");

	teardown(&fixture);
}

/* ── Whoever asked has gone ──────────────────────────────────────── */

static ClawtSecretRef *
the_program(
	Fixture *fixture
){
	g_autofree gchar *script = g_build_filename(fixture->dir, "secret", NULL);

	return clawt_secret_ref_new(CLAWT_SECRET_BACKEND_COMMAND, script);
}

static JsonNode *
in_process(
	Fixture     *fixture,
	const gchar *kind,
	const gchar *payload
){
	g_autoptr(JsonNode) frame = clawt_ipc_request_new(kind, "t");

	clawt_ipc_frame_set_payload(frame, json_from_string(payload, NULL));
	return clawt_daemon_handle_request(fixture->daemon, frame);
}

static void
on_secret_is_in(
	ClawtDaemon *daemon,
	gboolean     stopped,
	gpointer     user_data
){
	(void)daemon;
	(void)stopped;
	*(gboolean *)user_data = TRUE;
}

static void
turn_until(
	Fixture        *fixture,
	const gboolean *done
){
	static const Door here = { "the request", NULL, FALSE, FALSE };
	GSource *watchdog = every(fixture, 30000, on_watchdog, (gpointer)&here);

	while (!*done)
		g_main_context_iteration(fixture->context, TRUE);
	g_source_destroy(watchdog);
	g_source_unref(watchdog);
}

static gboolean
set_flag(
	gpointer user_data
){
	*(gboolean *)user_data = TRUE;
	return G_SOURCE_REMOVE;
}

/*
 * A request that waits for its secret is not run once the device that
 * sent it has been revoked, or has hung up; from one still there it is.
 */
static void
test_a_request_goes_with_its_sender(
	void
){
	enum { STAYS, REVOKED, HUNG_UP };
	guint what;

	for (what = STAYS; what <= HUNG_UP; what++) {
		Fixture fixture;
		g_autoptr(JsonNode) paired = NULL;
		g_autoptr(ClawtClient) phone = NULL;
		g_autoptr(ClawtSecretRef) ref = NULL;
		g_autoptr(GError) error = NULL;
		gboolean asked = FALSE;
		gboolean settled = FALSE;
		GSource *later;

		g_test_message("%u", what);
		setup(&fixture, TRUE);
		ref = the_program(&fixture);

		paired = in_process(&fixture, "device.pair", "{\"name\":\"phone\"}");
		{
			g_autofree gchar *socket = g_build_filename(fixture.dir,
			                                            "d.sock", NULL);

			phone = clawt_client_new(socket);
		}
		clawt_client_set_auto_reconnect(phone, FALSE);
		clawt_client_set_pairing_code(phone, json_object_get_string_member(
			clawt_ipc_frame_get_payload(paired), "code"), "phone");
		g_assert_true(clawt_client_connect(phone, &error));
		g_assert_no_error(error);

		clawt_client_request_async(phone, "inbox.provision",
			json_from_string("{\"agent\":\"alpha\","
			                 "\"integration\":\"post\"}", NULL),
			NULL, on_reply, &fixture);
		while (fixture.daemon->secrets == NULL ||
		       !clawt_secret_cache_is_asking(fixture.daemon->secrets, ref))
			g_main_context_iteration(fixture.context, TRUE);

		if (what == REVOKED) {
			g_autofree gchar *body = g_strdup_printf("{\"id\":\"%s\"}",
				clawt_client_get_device_id(phone));
			g_autoptr(JsonNode) revoked = in_process(&fixture,
			                                         "device.revoke", body);

			g_assert_false(clawt_ipc_frame_is_error(revoked));
		} else if (what == HUNG_UP) {
			clawt_client_disconnect(phone);
			later = every(&fixture, 200, set_flag, &settled);
			turn_until(&fixture, &settled);
			g_source_unref(later);
			settled = FALSE;
		}

		/* Told after the request is, which asked first. */
		clawt_daemon_secret_ask(fixture.daemon, ref, "a test",
		                        on_secret_is_in, &asked);
		g_assert_true(g_file_set_contents(fixture.release, "", -1, NULL));
		turn_until(&fixture, &asked);
		later = every(&fixture, 300, set_flag, &settled);
		turn_until(&fixture, &settled);
		g_source_unref(later);

		if (what == STAYS)
			g_assert_nonnull(strstr(fixture.seen->str, SECRET));
		else
			g_assert_cmpstr(fixture.seen->str, ==, "");

		clawt_client_disconnect(phone);
		teardown(&fixture);
	}
}

static gboolean
take_it_out(
	gpointer user_data
){
	Fixture *fixture = user_data;
	g_autofree gchar *path = g_build_filename(fixture->dir, "config.yaml",
	                                          NULL);
	g_autofree gchar *yaml = NULL;
	g_autoptr(GString) edited = NULL;

	g_assert_true(g_file_get_contents(path, &yaml, NULL, NULL));
	edited = g_string_new(yaml);
	g_assert_cmpuint(g_string_replace(edited, "name: post", "name: gone", 1),
	                 ==, 1);
	g_assert_true(g_file_set_contents(path, edited->str, -1, NULL));
	g_assert_true(clawt_daemon_reload(fixture->daemon, NULL));
	return let_it_answer(fixture);
}

/*
 * In-process there is nobody to answer later, so the loop is turned, and
 * a reload on it takes away the integration the request is about: it is
 * looked up again, not used from before.
 */
static void
test_in_process_looks_again(
	void
){
	Fixture fixture;
	GSource *reload;
	g_autoptr(JsonNode) reply = NULL;
	g_autofree gchar *text = NULL;

	setup(&fixture, TRUE);
	reload = every(&fixture, 100, take_it_out, &fixture);
	reply = in_process(&fixture, "inbox.provision",
	                   "{\"agent\":\"alpha\",\"integration\":\"post\"}");
	g_source_destroy(reload);
	g_source_unref(reload);

	g_assert_nonnull(reply);
	text = json_to_string(reply, FALSE);
	g_test_message("%s", text);
	g_assert_true(clawt_ipc_frame_is_error(reply));
	g_assert_nonnull(strstr(text, "no integration called"));
	g_assert_cmpstr(fixture.seen->str, ==, "");
	teardown(&fixture);
}

/*
 * A client is made with a credential in it, so it goes when the
 * configuration is reloaded, or the credential would outlive its removal;
 * and what the configuration stops naming is not kept in memory.
 */
static void
test_a_reload_lets_go(
	void
){
	Fixture fixture;
	g_autoptr(ClawtSecretRef) ref = NULL;
	g_autofree gchar *path = NULL;

	setup(&fixture, TRUE);
	ref = the_program(&fixture);
	path = g_build_filename(fixture.dir, "config.yaml", NULL);
	g_assert_true(g_file_set_contents(fixture.release, "", -1, NULL));

	open_media(&fixture);
	turn_until(&fixture, &fixture.done);
	g_clear_pointer(&fixture.text, g_free);
	fixture.done = FALSE;
	open_web_search(&fixture);
	turn_until(&fixture, &fixture.done);
	g_assert_cmpuint(g_hash_table_size(fixture.daemon->media_clients), ==, 1);
	g_assert_cmpuint(g_hash_table_size(fixture.daemon->search_clients), ==, 1);

	g_assert_true(clawt_daemon_reload(fixture.daemon, NULL));
	g_assert_cmpuint(g_hash_table_size(fixture.daemon->media_clients), ==, 0);
	g_assert_cmpuint(g_hash_table_size(fixture.daemon->search_clients), ==, 0);
	g_assert_true(clawt_secret_cache_is_current(fixture.daemon->secrets, ref));

	/* Named by nothing any more. */
	{
		g_autofree gchar *yaml = NULL;
		g_autoptr(GString) edited = NULL;

		g_assert_true(g_file_get_contents(path, &yaml, NULL, NULL));
		edited = g_string_new(yaml);
		g_string_replace(edited, "/secret\"}", "/other\"}", 0);
		g_assert_true(g_file_set_contents(path, edited->str, -1, NULL));
	}
	g_assert_true(clawt_daemon_reload(fixture.daemon, NULL));
	g_assert_false(clawt_secret_cache_is_current(fixture.daemon->secrets, ref));
	teardown(&fixture);
}

/* What changes the secret @key of an integration to another command. */
#define ANOTHER(key) \
	"\"secret_key\":\"" key "\",\"secret_backend\":\"command\"," \
	"\"secret_locator\":\"echo another\""

/* config.yaml with every @from written as @to, and a reload asked for. */
static void
edit_and_reload(
	Fixture     *fixture,
	const gchar *from,
	const gchar *to
){
	g_autofree gchar *path = g_build_filename(fixture->dir, "config.yaml",
	                                          NULL);
	g_autofree gchar *yaml = NULL;
	g_autoptr(GString) edited = NULL;

	g_assert_true(g_file_get_contents(path, &yaml, NULL, NULL));
	edited = g_string_new(yaml);
	g_assert_cmpuint(g_string_replace(edited, from, to, 0), >=, 1);
	g_assert_true(g_file_set_contents(path, edited->str, -1, NULL));
	g_assert_true(clawt_daemon_reload(fixture->daemon, NULL));
}

/* A setting changed in a client: saved, then taken up. */
static void
change(
	Fixture     *fixture,
	const gchar *payload
){
	g_clear_pointer(&fixture->text, g_free);
	fixture->done = FALSE;
	request(fixture, "integration.update", payload);
	turn_until(fixture, &fixture->done);
	g_test_message("%s", fixture->text);
	g_assert_true(g_str_has_prefix(fixture->text, "{"));
}

/*
 * A client whose token a command answered outlives the settings saved
 * beside it, or each save would run the command again; but not the save
 * that takes the command out of its integration, though another one goes
 * on naming it.
 */
static void
test_a_dropped_reference_drops_its_client(
	void
){
	Fixture fixture;
	GHashTable *media;
	GHashTable *search;

	setup(&fixture, TRUE);
	g_assert_true(g_file_set_contents(fixture.release, "", -1, NULL));
	open_media(&fixture);
	turn_until(&fixture, &fixture.done);
	g_clear_pointer(&fixture.text, g_free);
	fixture.done = FALSE;
	open_web_search(&fixture);
	turn_until(&fixture, &fixture.done);
	media = fixture.daemon->media_clients;
	search = fixture.daemon->search_clients;

	change(&fixture, "{\"name\":\"forge\",\"scopes\":\"all\"}");
	g_assert_cmpuint(g_hash_table_size(media), ==, 1);
	g_assert_cmpuint(g_hash_table_size(search), ==, 1);

	change(&fixture, "{\"name\":\"me\","
	                 "" ANOTHER("token") "}");
	g_assert_cmpuint(g_hash_table_size(media), ==, 0);
	g_assert_cmpuint(g_hash_table_size(search), ==, 1);

	change(&fixture, "{\"name\":\"find\","
	                 "" ANOTHER("token") "}");
	g_assert_cmpuint(g_hash_table_size(search), ==, 0);
	teardown(&fixture);
}

/* Turns the loop for @ms. */
static void
turn_for(
	Fixture *fixture,
	guint    ms
){
	gboolean over = FALSE;
	GSource *source = every(fixture, ms, set_flag, &over);

	turn_until(fixture, &over);
	g_source_unref(source);
}

static void
remove_the_connector(
	Fixture *fixture
){
	edit_and_reload(fixture, "name: forge", "name: other");
}

/*
 * A device sign-in under way polls no more once a reload has taken its
 * connector or its client secret away, and says so to whoever waits for
 * it, or asks later; one whose password manager is locked, or that a
 * reload leaves alone, goes on.
 */
static void
test_a_removal_ends_a_device_sign_in(
	void
){
	enum { UNTOUCHED, LOCKED, EMPTY, REMOVED, SAVED, AT_ONCE };
	guint what;

	for (what = UNTOUCHED; what <= AT_ONCE; what++) {
		Fixture fixture;
		g_autofree gchar *script = NULL;
		g_autofree gchar *await = NULL;
		g_autoptr(JsonNode) begun = NULL;
		g_autoptr(JsonNode) saved = NULL;
		gboolean waited = what != EMPTY;
		guint polls;

		g_test_message("%u", what);
		setup(&fixture, TRUE);
		fixture.device = TRUE;
		fixture.at_device = what == AT_ONCE ? remove_the_connector : NULL;
		g_assert_true(g_file_set_contents(fixture.release, "", -1, NULL));
		script = g_build_filename(fixture.dir, "secret", NULL);

		open_begin(&fixture);
		turn_until(&fixture, &fixture.done);

		/* no code is shown for a sign-in that is over */
		if (what == AT_ONCE) {
			g_assert_nonnull(strstr(fixture.text, "removed"));
			turn_for(&fixture, 1500);
			g_assert_cmpuint(fixture.polls, ==, 0);
			g_assert_cmpuint(g_hash_table_size(
				fixture.daemon->connector_flows), ==, 0);
			teardown(&fixture);
			continue;
		}

		begun = json_from_string(fixture.text, NULL);
		g_assert_nonnull(begun);
		await = g_strdup_printf("{\"flow\":\"%s\"}",
			json_object_get_string_member(json_node_get_object(begun),
			                              "flow"));
		g_clear_pointer(&fixture.text, g_free);
		fixture.done = FALSE;
		if (waited)
			request(&fixture, "connector.await", await);
		while (fixture.polls == 0)
			g_main_context_iteration(fixture.context, TRUE);

		switch (what) {
		case UNTOUCHED:
			g_assert_true(clawt_daemon_reload(fixture.daemon, NULL));
			break;
		case LOCKED:
		case EMPTY:
			g_assert_true(g_file_set_contents(script,
				what == LOCKED ? "#!/bin/sh\nexit 1\n" : "#!/bin/sh\n", -1,
				NULL));
			g_assert_cmpint(g_chmod(script, 0755), ==, 0);
			g_assert_true(clawt_daemon_reload(fixture.daemon, NULL));
			break;
		case REMOVED:
			remove_the_connector(&fixture);
			break;
		default:
			saved = in_process(&fixture, "integration.update",
			                   "{\"name\":\"forge\","
			                   "" ANOTHER("client_secret") "}");
			g_assert_false(clawt_ipc_frame_is_error(saved));
			break;
		}

		if (what == UNTOUCHED || what == LOCKED) {
			polls = fixture.polls;
			while (fixture.polls < polls + 2)
				g_main_context_iteration(fixture.context, TRUE);
			g_assert_false(fixture.done);
			teardown(&fixture);
			continue;
		}

		if (!waited) {
			/* the program that finds it gone has run */
			turn_for(&fixture, 1000);
			request(&fixture, "connector.await", await);
		}
		turn_until(&fixture, &fixture.done);
		g_test_message("%s", fixture.text);
		g_assert_nonnull(strstr(fixture.text,
			what == EMPTY ? "taken away"
			: what == REMOVED ? "removed" : "changed"));

		polls = fixture.polls;
		turn_for(&fixture, 2500);
		g_assert_cmpuint(fixture.polls, ==, polls);
		teardown(&fixture);
	}
}

int
main(
	int   argc,
	char *argv[]
){
	guint i;

	clawt_test_init(&argc, &argv);

	for (i = 0; i < G_N_ELEMENTS(doors); i++) {
		g_autofree gchar *slow = g_strdup_printf("/secret-doors/slow/%s",
		                                         doors[i].name);
		g_autofree gchar *fails = g_strdup_printf("/secret-doors/fails/%s",
		                                          doors[i].name);

		g_test_add_data_func(slow, &doors[i], test_the_loop_runs_meanwhile);
		g_test_add_data_func(fails, &doors[i], test_a_failure_is_said);
	}

	g_test_add_func("/secret-doors/request-goes-with-its-sender",
	                test_a_request_goes_with_its_sender);
	g_test_add_func("/secret-doors/in-process-looks-again",
	                test_in_process_looks_again);
	g_test_add_func("/secret-doors/reload-lets-go", test_a_reload_lets_go);
	g_test_add_func("/secret-doors/dropped-reference-drops-its-client",
	                test_a_dropped_reference_drops_its_client);
	g_test_add_func("/secret-doors/removal-ends-a-device-sign-in",
	                test_a_removal_ends_a_device_sign_in);

	return g_test_run();
}
