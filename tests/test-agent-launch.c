/*
 * test-agent-launch.c - What an agent is started from, and what it is told
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * The files an agent's CLI is started from are out of the reach of its
 * computer, a relay in its box reads that agent's connectors and not the
 * fleet, and a credential goes when what it was for does (VENTURE #1030,
 * #1034).
 */

#include <clawtilla.h>

#include <glib/gstdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "clawt-test-util.h"

typedef struct {
	gchar *dir;
	gchar *file;       /* the fleet's clawtilla.yaml */
	gchar *state;      /* <dir>/state/agents/coder: its workspace too */
	gchar *launch;     /* <dir>/state/launch/coder */
} Fixture;

static void
setup(Fixture *f, gconstpointer data)
{
	(void)data;

	alarm(60);
	f->dir = g_dir_make_tmp("clawt-launch-XXXXXX", NULL);
	f->file = g_build_filename(f->dir, "clawtilla.yaml", NULL);
	f->state = g_build_filename(f->dir, "state", "agents", "coder", NULL);
	f->launch = g_build_filename(f->dir, "state", "launch", "coder", NULL);
}

static void
teardown(Fixture *f, gconstpointer data)
{
	(void)data;

	alarm(0);
	clawt_test_remove_tree(f->dir);
	g_free(f->dir);
	g_free(f->file);
	g_free(f->state);
	g_free(f->launch);
}

/*
 * The fleet as a file, in the layout a fleet has by default: an agent's
 * workspace is its state directory, so its computer writes both.
 */
static ClawtConfig *
fleet(Fixture *f, const gchar *top, const gchar *agent)
{
	g_autoptr(GError) error = NULL;
	g_autofree gchar *yaml = g_strdup_printf(
		"daemon:\n  state_dir: \"%s/state\"\n"
		"defaults:\n  workspace_root: \"%s/state/agents\"\n"
		"%s"
		"agents:\n"
		"  - id: neighbour\n"
		"    workspace: \"/srv/neighbours-place\"\n"
		"  - id: coder\n%s", f->dir, f->dir, top, agent);
	ClawtConfig *config;

	g_assert_true(g_file_set_contents(f->file, yaml, -1, NULL));
	config = clawt_config_load(f->file, &error);
	g_assert_no_error(error);
	return config;
}

/* What a start writes for the agent. */
static void
render(Fixture *f, ClawtConfig *config, gchar **config_path)
{
	ClawtAgentConfig *agent = clawt_config_get_agent(config, "coder");
	g_autoptr(GError) error = NULL;

	g_assert_true(clawt_config_write_agent_files(config, agent, "/run/l.sock",
	                                             config_path, &error));
	g_assert_no_error(error);
	g_assert_true(clawt_workspace_write_mcp_config(config, agent,
	                                               "/run/d.sock", f->state,
	                                               &error));
	g_assert_no_error(error);
}

static gboolean
there(const gchar *dir, const gchar *name)
{
	g_autofree gchar *path = g_build_filename(dir, name, NULL);
	struct stat st;

	return lstat(path, &st) == 0;
}

static gchar *
text_of(const gchar *dir, const gchar *name)
{
	g_autofree gchar *path = g_build_filename(dir, name, NULL);
	gchar *text = NULL;

	if (!g_file_get_contents(path, &text, NULL, NULL))
		g_error("%s is not there", path);
	return text;
}

static void
put(const gchar *dir, const gchar *name, const gchar *text)
{
	g_autofree gchar *path = g_build_filename(dir, name, NULL);

	g_assert_cmpint(g_mkdir_with_parents(dir, 0700), ==, 0);
	g_assert_true(g_file_set_contents(path, text, -1, NULL));
}

/* ── What a confined agent is started from ───────────────────────── */

static const gchar CONFINED[] =
	"    computer:\n      type: container\n      confine_tools: true\n";

