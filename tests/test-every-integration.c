/*
 * test-every-integration.c - A daemon starts on every kind of integration
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * What a daemon renders for an agent depends on the integrations it has,
 * and a fault in one kind's was a daemon that did not start at all
 * (VENTURE #1030: any connector with a client secret).  So a fleet here
 * has one of every type and of every connector, with every field a form
 * asks for filled in, walked from the library's own lists.
 */

#include <clawtilla.h>

#include <glib/gstdio.h>
#include <string.h>
#include <sys/stat.h>

#include "clawt-test-util.h"

/* In every secret's file and value here, and to be in no rendered file. */
#define SECRET "fake-credential"

static const gchar *
value_of(const ClawtIntegrationField *field)
{
	if (field->choices != NULL && field->choices[0] != NULL)
		return field->choices[0];
	if (field->kind == CLAWT_FIELD_INT)
		return "3";
	if (field->kind == CLAWT_FIELD_BOOLEAN)
		return "false";
	/* Discard, on this machine: nothing here asks anybody anything. */
	if (strstr(field->key, "url") != NULL ||
	    strstr(field->key, "homeserver") != NULL)
		return "http://127.0.0.1:9/";
	return "value";
}

/* Every field of @type, a line each, @indent spaces in. */
static void
write_fields(GString *yaml, guint indent, const gchar *type,
             const gchar *provider)
{
	const ClawtIntegrationField *fields;
	g_autoptr(GHashTable) seen = g_hash_table_new(g_str_hash, g_str_equal);
	gsize n = 0;
	gsize i;

	if (provider != NULL) {
		g_string_append_printf(yaml, "%*sprovider: %s\n", (gint)indent,
		                       "", provider);
		g_hash_table_add(seen, (gpointer)"provider");
	}

	fields = clawt_integration_fields(type, &n);
	for (i = 0; i < n; i++) {
		const ClawtIntegrationField *field = &fields[i];

		if (!g_hash_table_add(seen, (gpointer)field->key))
			continue;
		g_string_append_printf(yaml, "%*s%s: ", (gint)indent, "",
		                       field->key);
		if (field->kind == CLAWT_FIELD_SECRET)
			g_string_append(yaml, "{file: \"" SECRET "\"}\n");
		else if (field->kind == CLAWT_FIELD_LIST ||
		         field->kind == CLAWT_FIELD_FLAGS)
			g_string_append_printf(yaml, "[\"%s\"]\n", value_of(field));
		else
			g_string_append_printf(yaml, "\"%s\"\n", value_of(field));
	}

	/* What no form asks of a type is a key somebody can still write. */
	if (g_hash_table_add(seen, (gpointer)"client_secret"))
		g_string_append_printf(yaml, "%*sclient_secret: \"" SECRET "\"\n",
		                       (gint)indent, "");
	if (g_hash_table_add(seen, (gpointer)"password"))
		g_string_append_printf(yaml, "%*spassword: \"" SECRET "\"\n",
		                       (gint)indent, "");
}

/* One of each as the fleet has them; how many connectors that is. */
static guint
write_named(GString *yaml)
{
	const ClawtIntegrationInfo *types;
	const ClawtConnectorInfo *connectors;
	gsize n_types = 0;
	gsize n_connectors = 0;
	gsize i;

	types = clawt_integration_list(&n_types);
	connectors = clawt_connector_catalog_builtin(&n_connectors);
	g_assert_cmpuint(n_types, >, 5);
	g_assert_cmpuint(n_connectors, >, 5);

	g_string_append(yaml, "integrations:\n");
	for (i = 0; i < n_types; i++) {
		if (g_str_equal(types[i].id, "connector"))
			continue;
		g_string_append_printf(yaml, "  - name: all-%s\n    type: %s\n"
		                       "    scope: all\n",
		                       types[i].id, types[i].id);
		write_fields(yaml, 4, types[i].id, NULL);
	}
	for (i = 0; i < n_connectors; i++) {
		g_string_append_printf(yaml, "  - name: c-%s\n    type: connector\n"
		                       "    scope: all\n", connectors[i].id);
		write_fields(yaml, 4, "connector", connectors[i].id);
		/* An agent's own, which goes over the instance's. */
		g_string_append(yaml, "    per_agent:\n      scribe:\n"
		                "        account_label: mine\n"
		                "        token: \"" SECRET "\"\n");
	}

	return (guint)n_connectors;
}

/* And as an agent has them, under itself. */
static void
write_inline(GString *yaml)
{
	const ClawtIntegrationInfo *types;
	gsize n_types = 0;
	gsize i;

	types = clawt_integration_list(&n_types);
	g_string_append(yaml, "    integrations:\n");
	for (i = 0; i < n_types; i++) {
		if (g_str_equal(types[i].id, "connector"))
			continue;
		g_string_append_printf(yaml, "      %s:\n        enabled: true\n",
		                       types[i].id);
		write_fields(yaml, 8, types[i].id, NULL);
	}
}

