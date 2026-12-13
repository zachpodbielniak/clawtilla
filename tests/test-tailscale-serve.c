/*
 * test-tailscale-serve.c - The dashboard on the tailnet, never on the
 * internet
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * Three layers.  The serve configuration as data: an edit adds our
 * handler and nothing else, keeps every member it does not know and
 * somebody else's handlers and Funnel flags, refuses a funnelled or
 * occupied port, and takes back only what is ours.  The LocalAPI round
 * trip against a fake tailscaled on a unix socket: the Etag sent back,
 * a collision retried, a refusal to write named with its remedy, and
 * Funnel turned on under a handler of ours taking it down.  And the
 * daemon: `broker.serve` from a client writes the key, serves the
 * dashboard, records the URL AnythingMCP is told, refuses and withdraws
 * it when Funnel appears, and takes it back when switched off.
 */

#include <clawtilla.h>
#include "core/clawt-daemon-private.h"
#include "integration/clawt-broker-private.h"

#include <gio/gunixsocketaddress.h>
#include <glib/gstdio.h>
#include <libsoup/soup.h>
#include <string.h>

#include "clawt-test-util.h"

#define HOST "fleet.example-tailnet.ts.net"
#define TARGET "http://127.0.0.1:47300"

/* ── The configuration, as data ───────────────────────────────────── */

static JsonObject *
parse(
	JsonParser  *parser,
	const gchar *text
){
	g_assert_true(json_parser_load_from_data(parser, text, -1, NULL));

	return json_node_get_object(json_parser_get_root(parser));
}

static void
test_edit_adds_and_is_idempotent(
	void
){
	g_autoptr(GError) error = NULL;
	g_autoptr(JsonParser) parser = json_parser_new();
	g_autofree gchar *first = NULL;
	g_autofree gchar *second = NULL;
	gboolean changed = FALSE;
	JsonObject *root;

	first = clawt_tailscale_serve_config_edit("{}", HOST, 47443, TARGET,
	                                          TRUE, &changed, &error);
	g_assert_no_error(error);
	g_assert_true(changed);
	root = parse(parser, first);
	g_assert_true(json_object_get_boolean_member(
		json_object_get_object_member(
			json_object_get_object_member(root, "TCP"), "47443"),
		"HTTPS"));
	g_assert_cmpstr(json_object_get_string_member(
		json_object_get_object_member(
			json_object_get_object_member(
				json_object_get_object_member(
					json_object_get_object_member(root, "Web"),
					HOST ":47443"),
				"Handlers"),
			"/"),
		"Proxy"), ==, TARGET);

	/* never a Funnel flag of our own */
	g_assert_false(json_object_has_member(root, "AllowFunnel"));

	second = clawt_tailscale_serve_config_edit(first, HOST, 47443, TARGET,
	                                           TRUE, &changed, &error);
	g_assert_no_error(error);
	g_assert_false(changed);

	/* tailscaled's two spellings of nothing */
	g_clear_pointer(&second, g_free);
	second = clawt_tailscale_serve_config_edit("null", HOST, 47443, TARGET,
	                                           TRUE, &changed, &error);
	g_assert_no_error(error);
	g_assert_true(changed);
}

/*
 * A machine that already funnels a webhook on :443 -- this one's shape,
 * read off a real tailscaled: our port is added beside it, and theirs,
 * its Funnel flag and a member this file never heard of all survive.
 */
static void
test_edit_keeps_what_is_not_ours(
	void
){
	const gchar *theirs =
		"{\"TCP\":{\"443\":{\"HTTPS\":true}},"
		"\"Web\":{\"" HOST ":443\":{\"Handlers\":{\"/hook\":"
		"{\"Proxy\":\"http://127.0.0.1:8788\"}}}},"
		"\"AllowFunnel\":{\"" HOST ":443\":true},"
		"\"Services\":{\"svc:x\":{}}}";
	g_autoptr(GError) error = NULL;
	g_autoptr(JsonParser) parser = json_parser_new();
	g_autofree gchar *added = NULL;
	g_autofree gchar *removed = NULL;
	gboolean changed = FALSE;
	JsonObject *root;

	added = clawt_tailscale_serve_config_edit(theirs, HOST, 47443, TARGET,
	                                          TRUE, &changed, &error);
	g_assert_no_error(error);
	g_assert_true(changed);
	root = parse(parser, added);
	g_assert_true(json_object_has_member(
		json_object_get_object_member(root, "Web"), HOST ":443"));
	g_assert_true(json_object_get_boolean_member(
		json_object_get_object_member(root, "AllowFunnel"), HOST ":443"));
	g_assert_false(json_object_has_member(
		json_object_get_object_member(root, "AllowFunnel"), HOST ":47443"));
	g_assert_true(json_object_has_member(root, "Services"));

	/* and taking ours back leaves theirs exactly as it was */
	removed = clawt_tailscale_serve_config_edit(added, HOST, 47443, TARGET,
	                                            FALSE, &changed, &error);
	g_assert_no_error(error);
	g_assert_true(changed);
	root = parse(parser, removed);
	g_assert_false(json_object_has_member(
		json_object_get_object_member(root, "TCP"), "47443"));
	g_assert_false(json_object_has_member(
		json_object_get_object_member(root, "Web"), HOST ":47443"));
	g_assert_true(json_object_has_member(
		json_object_get_object_member(root, "Web"), HOST ":443"));
	g_assert_true(json_object_get_boolean_member(
		json_object_get_object_member(root, "AllowFunnel"), HOST ":443"));
}

static void
test_edit_refuses(
	void
){
	g_autoptr(GError) error = NULL;
	g_autofree gchar *out = NULL;
	gboolean changed = TRUE;

	/* Funnel on the port: the dashboard would be on the internet */
	out = clawt_tailscale_serve_config_edit(
		"{\"AllowFunnel\":{\"" HOST ":47443\":true}}", HOST, 47443, TARGET,
		TRUE, &changed, &error);
	g_assert_null(out);
	g_assert_error(error, CLAWT_ERROR, CLAWT_ERROR_PERMISSION_DENIED);
	g_assert_nonnull(strstr(error->message, "Funnel"));
	g_assert_false(changed);
	g_clear_error(&error);

	/* somebody's raw TCP forward */
	out = clawt_tailscale_serve_config_edit(
		"{\"TCP\":{\"47443\":{\"TCPForward\":\"127.0.0.1:22\"}}}", HOST,
		47443, TARGET, TRUE, &changed, &error);
	g_assert_null(out);
	g_assert_error(error, CLAWT_ERROR, CLAWT_ERROR_ALREADY_EXISTS);
	g_clear_error(&error);

	/* somebody's own proxy at the root */
	out = clawt_tailscale_serve_config_edit(
		"{\"TCP\":{\"47443\":{\"HTTPS\":true}},\"Web\":{\"" HOST
		":47443\":{\"Handlers\":{\"/\":{\"Proxy\":\"http://127.0.0.1:9\"}}}}}",
		HOST, 47443, TARGET, TRUE, &changed, &error);
	g_assert_null(out);
	g_assert_error(error, CLAWT_ERROR, CLAWT_ERROR_ALREADY_EXISTS);
	g_clear_error(&error);
}

