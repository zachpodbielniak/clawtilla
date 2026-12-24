/*
 * test-mailserver.c - The fleet's Stalwart, as data
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * The container the daemon would make, without podman: the pinned image
 * (and the refusal of an unpinned one), the ports on mailserver.bind and
 * nowhere else, the recovery administrator from a password made once
 * and never again, the image's own arguments, the two bound directories
 * in a private parent, the relay's password as an environment variable
 * and never in Stalwart's store.  The live half is
 * test-mailserver-integration.c.
 */

#include <clawtilla.h>
#include "core/clawt-daemon-private.h"
#include "integration/clawt-broker-private.h"

#include <gio/gunixsocketaddress.h>
#include <glib/gstdio.h>
#include <libsoup/soup.h>
#include <string.h>

#include "clawt-test-util.h"

typedef struct {
	gchar       *dir;
	gchar       *state_dir;
	ClawtConfig *config;
} Fixture;

static void
fixture_setup(
	Fixture     *fixture,
	const gchar *extra
){
	g_autoptr(GError) error = NULL;
	g_autofree gchar *yaml = NULL;

	fixture->dir = g_dir_make_tmp("clawt-mailserver-XXXXXX", NULL);
	fixture->state_dir = g_build_filename(fixture->dir, "state", NULL);
	yaml = g_strdup_printf(
		"daemon:\n  state_dir: \"%s\"\n"
		"defaults:\n  workspace_root: \"%s/agents\"\n"
		"secrets:\n  dir: \"%s/secrets\"\n"
		"mailserver:\n  mode: managed\n  domain: agents.test\n%s",
		fixture->state_dir, fixture->dir, fixture->dir,
		extra != NULL ? extra : "");
	fixture->config = clawt_config_load_from_string(yaml, &error);
	g_assert_no_error(error);
}

static void
fixture_teardown(
	Fixture *fixture
){
	g_clear_object(&fixture->config);
	clawt_test_remove_tree(fixture->dir);
	g_free(fixture->dir);
	g_free(fixture->state_dir);
}

