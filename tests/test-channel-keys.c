/*
 * test-channel-keys.c - libreclaw 0.44.0's channel keys, rendered
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * libreclaw 0.44.0 added three keys an integration can set:
 *
 *   - channels.matrix.thread_sessions (VENTURE #723): whether a Matrix
 *     thread is a conversation of its own;
 *   - channels.email.require_dmarc and channels.email.trusted_authserv_id
 *     (VENTURE #714): trust an email sender only on a DMARC pass that
 *     the operator's own mail server reported.
 *
 * Each is rendered exactly as the integration writes it and left out
 * when it does not, so libreclaw's own default stands and the agent's
 * `libreclaw:` passthrough may still set it.  And an editor draws each
 * flag at the schema's default, because an editor saves its switches
 * whatever they show.
 */

#include <clawtilla.h>
#include <yaml-glib.h>
#include <glib/gstdio.h>
#include <string.h>

#include "clawt-test-util.h"

typedef struct {
	gchar       *dir;
	gchar       *state;
	ClawtConfig *config;
} Fixture;

/* A fleet of one agent, "courier", with a real state directory. */
static void
fixture_setup(Fixture *fixture, const gchar *body)
{
	g_autofree gchar *yaml = NULL;
	g_autoptr(GError) error = NULL;

	fixture->dir = g_dir_make_tmp("clawt-chkeys-XXXXXX", NULL);
	fixture->state = g_build_filename(fixture->dir, "state", "agents",
	                                  "courier", NULL);
	g_assert_cmpint(g_mkdir_with_parents(fixture->state, 0700), ==, 0);

	yaml = g_strdup_printf(
		"daemon:\n"
		"  state_dir: \"%s/state\"\n"
		"defaults:\n"
		"  workspace_root: \"%s/agents\"\n"
		"agents:\n"
		"  - id: courier\n"
		"    runtime:\n"
		"      type: process\n"
		"%s",
		fixture->dir, fixture->dir, body);

	fixture->config = clawt_config_load_from_string(yaml, &error);
	g_assert_no_error(error);
	g_assert_nonnull(fixture->config);
}

static void
fixture_teardown(Fixture *fixture)
{
	g_clear_object(&fixture->config);
	clawt_test_remove_tree(fixture->dir);
	g_clear_pointer(&fixture->dir, g_free);
	g_clear_pointer(&fixture->state, g_free);
}

static gchar *
render(Fixture *fixture)
{
	g_autoptr(GError) error = NULL;
	ClawtAgentConfig *agent = clawt_config_get_agent(fixture->config,
	                                                 "courier");
	gchar *yaml;

	g_assert_nonnull(agent);

	yaml = clawt_config_render_agent(fixture->config, agent,
	                                 "/run/agents.sock", fixture->state,
	                                 &error);
	g_assert_no_error(error);
	g_assert_nonnull(yaml);

	return yaml;
}

/* channels.@channel.@key as a scalar, or NULL when it is not there. */
static gchar *
channel_value(const gchar *yaml, const gchar *channel, const gchar *key)
{
	g_autoptr(YamlParser) parser = yaml_parser_new();
	g_autoptr(GError) error = NULL;
	YamlNode *node;

	g_assert_true(yaml_parser_load_from_data(parser, yaml, -1, &error));
	g_assert_no_error(error);

	node = yaml_parser_get_root(parser);
	g_assert_nonnull(node);
	node = yaml_mapping_get_member(yaml_node_get_mapping(node), "channels");
	g_assert_nonnull(node);
	node = yaml_mapping_get_member(yaml_node_get_mapping(node), channel);
	g_assert_nonnull(node);
	node = yaml_mapping_get_member(yaml_node_get_mapping(node), key);

	if (node == NULL || yaml_node_get_node_type(node) != YAML_NODE_SCALAR)
		return NULL;

	return g_strdup(yaml_node_get_string(node));
}