static void
test_edit_remove_only_ours(
	void
){
	const gchar *other =
		"{\"TCP\":{\"47443\":{\"HTTPS\":true}},\"Web\":{\"" HOST
		":47443\":{\"Handlers\":{\"/\":{\"Proxy\":\"http://127.0.0.1:9\"}}}}}";
	g_autoptr(GError) error = NULL;
	g_autofree gchar *out = NULL;
	gboolean changed = TRUE;

	out = clawt_tailscale_serve_config_edit(other, HOST, 47443, TARGET,
	                                        FALSE, &changed, &error);
	g_assert_no_error(error);
	g_assert_false(changed);
	g_assert_nonnull(strstr(out, "http://127.0.0.1:9"));
}

static void
test_status_and_url(
	void
){
	g_autoptr(GError) error = NULL;
	g_autofree gchar *name = NULL;
	g_autofree gchar *url = clawt_tailscale_serve_url(HOST, 47443);
	g_autofree gchar *bare = clawt_tailscale_serve_url(HOST, 443);

	g_assert_cmpstr(url, ==, "https://" HOST ":47443");
	g_assert_cmpstr(bare, ==, "https://" HOST);

	name = clawt_tailscale_cert_name_from_status(
		"{\"Self\":{\"DNSName\":\"" HOST ".\"},\"CertDomains\":[\"" HOST "\"]}",
		-1, &error);
	g_assert_no_error(error);
	g_assert_cmpstr(name, ==, HOST);
	g_clear_pointer(&name, g_free);

	/* HTTPS certificates off for the tailnet: the one step left to a person */
	name = clawt_tailscale_cert_name_from_status(
		"{\"Self\":{\"DNSName\":\"" HOST ".\"},\"CertDomains\":null}", -1,
		&error);
	g_assert_null(name);
	g_assert_error(error, CLAWT_ERROR, CLAWT_ERROR_NOT_SUPPORTED);
	g_assert_nonnull(strstr(error->message, "admin console"));
}

/* ── A fake tailscaled ────────────────────────────────────────────── */

static struct {
	gchar          *dir;
	gchar          *path;
	SoupServer     *server;
	gchar          *config;
	guint           version;
	gboolean        certs;
	gboolean        forbid_writes;
	guint           collide;
	guint           posts;
	gboolean        stale_if_match;
	gboolean        status_fails;
	gboolean        stall;
	GPtrArray      *stalled;
} fake;

static gchar *
etag(
	void
){
	return g_strdup_printf("\"v%u\"", fake.version);
}

static void
handle_localapi(
	SoupServer        *server,
	SoupServerMessage *message,
	const char        *path,
	GHashTable        *query,
	gpointer           data
){
	const gchar *method = soup_server_message_get_method(message);
	g_autofree gchar *tag = etag();

	if (fake.stall) {
		soup_server_message_pause(message);
		g_ptr_array_add(fake.stalled, g_object_ref(message));
		return;
	}

	if (fake.status_fails && g_strcmp0(path, "/localapi/v0/status") == 0) {
		soup_server_message_set_status(message, 500, NULL);
		return;
	}

	if (g_strcmp0(path, "/localapi/v0/status") == 0) {
		g_autofree gchar *body = g_strdup_printf(
			"{\"Self\":{\"DNSName\":\"" HOST ".\"},\"CertDomains\":%s}",
			fake.certs ? "[\"" HOST "\"]" : "null");

		soup_server_message_set_status(message, 200, NULL);
		soup_server_message_set_response(message, "application/json",
		                                 SOUP_MEMORY_COPY, body,
		                                 strlen(body));
		return;
	}

	if (g_strcmp0(path, "/localapi/v0/serve-config") != 0) {
		soup_server_message_set_status(message, 404, NULL);
		return;
	}

	if (g_strcmp0(method, "GET") == 0) {
		soup_message_headers_replace(
			soup_server_message_get_response_headers(message), "Etag", tag);
		soup_server_message_set_status(message, 200, NULL);
		soup_server_message_set_response(message, "application/json",
		                                 SOUP_MEMORY_COPY, fake.config,
		                                 strlen(fake.config));
		return;
	}

	if (g_strcmp0(method, "POST") == 0) {
		SoupMessageBody *body = soup_server_message_get_request_body(message);
		const gchar *if_match = soup_message_headers_get_one(
			soup_server_message_get_request_headers(message), "If-Match");

		if (fake.forbid_writes) {
			soup_server_message_set_status(message, 403, NULL);
			soup_server_message_set_response(
				message, "text/plain", SOUP_MEMORY_STATIC,
				"serve config denied", 19);
			return;
		}

		/* somebody else wrote in between: bump the version under us */
		if (fake.collide > 0) {
			fake.collide--;
			fake.version++;
		}

		g_free(tag);
		tag = etag();

		if (g_strcmp0(if_match, tag) != 0) {
			fake.stale_if_match = TRUE;
			soup_server_message_set_status(message, 412, NULL);
			return;
		}

		g_free(fake.config);
		fake.config = g_strndup(body->data, body->length);
		fake.version++;
		fake.posts++;
		soup_server_message_set_status(message, 200, NULL);
		return;
	}

	soup_server_message_set_status(message, 405, NULL);
}

static void
fake_start(
	GMainContext *context
){
	g_autoptr(GError) error = NULL;
	g_autoptr(GSocketAddress) address = NULL;

	fake.dir = g_dir_make_tmp("clawt-ts-XXXXXX", NULL);
	fake.path = g_build_filename(fake.dir, "tailscaled.sock", NULL);
	fake.config = g_strdup("{}");
	fake.version = 1;
	fake.certs = TRUE;
	fake.forbid_writes = FALSE;
	fake.collide = 0;
	fake.posts = 0;
	fake.stale_if_match = FALSE;
	fake.status_fails = FALSE;
	fake.stall = FALSE;
	fake.stalled = g_ptr_array_new_with_free_func(g_object_unref);

	if (context != NULL)
		g_main_context_push_thread_default(context);

	fake.server = soup_server_new(NULL, NULL);
	soup_server_add_handler(fake.server, "/localapi", handle_localapi, NULL,
	                        NULL);
	address = g_unix_socket_address_new(fake.path);
	g_assert_true(soup_server_listen(fake.server, address, 0, &error));
	g_assert_no_error(error);

	if (context != NULL)
		g_main_context_pop_thread_default(context);

	clawt_tailscale_set_socket_path(fake.path);
}

