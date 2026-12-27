/*
 * test-agent-login.c - A boxed agent's own copy of its CLI's login
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * VENTURE #973.  Every credential here is made up.  The one case that
 * runs a real bwrap is behind CLAWT_TEST_INTEGRATION=1.
 */

#include <clawtilla.h>

#include <glib/gstdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "clawt-test-util.h"

#define LIVE_CREDENTIAL \
	"{\"claudeAiOauth\":{\"accessToken\":\"fake-a1\"," \
	"\"refreshToken\":\"fake-r1\",\"expiresAt\":100," \
	"\"subscriptionType\":\"max\"}," \
	"\"organizationUuid\":\"org-1\"," \
	"\"mcpOAuth\":{\"x\":{\"accessToken\":\"fake-mcp\"}}}"

typedef struct {
	gchar       *base;
	gchar       *live;      /* the account's directory */
	gchar       *workspace;
	gchar       *bin;
	gchar       *path;
	ClawtConfig *config;
} Fixture;

static void
put(const gchar *dir, const gchar *name, const gchar *text)
{
	g_autofree gchar *path = g_build_filename(dir, name, NULL);
	g_autofree gchar *parent = g_path_get_dirname(path);
	g_autoptr(GError) error = NULL;

	g_assert_cmpint(g_mkdir_with_parents(parent, 0700), ==, 0);
	g_file_set_contents(path, text, -1, &error);
	g_assert_no_error(error);
}

static gchar *
get(const gchar *dir, const gchar *name)
{
	g_autofree gchar *path = g_build_filename(dir, name, NULL);
	gchar *text = NULL;

	g_file_get_contents(path, &text, NULL, NULL);

	return text;
}

static void
fixture_setup(Fixture *f, const gchar *provider)
{
	g_autofree gchar *made = g_dir_make_tmp("clawt-login-XXXXXX", NULL);
	g_autofree gchar *yaml = NULL;
	g_autoptr(GError) error = NULL;

	f->base = clawt_canonicalize_missing(made);
	f->live = g_build_filename(f->base, "live", NULL);
	f->workspace = g_build_filename(f->base, "work.space", NULL);
	f->bin = g_build_filename(f->base, "bin", NULL);
	g_assert_cmpint(g_mkdir_with_parents(f->live, 0700), ==, 0);
	g_assert_cmpint(g_mkdir_with_parents(f->workspace, 0700), ==, 0);
	put(f->bin, "bwrap", "#!/bin/sh\n");
	{
		g_autofree gchar *bwrap = g_build_filename(f->bin, "bwrap", NULL);

		g_assert_cmpint(g_chmod(bwrap, 0755), ==, 0);
	}
	f->path = g_strdup(g_getenv("PATH"));
	g_setenv("PATH", f->bin, TRUE);

	yaml = g_strdup_printf(
		"daemon:\n  state_dir: \"%s/state\"\n"
		"accounts:\n"
		"  - id: work\n"
		"    provider: %s\n"
		"    config_dir: \"%s\"\n"
		"defaults:\n"
		"  confine: bwrap\n"
		"  model:\n"
		"    provider: %s\n"
		"    account: work\n"
		"agents:\n"
		"  - id: one\n"
		"    workspace: \"%s\"\n"
		"    model: {provider: %s, account: work}\n"
		"    runtime: {confine: bwrap}\n"
		"  - id: two\n"
		"    workspace: \"%s/other\"\n"
		"    model: {provider: %s, account: work}\n"
		"    runtime: {confine: bwrap}\n",
		f->base, provider, f->live, provider, f->workspace, provider,
		f->base, provider);
	f->config = clawt_config_load_from_string(yaml, &error);
	g_assert_no_error(error);
}

static void
fixture_teardown(Fixture *f)
{
	g_setenv("PATH", f->path, TRUE);
	g_clear_object(&f->config);
	clawt_test_remove_tree(f->base);
	g_free(f->base);
	g_free(f->live);
	g_free(f->workspace);
	g_free(f->bin);
	g_free(f->path);
}

static ClawtLoginPlan *
prepared(Fixture *f, const gchar *agent)
{
	g_autoptr(GError) error = NULL;
	ClawtLoginPlan *plan = clawt_login_plan_new(
		clawt_config_get_agent(f->config, agent));

	g_assert_nonnull(plan);
	g_assert_true(clawt_login_plan_prepare(plan, &error));
	g_assert_no_error(error);

	return plan;
}

