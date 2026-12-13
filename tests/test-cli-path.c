/*
 * test-cli-path.c - Where an agent's AI CLI is, and what it is told about it
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * VENTURE #226.  A codex-cli agent's `codex` was looked up on the
 * daemon's PATH, not the login shell's, so one in ~/.local/bin or under
 * npm's prefix was missed and the agent failed its first turn; and its
 * prompt suffix told it its own tools "run on the host", which codex's
 * workspace-write sandbox does not allow.  Covered here:
 *
 *   - clawt_find_cli() finds a stub on the search path, and not a
 *     non-executable one;
 *   - creating a codex-cli agent stores the absolute path it found, and
 *     the agent is refused, naming codex, when there is none;
 *   - agent.set model.provider codex-cli is refused the same way;
 *   - the rendered suffix of a codex-cli agent has the workspace-write
 *     sentence and no "run on the host"; a claude-code agent's is as it
 *     was.
 */

#include <clawtilla.h>

#include <glib/gstdio.h>
#include <string.h>

#include "clawt-test-util.h"
#include "core/clawt-daemon-private.h"

/* A directory holding an executable stub called @name. */
static gchar *
stub_dir(
	const gchar *name,
	gboolean     executable
){
	gchar *dir = g_dir_make_tmp("clawt-cli-XXXXXX", NULL);
	g_autofree gchar *path = g_build_filename(dir, name, NULL);

	g_assert_true(g_file_set_contents(path, "#!/bin/sh\nexit 0\n", -1, NULL));
	g_assert_cmpint(g_chmod(path, executable ? 0755 : 0644), ==, 0);

	return dir;
}

static void
test_find_cli(void)
{
	g_autofree gchar *good = stub_dir("codex", TRUE);
	g_autofree gchar *bad = stub_dir("codex", FALSE);
	g_autofree gchar *found = NULL;
	g_autofree gchar *expected = g_build_filename(good, "codex", NULL);
	const gchar *search[] = { bad, good, NULL };
	const gchar *nowhere[] = { bad, NULL };

	clawt_set_cli_search_dirs(search);
	found = clawt_find_cli("codex");
	g_assert_cmpstr(found, ==, expected);

	clawt_set_cli_search_dirs(nowhere);
	g_assert_null(clawt_find_cli("codex"));

	clawt_set_cli_search_dirs(NULL);
	clawt_test_remove_tree(good);
	clawt_test_remove_tree(bad);
}

typedef struct {
	gchar        *dir;
	gchar        *config_path;
	GMainContext *context;
	ClawtDaemon  *daemon;
} Fixture;

static void
fixture_setup(
	Fixture *fixture
){
	g_autofree gchar *yaml = NULL;
	g_autoptr(GError) error = NULL;

	fixture->dir = g_dir_make_tmp("clawt-cli-d-XXXXXX", NULL);
	fixture->config_path = g_build_filename(fixture->dir, "config.yaml", NULL);
	yaml = g_strdup_printf(
		"daemon:\n"
		"  tailscale: false\n"
		"  state_dir: \"%s/state\"\n"
		"  socket: \"%s/daemon.sock\"\n"
		"  automation_dir: \"%s/pods\"\n"
		"defaults:\n  workspace_root: \"%s/agents\"\n"
		"agents:\n  - id: chief\n",
		fixture->dir, fixture->dir, fixture->dir, fixture->dir);
	g_assert_true(g_file_set_contents(fixture->config_path, yaml, -1, NULL));

	fixture->context = g_main_context_new();
	fixture->daemon = clawt_daemon_new(fixture->config_path, fixture->context);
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
	while (g_main_context_iteration(fixture->context, FALSE))
		;
	g_clear_pointer(&fixture->context, g_main_context_unref);
	clawt_test_remove_tree(fixture->dir);
	g_free(fixture->dir);
	g_free(fixture->config_path);
}

static ClawtAgentConfig *
create_codex(
	Fixture  *fixture,
	GError  **error
){
	g_autoptr(GHashTable) fields = g_hash_table_new(g_str_hash, g_str_equal);

	g_hash_table_insert(fields, (gpointer)"model.provider",
	                    (gpointer)"codex-cli");
	/* Outside a request: made, and reloaded, before this returns. */
	if (!clawt_daemon_create_agent(fixture->daemon, "coder", fields, NULL,
	                               NULL, NULL, NULL, NULL, error))
		return NULL;

	return clawt_config_get_agent(clawt_daemon_get_config(fixture->daemon),
	                              "coder");
}