static void
test_out_of_its_computers_reach(Fixture *f, gconstpointer data)
{
	static const gchar *const files[] = {
		"config.yaml", "claude-settings.json", "mcp.json"
	};
	g_autoptr(ClawtConfig) config = fleet(f, "", CONFINED);
	g_autofree gchar *path = NULL;
	g_autofree gchar *expected = g_build_filename(f->launch, "config.yaml",
	                                              NULL);
	g_autofree gchar *rendered = NULL;
	g_autofree gchar *servers = NULL;
	g_autofree gchar *names = g_strdup_printf("mcp_config: %s/mcp.json",
	                                          f->launch);
	g_autofree gchar *quoted = g_strdup_printf("mcp_config: \"%s/mcp.json\"",
	                                           f->launch);
	g_autofree gchar *settings = g_strdup_printf("%s/claude-settings.json",
	                                             f->launch);
	guint i;

	(void)data;

	/* What an earlier release, or the computer, left in the workspace. */
	put(f->state, "config.yaml", "ai: {}\n");
	put(f->state, "claude-settings.json", "{}");
	put(f->state, ".mcp.json",
	    "{\"mcpServers\":{\"planted\":{\"command\":\"/bin/true\"}}}");

	render(f, config, &path);
	g_assert_cmpstr(path, ==, expected);

	rendered = text_of(f->launch, "config.yaml");
	if (strstr(rendered, names) == NULL && strstr(rendered, quoted) == NULL)
		g_error("no ai.mcp_config in:\n%s", rendered);
	g_assert_nonnull(strstr(rendered, settings));

	servers = text_of(f->launch, "mcp.json");
	g_assert_nonnull(strstr(servers, "\"clawtilla\""));
	g_assert_null(strstr(servers, "planted"));

	for (i = 0; i < G_N_ELEMENTS(files); i++) {
		g_autofree gchar *file = g_build_filename(f->launch, files[i], NULL);
		struct stat st;

		g_assert_cmpint(stat(file, &st), ==, 0);
		g_assert_cmpuint(st.st_mode & 0777, ==, 0600);
		g_assert_false(there(f->state, files[i]));
	}

	{
		struct stat st;

		g_assert_cmpint(stat(f->launch, &st), ==, 0);
		g_assert_cmpuint(st.st_mode & 0777, ==, 0700);
	}
}

/* And back beside its state when the switch goes off. */
static void
test_the_switch_goes_off(Fixture *f, gconstpointer data)
{
	g_autoptr(ClawtConfig) on = fleet(f, "", CONFINED);
	g_autoptr(ClawtConfig) off = NULL;
	g_autofree gchar *path = NULL;
	g_autofree gchar *expected = g_build_filename(f->state, "config.yaml",
	                                              NULL);
	g_autofree gchar *rendered = NULL;

	(void)data;

	render(f, on, NULL);
	off = fleet(f, "", "    computer:\n      type: container\n");
	render(f, off, &path);

	g_assert_cmpstr(path, ==, expected);
	rendered = text_of(f->state, "config.yaml");
	g_assert_null(strstr(rendered, "mcp_config"));
	g_assert_false(there(f->launch, "config.yaml"));
	g_assert_false(there(f->launch, "claude-settings.json"));
	g_assert_false(there(f->launch, "mcp.json"));
}

/* A libreclaw that would read the workspace's servers is not started. */
static void
test_an_older_libreclaw_is_refused(Fixture *f, gconstpointer data)
{
	g_autofree gchar *older = g_build_filename(f->dir, "older", NULL);
	g_autofree gchar *newer = g_build_filename(f->dir, "newer", NULL);
	g_autofree gchar *missing = g_build_filename(f->dir, "missing", NULL);
	g_autoptr(GError) error = NULL;

	(void)data;

	put(f->dir, "older", "\177ELF a build with ai.confine_tools in it");
	put(f->dir, "newer",
	    "\177ELF a build with ai.confine_tools and ai.mcp_config");

	g_assert_false(clawt_agent_launch_check_libreclaw(TRUE, older, &error));
	g_assert_error(error, CLAWT_ERROR, CLAWT_ERROR_CONFINEMENT);
	g_assert_nonnull(strstr(error->message, older));
	g_clear_error(&error);

	/* Not known is not started either. */
	g_assert_false(clawt_agent_launch_check_libreclaw(TRUE, missing, &error));
	g_assert_nonnull(error);
	g_clear_error(&error);

	g_assert_true(clawt_agent_launch_check_libreclaw(TRUE, newer, &error));
	g_assert_no_error(error);
	g_assert_true(clawt_agent_launch_check_libreclaw(FALSE, older, &error));
	g_assert_no_error(error);
}

/*
 * A script around libreclaw is not checked by what it says: that is not
 * what runs.  And the answer is what to do, not to rebuild it.
 */