static void
fake_stop(
	void
){
	clawt_tailscale_set_socket_path(NULL);
	soup_server_disconnect(fake.server);
	g_clear_pointer(&fake.stalled, g_ptr_array_unref);
	g_clear_object(&fake.server);
	g_clear_pointer(&fake.config, g_free);
	clawt_test_remove_tree(fake.dir);
	g_clear_pointer(&fake.dir, g_free);
	g_clear_pointer(&fake.path, g_free);
}

/* ── The LocalAPI round trip ──────────────────────────────────────── */

typedef struct {
	gboolean  done;
	gboolean  ok;
	gchar    *url;
	gboolean  changed;
	gboolean  funnel;
	GError   *error;
} Outcome;

static void
outcome_clear(
	Outcome *outcome
){
	g_free(outcome->url);
	g_clear_error(&outcome->error);
	memset(outcome, 0, sizeof(*outcome));
}

static void
on_served(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	Outcome *outcome = user_data;

	outcome->ok = clawt_tailscale_serve_finish(result, &outcome->url,
	                                           &outcome->changed,
	                                           &outcome->error);
	outcome->done = TRUE;
}

static void
on_checked(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	Outcome *outcome = user_data;

	outcome->ok = clawt_tailscale_funnel_check_finish(result,
	                                                  &outcome->funnel,
	                                                  &outcome->error);
	outcome->done = TRUE;
}

/*
 * A watchdog on every wait: a test that can hang is worse than one that
 * fails.  The context is pushed for the whole wait, as a running daemon's
 * is: libsoup attaches new sources to the thread-default from inside its
 * own callbacks, and iterated unpushed the request is never even dialled.
 */
static void
wait_for(
	GMainContext *context,
	Outcome      *outcome
){
	gint64 deadline = g_get_monotonic_time() + 10 * G_USEC_PER_SEC;

	g_main_context_push_thread_default(context);

	while (!outcome->done) {
		g_assert_cmpint(g_get_monotonic_time(), <, deadline);
		g_main_context_iteration(context, FALSE);
		g_usleep(1000);
	}

	g_main_context_pop_thread_default(context);
}

static void
serve(
	GMainContext *context,
	gboolean      enable,
	Outcome      *outcome
){
	outcome_clear(outcome);
	g_main_context_push_thread_default(context);
	clawt_tailscale_serve_async(context, 47443, TARGET, enable, NULL,
	                            on_served, outcome);
	g_main_context_pop_thread_default(context);
	wait_for(context, outcome);
}

static void
test_round_trip(
	void
){
	g_autoptr(GMainContext) context = g_main_context_new();
	Outcome outcome = { 0 };

	fake_start(context);

	/* on: one write, under the Etag it was read with */
	serve(context, TRUE, &outcome);
	g_assert_no_error(outcome.error);
	g_assert_true(outcome.ok);
	g_assert_true(outcome.changed);
	g_assert_cmpstr(outcome.url, ==, "https://" HOST ":47443");
	g_assert_cmpuint(fake.posts, ==, 1);
	g_assert_nonnull(strstr(fake.config, TARGET));

	/* again: nothing to write */
	serve(context, TRUE, &outcome);
	g_assert_true(outcome.ok);
	g_assert_false(outcome.changed);
	g_assert_cmpuint(fake.posts, ==, 1);

	/* off: ours taken back */
	serve(context, FALSE, &outcome);
	g_assert_true(outcome.ok);
	g_assert_cmpuint(fake.posts, ==, 2);
	g_assert_null(strstr(fake.config, TARGET));

	/* somebody writes between our read and our write: read again, once */
	fake.collide = 1;
	serve(context, TRUE, &outcome);
	g_assert_no_error(outcome.error);
	g_assert_true(outcome.ok);
	g_assert_true(fake.stale_if_match);
	g_assert_nonnull(strstr(fake.config, TARGET));

	fake_stop();
	outcome_clear(&outcome);
}

static void
test_refusals(
	void
){
	g_autoptr(GMainContext) context = g_main_context_new();
	Outcome outcome = { 0 };

	fake_start(context);

	/* no certificates for the tailnet: nothing written */
	fake.certs = FALSE;
	serve(context, TRUE, &outcome);
	g_assert_false(outcome.ok);
	g_assert_error(outcome.error, CLAWT_ERROR, CLAWT_ERROR_NOT_SUPPORTED);
	g_assert_cmpuint(fake.posts, ==, 0);
	fake.certs = TRUE;

	/* not the operator: says how to become one */
	fake.forbid_writes = TRUE;
	serve(context, TRUE, &outcome);
	g_assert_false(outcome.ok);
	g_assert_error(outcome.error, CLAWT_ERROR, CLAWT_ERROR_PERMISSION_DENIED);
	g_assert_nonnull(strstr(outcome.error->message, "--operator="));
	fake.forbid_writes = FALSE;

	/*
	 * Funnel turned on under a handler of ours: refused, and the handler
	 * is taken down before the refusal is reported.
	 */
	serve(context, TRUE, &outcome);
	g_assert_true(outcome.ok);
	{
		g_autofree gchar *with_funnel = NULL;
		JsonParser *parser = json_parser_new();
		JsonObject *root;
		JsonObject *funnel = json_object_new();

		g_assert_true(json_parser_load_from_data(parser, fake.config, -1,
		                                         NULL));
		root = json_node_get_object(json_parser_get_root(parser));
		json_object_set_boolean_member(funnel, HOST ":47443", TRUE);
		json_object_set_object_member(root, "AllowFunnel", funnel);
		with_funnel = json_to_string(json_parser_get_root(parser), FALSE);
		g_free(fake.config);
		fake.config = g_steal_pointer(&with_funnel);
		fake.version++;
		g_object_unref(parser);
	}

	outcome_clear(&outcome);
	g_main_context_push_thread_default(context);
	clawt_tailscale_funnel_check_async(context, HOST ":47443", NULL,
	                                   on_checked, &outcome);
	g_main_context_pop_thread_default(context);
	wait_for(context, &outcome);
	g_assert_true(outcome.ok);
	g_assert_true(outcome.funnel);

	serve(context, TRUE, &outcome);
	g_assert_false(outcome.ok);
	g_assert_error(outcome.error, CLAWT_ERROR, CLAWT_ERROR_PERMISSION_DENIED);
	g_assert_nonnull(strstr(outcome.error->message, "Funnel"));
	g_assert_true(outcome.changed);
	g_assert_null(strstr(fake.config, TARGET));
	g_assert_null(strstr(fake.config, "AllowFunnel"));

	fake_stop();
	outcome_clear(&outcome);
}

static void
test_no_tailscaled(
	void
){
	g_autoptr(GMainContext) context = g_main_context_new();
	g_autofree gchar *dir = g_dir_make_tmp("clawt-ts-none-XXXXXX", NULL);
	g_autofree gchar *path = g_build_filename(dir, "absent.sock", NULL);
	Outcome outcome = { 0 };

	clawt_tailscale_set_socket_path(path);
	serve(context, TRUE, &outcome);
	g_assert_false(outcome.ok);
	g_assert_error(outcome.error, CLAWT_ERROR, CLAWT_ERROR_NOT_FOUND);
	clawt_tailscale_set_socket_path(NULL);
	outcome_clear(&outcome);
	clawt_test_remove_tree(dir);
}