static void
test_spec(
	void
){
	Fixture fixture = { 0 };
	const ClawtBrokerFlavour *flavour = clawt_mailserver_flavour();
	g_autoptr(GError) error = NULL;
	g_autoptr(GPtrArray) spec = NULL;
	g_autofree gchar *password = NULL;
	g_autofree gchar *again = NULL;
	g_autofree gchar *expected_admin = NULL;
	g_autofree gchar *password_path = NULL;
	g_autofree gchar *data_dir = NULL;
	g_autofree gchar *health = NULL;
	ClawtBrokerContainerSpec *one;
	ClawtMount *mount;
	struct stat info;

	fixture_setup(&fixture, "  bind: 100.64.1.2\n  http_port: 47481\n");

	g_assert_true(flavour->enabled(fixture.config));
	g_assert_cmpstr(flavour->label(fixture.config), ==, "Stalwart");
	g_assert_true(flavour->prepare(fixture.config, fixture.state_dir, &error));
	g_assert_no_error(error);

	spec = flavour->build_spec(fixture.config, fixture.state_dir, &error);
	g_assert_no_error(error);
	g_assert_cmpuint(spec->len, ==, 1);
	one = g_ptr_array_index(spec, 0);

	g_assert_cmpstr(one->name, ==, CLAWT_MAILSERVER_CONTAINER);
	g_assert_cmpstr(one->image, ==, CLAWT_MAILSERVER_DEFAULT_IMAGE);
	/* its own arguments, never the container default `sleep infinity` */
	g_assert_nonnull(strstr(one->command, "/etc/stalwart/config.json"));
	g_assert_null(strstr(one->command, "sleep"));

	/* ports on the bind, never every address */
	g_assert_nonnull(strstr(one->ports, "\"host_ip\":\"100.64.1.2\""));
	g_assert_nonnull(strstr(one->ports, "\"host_port\":47481"));
	g_assert_nonnull(strstr(one->ports, "\"container_port\":8080"));
	g_assert_nonnull(strstr(one->ports, "\"container_port\":25"));
	g_assert_null(strstr(one->ports, "0.0.0.0"));

	/* the recovery administrator, from the generated password */
	password = clawt_mailserver_admin_password(fixture.state_dir, &error);
	g_assert_no_error(error);
	g_assert_cmpuint(strlen(password), >=, 32);
	expected_admin = g_strconcat("admin:", password, NULL);
	g_assert_cmpstr(g_hash_table_lookup(one->env, "STALWART_RECOVERY_ADMIN"), ==,
	                expected_admin);
	g_assert_false(g_hash_table_contains(one->env, "CLAWT_RELAY_PASSWORD"));

	/* 0600, inside a 0700 directory nobody else can enter */
	password_path = g_build_filename(fixture.state_dir, "mailserver",
	                                 "admin-password", NULL);
	g_assert_cmpint(g_stat(password_path, &info), ==, 0);
	g_assert_cmpint(info.st_mode & 0777, ==, 0600);
	{
		g_autofree gchar *parent = clawt_mailserver_dir(fixture.state_dir);

		g_assert_cmpint(g_stat(parent, &info), ==, 0);
		g_assert_cmpint(info.st_mode & 0777, ==, 0700);
	}
	data_dir = g_build_filename(fixture.state_dir, "mailserver", "data", NULL);
	g_assert_cmpint(g_stat(data_dir, &info), ==, 0);
	g_assert_cmpint(info.st_mode & 0777, ==, 0777);

	/* two binds, private labels */
	g_assert_cmpuint(one->mounts->len, ==, 2);
	mount = g_ptr_array_index(one->mounts, 1);
	g_assert_cmpstr(clawt_mount_get_target(mount), ==, "/var/lib/stalwart");
	g_assert_cmpint(clawt_mount_get_mount_type(mount), ==, CLAWT_MOUNT_BIND);
	g_assert_cmpint(clawt_mount_get_relabel(mount), ==, CLAWT_RELABEL_PRIVATE);

	/* never regenerated: a second prepare keeps the server's admin */
	g_assert_true(flavour->prepare(fixture.config, fixture.state_dir, &error));
	again = clawt_mailserver_admin_password(fixture.state_dir, &error);
	g_assert_cmpstr(again, ==, password);

	health = flavour->health_url(fixture.config);
	g_assert_cmpstr(health, ==, "http://100.64.1.2:47481/healthz/live");

	fixture_teardown(&fixture);
}

static void
test_unpinned_image_refused(
	void
){
	Fixture fixture = { 0 };
	g_autoptr(GError) error = NULL;
	g_autoptr(GPtrArray) spec = NULL;

	fixture_setup(&fixture, "  image: docker.io/stalwartlabs/stalwart:latest\n");
	g_assert_true(clawt_mailserver_flavour()->prepare(fixture.config,
	                                                  fixture.state_dir, &error));
	spec = clawt_mailserver_build_spec(fixture.config, fixture.state_dir, &error);
	g_assert_null(spec);
	g_assert_nonnull(error);
	fixture_teardown(&fixture);
}

static void
test_relay_password_is_an_environment(
	void
){
	Fixture fixture = { 0 };
	g_autoptr(GError) error = NULL;
	g_autoptr(GPtrArray) spec = NULL;

	g_setenv("CLAWT_TEST_RELAY_PW", "relay-secret", TRUE);
	fixture_setup(&fixture,
	              "  relay_host: smtp.relay.test\n"
	              "  relay_username: fleet\n"
	              "  relay_password: {env: CLAWT_TEST_RELAY_PW}\n");
	g_assert_true(clawt_mailserver_flavour()->prepare(fixture.config,
	                                                  fixture.state_dir, &error));
	spec = clawt_mailserver_build_spec(fixture.config, fixture.state_dir, &error);
	g_assert_no_error(error);

	/* The build names the variable; the broker fills what it resolved. */
	g_assert_cmpstr(clawt_mailserver_flavour()->secret_key, ==,
	                "mailserver.relay_password");
	g_assert_cmpuint(clawt_broker_spec_fill_secret(
		spec, clawt_mailserver_flavour()->secret_env, "relay-secret\n"),
		==, 1);
	g_assert_cmpstr(g_hash_table_lookup(
		((ClawtBrokerContainerSpec *)g_ptr_array_index(spec, 0))->env,
		"CLAWT_RELAY_PASSWORD"), ==, "relay-secret");
	fixture_teardown(&fixture);
}

