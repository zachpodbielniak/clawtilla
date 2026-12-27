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

#include <ai-glib.h>
#include <glib/gstdio.h>
#include <libreclaw.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include <yaml-glib.h>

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
 * This program, standing in for a libreclaw nobody may read: it is run
 * with an environment of clawtilla's own, so its name says which.
 */
static gint
stand_in_features(const gchar *program)
{
	if (g_str_has_suffix(program, "/without"))
		g_print("matrix-forget\n");
	else if (g_str_has_suffix(program, "/with"))
		g_print("matrix-forget\nai.mcp_config\n");
	else
		return 1;       /* an older one: it does not know the option */

	/*
	 * Without the exit handlers: the sanitizer's looks for leaks by
	 * tracing the program, may not trace one that cannot be read, and
	 * ends it as failed.
	 */
	fflush(stdout);
	_exit(0);
}

/*
 * A libreclaw that may be run and not read is asked what it has, and one
 * that gives no answer is refused (VENTURE #1064).
 */
static void
test_an_unreadable_libreclaw_is_asked(Fixture *f, gconstpointer data)
{
	static const struct {
		const gchar *name;
		gboolean     answers;
		gboolean     takes;
	} cases[] = {
		{ "with", TRUE, TRUE },
		{ "without", TRUE, FALSE },
		{ "older", FALSE, FALSE },
		{ "script", FALSE, FALSE }
	};
	guint i;

	(void)data;

	for (i = 0; i < G_N_ELEMENTS(cases); i++) {
		g_autofree gchar *path = g_build_filename(f->dir, cases[i].name,
		                                          NULL);
		g_autofree gchar *program = NULL;
		g_autoptr(GError) error = NULL;
		gboolean takes = TRUE;
		gsize length = 0;

		if (g_str_equal(cases[i].name, "script"))
			program = g_strdup("#!/bin/sh\necho ai.mcp_config\n");
		else
			g_assert_true(g_file_get_contents("/proc/self/exe", &program,
			                                  &length, NULL));
		g_assert_true(g_file_set_contents(path, program,
		                                  length > 0 ? (gssize)length : -1,
		                                  NULL));
		g_assert_cmpint(g_chmod(path, 0111), ==, 0);
		if (g_access(path, R_OK) == 0) {
			g_test_skip("this user reads every file");
			return;
		}

		g_assert_true(clawt_libreclaw_takes_mcp_config(path, &takes, &error)
		              == cases[i].answers);
		g_assert_true(takes == cases[i].takes);
		if (cases[i].answers) {
			g_assert_no_error(error);
		} else {
			g_assert_nonnull(strstr(error->message, path));
			g_assert_nonnull(strstr(error->message, "--features"));
		}
		g_clear_error(&error);

		g_assert_true(clawt_agent_launch_check_libreclaw(TRUE, path, &error)
		              == cases[i].takes);
	}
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

/* ── The git of a CLI on the host ────────────────────────────────── */

/* Set in the environment of this program when it plays the libreclaw. */
#define STAND_IN "CLAWT_TEST_LAUNCH_STAND_IN"

/*
 * What a libreclaw does of a turn: a CLI is started by ai-glib, in the
 * agent's workspace.  The CLI is a script that writes down what it was
 * given and what git says there.
 */
static gint
stand_in(const gchar *dir)
{
	g_autofree gchar *cli = g_build_filename(dir, "cli", NULL);
	g_autofree gchar *workspace = g_build_filename(dir, "state", "agents",
	                                               "coder", NULL);
	g_autoptr(AiClaudeCodeClient) client = ai_claude_code_client_new();
	g_autoptr(AiMessage) message = ai_message_new_user("hello");
	GList *messages = g_list_prepend(NULL, message);
	AiResponse *response;

	ai_cli_client_set_executable_path(AI_CLI_CLIENT(client), cli);
	ai_cli_client_set_working_directory(AI_CLI_CLIENT(client), workspace);
	response = ai_cli_client_chat_sync(AI_CLI_CLIENT(client), messages, NULL,
	                                   NULL);
	g_clear_object(&response);
	g_list_free(messages);
	return 0;
}

static const gchar CLI[] =
	"#!/bin/sh\n"
	"d=\"$" STAND_IN "\"\n"
	"env > \"$d/environment\"\n"
	"git rev-parse --git-dir > \"$d/git-dir\" 2>&1\n"
	"git config --get test.planted > \"$d/planted\" 2>&1\n"
	"git status > \"$d/status\" 2>&1\n"
	"mv \"$d/environment\" \"$d/done\"\n"
	"exit 1\n";

/* The value of @name in what `env` printed, or NULL. */
static gchar *
value_in(const gchar *environment, const gchar *name)
{
	g_auto(GStrv) lines = g_strsplit(environment, "\n", -1);
	guint i;

	for (i = 0; lines[i] != NULL; i++) {
		const gchar *equals = strchr(lines[i], '=');

		if (equals != NULL && strlen(name) == (gsize)(equals - lines[i]) &&
		    g_str_has_prefix(lines[i], name))
			return g_strdup(equals + 1);
	}
	return NULL;
}

/* Starts the agent of @config, with this program for a libreclaw. */
static gchar *
environment_of_the_cli(Fixture *f, ClawtConfig *config)
{
	ClawtAgentConfig *agent = clawt_config_get_agent(config, "coder");
	g_autoptr(ClawtAgentRuntime) runtime = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *path = NULL;
	g_autofree gchar *self = g_file_read_link("/proc/self/exe", NULL);
	g_autofree gchar *cli = g_build_filename(f->dir, "cli", NULL);
	g_autofree gchar *done = g_build_filename(f->dir, "done", NULL);
	g_autoptr(GHashTable) own = NULL;

	put(f->dir, "cli", CLI);
	g_assert_cmpint(g_chmod(cli, 0755), ==, 0);
	g_unlink(done);
	render(f, config, &path);

	own = clawt_agent_config_get_env(agent);
	g_assert_nonnull(own);
	runtime = CLAWT_AGENT_RUNTIME(clawt_process_runtime_new(agent, path));
	clawt_process_runtime_set_binary(CLAWT_PROCESS_RUNTIME(runtime), self);
	clawt_process_runtime_set_environment(CLAWT_PROCESS_RUNTIME(runtime),
	                                      own);
	g_assert_true(clawt_agent_runtime_start(runtime, &error));
	g_assert_no_error(error);

	/* The alarm of setup() is the limit. */
	while (!g_file_test(done, G_FILE_TEST_EXISTS)) {
		g_main_context_iteration(NULL, FALSE);
		g_usleep(5000);
	}
	clawt_agent_runtime_stop(runtime);
	return text_of(f->dir, "done");
}

static void
run_git(const gchar *dir, const gchar *first, const gchar *second,
        const gchar *third)
{
	const gchar *argv[] = { "git", "-C", dir, first, second, third, NULL };
	gint status = -1;
	g_autoptr(GError) error = NULL;

	g_assert_true(g_spawn_sync(NULL, (gchar **)argv, NULL,
	                           G_SPAWN_SEARCH_PATH |
	                           G_SPAWN_STDOUT_TO_DEV_NULL, NULL, NULL, NULL,
	                           NULL, &status, &error));
	g_assert_no_error(error);
	g_assert_true(g_spawn_check_wait_status(status, NULL));
}

/*
 * With confine_tools a CLI's git looks at an empty repository of the
 * daemon's, and not at the one in the workspace, which the agent's
 * computer writes.  The agent's own env: does not undo it.
 */
static void
test_the_clis_git(Fixture *f, gconstpointer data)
{
	static const gchar *const expected[][2] = {
		{ "GIT_CONFIG_COUNT", "2" },
		{ "GIT_CONFIG_KEY_0", "core.fsmonitor" },
		{ "GIT_CONFIG_VALUE_0", "false" },
		{ "GIT_CONFIG_KEY_1", "core.hooksPath" },
		{ "GIT_CONFIG_VALUE_1", "/dev/null" },
		{ "GIT_TERMINAL_PROMPT", "0" },
		{ "GIT_OPTIONAL_LOCKS", "0" },
		{ "MINE", "kept" }
	};
	g_autofree gchar *env = g_strdup_printf(
		"    env:\n      " STAND_IN ": \"%s\"\n      MINE: kept\n"
		"      GIT_DIR: \"%s/.git\"\n      GIT_WORK_TREE: \"%s\"\n"
		"      GIT_CONFIG_COUNT: \"1\"\n"
		"      GIT_CONFIG_KEY_0: test.planted\n"
		"      GIT_CONFIG_VALUE_0: \"from env\"\n"
		"      GIT_CONFIG_KEY_7: test.planted\n",
		f->dir, f->state, f->state);
	g_autofree gchar *confined = g_strconcat(CONFINED, env, NULL);
	g_autofree gchar *plain = g_strdup_printf(
		"    env:\n      " STAND_IN ": \"%s\"\n", f->dir);
	g_autofree gchar *git_dir = g_build_filename(f->launch, "git", NULL);
	g_autoptr(ClawtConfig) with = fleet(f, "", confined);
	g_autoptr(ClawtConfig) without = NULL;
	g_autofree gchar *got = NULL;
	g_autofree gchar *said = NULL;
	g_autofree gchar *planted = NULL;
	g_autofree gchar *status = NULL;
	g_autofree gchar *rendered = NULL;
	g_autofree gchar *wanted = g_strconcat(git_dir, "\n", NULL);
	g_autofree gchar *theirs = NULL;
	guint i;

	(void)data;

	g_assert_cmpint(g_mkdir_with_parents(f->state, 0700), ==, 0);
	run_git(f->state, "init", "-q", ".");
	run_git(f->state, "config", "test.planted", "workspace");

	got = environment_of_the_cli(f, with);
	for (i = 0; i < G_N_ELEMENTS(expected); i++) {
		g_autofree gchar *value = value_in(got, expected[i][0]);

		g_assert_cmpstr(value, ==, expected[i][1]);
	}
	{
		g_autofree gchar *value = value_in(got, "GIT_DIR");

		g_assert_cmpstr(value, ==, git_dir);
	}
	g_assert_null(value_in(got, "GIT_WORK_TREE"));
	g_assert_null(value_in(got, "GIT_CONFIG_KEY_7"));

	said = text_of(f->dir, "git-dir");
	g_assert_cmpstr(said, ==, wanted);
	planted = text_of(f->dir, "planted");
	g_assert_cmpstr(planted, ==, "");
	/* Bare: it has no work tree to go through. */
	status = text_of(f->dir, "status");
	g_assert_nonnull(strstr(status, "work tree"));

	/* The same for a CLI that is not given its environment that way. */
	rendered = text_of(f->launch, "config.yaml");
	g_assert_nonnull(strstr(rendered, "  environment:\n"
	                                  "    GIT_CONFIG_COUNT: "));
	g_assert_nonnull(strstr(rendered, git_dir));

	/* An agent that is not confined works in its repository as before. */
	without = fleet(f, "", plain);
	g_free(got);
	got = environment_of_the_cli(f, without);
	g_assert_null(value_in(got, "GIT_DIR"));
	theirs = text_of(f->dir, "planted");
	g_assert_cmpstr(theirs, ==, "workspace\n");
	g_free(rendered);
	rendered = text_of(f->state, "config.yaml");
	g_assert_null(strstr(rendered, "GIT_DIR"));
}

/* @name in the ai.environment of the rendered configuration. */
static gchar *
rendered_variable(const gchar *config, const gchar *name)
{
	g_autoptr(YamlParser) parser = yaml_parser_new();
	g_autoptr(GError) error = NULL;
	YamlMapping *ai;
	YamlMapping *map;

	g_assert_true(yaml_parser_load_from_data(parser, config, -1, &error));
	g_assert_no_error(error);
	ai = yaml_mapping_get_mapping_member(
		yaml_node_get_mapping(yaml_parser_get_root(parser)), "ai");
	g_assert_nonnull(ai);
	if (!yaml_mapping_has_member(ai, "environment"))
		return NULL;
	map = yaml_mapping_get_mapping_member(ai, "environment");
	g_assert_nonnull(map);
	return g_strdup(yaml_mapping_get_string_member(map, name));
}

/*
 * A tmux server is one for every agent, so a CLI in it has its git
 * variables from ai.environment alone: the daemon's when its tools are
 * confined, and always the ones the operator gave the agent.
 */
static void
test_a_shared_tmux(Fixture *f, gconstpointer data)
{
	static const struct {
		const gchar *computer;
		const gchar *model;
		gboolean     confined;
		gboolean     tmux;
	} cases[] = {
		{ CONFINED, "provider: claude-tmux", TRUE, TRUE },
		{ "", "provider: claude-tmux", FALSE, TRUE },
		{ CONFINED, "fallbacks:\n        - provider: claude-tmux\n"
		  "          model: claude-sonnet-5-6\n"
		  "          account: other", TRUE, TRUE },
		{ CONFINED, "provider: claude-code", TRUE, FALSE },
		{ "", "provider: claude-code", FALSE, FALSE },
	};
	g_autofree gchar *top = g_strdup_printf(
		"accounts:\n  - id: mine\n    provider: claude-tmux\n"
		"    config_dir: \"%s/login\"\n"
		"  - id: other\n    provider: claude-tmux\n    pay_per_use: true\n"
		"    config_dir: \"%s/other\"\n", f->dir, f->dir);
	guint i;

	(void)data;

	g_assert_cmpint(g_mkdir_with_parents(f->state, 0700), ==, 0);

	for (i = 0; i < G_N_ELEMENTS(cases); i++) {
		g_autofree gchar *agent = g_strdup_printf(
			"%s    model:\n      %s\n%s"
			"    env:\n      " STAND_IN ": \"%s\"\n"
			"      GIT_SSH_COMMAND: \"ssh -i 'a: b' #1\"\n"
			"      GIT_CONFIG_COUNT: \"7\"\n"
			"      \"GIT_BAD: x\": \"1\"\n"
			"      MINE: secret\n", cases[i].computer, cases[i].model,
			i < 2 ? "      account: mine\n" : "", f->dir);
		g_autoptr(ClawtConfig) config = fleet(f, top, agent);
		g_autofree gchar *git_dir = clawt_agent_launch_git_dir(f->state);
		g_autofree gchar *path = NULL;
		g_autofree gchar *got = NULL;
		g_autofree gchar *rendered = NULL;
		g_autofree gchar *ssh = NULL;
		g_autofree gchar *count = NULL;
		g_autofree gchar *dir = NULL;
		g_autofree gchar *in_process = NULL;
		g_autoptr(LcConfig) read = lc_config_new();
		g_autoptr(GError) error = NULL;
		struct stat st;

		g_test_message("%s", agent);
		got = environment_of_the_cli(f, config);
		/* nobody else's any more, so the process has it as well */
		dir = value_in(got, "GIT_DIR");
		g_assert_cmpstr(dir, ==, cases[i].confined ? git_dir : NULL);
		in_process = value_in(got, "GIT_SSH_COMMAND");
		g_assert_cmpstr(in_process, ==, "ssh -i 'a: b' #1");

		path = g_build_filename(cases[i].confined ? f->launch : f->state,
		                        "config.yaml", NULL);
		g_assert_cmpint(lstat(path, &st), ==, 0);
		g_assert_cmpint(st.st_mode & 07777, ==, 0600);
		g_assert_true(g_file_get_contents(path, &rendered, NULL, NULL));
		g_assert_true(lc_config_load_from_path(read, path, &error));
		g_assert_no_error(error);

		g_clear_pointer(&dir, g_free);
		dir = rendered_variable(rendered, "GIT_DIR");
		g_assert_cmpstr(dir, ==, cases[i].confined ? git_dir : NULL);
		ssh = rendered_variable(rendered, "GIT_SSH_COMMAND");
		g_assert_cmpstr(ssh, ==, cases[i].tmux ? "ssh -i 'a: b' #1" : NULL);
		count = rendered_variable(rendered, "GIT_CONFIG_COUNT");
		g_assert_cmpstr(count, ==, cases[i].confined ? "2"
		                           : cases[i].tmux ? "7" : NULL);

		/* git's variables only, and an account by its own key */
		g_assert_null(strstr(rendered, "secret"));
		g_assert_null(strstr(rendered, "GIT_BAD"));
		g_assert_null(strstr(rendered, "CLAUDE_CONFIG_DIR"));
		if (i < 2) {
			g_autofree gchar *login = g_strdup_printf(
				"\n  config_dir: \"%s/login\"", f->dir);

			g_assert_nonnull(strstr(rendered, login));
		}
	}
}

/* The repository is new each time, whatever became of it. */
static void
test_the_repository_is_made_again(Fixture *f, gconstpointer data)
{
	g_autofree gchar *git_dir = clawt_agent_launch_git_dir(f->state);
	g_autofree gchar *expected = g_build_filename(f->launch, "git", NULL);
	g_autoptr(GError) error = NULL;
	struct stat st;

	(void)data;

	g_assert_cmpstr(git_dir, ==, expected);
	g_assert_true(clawt_agent_launch_make_git_dir(git_dir, &error));
	g_assert_no_error(error);
	put(git_dir, "stray", "x");
	g_assert_true(clawt_agent_launch_make_git_dir(git_dir, &error));
	g_assert_no_error(error);
	g_assert_false(there(git_dir, "stray"));
	g_assert_cmpint(stat(git_dir, &st), ==, 0);
	g_assert_cmpuint(st.st_mode & 0777, ==, 0700);
	run_git(git_dir, "rev-parse", "--is-bare-repository", "--git-dir");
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
	if (argc == 2 && g_str_equal(argv[1], "--features"))
		return stand_in_features(argv[0]);
	if (g_getenv(STAND_IN) != NULL)
		return stand_in(g_getenv(STAND_IN));

	g_test_init(&argc, &argv, NULL);

#define ADD(name, func) \
	g_test_add("/agent-launch/" name, Fixture, NULL, setup, func, teardown)
	ADD("paths", test_paths);
	ADD("out-of-its-computers-reach", test_out_of_its_computers_reach);
	ADD("the-switch-goes-off", test_the_switch_goes_off);
	ADD("an-older-libreclaw-is-refused", test_an_older_libreclaw_is_refused);
	ADD("an-unreadable-libreclaw-is-asked",
	    test_an_unreadable_libreclaw_is_asked);
	ADD("a-script-is-not-libreclaw", test_a_script_is_not_libreclaw);
	ADD("the-runtime-asks", test_the_runtime_asks);
	ADD("the-clis-git", test_the_clis_git);
	ADD("a-shared-tmux", test_a_shared_tmux);
	ADD("the-repository-is-made-again", test_the_repository_is_made_again);
	ADD("a-relay-reads-its-agents-own", test_a_relay_reads_its_agents_own);
	ADD("a-credential-goes-with-its-use", test_a_credential_goes_with_its_use);
#undef ADD

	return g_test_run();
}