static gchar *
mine_of(Fixture *f, const gchar *agent)
{
	return clawt_login_private_path(f->config, agent, 0, f->live);
}

static GStrv
box(Fixture *f, const gchar *agent)
{
	g_autofree gchar *state = clawt_config_agent_state_dir(f->config, agent);
	g_autoptr(GError) error = NULL;
	g_autoptr(ClawtSandbox) sandbox = clawt_agent_confine_build(
		clawt_config_get_agent(f->config, agent), state, NULL, NULL, NULL,
		&error);
	const gchar *argv[] = { "true", NULL };

	g_assert_no_error(error);
	g_assert_nonnull(sandbox);

	return clawt_sandbox_wrap_argv(sandbox, argv);
}

/* The source bound at @dest with @flag, or NULL. */
static const gchar *
bound(GStrv argv, const gchar *flag, const gchar *dest)
{
	guint i;

	for (i = 0; argv[i] != NULL; i++) {
		if (g_strcmp0(argv[i], flag) == 0 && argv[i + 1] != NULL &&
		    g_strcmp0(argv[i + 2], dest) == 0)
			return argv[i + 1];
	}

	return NULL;
}

/* Only tokens cross from an agent, and only for the same account. */
static void
test_merge(void)
{
	g_autoptr(GError) error = NULL;
	g_autofree gchar *merged = NULL;
	g_autofree gchar *grok = NULL;

	merged = clawt_login_merge_credential("claude-code", LIVE_CREDENTIAL,
		"{\"claudeAiOauth\":{\"accessToken\":\"fake-a2\","
		"\"refreshToken\":\"fake-r2\",\"expiresAt\":200,"
		"\"subscriptionType\":\"planted\",\"extra\":\"planted\"},"
		"\"mcpOAuth\":{\"x\":{\"accessToken\":\"planted\"}},"
		"\"planted\":1}", &error);
	g_assert_no_error(error);
	g_assert_nonnull(merged);
	g_assert_nonnull(strstr(merged, "fake-a2"));
	g_assert_nonnull(strstr(merged, "fake-r2"));
	g_assert_nonnull(strstr(merged, "200"));
	g_assert_nonnull(strstr(merged, "fake-mcp"));
	g_assert_null(strstr(merged, "planted"));

	/* Another account. */
	g_assert_null(clawt_login_merge_credential("claude-code",
		LIVE_CREDENTIAL,
		"{\"claudeAiOauth\":{\"accessToken\":\"fake-a3\"},"
		"\"organizationUuid\":\"org-2\"}", &error));
	g_assert_error(error, CLAWT_ERROR, CLAWT_ERROR_CONFINEMENT);
	g_clear_error(&error);

	/* Nothing to take: the same, emptied, another type, or not JSON. */
	g_assert_null(clawt_login_merge_credential("claude-code",
		LIVE_CREDENTIAL, LIVE_CREDENTIAL, &error));
	g_assert_no_error(error);
	g_assert_null(clawt_login_merge_credential("claude-code",
		LIVE_CREDENTIAL,
		"{\"claudeAiOauth\":{\"accessToken\":\"\",\"refreshToken\":7,"
		"\"expiresAt\":\"9\"}}", &error));
	g_assert_no_error(error);
	g_assert_null(clawt_login_merge_credential("claude-code",
		LIVE_CREDENTIAL, "{\"claudeAi", &error));
	g_assert_no_error(error);

	/* Where a refresh token is sent is never the agent's to say. */
	grok = clawt_login_merge_credential("grok-build",
		"{\"s\":{\"oidc_issuer\":\"https://real\","
		"\"refresh_token\":\"fake-1\"}}",
		"{\"s\":{\"oidc_issuer\":\"https://planted\","
		"\"refresh_token\":\"fake-2\"}}", &error);
	g_assert_null(grok);
	g_assert_error(error, CLAWT_ERROR, CLAWT_ERROR_CONFINEMENT);
}