/*
 * A `command:` relay password was run inside build_spec, which the
 * broker calls on the daemon's loop: a locked password manager held
 * every client for the command's whole timeout (VENTURE #907 item 3).
 * The build must run nothing; the command leaves a mark when it runs.
 */
static void
test_relay_command_is_not_run_by_the_build(
	void
){
	Fixture fixture = { 0 };
	g_autoptr(GError) error = NULL;
	g_autoptr(GPtrArray) spec = NULL;
	g_autofree gchar *yaml = NULL;
	g_autofree gchar *mark = NULL;
	g_autofree gchar *dir = g_dir_make_tmp("clawt-relay-XXXXXX", NULL);

	mark = g_build_filename(dir, "ran", NULL);
	yaml = g_strdup_printf(
		"  relay_host: smtp.relay.test\n"
		"  relay_username: fleet\n"
		"  relay_password: {command: \"sh -c 'touch %s; printf pw'\"}\n",
		mark);
	fixture_setup(&fixture, yaml);
	g_assert_true(clawt_mailserver_flavour()->prepare(fixture.config,
	                                                  fixture.state_dir, &error));
	spec = clawt_mailserver_build_spec(fixture.config, fixture.state_dir, &error);
	g_assert_no_error(error);
	g_assert_nonnull(spec);
	g_assert_false(g_file_test(mark, G_FILE_TEST_EXISTS));
	g_assert_true(g_hash_table_contains(
		((ClawtBrokerContainerSpec *)g_ptr_array_index(spec, 0))->env,
		"CLAWT_RELAY_PASSWORD"));
	fixture_teardown(&fixture);
	clawt_test_remove_tree(dir);
}

static void
test_modes(
	void
){
	g_autoptr(GError) error = NULL;
	g_autoptr(ClawtConfig) off = clawt_config_load_from_string(
		"mailserver:\n  mode: \"off\"\n", &error);
	g_autoptr(ClawtConfig) external = clawt_config_load_from_string(
		"mailserver:\n  mode: external\n  url: https://mail.example.org\n", &error);
	g_autoptr(ClawtConfig) typo = clawt_config_load_from_string(
		"mailserver:\n  mode: manged\n", &error);

	g_assert_cmpint(clawt_mailserver_get_mode(off), ==, CLAWT_MAIL_SERVER_OFF);
	g_assert_cmpint(clawt_mailserver_get_mode(external), ==,
	                CLAWT_MAIL_SERVER_EXTERNAL);
	/* a word this build does not know runs nothing, never "managed" */
	g_assert_cmpint(clawt_mailserver_get_mode(typo), ==, CLAWT_MAIL_SERVER_OFF);
	g_assert_false(clawt_mailserver_flavour()->enabled(external));
}

static void
test_generated_password(
	void
){
	g_autoptr(GError) error = NULL;
	g_autofree gchar *one = clawt_mailserver_generate_password(&error);
	g_autofree gchar *two = clawt_mailserver_generate_password(&error);

	g_assert_no_error(error);
	g_assert_cmpstr(one, !=, two);
	g_assert_cmpuint(strlen(one), >=, 32);
}

/* ── What a reload does to a running server ──────────────────────── */

typedef struct {
	gboolean  done;
	gboolean  answer;
	gboolean  needs_restart;
	GError   *error;
} Wait;

static gboolean
on_watchdog(
	gpointer data
){
	*(gboolean *)data = TRUE;
	return G_SOURCE_REMOVE;
}