#define MATRIX_INSTANCE \
	"integrations:\n" \
	"  - name: home\n" \
	"    type: matrix\n" \
	"    scope: selected\n" \
	"    agents: [courier]\n" \
	"    homeserver: https://matrix.example.org\n" \
	"    user_id: \"@courier:example.org\"\n" \
	"    backend: matrix-glib\n"

#define EMAIL_INSTANCE \
	"integrations:\n" \
	"  - name: mail\n" \
	"    type: email\n" \
	"    scope: selected\n" \
	"    agents: [courier]\n" \
	"    username: courier@example.org\n" \
	"    password: {env: CLAWT_TEST_CHANNEL_KEYS_PASSWORD}\n" \
	"    imap_host: imap.example.org\n" \
	"    smtp_host: smtp.example.org\n"

/* ── Matrix: thread_sessions (VENTURE #723) ─────────────────────────── */

/* Written: rendered as written, either way. */
static void
test_thread_sessions_rendered(void)
{
	static const gchar *const values[] = { "true", "false" };
	guint i;

	for (i = 0; i < G_N_ELEMENTS(values); i++) {
		Fixture fixture = { 0 };
		g_autofree gchar *body = g_strdup_printf(
			MATRIX_INSTANCE "    thread_sessions: %s\n", values[i]);
		g_autofree gchar *yaml = NULL;
		g_autofree gchar *value = NULL;

		fixture_setup(&fixture, body);
		yaml = render(&fixture);
		value = channel_value(yaml, "matrix", "thread_sessions");
		g_assert_cmpstr(value, ==, values[i]);
		fixture_teardown(&fixture);
	}
}

/* Unset: left out, so libreclaw's own default (false) stands. */
static void
test_thread_sessions_unset(void)
{
	Fixture fixture = { 0 };
	g_autofree gchar *yaml = NULL;

	fixture_setup(&fixture, MATRIX_INSTANCE);
	yaml = render(&fixture);
	g_assert_nonnull(strstr(yaml, "  matrix:\n"));
	g_assert_null(strstr(yaml, "thread_sessions"));
	fixture_teardown(&fixture);
}

/* Per agent, through the instance's per_agent block. */
static void
test_thread_sessions_per_agent(void)
{
	Fixture fixture = { 0 };
	g_autofree gchar *yaml = NULL;
	g_autofree gchar *value = NULL;

	fixture_setup(&fixture, MATRIX_INSTANCE
		"    per_agent:\n"
		"      courier:\n"
		"        thread_sessions: true\n");
	yaml = render(&fixture);
	value = channel_value(yaml, "matrix", "thread_sessions");
	g_assert_cmpstr(value, ==, "true");
	fixture_teardown(&fixture);
}

/* ── Email: require_dmarc, trusted_authserv_id (VENTURE #714) ──────── */

static void
test_dmarc_rendered(void)
{
	Fixture fixture = { 0 };
	g_autofree gchar *yaml = NULL;
	g_autofree gchar *require = NULL;
	g_autofree gchar *authserv = NULL;

	fixture_setup(&fixture, EMAIL_INSTANCE
		"    require_dmarc: false\n"
		"    trusted_authserv_id: mx.example.org\n");
	yaml = render(&fixture);

	require = channel_value(yaml, "email", "require_dmarc");
	authserv = channel_value(yaml, "email", "trusted_authserv_id");
	g_assert_cmpstr(require, ==, "false");
	g_assert_cmpstr(authserv, ==, "mx.example.org");
	fixture_teardown(&fixture);
}

/*
 * Neither written: neither rendered.  libreclaw then requires DMARC and
 * trusts no authserv id -- every email sender is answered, untrusted --
 * which is what the docs say, not something clawtilla decided.
 */
static void
test_dmarc_unset(void)
{
	Fixture fixture = { 0 };
	g_autofree gchar *yaml = NULL;

	fixture_setup(&fixture, EMAIL_INSTANCE);
	yaml = render(&fixture);
	g_assert_nonnull(strstr(yaml, "  email:\n"));
	g_assert_null(strstr(yaml, "require_dmarc"));
	g_assert_null(strstr(yaml, "trusted_authserv_id"));
	fixture_teardown(&fixture);
}