/* ── The daemon, as a client drives it ────────────────────────────── */

typedef struct {
	gchar        *dir;
	gchar        *state;
	GMainContext *context;
	ClawtDaemon  *daemon;
} DaemonFixture;

static void
daemon_setup_with(
	DaemonFixture *fixture,
	const gchar   *broker,
	const gchar   *config,
	gboolean       down
){
	g_autoptr(GError) error = NULL;
	g_autofree gchar *path = NULL;
	g_autofree gchar *yaml = NULL;

	fixture->dir = g_dir_make_tmp("clawt-serve-daemon-XXXXXX", NULL);
	fixture->state = g_build_filename(fixture->dir, "state", NULL);
	fixture->context = g_main_context_new();
	fake_start(fixture->context);

	if (config != NULL) {
		g_free(fake.config);
		fake.config = g_strdup(config);
	}

	if (down)
		soup_server_disconnect(fake.server);

	path = g_build_filename(fixture->dir, "config.yaml", NULL);

	/* a podman that is not there: the broker fails inside the fixture */
	yaml = g_strdup_printf(
		"daemon:\n  tailscale: false\n  state_dir: \"%s\"\n"
		"  socket: \"%s/d.sock\"\n  automation_dir: \"%s/pods\"\n"
		"  tailscale_socket: \"%s\"\n"
		"secrets:\n  dir: \"%s/secrets\"\n"
		"skills:\n  dir: \"%s/skills\"\n  extra_dirs: []\n"
		"defaults:\n  workspace_root: \"%s/agents\"\n"
		"connectors:\n  dir: \"%s/connectors.d\"\n"
		"broker:\n  enabled: true\n  tailscale: false\n"
		"  dashboard_port: 47300\n%s"
		"  connection: \"unix://%s/no-podman.sock\"\n",
		fixture->state, fixture->dir, fixture->dir, fake.path,
		fixture->dir, fixture->dir, fixture->dir, fixture->dir,
		broker != NULL ? broker : "", fixture->dir);
	g_assert_true(g_file_set_contents(path, yaml, -1, &error));
	fixture->daemon = clawt_daemon_new(path, fixture->context);
	clawt_daemon_start(fixture->daemon, &error);
	g_assert_no_error(error);
}

static void
daemon_setup(
	DaemonFixture *fixture,
	const gchar   *broker
){
	daemon_setup_with(fixture, broker, NULL, FALSE);
}

static void
daemon_teardown(
	DaemonFixture *fixture
){
	/* pushed while a cancelled request unwinds, as everywhere else */
	g_main_context_push_thread_default(fixture->context);
	clawt_daemon_stop(fixture->daemon);
	clawt_test_daemon_stopped();
	g_clear_object(&fixture->daemon);

	while (g_main_context_iteration(fixture->context, FALSE))
		;

	g_main_context_pop_thread_default(fixture->context);

	fake_stop();
	g_clear_pointer(&fixture->context, g_main_context_unref);
	clawt_test_remove_tree(fixture->dir);
	g_free(fixture->dir);
	g_free(fixture->state);
}

static JsonNode *
ask(
	DaemonFixture *fixture,
	const gchar   *kind,
	const gchar   *payload_json
){
	g_autoptr(JsonNode) frame = clawt_ipc_request_new(kind, "t1");

	if (payload_json != NULL) {
		g_autoptr(JsonParser) parser = json_parser_new();

		g_assert_true(json_parser_load_from_data(parser, payload_json, -1,
		                                         NULL));
		clawt_ipc_frame_set_payload(
			frame, json_node_copy(json_parser_get_root(parser)));
	}

	return clawt_daemon_handle_request(fixture->daemon, frame);
}

/* The serve state broker.status reports, once it stops being pending. */
static gchar *
settled_state(
	DaemonFixture *fixture,
	gchar        **url
){
	gint64 deadline = g_get_monotonic_time() + 10 * G_USEC_PER_SEC;
	gchar *settled = NULL;

	/* pushed for the whole wait, as the daemon's context is when it runs */
	g_main_context_push_thread_default(fixture->context);

	while (settled == NULL) {
		g_autoptr(JsonNode) reply = ask(fixture, "broker.status", NULL);
		JsonObject *payload = json_object_get_object_member(
			json_node_get_object(reply), "payload");
		JsonObject *serve = json_object_get_object_member(payload, "serve");
		const gchar *state = json_object_get_string_member(serve, "state");

		if (!fixture->daemon->broker_serve_busy &&
		    g_strcmp0(state, "pending") != 0) {
			if (url != NULL)
				*url = g_strdup(json_object_get_string_member_with_default(
					serve, "url", NULL));
			settled = g_strdup(state);
			break;
		}

		g_assert_cmpint(g_get_monotonic_time(), <, deadline);
		g_main_context_iteration(fixture->context, FALSE);
		g_usleep(1000);
	}

	g_main_context_pop_thread_default(fixture->context);

	return settled;
}

static gchar *
stored_url(
	DaemonFixture *fixture
){
	g_autofree gchar *path = g_build_filename(fixture->state, "broker",
	                                          "public-url", NULL);
	gchar *text = NULL;

	if (!g_file_get_contents(path, &text, NULL, NULL))
		return NULL;

	return text;
}