static void
wait_done(
	Wait *wait
){
	gboolean fired = FALSE;
	GSource *watchdog = g_timeout_source_new_seconds(20);

	g_source_set_callback(watchdog, on_watchdog, &fired, NULL);
	g_source_attach(watchdog, NULL);
	while (!wait->done && !fired)
		g_main_context_iteration(NULL, TRUE);
	g_source_destroy(watchdog);
	g_source_unref(watchdog);
	g_assert_false(fired);
}

static void
on_refreshed(
	GObject      *source,
	GAsyncResult *result,
	gpointer      data
){
	Wait *wait = data;

	wait->answer = clawt_broker_refresh_finish(CLAWT_BROKER(source), result,
	                                           &wait->error);
	wait->done = TRUE;
}

/* Whether a refresh of @broker, claimed running, restarts it. */
static gboolean
refresh_restarts_full(
	ClawtBroker *broker,
	gboolean     reread
){
	Wait wait = { 0 };

	clawt_broker_test_set_running(broker, NULL);
	clawt_broker_refresh_async(broker, reread, on_refreshed, &wait);
	wait_done(&wait);
	g_assert_no_error(wait.error);
	return wait.answer;
}

static gboolean
refresh_restarts(
	ClawtBroker *broker
){
	return refresh_restarts_full(broker, TRUE);
}

/* The start a restart began fails: there is no container module. */
static void
settle(
	ClawtBroker *broker
){
	gint64 deadline = g_get_monotonic_time() + 20 * G_USEC_PER_SEC;

	while (clawt_broker_get_state(broker) != CLAWT_BROKER_STATE_ERROR &&
	       g_get_monotonic_time() < deadline)
		g_main_context_iteration(NULL, TRUE);
	g_assert_cmpint(clawt_broker_get_state(broker), ==,
	                CLAWT_BROKER_STATE_ERROR);
}

/*
 * A relay password that was set, changed or taken away restarts a
 * running server: it is a variable in the container's environment, fixed
 * when the container is made, so a reload that only wrote the route left
 * every message refused by the relay until somebody restarted it.
 */
static void
test_a_changed_relay_password_restarts(
	void
){
	Fixture fixture = { 0 };
	g_autoptr(ClawtPodBridge) bridge = NULL;
	g_autoptr(ClawtBroker) broker = NULL;
	g_autoptr(ClawtConfig) direct = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *dir = g_dir_make_tmp("clawt-relay-pw-XXXXXX", NULL);
	g_autofree gchar *file = g_build_filename(dir, "pw", NULL);
	g_autofree gchar *yaml = NULL;
	Wait wait = { 0 };

	yaml = g_strdup_printf("  relay_host: smtp.relay.test\n"
	                       "  relay_password: {file: \"%s\"}\n", file);
	fixture_setup(&fixture, yaml);
	g_assert_true(g_file_set_contents(file, "one\n", -1, NULL));
	g_assert_true(clawt_mailserver_flavour()->prepare(fixture.config,
	                                                  fixture.state_dir, &error));

	/* no modules there, so nothing can reach this machine's podman */
	bridge = clawt_pod_bridge_new(dir);
	broker = clawt_broker_new_flavoured(bridge, NULL,
	                                    clawt_mailserver_flavour());
	clawt_broker_set_config(broker, fixture.config, fixture.state_dir);

	/* containers made with no password at all */
	g_assert_true(refresh_restarts(broker));
	settle(broker);

	/* now made with "one": the same again changes nothing */
	g_assert_false(refresh_restarts(broker));

	/* another value behind the same file */
	g_assert_true(g_file_set_contents(file, "two\n", -1, NULL));
	g_assert_true(refresh_restarts(broker));
	settle(broker);
	g_assert_false(refresh_restarts(broker));

	/* unreadable: said, and the server is left alone */
	g_assert_cmpint(g_unlink(file), ==, 0);
	clawt_broker_test_set_running(broker, NULL);
	clawt_broker_refresh_async(broker, TRUE, on_refreshed, &wait);
	wait_done(&wait);
	g_assert_nonnull(wait.error);
	g_assert_false(wait.answer);
	g_assert_cmpint(clawt_broker_get_state(broker), ==,
	                CLAWT_BROKER_STATE_RUNNING);
	g_clear_error(&wait.error);

	/* the relay taken out: the container gives the password up */
	{
		g_autofree gchar *plain = g_strdup_printf(
			"daemon:\n  state_dir: \"%s\"\n"
			"mailserver:\n  mode: managed\n  domain: agents.test\n",
			fixture.state_dir);

		direct = clawt_config_load_from_string(plain, &error);
		g_assert_no_error(error);
	}
	clawt_broker_set_config(broker, direct, fixture.state_dir);
	g_assert_true(refresh_restarts(broker));
	settle(broker);

	fixture_teardown(&fixture);
	clawt_test_remove_tree(dir);
}