/* An inline agent integration renders them too. */
static void
test_dmarc_inline(void)
{
	Fixture fixture = { 0 };
	g_autofree gchar *yaml = NULL;
	g_autofree gchar *require = NULL;
	g_autofree gchar *authserv = NULL;

	fixture_setup(&fixture,
		"    integrations:\n"
		"      email:\n"
		"        enabled: true\n"
		"        username: courier@example.org\n"
		"        password: {env: CLAWT_TEST_CHANNEL_KEYS_PASSWORD}\n"
		"        imap_host: imap.example.org\n"
		"        smtp_host: smtp.example.org\n"
		"        require_dmarc: true\n"
		"        trusted_authserv_id: mx.example.org\n");
	yaml = render(&fixture);

	require = channel_value(yaml, "email", "require_dmarc");
	authserv = channel_value(yaml, "email", "trusted_authserv_id");
	g_assert_cmpstr(require, ==, "true");
	g_assert_cmpstr(authserv, ==, "mx.example.org");
	fixture_teardown(&fixture);
}

/* ── What an editor draws for an unset flag ──────────────────────── */

static const ClawtIntegrationField *
field_named(const gchar *type, const gchar *key)
{
	const ClawtIntegrationField *list;
	gsize n = 0;
	gsize i;

	list = clawt_integration_fields(type, &n);

	for (i = 0; i < n; i++)
		if (g_strcmp0(list[i].key, key) == 0)
			return &list[i];

	g_error("%s has no field %s", type, key);
	return NULL;
}

/*
 * The switch stands where the daemon would read the key: require_dmarc
 * on, thread_sessions off.  The clients each had a constant -- GTK and
 * lrg on, web off -- so one of the two was always rewritten on save.
 */
static void
test_flag_defaults(void)
{
	g_assert_true(clawt_integration_field_flag_default(
		field_named("email", "require_dmarc")));
	g_assert_false(clawt_integration_field_flag_default(
		field_named("matrix", "thread_sessions")));
	g_assert_false(clawt_integration_field_flag_default(
		field_named("matrix", "encryption")));
	g_assert_true(clawt_integration_field_flag_default(
		field_named("matrix", "require_mention")));

	/* And the text field is asked for, with no default invented. */
	g_assert_null(clawt_integration_field_default(
		field_named("email", "trusted_authserv_id")));
}

/* thread_sessions is asked only where it does something. */
static void
test_thread_sessions_only_on_glib(void)
{
	const ClawtIntegrationField *field =
		field_named("matrix", "thread_sessions");

	g_assert_true(clawt_integration_field_applies(field, "matrix-glib"));
	g_assert_false(clawt_integration_field_applies(field, "libsoup"));
}

int
main(int argc, char **argv)
{
	g_setenv("CLAWT_TEST_CHANNEL_KEYS_PASSWORD", "not-a-real-password",
	         TRUE);
	g_test_init(&argc, &argv, NULL);

	g_test_add_func("/channel-keys/matrix/thread-sessions",
	                test_thread_sessions_rendered);
	g_test_add_func("/channel-keys/matrix/thread-sessions-unset",
	                test_thread_sessions_unset);
	g_test_add_func("/channel-keys/matrix/thread-sessions-per-agent",
	                test_thread_sessions_per_agent);
	g_test_add_func("/channel-keys/matrix/thread-sessions-glib-only",
	                test_thread_sessions_only_on_glib);
	g_test_add_func("/channel-keys/email/dmarc", test_dmarc_rendered);
	g_test_add_func("/channel-keys/email/dmarc-unset", test_dmarc_unset);
	g_test_add_func("/channel-keys/email/dmarc-inline", test_dmarc_inline);
	g_test_add_func("/channel-keys/editor/flag-defaults",
	                test_flag_defaults);

	return g_test_run();
}