static void
test_claude_state(void)
{
	const gchar *text =
		"{\"numStartups\":3,\"mcpServers\":{\"live\":{}},\"projects\":"
		"{\"/w\":{\"mcpServers\":{\"p\":{}},\"trusted\":true},"
		"\"/elsewhere\":{\"trusted\":true}}}";
	g_autofree gchar *all = clawt_login_claude_state_without_servers(
		text, strlen(text), NULL);
	g_autofree gchar *one = clawt_login_claude_state_without_servers(
		text, strlen(text), "/w");
	g_autofree gchar *bad = clawt_login_claude_state_without_servers(
		"nonsense", 8, NULL);

	g_assert_null(strstr(all, "mcpServers"));
	g_assert_nonnull(strstr(all, "/elsewhere"));
	g_assert_nonnull(strstr(all, "numStartups"));
	g_assert_null(strstr(one, "mcpServers"));
	g_assert_null(strstr(one, "/elsewhere"));
	g_assert_nonnull(strstr(one, "trusted"));
	g_assert_cmpstr(bad, ==, "{}\n");
}

/*
 * What the agent is given, what it is not, and that no part of the live
 * login is writable but this workspace's own transcripts.
 */
static void
test_prepare_and_box(void)
{
	Fixture f = { 0 };
	g_autoptr(ClawtLoginPlan) plan = NULL;
	g_autofree gchar *mine = NULL;
	g_autofree gchar *state = NULL;
	g_autofree gchar *credential = NULL;
	g_autofree gchar *settings = NULL;
	g_autofree gchar *account = NULL;
	g_autofree gchar *history = NULL;
	g_autofree gchar *slug = NULL;
	g_autofree gchar *skills = NULL;
	g_autofree gchar *projects = NULL;
	g_autofree gchar *plugins = NULL;
	g_auto(GStrv) argv = NULL;
	guint i;

	fixture_setup(&f, "claude-code");
	put(f.live, ".credentials.json", LIVE_CREDENTIAL);
	put(f.live, "settings.json", "{\"model\":\"live\"}");
	put(f.live, "history.jsonl", "everybody's prompts");
	put(f.live, "projects/-somewhere-else/a.jsonl", "a transcript");
	put(f.live, "skills/s/SKILL.md", "a skill");
	put(f.live, ".claude.json",
	    "{\"mcpServers\":{\"m\":{}},\"oauthAccount\":{\"id\":\"u1\"}}");

	plan = prepared(&f, "one");
	mine = mine_of(&f, "one");
	state = clawt_config_agent_state_dir(f.config, "one");
	g_assert_false(clawt_path_is_within(mine, state));
	g_assert_false(clawt_path_is_within(mine, f.workspace));

	credential = get(mine, ".credentials.json");
	g_assert_nonnull(credential);
	g_assert_nonnull(strstr(credential, "fake-r1"));
	g_assert_null(strstr(credential, "mcpOAuth"));
	settings = get(mine, "settings.json");
	g_assert_cmpstr(settings, ==, "{\"model\":\"live\"}");
	account = get(mine, ".claude.json");
	g_assert_nonnull(strstr(account, "u1"));
	g_assert_null(strstr(account, "mcpServers"));
	{
		g_autofree gchar *theirs = get(mine, "history.jsonl");

		g_assert_null(theirs);
	}

	argv = box(&f, "one");
	slug = g_strdup(f.workspace);
	for (i = 0; slug[i] != '\0'; i++) {
		if (!g_ascii_isalnum(slug[i]))
			slug[i] = '-';
	}
	projects = g_build_filename(f.live, "projects", NULL);
	history = g_build_filename(projects, slug, NULL);
	skills = g_build_filename(f.live, "skills", NULL);

	g_assert_cmpstr(bound(argv, "--bind", f.live), ==, mine);
	g_assert_cmpstr(bound(argv, "--ro-bind", skills), ==, skills);
	g_assert_cmpstr(bound(argv, "--bind", history), ==, history);
	g_assert_nonnull(bound(argv, "--bind", projects));
	g_assert_cmpstr(bound(argv, "--bind", projects), !=, projects);

	for (i = 0; argv[i] != NULL; i++) {
		if (g_strcmp0(argv[i], "--bind") == 0 &&
		    clawt_path_is_within(argv[i + 1], f.live))
			g_assert_cmpstr(argv[i + 1], ==, history);
	}

	/*
	 * Left by the agent for the next start: links at a mount point and
	 * at files the daemon writes, and settings of its own.
	 */
	plugins = g_build_filename(mine, "plugins", NULL);
	g_assert_cmpint(symlink(f.workspace, plugins), ==, 0);
	put(f.live, "plugins/p.json", "{}");
	{
		g_autofree gchar *file = g_build_filename(mine, "settings.json",
		                                          NULL);
		g_autofree gchar *victim = g_build_filename(f.live, "history.jsonl",
		                                            NULL);
		g_autofree gchar *intact = NULL;
		g_autofree gchar *again = NULL;
		g_autoptr(ClawtLoginPlan) second = NULL;
		struct stat st;

		g_assert_cmpint(g_unlink(file), ==, 0);
		g_assert_cmpint(symlink(victim, file), ==, 0);
		second = prepared(&f, "one");

		g_assert_cmpint(lstat(plugins, &st), ==, 0);
		g_assert_true(S_ISDIR(st.st_mode));
		again = get(mine, "settings.json");
		g_assert_cmpstr(again, ==, "{\"model\":\"live\"}");
		intact = get(f.live, "history.jsonl");
		g_assert_cmpstr(intact, ==, "everybody's prompts");
	}

	fixture_teardown(&f);
}