static void
test_create_stores_the_path(void)
{
	Fixture fixture = { 0 };
	g_autofree gchar *bin = stub_dir("codex", TRUE);
	g_autofree gchar *expected = g_build_filename(bin, "codex", NULL);
	const gchar *search[] = { bin, NULL };
	g_autoptr(GError) error = NULL;
	g_autofree gchar *rendered = NULL;
	ClawtAgentConfig *created;

	fixture_setup(&fixture);
	clawt_set_cli_search_dirs(search);

	created = create_codex(&fixture, &error);
	g_assert_no_error(error);
	g_assert_nonnull(created);
	g_assert_cmpstr(clawt_agent_config_get_string(created,
	                "runtime.cli_path"), ==, expected);
	g_assert_cmpstr(clawt_cli_path_variable("codex-cli"), ==, "CODEX_PATH");

	clawt_set_cli_search_dirs(NULL);
	fixture_teardown(&fixture);
	clawt_test_remove_tree(bin);
}

static void
test_create_refused_without_codex(void)
{
	Fixture fixture = { 0 };
	g_autofree gchar *empty = g_dir_make_tmp("clawt-cli-none-XXXXXX", NULL);
	const gchar *search[] = { empty, NULL };
	g_autoptr(GError) error = NULL;

	fixture_setup(&fixture);
	clawt_set_cli_search_dirs(search);

	g_assert_null(create_codex(&fixture, &error));
	g_assert_nonnull(error);
	g_assert_nonnull(strstr(error->message, "codex"));
	g_assert_null(clawt_config_get_agent(
		clawt_daemon_get_config(fixture.daemon), "coder"));

	/* And switching an agent to codex-cli is refused the same way. */
	{
		g_autoptr(JsonNode) frame = clawt_ipc_request_new("agent.set", "s1");
		g_autoptr(JsonNode) reply = NULL;

		clawt_ipc_frame_set_payload(frame, clawt_ipc_payload_new(
			"agent", "chief", "key", "model.provider",
			"value", "codex-cli", NULL));
		reply = clawt_daemon_handle_request(fixture.daemon, frame);
		g_assert_true(clawt_ipc_frame_is_error(reply));
		g_assert_cmpstr(clawt_agent_config_get_string(
			clawt_config_get_agent(clawt_daemon_get_config(fixture.daemon),
			                       "chief"), "model.provider"), !=,
			"codex-cli");
	}

	clawt_set_cli_search_dirs(NULL);
	fixture_teardown(&fixture);
	clawt_test_remove_tree(empty);
}

/* The suffix says what codex's sandbox allows; claude-code's is unchanged. */
static void
test_codex_suffix(void)
{
	static const gchar *yaml =
		"agents:\n"
		"  - id: coder\n"
		"    model:\n      provider: codex-cli\n"
		"    computer:\n      type: container\n"
		"  - id: writer\n"
		"    model:\n      provider: claude-code\n"
		"    computer:\n      type: container\n";
	g_autoptr(GError) error = NULL;
	g_autoptr(ClawtConfig) config = clawt_config_load_from_string(yaml,
	                                                              &error);
	g_autofree gchar *codex = NULL;
	g_autofree gchar *claude = NULL;

	g_assert_no_error(error);
	codex = clawt_config_render_agent(config,
		clawt_config_get_agent(config, "coder"), "/tmp/s.sock", "/tmp/state",
		&error);
	g_assert_no_error(error);
	claude = clawt_config_render_agent(config,
		clawt_config_get_agent(config, "writer"), "/tmp/s.sock",
		"/tmp/state", &error);
	g_assert_no_error(error);

	g_assert_nonnull(strstr(codex, "workspace-write sandbox"));
	g_assert_null(strstr(codex, "tools run on the host, outside it"));
	g_assert_nonnull(strstr(codex, "clawtilla_computer_exec"));
	g_assert_nonnull(strstr(claude, "tools run on the host, outside it"));
	g_assert_null(strstr(claude, "workspace-write"));
}

int
main(
	int   argc,
	char *argv[]
){
	g_test_init(&argc, &argv, G_TEST_OPTION_ISOLATE_DIRS, NULL);

	g_test_add_func("/cli-path/find", test_find_cli);
	g_test_add_func("/cli-path/create-stores-the-path",
	                test_create_stores_the_path);
	g_test_add_func("/cli-path/create-refused-without-codex",
	                test_create_refused_without_codex);
	g_test_add_func("/cli-path/codex-suffix", test_codex_suffix);

	return g_test_run();
}