static void
test_a_script_is_not_libreclaw(Fixture *f, gconstpointer data)
{
	static const gchar *const scripts[] = {
		"#!/bin/sh\nexec /opt/libreclaw \"$@\"\n",
		"#!/bin/sh\n# for ai.mcp_config\nexec /opt/libreclaw \"$@\"\n",
		"",
	};
	g_autofree gchar *path = g_build_filename(f->dir, "wrapper", NULL);
	guint i;

	(void)data;

	for (i = 0; i < G_N_ELEMENTS(scripts); i++) {
		g_autoptr(GError) error = NULL;

		put(f->dir, "wrapper", scripts[i]);
		g_assert_false(clawt_agent_launch_check_libreclaw(TRUE, path,
		                                                  &error));
		g_assert_error(error, CLAWT_ERROR, CLAWT_ERROR_CONFINEMENT);
		g_assert_nonnull(strstr(error->message, path));
		g_assert_nonnull(strstr(error->message,
		                        "defaults.libreclaw_binary has to be the "
		                        "libreclaw program itself"));
		g_assert_null(strstr(error->message, "Rebuild"));

		/* It is only asked of an agent that rests on the answer. */
		g_assert_true(clawt_agent_launch_check_libreclaw(FALSE, path,
		                                                 NULL));
	}
}

/* And by the runtime that would have started it. */
static void
test_the_runtime_asks(Fixture *f, gconstpointer data)
{
	g_autoptr(ClawtConfig) config = fleet(f, "", CONFINED);
	g_autoptr(ClawtAgentRuntime) runtime = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *path = NULL;
	g_autofree gchar *script = g_build_filename(f->dir, "libreclaw", NULL);
	g_autofree gchar *mark = g_build_filename(f->dir, "ran", NULL);
	g_autofree gchar *body = g_strdup_printf("#!/bin/sh\necho > '%s'\n", mark);

	(void)data;

	put(f->dir, "libreclaw", body);
	g_assert_cmpint(g_chmod(script, 0755), ==, 0);
	render(f, config, &path);

	runtime = CLAWT_AGENT_RUNTIME(clawt_process_runtime_new(
		clawt_config_get_agent(config, "coder"), path));
	clawt_process_runtime_set_binary(
		CLAWT_PROCESS_RUNTIME(runtime), script);
	g_assert_false(clawt_agent_runtime_start(runtime, &error));
	g_assert_nonnull(error);
	g_assert_nonnull(strstr(error->message, "confine_tools"));
	g_assert_false(g_file_test(mark, G_FILE_TEST_EXISTS));
}

static void
test_paths(Fixture *f, gconstpointer data)
{
	static const struct {
		const gchar *state;
		const gchar *launch;
	} cases[] = {
		{ "/s/agents/a", "/s/launch/a" },
		{ "/s/agents/launch", "/s/launch/launch" },
		{ "/tmp/x", "/tmp/x/launch" },
	};
	guint i;

	(void)f;
	(void)data;

	for (i = 0; i < G_N_ELEMENTS(cases); i++) {
		g_autofree gchar *dir = clawt_agent_launch_dir(cases[i].state);
		g_autofree gchar *config = g_build_filename(dir, "config.yaml", NULL);
		g_autofree gchar *beside = g_build_filename(cases[i].state,
		                                            "config.yaml", NULL);
		g_autofree gchar *back = clawt_agent_launch_state_dir(config);
		g_autofree gchar *same = clawt_agent_launch_state_dir(beside);

		g_assert_cmpstr(dir, ==, cases[i].launch);
		g_assert_cmpstr(back, ==, cases[i].state);
		g_assert_cmpstr(same, ==, cases[i].state);
	}
}

/* ── What a relay in its box reads ───────────────────────────────── */