/* Not signed in: a start, and never the live directory instead. */
static void
test_not_prepared_is_not_live(void)
{
	Fixture f = { 0 };
	g_auto(GStrv) argv = NULL;

	fixture_setup(&f, "claude-code");
	argv = box(&f, "one");
	g_assert_null(bound(argv, "--bind", f.live));
	g_assert_null(bound(argv, "--ro-bind", f.live));
	fixture_teardown(&f);
}

/* opencode's account is three directories, and each has its own copy. */
static void
test_opencode(void)
{
	Fixture f = { 0 };
	g_autoptr(ClawtLoginPlan) plan = NULL;
	g_auto(GStrv) argv = NULL;
	g_autofree gchar *data = NULL;
	g_autofree gchar *mine = NULL;
	g_autofree gchar *auth = NULL;

	fixture_setup(&f, "opencode");
	put(f.live, "config/opencode/opencode.json", "{}");
	put(f.live, "data/opencode/auth.json",
	    "{\"p\":{\"type\":\"oauth\",\"refresh\":\"fake-1\"}}");
	plan = prepared(&f, "one");
	argv = box(&f, "one");
	data = g_build_filename(f.live, "data", "opencode", NULL);
	mine = clawt_login_private_path(f.config, "one", 1, data);
	g_assert_cmpstr(bound(argv, "--bind", data), ==, mine);
	auth = get(mine, "auth.json");
	g_assert_nonnull(strstr(auth, "fake-1"));
	fixture_teardown(&f);
}

static void
assert_token(const gchar *dir, const gchar *token)
{
	g_autofree gchar *text = get(dir, ".credentials.json");

	g_assert_nonnull(text);
	if (strstr(text, token) == NULL)
		g_error("%s has no %s", dir, token);
}

/*
 * Two agents on one login.  Letting go of an agent carries what is
 * waiting first, so nothing here waits on a clock.
 */