static void
test_daemon_serve(
	void
){
	DaemonFixture fixture = { 0 };
	g_autoptr(JsonNode) on = NULL;
	g_autoptr(JsonNode) check = NULL;
	g_autoptr(JsonNode) off = NULL;
	g_autofree gchar *state = NULL;
	g_autofree gchar *url = NULL;
	g_autofree gchar *stored = NULL;
	g_autoptr(GError) error = NULL;
	g_autoptr(GPtrArray) spec = NULL;
	g_autofree gchar *broker_dir = NULL;
	ClawtBrokerContainerSpec *app = NULL;
	guint i;

	daemon_setup(&fixture, NULL);

	/* off and never asked: tailscaled was not touched */
	g_assert_cmpuint(fake.posts, ==, 0);

	/* on, from a client: written, served, recorded */
	on = ask(&fixture, "broker.serve", "{\"enabled\":true}");
	g_assert_true(json_object_get_boolean_member(json_node_get_object(on),
	                                             "ok"));
	g_assert_true(clawt_config_get_boolean(fixture.daemon->config,
	                                       "broker.serve"));
	state = settled_state(&fixture, &url);
	g_assert_cmpstr(state, ==, "on");
	g_assert_cmpstr(url, ==, "https://" HOST ":47443");
	g_assert_nonnull(strstr(fake.config, "http://127.0.0.1:47300"));
	stored = stored_url(&fixture);
	g_assert_cmpstr(stored, ==, "https://" HOST ":47443");

	/* what AnythingMCP is told: every sign-in comes back to it */
	broker_dir = clawt_broker_dir(fixture.state);
	spec = clawt_broker_build_spec(fixture.daemon->config, fixture.state,
	                               &error);
	g_assert_no_error(error);

	for (i = 0; i < spec->len; i++)
		if (g_strcmp0(((ClawtBrokerContainerSpec *)
		               g_ptr_array_index(spec, i))->name,
		              "clawt-broker-anythingmcp") == 0)
			app = g_ptr_array_index(spec, i);

	g_assert_nonnull(app);
	g_assert_cmpstr(app->public_url, ==, "https://" HOST ":47443");
	g_assert_cmpstr(g_hash_table_lookup(app->env, "SERVER_URL"), ==,
	                "https://" HOST ":47443");
	g_assert_cmpstr(g_hash_table_lookup(app->env, "FRONTEND_URL"), ==,
	                "https://" HOST ":47443");
	g_assert_nonnull(strstr(g_hash_table_lookup(app->env, "CORS_ORIGIN"),
	                        "https://" HOST ":47443"));
	g_assert_nonnull(strstr(g_hash_table_lookup(app->env, "CORS_ORIGIN"),
	                        "http://127.0.0.1:47300"));

	/*
	 * Somebody turns Funnel on for it.  The next check refuses it, takes
	 * the handler down and stops telling the gateway the URL.
	 */
	{
		JsonParser *parser = json_parser_new();
		JsonObject *funnel = json_object_new();

		g_assert_true(json_parser_load_from_data(parser, fake.config, -1,
		                                         NULL));
		json_object_set_boolean_member(funnel, HOST ":47443", TRUE);
		json_object_set_object_member(
			json_node_get_object(json_parser_get_root(parser)),
			"AllowFunnel", funnel);
		g_free(fake.config);
		fake.config = json_to_string(json_parser_get_root(parser), FALSE);
		fake.version++;
		g_object_unref(parser);
	}

	check = ask(&fixture, "broker.serve", NULL);
	g_clear_pointer(&state, g_free);
	g_clear_pointer(&url, g_free);
	state = settled_state(&fixture, &url);
	g_assert_cmpstr(state, ==, "refused");
	g_assert_null(url);
	g_assert_null(strstr(fake.config, "http://127.0.0.1:47300"));
	g_clear_pointer(&stored, g_free);
	stored = stored_url(&fixture);
	g_assert_null(stored);

	/* off: written back, nothing of ours left, nothing stored */
	off = ask(&fixture, "broker.serve", "{\"enabled\":false}");
	g_clear_pointer(&state, g_free);
	state = settled_state(&fixture, NULL);
	g_assert_cmpstr(state, ==, "off");
	g_assert_false(clawt_config_get_boolean(fixture.daemon->config,
	                                        "broker.serve"));
	g_assert_null(strstr(fake.config, "http://127.0.0.1:47300"));

	daemon_teardown(&fixture);
}

/*
 * Turned off while the daemon was down, with a different port: the
 * handler recorded on disk is still found and taken back.
 */
static void
test_daemon_takes_back_after_restart(
	void
){
	DaemonFixture fixture = { 0 };
	g_autofree gchar *state = NULL;
	g_autofree gchar *handler = NULL;
	g_autofree gchar *dir = NULL;
	g_autoptr(GError) error = NULL;

	daemon_setup(&fixture, NULL);
	g_free(fake.config);
	fake.config = g_strdup(
		"{\"TCP\":{\"47999\":{\"HTTPS\":true}},\"Web\":{\"" HOST
		":47999\":{\"Handlers\":{\"/\":{\"Proxy\":\"http://127.0.0.1:47300\"}}}}}");
	dir = g_build_filename(fixture.state, "broker", NULL);
	g_assert_cmpint(g_mkdir_with_parents(dir, 0700), ==, 0);
	handler = g_build_filename(dir, "serve-handler", NULL);
	g_assert_true(g_file_set_contents(handler,
	                                  "47999 http://127.0.0.1:47300\n", -1,
	                                  &error));
	json_node_unref(ask(&fixture, "broker.serve", NULL));
	state = settled_state(&fixture, NULL);
	g_assert_cmpstr(state, ==, "off");
	g_assert_null(strstr(fake.config, "47999"));
	g_assert_false(g_file_test(handler, G_FILE_TEST_EXISTS));

	daemon_teardown(&fixture);
}

static void
test_public_url_checked(
	void
){
	g_autoptr(GError) error = NULL;

	g_assert_true(clawt_broker_check_public_url("https://mcp.example.org",
	                                            &error));
	g_assert_true(clawt_broker_check_public_url("http://100.64.1.2:47300",
	                                            &error));
	g_assert_true(clawt_broker_check_public_url("http://127.0.0.1:47300",
	                                            &error));
	g_assert_false(clawt_broker_check_public_url("http://192.168.1.4:47300",
	                                             &error));
	g_assert_error(error, CLAWT_ERROR, CLAWT_ERROR_CONFIG_INVALID);
	g_clear_error(&error);
	g_assert_false(clawt_broker_check_public_url("https://x.example/dash",
	                                             &error));
	g_clear_error(&error);
	g_assert_false(clawt_broker_check_public_url("https://u:p@x.example",
	                                             &error));
	g_clear_error(&error);
}

/* What every client opens, and says, from one status. */
static void
test_client_rules(
	void
){
	g_autoptr(JsonParser) parser = json_parser_new();
	g_autofree gchar *on = NULL;
	g_autofree gchar *refused = NULL;
	JsonObject *status;

	status = parse(parser,
	               "{\"dashboard_url\":\"http://127.0.0.1:47300\","
	               "\"tailnet_dashboard_url\":\"http://100.64.1.2:47300\","
	               "\"public_url\":\"https://" HOST ":47443\","
	               "\"serve\":{\"state\":\"on\",\"url\":\"https://" HOST
	               ":47443\"}}");
	g_assert_cmpstr(clawt_broker_status_open_url(status), ==,
	                "https://" HOST ":47443");
	on = clawt_broker_serve_caption(status);
	g_assert_nonnull(strstr(on, "tailnet only"));

	status = parse(parser,
	               "{\"dashboard_url\":\"http://127.0.0.1:47300\","
	               "\"tailnet_dashboard_url\":\"http://100.64.1.2:47300\","
	               "\"serve\":{\"state\":\"refused\",\"detail\":\"Funnel is "
	               "on\"}}");
	g_assert_cmpstr(clawt_broker_status_open_url(status), ==,
	                "http://100.64.1.2:47300");
	refused = clawt_broker_serve_caption(status);
	g_assert_nonnull(strstr(refused, "Funnel is on"));

	status = parse(parser, "{\"dashboard_url\":\"http://127.0.0.1:47300\"}");
	g_assert_cmpstr(clawt_broker_status_open_url(status), ==,
	                "http://127.0.0.1:47300");
}

/* ── 0.80.2: everything that is not a plain "no" is not a "no" ────── */