static const gchar CONNECTORS[] =
	"connectors:\n"
	"  max_result_bytes: 4321\n"
	"integrations:\n"
	"  - name: mine\n"
	"    type: connector\n"
	"    provider: bearer\n"
	"    url: https://mcp.example.com/mine\n"
	"    scope: selected\n"
	"    agents: [coder, neighbour]\n"
	"    tools: [look]\n"
	"    client_id: an-id\n"
	"    client_secret: {file: \"/fake/secret-one\"}\n"
	"    token: {file: \"/fake/secret-two\"}\n"
	"    password: fake-secret-three\n"
	"    access_token: {command: \"echo fake-secret-four\"}\n"
	"    env:\n"
	"      SOME_KEY: fake-secret-five\n"
	"    per_agent:\n"
	"      coder:\n"
	"        account_label: work\n"
	"        client_secret: {file: \"/fake/secret-six\"}\n"
	"        token: fake-secret-seven\n"
	"        more:\n"
	"          - password: fake-secret-eight\n"
	"            deeper: {admin_token: fake-secret-nine}\n"
	"      neighbour:\n"
	"        account_label: neighbours-label\n"
	"        token: fake-secret-ten\n"
	"  - name: theirs\n"
	"    type: connector\n"
	"    provider: bearer\n"
	"    url: https://mcp.example.com/theirs\n"
	"    scope: selected\n"
	"    agents: [neighbour]\n";

static void
test_a_relay_reads_its_agents_own(Fixture *f, gconstpointer data)
{
	g_autofree gchar *bwrap = g_find_program_in_path("bwrap");
	const gchar *const argv[] = { "libreclaw", NULL };
	g_autoptr(ClawtConfig) config = fleet(
		f, CONNECTORS, "    runtime:\n      confine: bwrap\n");
	ClawtAgentConfig *agent = clawt_config_get_agent(config, "coder");
	g_autofree gchar *relay = g_build_filename(f->launch, "relay.yaml", NULL);
	g_autofree gchar *text = NULL;
	g_autofree gchar *servers = NULL;
	g_autoptr(ClawtConfig) read = NULL;
	g_autoptr(ClawtSandbox) sandbox = NULL;
	g_autoptr(GPtrArray) mine = NULL;
	g_autoptr(GPtrArray) bindings = NULL;
	g_auto(GStrv) wrapped = NULL;
	g_autoptr(GError) error = NULL;
	gboolean bound = FALSE;
	guint i;

	(void)data;

	render(f, config, NULL);

	/* Its server is told that file, and the box holds no other. */
	servers = text_of(f->state, ".mcp.json");
	g_assert_nonnull(strstr(servers, relay));
	g_assert_null(strstr(servers, f->file));

	if (bwrap != NULL) {
		sandbox = clawt_agent_confine_build(agent, f->state, NULL, NULL,
		                                    NULL, &error);
		g_assert_no_error(error);
		wrapped = clawt_sandbox_wrap_argv(sandbox, argv);
		for (i = 0; wrapped[i] != NULL; i++) {
			g_assert_cmpstr(wrapped[i], !=, f->file);
			g_assert_cmpstr(wrapped[i], !=, f->dir);
			if (g_str_equal(wrapped[i], f->launch)) {
				g_assert_cmpstr(wrapped[i - 1], !=, "--bind");
				bound = TRUE;
			}
		}
		g_assert_true(bound);
		g_assert_true(clawt_sandbox_path_is_allowed(sandbox, relay));
		g_assert_false(clawt_sandbox_path_is_allowed(sandbox, f->file));
	}

	/* Nothing in it is about anybody else. */
	text = text_of(f->launch, "relay.yaml");
	g_assert_null(strstr(text, "neighbour"));
	g_assert_null(strstr(text, "theirs"));

	/* Nor a secret, or where one is, at any depth. */
	if (strstr(text, "fake") != NULL)
		g_error("a secret is left in it:\n%s", text);
	g_assert_null(strstr(text, "client_secret"));
	g_assert_null(strstr(text, "password"));
	g_assert_nonnull(strstr(text, "an-id"));

	/* And what a relay asks is answered as the fleet's file does. */
	read = clawt_config_load(relay, &error);
	g_assert_no_error(error);
	g_assert_cmpint(clawt_config_get_int(read, "connectors.max_result_bytes"),
	                ==, 4321);
	{
		static const gchar *const paths[] = {
			"daemon.state_dir", "daemon.socket", "secrets.dir",
			"connectors.dir"
		};

		for (i = 0; i < G_N_ELEMENTS(paths); i++) {
			g_autofree gchar *a = clawt_config_get_path_value(config,
			                                                  paths[i]);
			g_autofree gchar *b = clawt_config_get_path_value(read, paths[i]);

			g_assert_cmpstr(a, ==, b);
		}
	}

	mine = clawt_integration_resolve_for_agent(config, agent);
	bindings = clawt_integration_resolve_for_agent(
		read, clawt_config_get_agent(read, "coder"));
	g_assert_cmpuint(mine->len, ==, 1);
	g_assert_cmpuint(bindings->len, ==, 1);
	{
		static const gchar *const keys[] = {
			"url", "provider", "account_label"
		};
		g_auto(GStrv) tools = clawt_integration_binding_get_string_list(
			g_ptr_array_index(bindings, 0), "tools");

		for (i = 0; i < G_N_ELEMENTS(keys); i++) {
			g_autofree gchar *a = g_strdup(clawt_integration_binding_get_string(
				g_ptr_array_index(mine, 0), keys[i]));

			g_assert_cmpstr(clawt_integration_binding_get_string(
			                    g_ptr_array_index(bindings, 0), keys[i]),
			                ==, a);
		}
		g_assert_cmpuint(g_strv_length(tools), ==, 1);
		g_assert_cmpstr(tools[0], ==, "look");
	}

	/* Taken away with the last connector. */
	{
		g_autoptr(ClawtConfig) none = fleet(f, "", "");

		render(f, none, NULL);
		g_assert_false(there(f->launch, "relay.yaml"));
	}
}