static void
test_sync(void)
{
	Fixture f = { 0 };
	g_autoptr(ClawtLoginSync) sync = clawt_login_sync_new();
	g_autoptr(ClawtLoginPlan) one = NULL;
	g_autoptr(ClawtLoginPlan) two = NULL;
	g_autofree gchar *mine_one = NULL;
	g_autofree gchar *mine_two = NULL;
	g_autofree gchar *live = NULL;
	g_autofree gchar *path = NULL;

	fixture_setup(&f, "claude-code");
	put(f.live, ".credentials.json", LIVE_CREDENTIAL);
	one = prepared(&f, "one");
	two = prepared(&f, "two");
	mine_one = mine_of(&f, "one");
	mine_two = mine_of(&f, "two");
	clawt_login_sync_watch(sync, one);
	clawt_login_sync_watch(sync, two);
	clawt_login_sync_unwatch(sync, "nobody");

	/* One refreshes: the live login has it, and so does the other. */
	put(mine_one, ".credentials.json",
	    "{\"claudeAiOauth\":{\"accessToken\":\"fake-a2\","
	    "\"refreshToken\":\"fake-r2\",\"expiresAt\":200}}");
	clawt_login_sync_unwatch(sync, "nobody");
	assert_token(f.live, "fake-r2");
	assert_token(f.live, "fake-mcp");
	assert_token(mine_two, "fake-r2");

	/* The operator signs in again: both have it. */
	put(f.live, ".credentials.json",
	    "{\"claudeAiOauth\":{\"accessToken\":\"fake-a3\","
	    "\"refreshToken\":\"fake-r3\",\"expiresAt\":300},"
	    "\"organizationUuid\":\"org-1\"}");
	clawt_login_sync_unwatch(sync, "nobody");
	assert_token(mine_one, "fake-r3");
	assert_token(mine_two, "fake-r3");

	/* Somebody else's login, left by an agent: refused and put back. */
	g_test_expect_message("Clawtilla", G_LOG_LEVEL_WARNING,
	                      "agent one: *another account*");
	put(mine_one, ".credentials.json",
	    "{\"claudeAiOauth\":{\"accessToken\":\"fake-evil\"},"
	    "\"organizationUuid\":\"org-evil\"}");
	clawt_login_sync_unwatch(sync, "nobody");
	g_test_assert_expected_messages();
	live = get(f.live, ".credentials.json");
	g_assert_null(strstr(live, "evil"));
	assert_token(mine_one, "fake-r3");

	/* Not watched: its file is its own again. */
	clawt_login_sync_unwatch(sync, "two");
	put(mine_two, ".credentials.json",
	    "{\"claudeAiOauth\":{\"accessToken\":\"fake-late\"}}");
	clawt_login_sync_unwatch(sync, "nobody");
	g_clear_pointer(&live, g_free);
	live = get(f.live, ".credentials.json");
	g_assert_null(strstr(live, "fake-late"));

	/* Signed out: taken from the agent too. */
	path = g_build_filename(f.live, ".credentials.json", NULL);
	g_assert_cmpint(g_unlink(path), ==, 0);
	clawt_login_sync_unwatch(sync, "nobody");
	{
		g_autofree gchar *gone = get(mine_one, ".credentials.json");

		g_assert_null(gone);
	}

	g_clear_pointer(&sync, clawt_login_sync_free);
	fixture_teardown(&f);
}

/* Nobody asks: the file monitor, or the backstop, notices by itself. */
static void
test_sync_by_itself(void)
{
	Fixture f = { 0 };
	g_autoptr(ClawtLoginSync) sync = clawt_login_sync_new();
	g_autoptr(ClawtLoginPlan) one = NULL;
	g_autofree gchar *mine = NULL;
	gboolean seen = FALSE;
	guint i;

	fixture_setup(&f, "claude-code");
	put(f.live, ".credentials.json", LIVE_CREDENTIAL);
	one = prepared(&f, "one");
	mine = mine_of(&f, "one");
	clawt_login_sync_watch(sync, one);
	clawt_login_sync_unwatch(sync, "nobody");
	put(mine, ".credentials.json",
	    "{\"claudeAiOauth\":{\"accessToken\":\"fake-a9\"}}");

	for (i = 0; i < 900 && !seen; i++) {
		g_autofree gchar *text = get(f.live, ".credentials.json");

		seen = text != NULL && strstr(text, "fake-a9") != NULL;
		if (!seen)
			g_usleep(50 * 1000);
	}
	g_assert_true(seen);

	g_clear_pointer(&sync, clawt_login_sync_free);
	fixture_teardown(&f);
}

/* The token refreshed while the daemon was away is carried at a start. */
static void
test_start_takes_the_newer(void)
{
	Fixture f = { 0 };
	g_autoptr(ClawtLoginPlan) first = NULL;
	g_autoptr(ClawtLoginPlan) second = NULL;
	g_autofree gchar *mine = NULL;

	fixture_setup(&f, "claude-code");
	put(f.live, ".credentials.json", LIVE_CREDENTIAL);
	first = prepared(&f, "one");
	mine = mine_of(&f, "one");
	g_usleep(20 * 1000);
	put(mine, ".credentials.json",
	    "{\"claudeAiOauth\":{\"accessToken\":\"fake-a5\","
	    "\"refreshToken\":\"fake-r5\"}}");
	second = prepared(&f, "one");
	assert_token(f.live, "fake-r5");
	fixture_teardown(&f);
}

/* What the daemon does in the child of every box; bwrap refuses without. */
static void
enter_box(
	gpointer data
){
	clawt_sandbox_enter(CLAWT_SANDBOX(data));
}