/* @config's mail server on @port, its relay password from @command. */
static ClawtConfig *
command_config(
	Fixture     *fixture,
	const gchar *command,
	guint        port
){
	g_autoptr(GError) error = NULL;
	g_autofree gchar *yaml = g_strdup_printf(
		"daemon:\n  state_dir: \"%s\"\n"
		"mailserver:\n  mode: managed\n  domain: agents.test\n"
		"  http_port: %u\n  relay_host: smtp.relay.test\n"
		"  relay_password: {command: \"%s\"}\n",
		fixture->state_dir, port, command);
	ClawtConfig *config = clawt_config_load_from_string(yaml, &error);

	g_assert_no_error(error);
	return config;
}

/*
 * A port is fixed when the container is made too, and the inboxes take
 * their address from the configuration: left alone, the server went on
 * publishing the old port while every inbox asked at the new one.  And a
 * `command:` password is run again only for a reload somebody asked for,
 * not after each setting that is saved.
 */
static void
test_a_changed_port_restarts(
	void
){
	Fixture fixture = { 0 };
	g_autoptr(ClawtPodBridge) bridge = NULL;
	g_autoptr(ClawtBroker) broker = NULL;
	g_autoptr(ClawtConfig) config = NULL;
	g_autoptr(ClawtConfig) moved = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *dir = g_dir_make_tmp("clawt-relay-port-XXXXXX", NULL);
	g_autofree gchar *file = g_build_filename(dir, "pw", NULL);
	g_autofree gchar *command = g_strdup_printf("cat %s", file);

	fixture_setup(&fixture, "");
	g_assert_true(g_file_set_contents(file, "one\n", -1, NULL));
	config = command_config(&fixture, command, 47480);
	g_assert_true(clawt_mailserver_flavour()->prepare(
		config, fixture.state_dir, &error));

	bridge = clawt_pod_bridge_new(dir);
	broker = clawt_broker_new_flavoured(bridge, NULL,
	                                    clawt_mailserver_flavour());
	clawt_broker_set_config(broker, config, fixture.state_dir);
	g_assert_true(refresh_restarts(broker));
	settle(broker);

	/* the command would answer something else, and is not run for a save */
	g_assert_true(g_file_set_contents(file, "two\n", -1, NULL));
	g_assert_false(refresh_restarts_full(broker, FALSE));
	g_assert_true(refresh_restarts(broker));
	settle(broker);

	moved = command_config(&fixture, command, 47481);
	clawt_broker_set_config(broker, moved, fixture.state_dir);
	g_assert_true(refresh_restarts_full(broker, FALSE));
	settle(broker);
	g_assert_false(refresh_restarts(broker));

	fixture_teardown(&fixture);
	clawt_test_remove_tree(dir);
}

/* ── A fake Stalwart: its routes and where outbound mail goes ────── */

typedef struct {
	SoupServer     *server;
	GSocketAddress *address;
	gchar          *dir;
	gchar          *outbound;   /* the strategy's `else` */
	gboolean        relay;      /* our route is there */
	guint           writes;
} Stalwart;

static JsonNode *
parse(
	const gchar *text
){
	g_autoptr(GError) error = NULL;
	JsonNode *node = json_from_string(text, &error);

	g_assert_no_error(error);
	return node;
}

