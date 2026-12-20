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

#include <glib/gstdio.h>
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
	g_test_add_func("/mailserver/modes", test_modes);
	g_test_add_func("/mailserver/generated-password", test_generated_password);

	return g_test_run();
}