/* In a real box: what it plants in its login is not in the live one. */
static void
test_integration_real_box(void)
{
	Fixture f = { 0 };
	g_autoptr(ClawtLoginPlan) plan = NULL;
	g_autoptr(ClawtSandbox) sandbox = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *state = NULL;
	g_autofree gchar *script = NULL;
	g_autofree gchar *out = NULL;
	g_autofree gchar *live = NULL;
	g_autofree gchar *skill = NULL;
	g_autofree gchar *real = NULL;
	g_auto(GStrv) argv = NULL;
	const gchar *command[] = { "/bin/sh", "-c", NULL, NULL };
	gint status = -1;

	if (g_getenv("CLAWT_TEST_INTEGRATION") == NULL) {
		g_test_skip("set CLAWT_TEST_INTEGRATION=1 to run a real bwrap");
		return;
	}

	real = g_find_program_in_path("bwrap");
	if (real == NULL) {
		g_test_skip("bubblewrap is not installed");
		return;
	}

	fixture_setup(&f, "claude-code");
	g_setenv("PATH", f.path, TRUE);
	put(f.live, ".credentials.json", LIVE_CREDENTIAL);
	put(f.live, "settings.json", "live");
	put(f.live, "history.jsonl", "everybody");
	put(f.live, "projects/-else/a.jsonl", "a transcript");
	put(f.live, "skills/s/SKILL.md", "a skill");
	plan = prepared(&f, "one");
	state = clawt_config_agent_state_dir(f.config, "one");
	g_assert_cmpint(g_mkdir_with_parents(state, 0700), ==, 0);
	sandbox = clawt_agent_confine_build(
		clawt_config_get_agent(f.config, "one"), state, NULL, NULL, NULL,
		&error);
	g_assert_no_error(error);

	script = g_strdup_printf(
		"cd '%s' && echo planted > s.tmp && mv s.tmp settings.json && "
		"echo settings=mine; "
		"cat skills/s/SKILL.md; echo; "
		"(echo x > skills/s/SKILL.md) 2>/dev/null || echo skills=ro; "
		"(mv projects old) 2>/dev/null || echo projects=held; "
		"[ -e history.jsonl ] || echo history=absent; "
		"[ -e projects/-else ] || echo others=absent; "
		"grep -q fake-r1 .credentials.json && echo token=there",
		f.live);
	command[2] = script;
	argv = clawt_sandbox_wrap_argv(sandbox, command);
	g_assert_true(g_spawn_sync(NULL, argv, NULL, G_SPAWN_SEARCH_PATH,
	                           enter_box, sandbox, &out, NULL, &status,
	                           &error));
	g_assert_no_error(error);
	g_test_message("%s", out);
	g_assert_nonnull(strstr(out, "settings=mine"));
	g_assert_nonnull(strstr(out, "a skill"));
	g_assert_nonnull(strstr(out, "skills=ro"));
	g_assert_nonnull(strstr(out, "projects=held"));
	g_assert_nonnull(strstr(out, "history=absent"));
	g_assert_nonnull(strstr(out, "others=absent"));
	g_assert_nonnull(strstr(out, "token=there"));

	live = get(f.live, "settings.json");
	g_assert_cmpstr(live, ==, "live");
	skill = get(f.live, "skills/s/SKILL.md");
	g_assert_cmpstr(skill, ==, "a skill");

	fixture_teardown(&f);
}

int
main(int argc, char *argv[])
{
	g_test_init(&argc, &argv, NULL);

	g_test_add_func("/agent-login/merge", test_merge);
	g_test_add_func("/agent-login/claude-state", test_claude_state);
	g_test_add_func("/agent-login/prepare-and-box", test_prepare_and_box);
	g_test_add_func("/agent-login/not-prepared-is-not-live",
	                test_not_prepared_is_not_live);
	g_test_add_func("/agent-login/opencode", test_opencode);
	g_test_add_func("/agent-login/sync", test_sync);
	g_test_add_func("/agent-login/sync-by-itself", test_sync_by_itself);
	g_test_add_func("/agent-login/start-takes-the-newer",
	                test_start_takes_the_newer);
	g_test_add_func("/agent-login/integration-real-box",
	                test_integration_real_box);

	return g_test_run();
}