#define FUNNEL_ON "{\"AllowFunnel\":{\"" HOST ":47443\":true}}"

static void
test_funnel_fails_closed(
	void
){
	const gchar *hp = HOST ":47443";

	g_assert_false(clawt_tailscale_serve_config_funnels("{}", hp));
	g_assert_false(clawt_tailscale_serve_config_funnels(
		"{\"AllowFunnel\":{\"" HOST ":47443\":false}}", hp));
	g_assert_false(clawt_tailscale_serve_config_funnels(
		"{\"AllowFunnel\":{\"" HOST ":443\":true}}", hp));
	g_assert_true(clawt_tailscale_serve_config_funnels("{ not json", hp));
	g_assert_true(clawt_tailscale_serve_config_funnels("[]", hp));
	g_assert_true(clawt_tailscale_serve_config_funnels(
		"{\"AllowFunnel\":\"what\"}", hp));
	g_assert_true(clawt_tailscale_serve_config_funnels(
		"{\"AllowFunnel\":{\"" HOST ":47443\":\"yes\"}}", hp));
}

/* `tailscale funnel PORT` without --bg keeps its flag in a session. */
static void
test_funnel_foreground(
	void
){
	const gchar *config = "{\"Foreground\":{\"s1\":" FUNNEL_ON "}}";
	g_autoptr(GError) error = NULL;
	g_autofree gchar *out = NULL;
	gboolean changed = FALSE;

	g_assert_true(clawt_tailscale_serve_config_funnels(config,
	                                                   HOST ":47443"));
	out = clawt_tailscale_serve_config_edit(config, HOST, 47443, TARGET, TRUE,
	                                        &changed, &error);
	g_assert_null(out);
	g_assert_error(error, CLAWT_ERROR, CLAWT_ERROR_PERMISSION_DENIED);
}

static void
test_check_unreadable(
	void
){
	g_autoptr(GMainContext) context = g_main_context_new();
	Outcome outcome = { 0 };

	fake_start(context);
	g_free(fake.config);
	fake.config = g_strdup("{ not json");
	clawt_tailscale_funnel_check_async(context, HOST ":47443", NULL,
	                                   on_checked, &outcome);
	wait_for(context, &outcome);
	g_assert_false(outcome.ok);
	g_assert_nonnull(outcome.error);
	fake_stop();
	outcome_clear(&outcome);
}

/* The takedown itself refused: the error says it is still up. */
static void
test_takedown_refused(
	void
){
	g_autoptr(GMainContext) context = g_main_context_new();
	Outcome outcome = { 0 };

	fake_start(context);
	g_free(fake.config);
	fake.config = g_strdup(
		"{\"TCP\":{\"47443\":{\"HTTPS\":true}},\"Web\":{\"" HOST
		":47443\":{\"Handlers\":{\"/\":{\"Proxy\":\"" TARGET "\"}}}},"
		"\"AllowFunnel\":{\"" HOST ":47443\":true}}");
	fake.forbid_writes = TRUE;
	serve(context, TRUE, &outcome);
	g_assert_false(outcome.ok);
	g_assert_false(outcome.changed);
	g_assert_nonnull(strstr(outcome.error->message, "Funnel"));
	g_assert_nonnull(strstr(outcome.error->message, "still"));
	fake_stop();
	outcome_clear(&outcome);
}

static void
check_public_refused(
	const gchar *public_url,
	const gchar *config,
	gboolean     down,
	const gchar *expected
){
	DaemonFixture fixture = { 0 };
	g_autofree gchar *line = g_strdup_printf("  public_url: \"%s\"\n",
	                                         public_url);
	g_autofree gchar *state = NULL;
	g_autofree gchar *stored = NULL;

	daemon_setup_with(&fixture, line, config, down);
	state = settled_state(&fixture, NULL);
	stored = stored_url(&fixture);
	g_assert_cmpstr(state, ==, expected);
	g_assert_null(stored);
	daemon_teardown(&fixture);
}

static void
test_public_tailscaled_down(
	void
){
	check_public_refused("https://" HOST ":47443", NULL, TRUE, "error");
}

static void
test_public_host_spellings(
	void
){
	check_public_refused("https://FLEET.Example-Tailnet.TS.NET:47443",
	                     FUNNEL_ON, FALSE, "refused");
	check_public_refused("https://" HOST ".:47443", FUNNEL_ON, FALSE,
	                     "refused");
}

static gboolean
handler_recorded(
	DaemonFixture *fixture
){
	g_autofree gchar *path = g_build_filename(fixture->state, "broker",
	                                          "serve-handler", NULL);

	return g_file_test(path, G_FILE_TEST_EXISTS);
}

/*
 * A take-back that fails, three ways: the record is kept, it says so, it
 * waits for the minute timer rather than spinning, and it succeeds once
 * tailscaled answers again.
 */
static void
check_take_back(
	gint how
){
	DaemonFixture fixture = { 0 };
	g_autofree gchar *state = NULL;
	g_autofree gchar *after = NULL;
	gint64 until;
	guint started = 0;
	gboolean was_busy = FALSE;

	daemon_setup(&fixture, NULL);
	json_node_unref(ask(&fixture, "broker.serve", "{\"enabled\":true}"));
	state = settled_state(&fixture, NULL);
	g_assert_cmpstr(state, ==, "on");
	g_assert_true(handler_recorded(&fixture));

	if (how == 0)
		fake.forbid_writes = TRUE;
	else if (how == 1)
		soup_server_disconnect(fake.server);
	else
		g_assert_cmpint(g_unlink(fake.path), ==, 0);

	json_node_unref(ask(&fixture, "broker.serve", "{\"enabled\":false}"));
	until = g_get_monotonic_time() + 400 * 1000;
	g_main_context_push_thread_default(fixture.context);

	while (g_get_monotonic_time() < until) {
		g_main_context_iteration(fixture.context, FALSE);

		if (fixture.daemon->broker_serve_busy && !was_busy)
			started++;

		was_busy = fixture.daemon->broker_serve_busy;
		g_usleep(500);
	}

	g_main_context_pop_thread_default(fixture.context);
	g_assert_false(fixture.daemon->broker_serve_busy);
	g_assert_cmpuint(started, <=, 1);
	g_assert_true(handler_recorded(&fixture));
	g_assert_nonnull(fixture.daemon->broker_serve_recheck);
	g_assert_cmpstr(fixture.daemon->broker_serve_state, ==, "error");
	g_assert_nonnull(strstr(fixture.daemon->broker_serve_detail, "still"));

	{
		g_autofree gchar *stored = stored_url(&fixture);

		g_assert_null(stored);
	}

	if (how == 0) {
		fake.forbid_writes = FALSE;
		json_node_unref(ask(&fixture, "broker.serve", NULL));
		after = settled_state(&fixture, NULL);
		g_assert_cmpstr(after, ==, "off");
		g_assert_false(handler_recorded(&fixture));
		g_assert_null(strstr(fake.config, TARGET));
		g_assert_null(fixture.daemon->broker_serve_recheck);
	}

	daemon_teardown(&fixture);
}