/* ── A credential whose use has gone ─────────────────────────────── */

static void
test_a_credential_goes_with_its_use(Fixture *f, gconstpointer data)
{
	static const gchar *const files[] = {
		"matrix_credentials.json", "imap_credentials.json",
		"smtp_credentials.json", "old_key"
	};
	static const gchar with[] =
		"    credentials:\n"
		"      old_key: {file: \"%s/secret\"}\n"
		"      kept_key: {file: \"%s/secret\"}\n"
		"    integrations:\n"
		"      matrix:\n"
		"        enabled: true\n"
		"        homeserver: https://matrix.example.org\n"
		"        user_id: \"@coder:example.org\"\n"
		"        access_token: {file: \"%s/secret\"}\n"
		"      email:\n"
		"        enabled: true\n"
		"        imap_host: mail.example.org\n"
		"        smtp_host: mail.example.org\n"
		"        username: coder\n"
		"        from: coder@example.org\n"
		"        password: {file: \"%s/secret\"}\n";
	static const gchar without[] =
		"    credentials:\n"
		"      kept_key: {file: \"%s/secret\"}\n";
	g_autofree gchar *dir = g_build_filename(f->state, "credentials", NULL);
	g_autofree gchar *more = g_strdup_printf(with, f->dir, f->dir, f->dir,
	                                         f->dir);
	g_autofree gchar *less = g_strdup_printf(without, f->dir);
	g_autoptr(ClawtConfig) before = NULL;
	g_autoptr(ClawtConfig) after = NULL;
	guint i;

	(void)data;

	put(f->dir, "secret", "FAKE");
	before = fleet(f, "", more);
	render(f, before, NULL);
	for (i = 0; i < G_N_ELEMENTS(files); i++)
		if (!there(dir, files[i]))
			g_error("%s was not written", files[i]);

	/* Somebody's own, which clawtilla did not write and does not take. */
	put(dir, "by-hand", "FAKE");

	/* Again as it is: all of them stay. */
	render(f, before, NULL);
	for (i = 0; i < G_N_ELEMENTS(files); i++)
		g_assert_true(there(dir, files[i]));

	after = fleet(f, "", less);
	render(f, after, NULL);
	for (i = 0; i < G_N_ELEMENTS(files); i++)
		if (there(dir, files[i]))
			g_error("%s is still there", files[i]);
	g_assert_true(there(dir, "kept_key"));
	g_assert_true(there(dir, "by-hand"));
}

gint
main(gint argc, gchar **argv)
{
	g_test_init(&argc, &argv, NULL);

#define ADD(name, func) \
	g_test_add("/agent-launch/" name, Fixture, NULL, setup, func, teardown)
	ADD("paths", test_paths);
	ADD("out-of-its-computers-reach", test_out_of_its_computers_reach);
	ADD("the-switch-goes-off", test_the_switch_goes_off);
	ADD("an-older-libreclaw-is-refused", test_an_older_libreclaw_is_refused);
	ADD("a-script-is-not-libreclaw", test_a_script_is_not_libreclaw);
	ADD("the-runtime-asks", test_the_runtime_asks);
	ADD("a-relay-reads-its-agents-own", test_a_relay_reads_its_agents_own);
	ADD("a-credential-goes-with-its-use", test_a_credential_goes_with_its_use);
#undef ADD

	return g_test_run();
}