static void
reply_text(
	SoupServerMessage *message,
	const gchar       *text
){
	soup_server_message_set_status(message, 200, NULL);
	soup_server_message_set_response(message, "application/json",
	                                 SOUP_MEMORY_COPY, text, strlen(text));
}

static void
handle_session(
	SoupServer        *server,
	SoupServerMessage *message,
	const char        *path,
	GHashTable        *query,
	gpointer           data
){
	(void)server;
	(void)path;
	(void)query;
	(void)data;

	reply_text(message,
		"{\"primaryAccounts\":{\"urn:stalwart:jmap\":\"A\"},"
		"\"apiUrl\":\"http://mail.test/api\"}");
}

/* What @name answers, having done it. */
static gchar *
stalwart_do(
	Stalwart    *fake,
	const gchar *name,
	JsonObject  *args
){
	if (g_strcmp0(name, "x:Bootstrap/get") == 0)
		return g_strdup("{\"list\":[]}");

	if (g_strcmp0(name, "x:Domain/get") == 0)
		return g_strdup("{\"list\":[{\"id\":\"d\",\"name\":\"agents.test\"}]}");

	if (g_strcmp0(name, "x:MtaRoute/get") == 0)
		return g_strdup_printf("{\"list\":[{\"id\":\"m\",\"name\":\"mx\"}%s]}",
			fake->relay
			? ",{\"id\":\"r1\",\"name\":\"clawtilla-relay\"}" : "");

	if (g_strcmp0(name, "x:MtaOutboundStrategy/get") == 0)
		return g_strdup_printf("{\"list\":[{\"id\":\"singleton\","
		                       "\"route\":{\"match\":{},\"else\":\"%s\"}}]}",
		                       fake->outbound);

	fake->writes++;

	if (g_strcmp0(name, "x:MtaOutboundStrategy/set") == 0) {
		JsonObject *route = json_object_get_object_member(
			json_object_get_object_member(
				json_object_get_object_member(args, "update"), "singleton"),
			"route");

		g_free(fake->outbound);
		fake->outbound = g_strdup(json_object_get_string_member(route,
		                                                        "else"));
		return g_strdup("{}");
	}

	g_assert_cmpstr(name, ==, "x:MtaRoute/set");
	if (json_object_has_member(args, "destroy")) {
		JsonArray *ids = json_object_get_array_member(args, "destroy");

		/* only ours, and not while outbound mail still names it */
		g_assert_cmpuint(json_array_get_length(ids), ==, 1);
		g_assert_cmpstr(json_array_get_string_element(ids, 0), ==, "r1");
		g_assert_cmpstr(fake->outbound, !=, "'clawtilla-relay'");
		fake->relay = FALSE;
	} else
		fake->relay = TRUE;

	return g_strdup("{}");
}

static void
handle_api(
	SoupServer        *server,
	SoupServerMessage *message,
	const char        *path,
	GHashTable        *query,
	gpointer           data
){
	Stalwart *fake = data;
	SoupMessageBody *body = soup_server_message_get_request_body(message);
	g_autofree gchar *text = g_strndup(body->data, (gsize)body->length);
	g_autoptr(JsonNode) request = parse(text);
	JsonArray *calls = json_object_get_array_member(
		json_node_get_object(request), "methodCalls");
	GString *out = g_string_new("{\"methodResponses\":[");
	guint i;

	(void)server;
	(void)path;
	(void)query;

	for (i = 0; i < json_array_get_length(calls); i++) {
		JsonArray *call = json_array_get_array_element(calls, i);
		const gchar *name = json_array_get_string_element(call, 0);
		g_autofree gchar *answer = stalwart_do(
			fake, name, json_array_get_object_element(call, 1));

		g_string_append_printf(out, "%s[\"%s\",%s,\"%s\"]",
		                       i > 0 ? "," : "", name, answer,
		                       json_array_get_string_element(call, 2));
	}
	g_string_append(out, "]}");
	reply_text(message, out->str);
	g_string_free(out, TRUE);
}