static void test_take_back_forbidden(void) { check_take_back(0); }
static void test_take_back_refused(void) { check_take_back(1); }
static void test_take_back_missing(void) { check_take_back(2); }

/* ── 0.80.3 ───────────────────────────────────────────────────────── */

#define SERVED_AT(host) \
	"\"TCP\":{\"47443\":{\"HTTPS\":true}},\"Web\":{\"" host \
	":47443\":{\"Handlers\":{\"/\":{\"Proxy\":\"" TARGET "\"}}}}"

/*
 * Enabling cannot get as far as a certificate, and a handler of ours is
 * already there with Funnel on: it comes down all the same.
 */
static void
check_blocked_takedown(
	gboolean     certs,
	gboolean     status_fails,
	const gchar *config
){
	g_autoptr(GMainContext) context = g_main_context_new();
	Outcome outcome = { 0 };

	fake_start(context);
	fake.certs = certs;
	fake.status_fails = status_fails;
	g_free(fake.config);
	fake.config = g_strdup(config);
	serve(context, TRUE, &outcome);
	g_assert_false(outcome.ok);
	g_assert_error(outcome.error, CLAWT_ERROR, CLAWT_ERROR_PERMISSION_DENIED);
	g_assert_nonnull(strstr(outcome.error->message, "Funnel"));
	g_assert_true(outcome.changed);
	g_assert_null(strstr(fake.config, TARGET));
	fake_stop();
	outcome_clear(&outcome);
}

static void
test_blocked_takedown(
	void
){
	const gchar *on = "{" SERVED_AT(HOST) ",\"AllowFunnel\":{\"" HOST
	                  ":47443\":true}}";

	check_blocked_takedown(FALSE, FALSE, on);
	check_blocked_takedown(TRUE, TRUE, on);
}

/* Nothing funnelled: the first reason is reported and nothing is touched. */
static void
test_blocked_keeps_reason(
	void
){
	g_autoptr(GMainContext) context = g_main_context_new();
	Outcome outcome = { 0 };

	fake_start(context);
	g_free(fake.config);
	fake.config = g_strdup("{" SERVED_AT(HOST) "}");
	fake.certs = FALSE;
	serve(context, TRUE, &outcome);
	g_assert_error(outcome.error, CLAWT_ERROR, CLAWT_ERROR_NOT_SUPPORTED);
	g_assert_cmpuint(fake.posts, ==, 0);

	fake.status_fails = TRUE;
	serve(context, TRUE, &outcome);
	g_assert_error(outcome.error, CLAWT_ERROR, CLAWT_ERROR_FAILED);
	g_assert_cmpuint(fake.posts, ==, 0);

	fake_stop();
	outcome_clear(&outcome);
}

/* Another machine's Funnel is not in this one's configuration. */
static void
test_public_other_machine(
	void
){
	check_public_refused("https://other.example-tailnet.ts.net:47443", NULL,
	                     FALSE, "error");
}

/* A config nobody can read says a handler of ours may still be up. */
static void
test_unchecked_handler_said(
	void
){
	DaemonFixture fixture = { 0 };
	g_autofree gchar *state = NULL;

	daemon_setup(&fixture, NULL);
	json_node_unref(ask(&fixture, "broker.serve", "{\"enabled\":true}"));
	state = settled_state(&fixture, NULL);
	g_assert_cmpstr(state, ==, "on");
	g_free(fake.config);
	fake.config = g_strdup("{ not json");
	json_node_unref(ask(&fixture, "broker.serve", NULL));
	g_free(state);
	state = settled_state(&fixture, NULL);
	g_assert_cmpstr(state, ==, "error");
	g_assert_nonnull(strstr(fixture.daemon->broker_serve_detail, "unchecked"));
	g_assert_true(handler_recorded(&fixture));
	daemon_teardown(&fixture);
}

/* The bound on how long a Funnel somebody turns on goes unnoticed. */
static void
test_recheck_is_seconds(
	void
){
	DaemonFixture fixture = { 0 };
	g_autofree gchar *state = NULL;
	gint64 ready;

	daemon_setup(&fixture, NULL);
	json_node_unref(ask(&fixture, "broker.serve", "{\"enabled\":true}"));
	state = settled_state(&fixture, NULL);
	g_assert_nonnull(fixture.daemon->broker_serve_recheck);
	ready = g_source_get_ready_time(fixture.daemon->broker_serve_recheck);
	g_assert_cmpint(ready, >, 0);
	g_assert_cmpint(ready - g_get_monotonic_time(), <=,
	                6 * G_USEC_PER_SEC);
	daemon_teardown(&fixture);
}

/*
 * The gateway restarts exactly when what it was told is no longer what it
 * should be told -- judged by what it was told, never by the stored file,
 * which under a reloaded config already reads as nothing.
 */
static void
check_restart(
	const gchar *told,
	gboolean     reload,
	gboolean     restarts
){
	DaemonFixture fixture = { 0 };
	g_autofree gchar *state = NULL;
	gint64 deadline = g_get_monotonic_time() + 10 * G_USEC_PER_SEC;

	daemon_setup_with(&fixture, "  public_url: \"https://" HOST ":47443\"\n",
	                  NULL, FALSE);
	state = settled_state(&fixture, NULL);
	g_assert_cmpstr(state, ==, "on");

	/* the fixture's broker fails for want of a podman; let it */
	while (clawt_broker_get_state(fixture.daemon->broker) !=
	       CLAWT_BROKER_STATE_ERROR) {
		g_assert_cmpint(g_get_monotonic_time(), <, deadline);
		g_main_context_iteration(fixture.context, FALSE);
		g_usleep(1000);
	}

	clawt_broker_test_set_running(fixture.daemon->broker, told);
	g_assert_cmpint(clawt_broker_get_state(fixture.daemon->broker), ==,
	                CLAWT_BROKER_STATE_RUNNING);

	if (reload) {
		/* edited to a name Funnel is on for, which is then refused */
		g_free(fake.config);
		fake.config = g_strdup("{\"AllowFunnel\":{\"" HOST ":8443\":true}}");
		g_assert_true(clawt_config_set_string(
			fixture.daemon->config, "broker.public_url",
			"https://" HOST ":8443"));
	}

	json_node_unref(ask(&fixture, "broker.serve", NULL));
	g_free(state);
	state = settled_state(&fixture, NULL);
	g_assert_cmpstr(state, ==, reload ? "refused" : "on");

	if (restarts) {
		gint64 stop_deadline = g_get_monotonic_time() + 10 * G_USEC_PER_SEC;

		/*
		 * Stop returns at once.  A broker that really was up is still
		 * STOPPING here, and the backend's answer arrives on this
		 * context.  Drain that before judging, so a refused stop is
		 * this test's failure rather than one that lands inside a
		 * later wait on the same context.  A broker that never came
		 * up is not STOPPING: nothing is iterated, and the assertion
		 * below is the whole check.
		 */
		g_main_context_push_thread_default(fixture.context);
		while (clawt_broker_get_state(fixture.daemon->broker) ==
		       CLAWT_BROKER_STATE_STOPPING) {
			g_assert_cmpint(g_get_monotonic_time(), <, stop_deadline);
			g_main_context_iteration(fixture.context, FALSE);
			g_usleep(1000);
		}
		g_main_context_pop_thread_default(fixture.context);
		g_assert_cmpint(clawt_broker_get_state(fixture.daemon->broker), !=,
		                CLAWT_BROKER_STATE_RUNNING);
	} else
		g_assert_cmpint(clawt_broker_get_state(fixture.daemon->broker), ==,
		                CLAWT_BROKER_STATE_RUNNING);

	daemon_teardown(&fixture);
}