static void
drop_message(const gchar *domain, GLogLevelFlags level, const gchar *message,
             gpointer data)
{
	guint *criticals = data;

	(void)domain;
	if ((level & (G_LOG_LEVEL_CRITICAL | G_LOG_LEVEL_ERROR)) != 0) {
		g_printerr("%s\n", message);
		(*criticals)++;
	}
}

static void
test_a_daemon_starts(gconstpointer data)
{
	const gboolean named = GPOINTER_TO_INT(data);
	g_autofree gchar *dir = g_dir_make_tmp("clawt-every-XXXXXX", NULL);
	g_autofree gchar *path = g_build_filename(dir, "clawtilla.yaml", NULL);
	g_autofree gchar *secrets = g_build_filename(dir, "secrets", NULL);
	g_autofree gchar *secret = g_build_filename(secrets, SECRET, NULL);
	g_autofree gchar *relay = g_build_filename(dir, "state", "launch",
	                                           "scribe", "relay.yaml", NULL);
	g_autofree gchar *settings = g_build_filename(dir, "state", "agents",
	                                              "scribe", "config.yaml",
	                                              NULL);
	const gchar *rendered = named ? relay : settings;
	g_autofree gchar *text = NULL;
	g_autoptr(GString) yaml = g_string_new(NULL);
	g_autoptr(GMainContext) context = g_main_context_new();
	g_autoptr(ClawtDaemon) daemon = NULL;
	g_autoptr(GError) error = NULL;
	GLogLevelFlags fatal;
	GLogFunc before;
	guint criticals = 0;
	const gchar *place;
	guint wrote = 0;
	guint found = 0;
	gint64 deadline;

	g_assert_cmpint(g_mkdir(secrets, 0700), ==, 0);
	g_assert_true(g_file_set_contents(secret, SECRET "\n", -1, NULL));
	g_assert_cmpint(g_chmod(secret, 0600), ==, 0);

	g_string_append_printf(yaml,
		"daemon:\n"
		"  tailscale: false\n"
		"  state_dir: \"%s/state\"\n"
		"  socket: \"%s/d.sock\"\n"
		"  automation_dir: \"%s/pods\"\n"
		"skills:\n  dir: \"%s/skills\"\n"
		"secrets:\n  dir: \"%s\"\n"
		"defaults:\n"
		"  autostart: false\n"
		"  workspace_root: \"%s/state/agents\"\n"
		"  exchange_dir: \"%s/exchange\"\n"
		"agents:\n"
		"  - id: scribe\n"
		"    computer: {type: none}\n",
		dir, dir, dir, dir, secrets, dir, dir);
	if (named)
		wrote = write_named(yaml);
	else
		write_inline(yaml);
	g_assert_true(g_file_set_contents(path, yaml->str, -1, NULL));

	/* A made-up value may be warned about; it may not be a critical. */
	fatal = g_log_set_always_fatal(G_LOG_LEVEL_ERROR);
	before = g_log_set_default_handler(drop_message, &criticals);

	daemon = clawt_daemon_new(path, context);
	g_assert_true(clawt_daemon_start(daemon, &error));
	g_assert_no_error(error);

	deadline = g_get_monotonic_time() + 30 * G_USEC_PER_SEC;
	while (!g_file_test(rendered, G_FILE_TEST_EXISTS) &&
	       g_get_monotonic_time() < deadline)
		if (!g_main_context_iteration(context, FALSE))
			g_usleep(2000);

	g_assert_true(g_file_get_contents(rendered, &text, NULL, &error));
	g_assert_no_error(error);

	clawt_daemon_stop(daemon);
	clawt_test_daemon_stopped();
	g_clear_object(&daemon);
	while (g_main_context_iteration(context, FALSE))
		;

	g_log_set_default_handler(before, NULL);
	g_log_set_always_fatal(fatal);
	g_assert_cmpuint(criticals, ==, 0);

	if (named) {
		/* Every connector is in what its relay reads, no secret is. */
		for (place = text; (place = strstr(place, "- name: ")) != NULL;
		     place++)
			found++;
		g_assert_cmpuint(found, ==, wrote);
		if (strstr(text, SECRET) != NULL)
			g_error("a secret is left in it:\n%s", text);
	} else {
		g_assert_nonnull(strstr(text, "matrix"));
	}

	clawt_test_remove_tree(dir);
}

gint
main(gint argc, gchar **argv)
{
	g_autofree gchar *data_dir = g_dir_make_tmp("clawt-every-data-XXXXXX",
	                                            NULL);
	gint status;

	g_setenv("XDG_DATA_HOME", data_dir, TRUE);
	clawt_test_init(&argc, &argv);

	g_test_add_data_func("/every-integration/named", GINT_TO_POINTER(TRUE),
	                     test_a_daemon_starts);
	g_test_add_data_func("/every-integration/inline", GINT_TO_POINTER(FALSE),
	                     test_a_daemon_starts);

	status = g_test_run();
	clawt_test_remove_tree(data_dir);

	return status;
}