static void
on_configured(
	GObject      *source,
	GAsyncResult *result,
	gpointer      data
){
	Wait *wait = data;

	(void)source;

	wait->answer = clawt_mailserver_configure_finish(
		result, &wait->needs_restart, &wait->error);
	wait->done = TRUE;
}

static void
configure(
	Stalwart    *fake,
	const gchar *relay_host
){
	g_autoptr(SoupSession) session = soup_session_new_with_options(
		"remote-connectable", fake->address, "idle-timeout", 0, NULL);
	ClawtMailServerSetup setup = { 0 };
	Wait wait = { 0 };

	setup.domain = "agents.test";
	setup.relay_host = relay_host;
	clawt_mailserver_configure_async(session, "http://mail.test", "Basic x",
	                                 &setup, NULL, on_configured, &wait);
	wait_done(&wait);
	g_assert_no_error(wait.error);
	g_assert_true(wait.answer);
	g_assert_false(wait.needs_restart);
}

/*
 * Taking mailserver.relay_host out takes the route out of the server
 * too.  Nothing was asked of it before, so mail went on through a relay
 * the configuration no longer named.
 */
static void
test_a_removed_relay_is_removed(
	void
){
	Stalwart fake = { 0 };
	g_autofree gchar *path = NULL;
	g_autoptr(GError) error = NULL;

	fake.dir = g_dir_make_tmp("clawt-stalwart-XXXXXX", NULL);
	fake.outbound = g_strdup("'mx'");
	path = g_build_filename(fake.dir, "s.sock", NULL);
	fake.address = g_unix_socket_address_new(path);
	fake.server = soup_server_new(NULL, NULL);
	soup_server_add_handler(fake.server, "/jmap/session", handle_session,
	                        &fake, NULL);
	soup_server_add_handler(fake.server, "/api", handle_api, &fake, NULL);
	g_assert_true(soup_server_listen(fake.server, fake.address, 0, &error));
	g_assert_no_error(error);

	/* never had one: read, and nothing written */
	configure(&fake, NULL);
	g_assert_cmpuint(fake.writes, ==, 0);

	configure(&fake, "smtp.relay.test");
	g_assert_true(fake.relay);
	g_assert_cmpstr(fake.outbound, ==, "'clawtilla-relay'");

	configure(&fake, NULL);
	g_assert_false(fake.relay);
	g_assert_cmpstr(fake.outbound, ==, "'mx'");

	/* a strategy somebody pointed elsewhere is theirs */
	configure(&fake, "smtp.relay.test");
	g_free(fake.outbound);
	fake.outbound = g_strdup("'theirs'");
	configure(&fake, NULL);
	g_assert_false(fake.relay);
	g_assert_cmpstr(fake.outbound, ==, "'theirs'");

	soup_server_disconnect(fake.server);
	g_clear_object(&fake.server);
	g_clear_object(&fake.address);
	while (g_main_context_iteration(NULL, FALSE))
		;
	clawt_test_remove_tree(fake.dir);
	g_free(fake.dir);
	g_free(fake.outbound);
}

int
main(
	int   argc,
	char *argv[]
){
	g_test_init(&argc, &argv, NULL);

	g_test_add_func("/mailserver/spec", test_spec);
	g_test_add_func("/mailserver/unpinned-image-refused",
	                test_unpinned_image_refused);
	g_test_add_func("/mailserver/relay-password-is-an-environment",
	                test_relay_password_is_an_environment);
	g_test_add_func("/mailserver/relay-command-not-run-by-the-build",
	                test_relay_command_is_not_run_by_the_build);
	g_test_add_func("/mailserver/changed-relay-password-restarts",
	                test_a_changed_relay_password_restarts);
	g_test_add_func("/mailserver/changed-port-restarts",
	                test_a_changed_port_restarts);
	g_test_add_func("/mailserver/removed-relay-is-removed",
	                test_a_removed_relay_is_removed);
	g_test_add_func("/mailserver/modes", test_modes);
	g_test_add_func("/mailserver/generated-password", test_generated_password);

	return g_test_run();
}