static void
test_restart(
	void
){
	/* told what it should be told: left alone */
	check_restart("https://" HOST ":47443", FALSE, FALSE);

	/* told its loopback URLs, and now there is one: restarted */
	check_restart(NULL, FALSE, TRUE);

	/* told a URL that is now refused: restarted without it */
	check_restart("https://" HOST ":47443", TRUE, TRUE);
}

/* A client waiting on broker.serve is answered when the daemon stops. */
static void
test_waiting_answered(
	void
){
	DaemonFixture fixture = { 0 };
	g_autofree gchar *path = NULL;
	g_autofree gchar *line = NULL;
	g_autoptr(JsonNode) frame = clawt_ipc_request_new("broker.serve", "w1");
	g_autoptr(GSocketAddress) address = NULL;
	g_autoptr(GSocketClient) client = g_socket_client_new();
	g_autoptr(GSocketConnection) connection = NULL;
	g_autoptr(GError) error = NULL;
	gint64 deadline = g_get_monotonic_time() + 10 * G_USEC_PER_SEC;
	gchar reply[8192] = { 0 };
	gsize got = 0;

	daemon_setup(&fixture, NULL);
	fake.stall = TRUE;
	path = g_build_filename(fixture.dir, "d.sock", NULL);
	address = g_unix_socket_address_new(path);
	connection = g_socket_client_connect(
		client, G_SOCKET_CONNECTABLE(address), NULL, &error);
	g_assert_no_error(error);
	g_socket_set_timeout(g_socket_connection_get_socket(connection), 5);

	{
		g_autoptr(JsonParser) parser = json_parser_new();

		g_assert_true(json_parser_load_from_data(
			parser, "{\"enabled\":true}", -1, NULL));
		clawt_ipc_frame_set_payload(
			frame, json_node_copy(json_parser_get_root(parser)));
		line = clawt_ipc_frame_to_line(frame);
	}

	g_assert_true(g_output_stream_write_all(
		g_io_stream_get_output_stream(G_IO_STREAM(connection)), line,
		strlen(line), NULL, NULL, &error));
	g_assert_no_error(error);
	g_main_context_push_thread_default(fixture.context);

	while (fixture.daemon->broker_serve_waiting == NULL ||
	       fake.stalled->len == 0) {
		g_assert_cmpint(g_get_monotonic_time(), <, deadline);
		g_main_context_iteration(fixture.context, FALSE);
		g_usleep(1000);
	}

	g_main_context_pop_thread_default(fixture.context);
	g_assert_cmpuint(fixture.daemon->broker_serve_waiting->len, ==, 1);
	clawt_daemon_stop(fixture.daemon);
	clawt_test_daemon_stopped();

	for (;;) {
		gssize n = g_input_stream_read(
			g_io_stream_get_input_stream(G_IO_STREAM(connection)),
			reply + got, sizeof(reply) - 1 - got, NULL, NULL);

		if (n <= 0)
			break;

		got += n;
	}

	g_assert_nonnull(strstr(reply, "w1"));
	g_assert_nonnull(strstr(reply, "stopping"));
	g_assert_null(fixture.daemon->broker_serve_recheck);
	daemon_teardown(&fixture);
}

int
main(
	int   argc,
	char *argv[]
){
	clawt_test_init(&argc, &argv);

	g_test_add_func("/tailscale-serve/edit/adds", test_edit_adds_and_is_idempotent);
	g_test_add_func("/tailscale-serve/edit/keeps-theirs",
	                test_edit_keeps_what_is_not_ours);
	g_test_add_func("/tailscale-serve/edit/refuses", test_edit_refuses);
	g_test_add_func("/tailscale-serve/edit/remove-only-ours",
	                test_edit_remove_only_ours);
	g_test_add_func("/tailscale-serve/status-and-url", test_status_and_url);
	g_test_add_func("/tailscale-serve/localapi/round-trip", test_round_trip);
	g_test_add_func("/tailscale-serve/localapi/refusals", test_refusals);
	g_test_add_func("/tailscale-serve/localapi/no-tailscaled",
	                test_no_tailscaled);
	g_test_add_func("/tailscale-serve/public-url", test_public_url_checked);
	g_test_add_func("/tailscale-serve/client-rules", test_client_rules);
	g_test_add_func("/tailscale-serve/daemon/serve", test_daemon_serve);
	g_test_add_func("/tailscale-serve/daemon/takes-back-after-restart",
	                test_daemon_takes_back_after_restart);

	g_test_add_func("/tailscale-serve/funnel/fails-closed", test_funnel_fails_closed);
	g_test_add_func("/tailscale-serve/funnel/foreground", test_funnel_foreground);
	g_test_add_func("/tailscale-serve/funnel/unreadable", test_check_unreadable);
	g_test_add_func("/tailscale-serve/funnel/takedown-refused", test_takedown_refused);
	g_test_add_func("/tailscale-serve/public/tailscaled-down", test_public_tailscaled_down);
	g_test_add_func("/tailscale-serve/public/host-spellings", test_public_host_spellings);
	g_test_add_func("/tailscale-serve/take-back/forbidden", test_take_back_forbidden);
	g_test_add_func("/tailscale-serve/take-back/refused", test_take_back_refused);
	g_test_add_func("/tailscale-serve/take-back/missing", test_take_back_missing);
	g_test_add_func("/tailscale-serve/blocked/takedown", test_blocked_takedown);
	g_test_add_func("/tailscale-serve/blocked/keeps-reason", test_blocked_keeps_reason);
	g_test_add_func("/tailscale-serve/public/other-machine", test_public_other_machine);
	g_test_add_func("/tailscale-serve/daemon/unchecked-said", test_unchecked_handler_said);
	g_test_add_func("/tailscale-serve/daemon/recheck-seconds", test_recheck_is_seconds);
	g_test_add_func("/tailscale-serve/daemon/restart", test_restart);
	g_test_add_func("/tailscale-serve/daemon/waiting-answered", test_waiting_answered);

	return g_test_run();
}
