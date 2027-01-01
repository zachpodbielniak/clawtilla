/*
 * test-beneath.c - Files in a directory an agent can write
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * The clawt_beneath_ calls, and the render of an agent's files through
 * them: what a confined agent leaves under a name the daemon opens is
 * never followed, never waited for and never copied (VENTURE #1021,
 * #1022).
 */

#include <clawtilla.h>

#include <errno.h>
#include <fcntl.h>
#include <glib/gstdio.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <unistd.h>

#include "agent/clawt-file-plan.h"
#include "clawt-test-util.h"

#define SECRET "sk-somebody-elses-key"

/*
 * A file made here never has a second name, not even for a moment: a
 * reader refuses one that has.  And renameat2() is made to fail once, as
 * on a file system without RENAME_NOREPLACE, to see the way round it.
 */
static guint linked;
static gboolean no_noreplace;

int
linkat(int from_dir, const char *from, int to_dir, const char *to, int flags)
{
	linked++;
	return (int)syscall(SYS_linkat, from_dir, from, to_dir, to, flags);
}

int
renameat2(int from_dir, const char *from, int to_dir, const char *to,
          unsigned int flags)
{
	if (no_noreplace && flags != 0) {
		errno = EINVAL;
		return -1;
	}
	return (int)syscall(SYS_renameat2, from_dir, from, to_dir, to, flags);
}

typedef struct {
	gchar *dir;
	gchar *root;       /* what the agent can write */
	gchar *outside;    /* what it cannot */
	gchar *secret;     /* a file in there */
} Fixture;

static void
setup(Fixture *f, gconstpointer data)
{
	(void)data;

	/* A read that waits on a FIFO is a failure, not a hung suite. */
	alarm(60);

	f->dir = g_dir_make_tmp("clawt-beneath-XXXXXX", NULL);
	f->root = g_build_filename(f->dir, "agents", "scribe", NULL);
	f->outside = g_build_filename(f->dir, "outside", NULL);
	f->secret = g_build_filename(f->outside, "secret", NULL);
	g_assert_cmpint(g_mkdir_with_parents(f->root, 0700), ==, 0);
	g_assert_cmpint(g_mkdir(f->outside, 0700), ==, 0);
	g_assert_true(g_file_set_contents(f->secret, SECRET "\n", -1, NULL));
}

static void
teardown(Fixture *f, gconstpointer data)
{
	(void)data;

	alarm(0);
	clawt_test_remove_tree(f->dir);
	g_free(f->dir);
	g_free(f->root);
	g_free(f->outside);
	g_free(f->secret);
}

static gchar *
at(Fixture *f, const gchar *name)
{
	return g_build_filename(f->root, name, NULL);
}

static void
plant_link(Fixture *f, const gchar *target, const gchar *name)
{
	g_autofree gchar *path = at(f, name);

	g_unlink(path);
	g_assert_cmpint(symlink(target, path), ==, 0);
}

static void
plant_fifo(Fixture *f, const gchar *name)
{
	g_autofree gchar *path = at(f, name);

	g_unlink(path);
	g_assert_cmpint(mkfifo(path, 0600), ==, 0);
}

static void
assert_secret_is_untouched(Fixture *f)
{
	g_autofree gchar *text = NULL;
	struct stat st;

	g_assert_true(g_file_get_contents(f->secret, &text, NULL, NULL));
	g_assert_cmpstr(text, ==, SECRET "\n");
	g_assert_cmpint(stat(f->secret, &st), ==, 0);
	g_assert_cmpuint(st.st_mode & 0777, ==, 0644 & st.st_mode);
}

static void
assert_refuses_to_read(Fixture *f, const gchar *path)
{
	g_autoptr(GError) error = NULL;
	gchar *text = NULL;

	g_assert_false(clawt_beneath_read(f->root, path, FALSE, 4096, &text, NULL,
	                                  &error));
	g_assert_error(error, CLAWT_ERROR, CLAWT_ERROR_CONFINEMENT);
	g_assert_null(text);
}

static void
test_read(Fixture *f, gconstpointer data)
{
	g_autofree gchar *path = at(f, "a.txt");
	g_autofree gchar *link_root = g_build_filename(f->dir, "link", NULL);
	g_autofree gchar *through = g_build_filename(link_root, "a.txt", NULL);
	g_autofree gchar *text = NULL;
	g_autoptr(GError) error = NULL;
	gsize length = 0;

	(void)data;

	g_assert_false(clawt_beneath_read(f->root, path, FALSE, 10, &text, NULL,
	                                  &error));
	g_assert_error(error, G_IO_ERROR, G_IO_ERROR_NOT_FOUND);
	g_clear_error(&error);

	g_assert_true(g_file_set_contents(path, "0123456789", -1, NULL));
	g_assert_true(clawt_beneath_read(f->root, path, FALSE, 10, &text, &length,
	                                 &error));
	g_assert_cmpstr(text, ==, "0123456789");
	g_assert_cmpuint(length, ==, 10);
	g_clear_pointer(&text, g_free);

	/* relative to the root, and through a root that is itself a link */
	g_assert_true(clawt_beneath_read(f->root, "./a.txt", FALSE, 10, &text,
	                                 NULL, &error));
	g_clear_pointer(&text, g_free);
	g_assert_cmpint(symlink(f->root, link_root), ==, 0);
	g_assert_true(clawt_beneath_read(link_root, through, FALSE, 10, &text,
	                                 NULL, &error));
	g_clear_pointer(&text, g_free);
	g_assert_true(clawt_beneath_read(link_root, path, FALSE, 10, &text, NULL,
	                                 &error));
	g_assert_no_error(error);

	/* a bound, a way out, and somewhere else altogether */
	g_assert_true(g_file_set_contents(path, "0123456789a", -1, NULL));
	{
		gchar *none = NULL;

		g_assert_false(clawt_beneath_read(f->root, path, FALSE, 10, &none,
		                                  NULL, &error));
		g_assert_error(error, CLAWT_ERROR, CLAWT_ERROR_CONFINEMENT);
		g_assert_null(none);
	}
	assert_refuses_to_read(f, "../scribe/a.txt");
	assert_refuses_to_read(f, f->secret);
}

static void
test_read_refuses_what_leads_elsewhere(Fixture *f, gconstpointer data)
{
	g_autofree gchar *hard = at(f, "hard");
	g_autofree gchar *text = NULL;

	(void)data;

	plant_link(f, f->secret, "link");
	assert_refuses_to_read(f, "link");

	plant_link(f, f->outside, "dir");
	assert_refuses_to_read(f, "dir/secret");

	g_assert_cmpint(link(f->secret, hard), ==, 0);
	assert_refuses_to_read(f, "hard");

	plant_fifo(f, "fifo");
	assert_refuses_to_read(f, "fifo");

	plant_link(f, "/dev/zero", "device");
	assert_refuses_to_read(f, "device");

	/* An agent nothing confines may have its links; not its FIFOs. */
	g_assert_true(clawt_beneath_read(f->root, "link", TRUE, 4096, &text, NULL,
	                                 NULL));
	g_assert_cmpstr(text, ==, SECRET "\n");
	g_clear_pointer(&text, g_free);
	g_assert_false(clawt_beneath_read(f->root, "fifo", TRUE, 4096, &text, NULL,
	                                  NULL));
	g_assert_false(clawt_beneath_read(f->root, "device", TRUE, 4096, &text,
	                                  NULL, NULL));
}

static void
test_write_replaces_a_name(Fixture *f, gconstpointer data)
{
	g_autoptr(GError) error = NULL;
	g_autofree gchar *path = at(f, "link");
	g_autofree gchar *made = at(f, "one/two");
	struct stat st;

	(void)data;

	plant_link(f, f->secret, "link");
	g_assert_true(clawt_beneath_write(f->root, "link", FALSE, "mine", -1, 0600,
	                                  &error));
	g_assert_no_error(error);
	g_assert_cmpint(lstat(path, &st), ==, 0);
	g_assert_true(S_ISREG(st.st_mode));
	assert_secret_is_untouched(f);

	/* below a link: not written, not made */
	plant_link(f, f->outside, "dir");
	g_assert_false(clawt_beneath_write(f->root, "dir/new", FALSE, "mine", -1,
	                                   0600, &error));
	g_assert_error(error, CLAWT_ERROR, CLAWT_ERROR_CONFINEMENT);
	g_clear_error(&error);
	g_assert_false(clawt_beneath_mkdir(f->root, "dir", FALSE, 0777, &error));
	g_clear_error(&error);
	g_assert_false(clawt_beneath_mkdir(f->root, "dir/sub", FALSE, 0700,
	                                   &error));
	g_clear_error(&error);
	g_assert_false(clawt_beneath_remove(f->root, "dir/secret", FALSE, &error));
	g_clear_error(&error);
	assert_secret_is_untouched(f);

	g_assert_true(clawt_beneath_mkdir(f->root, "one/two", FALSE, 0750,
	                                  &error));
	g_assert_no_error(error);
	g_assert_cmpint(stat(made, &st), ==, 0);
	g_assert_cmpuint(st.st_mode & 0777, ==, 0750);

	/*
	 * What cannot be removed does not keep what stands beside it: a file
	 * in a directory that may not be written, among others that may.
	 */
	{
		static const gchar *const names[] = { "a", "k", "z" };
		g_autofree gchar *tree = g_build_filename(f->root, "stuck", NULL);
		guint i;

		for (i = 0; i < G_N_ELEMENTS(names); i++) {
			g_autofree gchar *sub = g_build_filename(tree, names[i], NULL);
			g_autofree gchar *key = g_build_filename(sub, "key", NULL);

			g_assert_cmpint(g_mkdir_with_parents(sub, 0700), ==, 0);
			g_assert_true(g_file_set_contents(key, "x", -1, NULL));
			if (g_str_equal(names[i], "k"))
				g_assert_cmpint(g_chmod(sub, 0500), ==, 0);
		}

		g_assert_false(clawt_remove_tree(tree, f->root, &error));
		g_assert_nonnull(strstr(error->message, "stuck/k/key"));
		g_clear_error(&error);

		for (i = 0; i < G_N_ELEMENTS(names); i++) {
			g_autofree gchar *sub = g_build_filename(tree, names[i], NULL);

			g_assert_cmpint(g_file_test(sub, G_FILE_TEST_EXISTS), ==,
			                g_str_equal(names[i], "k"));
			if (g_str_equal(names[i], "k"))
				g_assert_cmpint(g_chmod(sub, 0700), ==, 0);
		}
		g_assert_true(clawt_remove_tree(tree, f->root, &error));
		g_assert_no_error(error);
	}

	/* the link goes, and not what it leads to */
	g_assert_true(clawt_beneath_remove(f->root, "dir", FALSE, &error));
	g_assert_true(clawt_beneath_remove(f->root, "dir", FALSE, &error));
	assert_secret_is_untouched(f);
}

static void
test_write_if_unchanged(Fixture *f, gconstpointer data)
{
	g_autoptr(GError) error = NULL;
	g_autofree gchar *path = at(f, "a.txt");
	g_autofree gchar *text = NULL;

	(void)data;

	no_noreplace = TRUE;
	g_assert_true(clawt_beneath_write_if_unchanged(
		f->root, path, FALSE, NULL, "none", 0600, &error));
	g_assert_cmpuint(linked, ==, 1);
	no_noreplace = FALSE;
	g_assert_cmpint(g_unlink(path), ==, 0);

	g_assert_true(clawt_beneath_write_if_unchanged(
		f->root, path, FALSE, NULL, "one", 0600, &error));
	g_assert_cmpuint(linked, ==, 1);
	g_assert_false(clawt_beneath_write_if_unchanged(
		f->root, path, FALSE, NULL, "two", 0600, &error));
	g_assert_error(error, G_IO_ERROR, G_IO_ERROR_EXISTS);
	g_clear_error(&error);
	g_assert_true(clawt_beneath_write_if_unchanged(
		f->root, path, FALSE, "one", "two", 0600, &error));
	g_assert_no_error(error);
	g_assert_false(clawt_beneath_write_if_unchanged(
		f->root, path, FALSE, "one", "three", 0600, &error));
	g_assert_error(error, G_IO_ERROR, G_IO_ERROR_WRONG_ETAG);
	g_clear_error(&error);
	g_assert_true(g_file_get_contents(path, &text, NULL, NULL));
	g_assert_cmpstr(text, ==, "two");

	/* a link in its place, holding just what was expected */
	plant_link(f, f->secret, "a.txt");
	g_assert_false(clawt_beneath_write_if_unchanged(
		f->root, path, FALSE, SECRET "\n", "three", 0600, &error));
	g_clear_error(&error);
	g_assert_false(clawt_beneath_write_if_unchanged(
		f->root, path, FALSE, NULL, "three", 0600, &error));
	assert_secret_is_untouched(f);

	/* no temporary is left by any of it */
	{
		g_autoptr(GDir) dir = g_dir_open(f->root, 0, NULL);
		const gchar *name;

		while ((name = g_dir_read_name(dir)) != NULL)
			g_assert_cmpstr(name, ==, "a.txt");
	}
}

/* ── A render ────────────────────────────────────────────────────── */

static ClawtConfig *
load(Fixture *f, const gchar *agent)
{
	g_autofree gchar *yaml = g_strdup_printf(
		"daemon:\n  state_dir: \"%s\"\n"
		"defaults:\n  workspace_root: \"%s/agents\"\n"
		"agents:\n  - id: scribe\n%s", f->dir, f->dir, agent);
	g_autoptr(GError) error = NULL;
	ClawtConfig *config = clawt_config_load_from_string(yaml, &error);

	g_assert_no_error(error);
	return config;
}

static void
quiet(const gchar *domain, GLogLevelFlags level, const gchar *message,
      gpointer data)
{
	guint *warnings = data;

	(void)domain;
	(void)message;

	if ((level & G_LOG_LEVEL_WARNING) != 0)
		(*warnings)++;
}

/* Everything a start writes for an agent; how many warnings it gave. */
static guint
render(ClawtConfig *config)
{
	ClawtAgentConfig *agent = clawt_config_get_agent(config, "scribe");
	GLogLevelFlags fatal = g_log_set_always_fatal(G_LOG_FATAL_MASK);
	guint warnings = 0;
	guint handler = g_log_set_handler("Clawtilla", G_LOG_LEVEL_MASK, quiet,
	                                  &warnings);
	g_autofree gchar *state = clawt_config_agent_state_dir(config, "scribe");

	/* Any may fail over what is planted; none may hang or be fooled. */
	clawt_config_write_agent_files(config, agent, "/nowhere/link.sock", NULL,
	                               NULL);
	clawt_workspace_write_mcp_config(config, agent, "/nowhere/d.sock", state,
	                                 NULL);
	clawt_workspace_update_tools_org(config, agent, NULL);
	clawt_workspace_update_tool_list(agent, "the tools", NULL);
	clawt_workspace_update_operator_profile(agent, "the operator", NULL);
	clawt_workspace_update_projects(agent, "the projects", NULL);
	clawt_identity_size_free(clawt_workspace_measure_identity(agent));

	g_log_remove_handler("Clawtilla", handler);
	g_log_set_always_fatal(fatal);
	return warnings;
}

/* No ordinary file the agent can read holds the secret. */
static void
assert_nothing_leaked(const gchar *path)
{
	g_autoptr(GDir) dir = g_dir_open(path, 0, NULL);
	const gchar *name;

	g_assert_nonnull(dir);
	while ((name = g_dir_read_name(dir)) != NULL) {
		g_autofree gchar *child = g_build_filename(path, name, NULL);
		g_autofree gchar *text = NULL;
		struct stat st;

		g_assert_cmpint(lstat(child, &st), ==, 0);
		if (S_ISDIR(st.st_mode)) {
			assert_nothing_leaked(child);
		} else if (S_ISREG(st.st_mode)) {
			g_assert_true(g_file_get_contents(child, &text, NULL, NULL));
			if (strstr(text, SECRET) != NULL)
				g_error("%s holds what a planted link leads to", child);
		}
	}
}

static const gchar *const RENDERED[] = {
	"AGENTS.md", "CLAUDE.md", "SOUL.org", "TOOLS.org", "USER.org",
	"PROJECTS.org", ".mcp.json", "config.yaml", "token",
	"claude-settings.json", "credentials", NULL
};

static const gchar CONFINED[] = "    runtime:\n      confine: bwrap\n";

/* Every name a render opens, as a link to a file and to a directory. */
static void
test_render_copies_nothing(Fixture *f, gconstpointer data)
{
	g_autoptr(ClawtConfig) config = load(f, CONFINED);
	guint pass;
	guint i;

	(void)data;

	render(config);

	for (pass = 0; pass < 3; pass++) {
		for (i = 0; RENDERED[i] != NULL; i++) {
			g_autofree gchar *path = at(f, RENDERED[i]);

			if (pass == 1)
				g_assert_true(clawt_remove_tree(path, f->dir, NULL));
			else
				g_unlink(path);
			if (g_file_test(path, G_FILE_TEST_EXISTS))
				continue;    /* credentials, with files in it */
			if (pass < 2)
				plant_link(f, pass == 0 ? f->secret : f->outside,
				           RENDERED[i]);
			else
				g_assert_cmpint(link(f->secret, path), ==, 0);
		}

		g_assert_cmpuint(render(config), >, 0);
		assert_secret_is_untouched(f);

		/* pass 2 is a second name for the secret: that name goes */
		if (pass < 2)
			assert_nothing_leaked(f->root);
	}

	/* Nothing was made in the directory a link led to. */
	{
		g_autoptr(GDir) dir = g_dir_open(f->outside, 0, NULL);
		const gchar *name;

		while ((name = g_dir_read_name(dir)) != NULL)
			g_assert_cmpstr(name, ==, "secret");
	}
}

/* The same names as FIFOs: a render ends, and the rest is written. */
static void
test_render_does_not_wait(Fixture *f, gconstpointer data)
{
	static const gchar *const confined[] = {
		"    runtime:\n      confine: bwrap\n", ""
	};
	guint c;
	guint i;

	(void)data;

	for (c = 0; c < G_N_ELEMENTS(confined); c++) {
		g_autoptr(ClawtConfig) config = load(f, confined[c]);

		render(config);
		for (i = 0; RENDERED[i] != NULL; i++) {
			g_autofree gchar *path = at(f, RENDERED[i]);
			g_autofree gchar *others = at(f, "USER.org");
			g_autofree gchar *text = NULL;

			if (g_file_test(path, G_FILE_TEST_IS_DIR))
				continue;

			plant_fifo(f, RENDERED[i]);
			render(config);

			/* One planted file does not cost the ones after it. */
			if (g_strcmp0(RENDERED[i], "TOOLS.org") == 0) {
				g_assert_true(g_file_get_contents(others, &text, NULL,
				                                  NULL));
				g_assert_nonnull(strstr(text, "the operator"));
			}
			g_unlink(path);
		}
	}
}

/* .mcp.json is what gives an agent its tools: kept aside, and made anew. */
static void
test_mcp_config_is_made_again(Fixture *f, gconstpointer data)
{
	g_autoptr(ClawtConfig) config = load(f, CONFINED);
	g_autofree gchar *path = at(f, ".mcp.json");
	g_autofree gchar *aside = at(f, ".mcp.json.bad");
	g_autofree gchar *text = NULL;

	(void)data;

	plant_link(f, f->secret, ".mcp.json");
	render(config);
	g_assert_true(g_file_test(aside, G_FILE_TEST_IS_SYMLINK));
	g_assert_false(g_file_test(path, G_FILE_TEST_IS_SYMLINK));
	g_assert_true(g_file_get_contents(path, &text, NULL, NULL));
	g_assert_nonnull(strstr(text, "\"clawtilla\""));
}

/*
 * The operator's own link in the workspace of an agent nothing confines
 * is still read; a write still replaces it, as it always has.  And so is
 * a workspace that is itself a link, whatever the agent.
 */
static void
test_an_operators_links(Fixture *f, gconstpointer data)
{
	g_autofree gchar *dotfile = g_build_filename(f->outside, "SOUL.org", NULL);
	g_autofree gchar *kept = g_build_filename(f->outside, "ws", NULL);
	g_autofree gchar *real_tools = g_build_filename(kept, "TOOLS.org", NULL);
	g_autofree gchar *soul = at(f, "SOUL.org");
	g_autofree gchar *text = NULL;

	(void)data;

	g_assert_true(g_file_set_contents(dotfile, "my own words", -1, NULL));
	{
		g_autoptr(ClawtConfig) config = load(f, "");
		ClawtAgentConfig *agent = clawt_config_get_agent(config, "scribe");
		g_autoptr(GPtrArray) found = NULL;
		ClawtIdentitySize *size;
		guint i;
		gboolean measured = FALSE;

		g_assert_true(clawt_agent_config_follows_links(agent));
		plant_link(f, dotfile, "SOUL.org");
		g_assert_cmpuint(render(config), ==, 0);
		g_assert_true(g_file_test(soul, G_FILE_TEST_IS_SYMLINK));
		size = clawt_workspace_measure_identity(agent);
		for (i = 0; i < size->files->len; i++) {
			ClawtIdentityFile *file = g_ptr_array_index(size->files, i);

			if (g_strcmp0(file->name, "SOUL.org") == 0)
				measured = file->present;
		}
		clawt_identity_size_free(size);
		g_assert_true(measured);
	}

	/* the workspace moved elsewhere, and a link left in its place */
	clawt_test_remove_tree(f->root);
	g_assert_cmpint(g_mkdir(kept, 0700), ==, 0);
	g_assert_cmpint(symlink(kept, f->root), ==, 0);
	{
		g_autoptr(ClawtConfig) config = load(f, CONFINED);

		g_assert_cmpuint(render(config), ==, 0);
	}
	g_assert_true(g_file_get_contents(real_tools, &text, NULL, NULL));
	g_assert_nonnull(strstr(text, "the tools"));
	g_assert_cmpint(g_unlink(f->root), ==, 0);
}

/*
 * A workspace written with a slash at the end is the same directory: its
 * own links are refused for a confined agent, a linked directory in it
 * included, and the operator's are kept for one that is not.
 */
static void
test_a_slash_at_the_end(Fixture *f, gconstpointer data)
{
	static const gchar slash[] = "    workspace: \"%s/\"\n%s";
	g_autofree gchar *settings = g_build_filename(f->outside,
	                                              "settings.json", NULL);
	g_autofree gchar *through = NULL;
	g_autofree gchar *tools = NULL;
	guint i;

	(void)data;

	/* not the state directory, which has no slash and would cover it */
	g_free(f->root);
	f->root = g_build_filename(f->dir, "ws", NULL);
	g_assert_cmpint(g_mkdir(f->root, 0700), ==, 0);
	through = at(f, ".claude/settings.json");
	tools = at(f, "TOOLS.org");

	for (i = 0; i < 2; i++) {
		g_autofree gchar *yaml = g_strdup_printf(slash, f->root,
		                                         i == 0 ? CONFINED : "");
		g_autoptr(ClawtConfig) config = load(f, yaml);
		ClawtAgentConfig *agent = clawt_config_get_agent(config, "scribe");
		g_autoptr(ClawtFilePlan) plan = clawt_file_plan_new("scribe");
		g_autoptr(GError) error = NULL;

		plant_link(f, f->outside, ".claude");
		clawt_workspace_plan_roots(agent, plan);
		clawt_file_plan_begin_group(plan, CLAWT_FILE_PLAN_REPORT_RETURN,
		                            NULL);
		clawt_file_plan_write(plan, through, "{}", 0600, FALSE, 0);
		clawt_file_plan_run(g_steal_pointer(&plan), NULL, &error);
		if (i == 0)
			g_assert_error(error, CLAWT_ERROR, CLAWT_ERROR_CONFINEMENT);
		else
			g_assert_no_error(error);
		g_assert_cmpint(g_file_test(settings, G_FILE_TEST_EXISTS), ==,
		                i == 1);
		plant_link(f, f->secret, "TOOLS.org");
		g_assert_cmpuint(render(config) == 0, ==, i == 1);
		g_unlink(tools);
	}
}

/* What the operator linked is taken away through his link, as it was. */
static void
test_a_removal_through_a_link(Fixture *f, gconstpointer data)
{
	g_autofree gchar *old = g_build_filename(f->outside, "old.json", NULL);
	g_autofree gchar *through = at(f, ".claude/old.json");
	guint i;

	(void)data;

	g_assert_true(g_file_set_contents(old, "{}", -1, NULL));
	plant_link(f, f->outside, ".claude");

	for (i = 0; i < 2; i++) {
		g_autoptr(ClawtFilePlan) plan = clawt_file_plan_new("scribe");

		clawt_file_plan_add_root(plan, f->root, i == 1);
		clawt_file_plan_begin_group(plan, CLAWT_FILE_PLAN_REPORT_RETURN,
		                            NULL);
		clawt_file_plan_remove(plan, through);
		clawt_file_plan_run(g_steal_pointer(&plan), NULL, NULL);
		g_assert_cmpint(g_file_test(old, G_FILE_TEST_EXISTS), ==, i == 0);
	}
}

/* A persona file the operator keeps beside the workspace is counted. */
static void
test_a_shared_persona_file(Fixture *f, gconstpointer data)
{
	g_autofree gchar *house = g_build_filename(f->dir, "agents", "house.org",
	                                           NULL);
	g_autoptr(ClawtConfig) config = load(f,
		"    runtime:\n      confine: bwrap\n"
		"    persona:\n      identity_files: [\"../house.org\"]\n");
	ClawtIdentitySize *size;
	ClawtIdentityFile *file;

	(void)data;

	g_assert_true(g_file_set_contents(house, "the house rules", -1, NULL));
	size = clawt_workspace_measure_identity(
		clawt_config_get_agent(config, "scribe"));
	g_assert_cmpuint(size->files->len, ==, 1);
	file = g_ptr_array_index(size->files, 0);
	g_assert_true(file->present);
	clawt_identity_size_free(size);
}

/*
 * An agent nothing confines, in a workspace one that is can write: what
 * is there may be the other's.
 */
static void
test_a_workspace_shared_with_a_walled_one(Fixture *f, gconstpointer data)
{
	static const struct {
		const gchar *other;      /* %s is the fixture's directory */
		gboolean     follows;
	} cases[] = {
		{ "    workspace: \"%s/agents/scribe\"\n", TRUE },
		{ "    workspace: \"%s/agents/scribe/\"\n"
		  "    runtime:\n      confine: bwrap\n", FALSE },
		{ "    workspace: \"%s/alias/scribe\"\n"
		  "    runtime:\n      confine: bwrap\n", FALSE },
		{ "    workspace: \"%s/agents\"\n"
		  "    runtime:\n      confine: bwrap\n", FALSE },
		{ "    workspace: \"%s/outside\"\n"
		  "    runtime:\n      confine: bwrap\n", TRUE },
		{ "    computer:\n      type: container\n      mounts:\n"
		  "        - source: \"%s/agents\"\n          target: /work\n"
		  "          mode: rw\n", FALSE },
		{ "    computer:\n      type: container\n      mounts:\n"
		  "        - source: \"%s/agents\"\n          target: /work\n"
		  "          mode: ro\n", TRUE },
		{ "    computer:\n      type: host\n      host:\n"
		  "        confine: bwrap\n"
		  "        allow_paths: [\"%s/agents\"]\n", FALSE },
	};
	g_autofree gchar *agents = g_path_get_dirname(f->root);
	g_autofree gchar *alias = g_build_filename(f->dir, "alias", NULL);
	guint i;

	(void)data;

	g_assert_cmpint(symlink(agents, alias), ==, 0);

	for (i = 0; i < G_N_ELEMENTS(cases); i++) {
		g_auto(GStrv) halves = g_strsplit(cases[i].other, "%s", 2);
		g_autofree gchar *yaml = g_strconcat(
			"  - id: other\n", halves[0], f->dir, halves[1], NULL);
		g_autoptr(ClawtConfig) config = load(f, yaml);

		if (clawt_agent_config_follows_links(
			clawt_config_get_agent(config, "scribe")) != cases[i].follows)
			g_error("wrong for:\n%s", yaml);
	}

	/* and a folder the whole fleet is given */
	for (i = 0; i < 2; i++) {
		g_autofree gchar *yaml = g_strdup_printf(
			"daemon:\n  state_dir: \"%s\"\n"
			"defaults:\n  workspace_root: \"%s/agents\"\n"
			"  mounts:\n    - source: \"%s/agents\"\n"
			"      target: /all\n      mode: %s\n      scope: all\n"
			"agents:\n  - id: scribe\n  - id: other\n"
			"    computer:\n      type: container\n",
			f->dir, f->dir, f->dir, i == 0 ? "rw" : "ro");
		g_autoptr(ClawtConfig) config =
			clawt_config_load_from_string(yaml, NULL);

		g_assert_nonnull(config);
		g_assert_cmpint(clawt_agent_config_follows_links(
			clawt_config_get_agent(config, "scribe")), ==, i == 1);
	}
}

/*
 * The fleet's walled agents are remembered between questions, so every
 * way the configuration changes has to be seen by the next one: asked
 * before and after each here, on one configuration (VENTURE #1032).
 */
static void
test_an_edit_is_seen_at_once(Fixture *f, gconstpointer data)
{
	g_autoptr(ClawtConfig) config =
		load(f, "  - id: other\n    computer:\n      type: container\n");
	ClawtAgentConfig *other = clawt_config_get_agent(config, "other");
	g_autofree gchar *agents = g_path_get_dirname(f->root);
	g_autofree gchar *outside = g_build_filename(f->dir, "outside", NULL);
	g_autoptr(ClawtMount) mount = clawt_mount_new(agents, "/work");
	g_autoptr(GError) error = NULL;

	(void)data;

#define FOLLOWS(yes) \
	g_assert_cmpint(clawt_agent_config_follows_links( \
		clawt_config_get_agent(config, "scribe")), ==, (yes))

	clawt_mount_set_mode(mount, CLAWT_MOUNT_MODE_RW);
	FOLLOWS(TRUE);

	/* a mount of the agent's own, and gone again */
	g_assert_true(clawt_agent_config_add_mount(other, mount));
	FOLLOWS(FALSE);
	g_assert_true(clawt_agent_config_remove_mount(other, "/work"));
	FOLLOWS(TRUE);

	/* one the whole fleet is given */
	g_assert_true(clawt_config_add_default_mount(config, mount));
	FOLLOWS(FALSE);
	g_assert_true(clawt_config_remove_default_mount(config, "/work"));
	FOLLOWS(TRUE);

	/* its workspace, by a scalar; undone by a rollback */
	clawt_agent_config_begin_change(other);
	g_assert_true(clawt_agent_config_set_string(other, "workspace", agents));
	FOLLOWS(FALSE);
	clawt_agent_config_rollback_change(other);
	FOLLOWS(TRUE);

	/* a list, once the computer is one that reads it */
	g_assert_true(clawt_agent_config_set_string(other, "computer.type",
	                                            "host"));
	{
		const gchar *allow[] = { agents, NULL };

		g_assert_true(clawt_agent_config_set_string_list(
			other, "computer.host.allow_paths", allow));
	}
	FOLLOWS(TRUE);
	g_assert_true(clawt_agent_config_set_string(
		other, "computer.host.confine", "bwrap"));
	FOLLOWS(FALSE);

	/* the agent itself gone, and one like it back */
	g_assert_true(clawt_config_remove_agent(config, "other"));
	FOLLOWS(TRUE);
	other = clawt_config_add_agent(config, "third", &error);
	g_assert_no_error(error);
	g_assert_true(clawt_agent_config_set_string(other, "workspace", agents));
	FOLLOWS(TRUE);
	g_assert_true(clawt_agent_config_set_string(other, "runtime.confine",
	                                            "bwrap"));
	FOLLOWS(FALSE);

	/*
	 * And what is not the configuration's: only names are remembered, so
	 * a directory that becomes a link to this workspace counts at once.
	 */
	g_assert_true(clawt_agent_config_set_string(other, "workspace", outside));
	if (g_file_test(outside, G_FILE_TEST_EXISTS))
		clawt_test_remove_tree(outside);
	FOLLOWS(TRUE);
	g_assert_cmpint(symlink(agents, outside), ==, 0);
	FOLLOWS(FALSE);
#undef FOLLOWS
}

/* Who has a wall: every way an agent can write there and be held in. */
static void
test_who_is_confined(Fixture *f, gconstpointer data)
{
	static const struct {
		const gchar *yaml;
		gboolean     follows;
	} cases[] = {
		{ "", TRUE },
		{ "    runtime:\n      confine: bwrap\n", FALSE },
		{ "    computer:\n      type: host\n", TRUE },
		{ "    computer:\n      type: host\n      host:\n"
		  "        confine: bwrap\n", FALSE },
		{ "    computer:\n      type: host\n      confine_tools: true\n",
		  FALSE },
		{ "    computer:\n      type: container\n", FALSE },
		{ "    computer:\n      type: distrobox\n", FALSE },
		{ "    computer:\n      type: vm\n", FALSE },
	};
	guint i;

	(void)data;

	for (i = 0; i < G_N_ELEMENTS(cases); i++) {
		g_autoptr(ClawtConfig) config = load(f, cases[i].yaml);

		if (clawt_agent_config_follows_links(
			clawt_config_get_agent(config, "scribe")) != cases[i].follows)
			g_error("wrong for:\n%s", cases[i].yaml);
	}
}

/* A link and a FIFO as the names every reader below is given in turn. */
static void
plant(Fixture *f, guint which, const gchar *name)
{
	if (which == 0)
		plant_link(f, f->secret, name);
	else
		plant_fifo(f, name);
}

/* A path somebody named is read by the root's rules however it is spelled. */
static void
test_read_named(Fixture *f, gconstpointer data)
{
	g_autofree gchar *alias = g_build_filename(f->dir, "alias", NULL);
	g_autofree gchar *spelled = g_build_filename(alias, "scribe", "pic",
	                                             NULL);
	g_autofree gchar *agents = g_path_get_dirname(f->root);
	g_autofree gchar *text = NULL;
	g_autoptr(GError) error = NULL;
	guint i;

	(void)data;

	g_assert_cmpint(symlink(agents, alias), ==, 0);

	/* outside: the operator's own file, and his own link to it */
	g_assert_true(clawt_beneath_read_named(f->root, f->secret, FALSE, 4096,
	                                       &text, NULL, &error));
	g_assert_no_error(error);
	g_assert_cmpstr(text, ==, SECRET "\n");

	for (i = 0; i < 2; i++) {
		g_autofree gchar *mine = at(f, "pic");
		gchar *got = NULL;

		plant(f, i, "pic");
		g_assert_false(clawt_beneath_read_named(f->root, mine, FALSE, 4096,
		                                        &got, NULL, &error));
		g_assert_error(error, CLAWT_ERROR, CLAWT_ERROR_CONFINEMENT);
		g_clear_error(&error);
		g_assert_false(clawt_beneath_read_named(f->root, spelled, FALSE,
		                                        4096, &got, NULL, &error));
		g_assert_error(error, CLAWT_ERROR, CLAWT_ERROR_CONFINEMENT);
		g_clear_error(&error);
		g_assert_null(got);
	}

	/* his own link to a name in there, and to a directory in there */
	{
		g_autofree gchar *face = g_build_filename(f->dir, "face", NULL);
		g_autofree gchar *faces = g_build_filename(f->dir, "faces", NULL);
		g_autofree gchar *in = g_build_filename(faces, "one", NULL);
		g_autofree gchar *mine = at(f, "pic");
		g_autofree gchar *pics = at(f, "pics");
		const gchar *const names[] = { face, in };
		gchar *got = NULL;

		plant_link(f, f->secret, "pic");
		g_assert_cmpint(symlink("agents/../agents/scribe/pic", face), ==, 0);
		g_assert_cmpint(g_mkdir(pics, 0700), ==, 0);
		plant_link(f, f->secret, "pics/one");
		g_assert_cmpint(symlink(pics, faces), ==, 0);

		for (i = 0; i < G_N_ELEMENTS(names); i++) {
			g_assert_false(clawt_beneath_read_named(f->root, names[i], FALSE,
			                                        4096, &got, NULL,
			                                        &error));
			g_assert_error(error, CLAWT_ERROR, CLAWT_ERROR_CONFINEMENT);
			g_clear_error(&error);
			g_assert_null(got);
		}

		/* an ordinary picture there is read through the same links */
		g_unlink(mine);
		g_assert_true(g_file_set_contents(mine, "a face", -1, NULL));
		g_assert_true(clawt_beneath_read_named(f->root, face, FALSE, 4096,
		                                       &got, NULL, &error));
		g_assert_no_error(error);
		g_assert_cmpstr(got, ==, "a face");
		g_free(got);
	}
}

/* An agent's picture, whatever its name was put on. */
static void
test_avatar(Fixture *f, gconstpointer data)
{
	guint i;

	(void)data;

	for (i = 0; i < 2; i++) {
		g_autofree gchar *path = at(f, "avatar.png");
		g_autoptr(GError) error = NULL;
		g_autofree gchar *bytes = NULL;
		gsize length = 0;

		plant(f, i, "avatar.png");
		g_assert_false(clawt_avatar_load(path, f->root, FALSE, 0, &bytes,
		                                 &length, &error));
		g_assert_error(error, CLAWT_ERROR, CLAWT_ERROR_CONFINEMENT);
	}
}

/* A picture sent to a media service leaves the machine. */
static void
test_media_image(Fixture *f, gconstpointer data)
{
	const gchar *const services[] = { "pixellab", "meshy" };
	guint i;

	(void)data;

	for (i = 0; i < 2 * G_N_ELEMENTS(services); i++) {
		g_autoptr(AiMediaRequest) request = ai_media_request_new(NULL, NULL);
		g_autofree gchar *path = at(f, "in.png");
		g_autoptr(GError) error = NULL;

		plant(f, i / 2, "in.png");
		g_assert_false(clawt_media_request_add_image(services[i % 2],
		                                             request, "image",
		                                             f->root, path, FALSE,
		                                             &error));
		g_assert_error(error, CLAWT_ERROR, CLAWT_ERROR_CONFINEMENT);
	}
}

/* What a persona file leads to is not kept as a version of it. */
static void
test_history(Fixture *f, gconstpointer data)
{
	g_autofree gchar *db = g_build_filename(f->dir, "revisions.db", NULL);
	g_autofree gchar *path = at(f, "SOUL.org");
	g_autoptr(ClawtRevisions) store = NULL;
	g_autoptr(GError) error = NULL;
	guint i;

	(void)data;

	store = clawt_revisions_new(db, &error);
	g_assert_no_error(error);

	for (i = 0; i < 3; i++) {
		g_autoptr(JsonNode) all = NULL;

		if (i < 2) {
			plant(f, i, "SOUL.org");
		} else {
			g_unlink(path);
			g_assert_true(g_file_set_contents(path, "mine\n", -1, NULL));
		}
		clawt_revisions_record_below_later(store, "persona",
		                                   "scribe/SOUL.org", f->root, path,
		                                   FALSE, "scribe", NULL);
		clawt_revisions_flush(store);
		all = clawt_revisions_list(store, "persona", "scribe/SOUL.org", 0);
		g_assert_cmpuint(json_array_get_length(json_node_get_array(all)), ==,
		                 i < 2 ? 0 : 1);
	}
}

/* Held results and saved apps, in directories the agent can swap. */
static void
test_held_by_mcp(Fixture *f, gconstpointer data)
{
	g_autofree gchar *results = at(f, "mcp-results");
	g_autofree gchar *apps = at(f, "mcp-apps");
	g_autofree gchar *held = g_build_filename(f->outside,
	                                          "r00000000deadbeef.json", NULL);
	g_autofree gchar *app = g_build_filename(f->outside,
	                                         "a0123456789abcdef.json", NULL);
	g_autoptr(JsonObject) record = json_object_new();
	g_autoptr(JsonObject) loaded = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *answer = NULL;
	gboolean is_error = FALSE;

	(void)data;

	plant_link(f, f->outside, "mcp-results");
	plant_link(f, f->outside, "mcp-apps");
	json_object_set_string_member(record, "html", "x");

	g_assert_false(clawt_mcp_result_spill(results, "r00000000deadbeef", "{}",
	                                      2, "gh", "list", 4096, &error));
	g_assert_error(error, CLAWT_ERROR, CLAWT_ERROR_CONFINEMENT);
	g_clear_error(&error);
	g_assert_false(clawt_mcp_app_save(apps, "a0123456789abcdef", record,
	                                  &error));
	g_assert_error(error, CLAWT_ERROR, CLAWT_ERROR_CONFINEMENT);
	g_clear_error(&error);
	g_assert_false(g_file_test(held, G_FILE_TEST_EXISTS));
	g_assert_false(g_file_test(app, G_FILE_TEST_EXISTS));

	/* nor read from there, nor cleared away there */
	g_assert_true(g_file_set_contents(held, "{\"key\":\"" SECRET "\"}", -1,
	                                  NULL));
	g_assert_true(g_file_set_contents(app, "{\"html\":\"x\"}", -1, NULL));
	answer = clawt_mcp_result_query(results, "r00000000deadbeef", ".", NULL,
	                                0, 0, &is_error);
	g_assert_true(is_error);
	g_assert_null(strstr(answer, SECRET));
	loaded = clawt_mcp_app_load(apps, "a0123456789abcdef", NULL);
	g_assert_null(loaded);
	g_assert_cmpuint(clawt_mcp_result_sweep(results, G_MAXINT32, 0, 0), ==, 0);
	g_assert_cmpuint(clawt_mcp_app_sweep(apps, G_MAXINT32, 0, 0), ==, 0);
	g_assert_true(g_file_test(held, G_FILE_TEST_EXISTS));
	g_assert_true(g_file_test(app, G_FILE_TEST_EXISTS));
}

/* A checkout's `.git`, and the directory the turn record goes in. */
static void
test_checkout(Fixture *f, gconstpointer data)
{
	g_autofree gchar *turn = g_build_filename(f->outside, "clawtilla",
	                                          "provenance", NULL);
	g_autofree gchar *base = g_path_get_dirname(turn);
	g_autofree gchar *git = at(f, ".git");
	g_autofree gchar *none = NULL;
	guint i;

	(void)data;

	g_assert_cmpint(g_mkdir(base, 0700), ==, 0);

	for (i = 0; i < 2; i++) {
		g_autoptr(GError) error = NULL;

		if (i == 0) {
			plant_link(f, f->outside, ".git");
		} else {
			g_unlink(git);
			g_assert_cmpint(g_mkdir(git, 0700), ==, 0);
			plant_link(f, base, ".git/clawtilla");
		}

		g_assert_false(clawt_provenance_write_turn(f->root, "task-1", "scribe",
		                                           "t1", "r1", &error));
		g_assert_error(error, CLAWT_ERROR, CLAWT_ERROR_CONFINEMENT);
		g_assert_false(g_file_test(turn, G_FILE_TEST_EXISTS));
	}

	/* a file that names a directory which is not this checkout's */
	{
		g_autofree gchar *text = g_strdup_printf("gitdir: %s\n", f->outside);
		g_autoptr(GError) error = NULL;

		clawt_test_remove_tree(git);
		g_assert_true(g_file_set_contents(git, text, -1, NULL));
		g_assert_false(clawt_provenance_write_turn(f->root, "task-1", "scribe",
		                                           "t1", "r1", &error));
		g_assert_error(error, CLAWT_ERROR, CLAWT_ERROR_CONFINEMENT);
		g_assert_false(g_file_test(turn, G_FILE_TEST_EXISTS));
	}

	/* one that is a FIFO is no checkout, and is not waited for */
	clawt_test_remove_tree(git);
	plant_fifo(f, ".git");
	none = clawt_provenance_git_dir(f->root);
	g_assert_null(none);
}

gint
main(gint argc, gchar **argv)
{
	clawt_test_obey_file_modes(argv);
	g_test_init(&argc, &argv, NULL);

#define ADD(path, func) \
	g_test_add(path, Fixture, NULL, setup, func, teardown)

	ADD("/beneath/read", test_read);
	ADD("/beneath/read-refuses-what-leads-elsewhere",
	    test_read_refuses_what_leads_elsewhere);
	ADD("/beneath/write-replaces-a-name", test_write_replaces_a_name);
	ADD("/beneath/write-if-unchanged", test_write_if_unchanged);
	ADD("/beneath/render/copies-nothing", test_render_copies_nothing);
	ADD("/beneath/render/does-not-wait", test_render_does_not_wait);
	ADD("/beneath/render/mcp-config-is-made-again",
	    test_mcp_config_is_made_again);
	ADD("/beneath/render/an-operators-links", test_an_operators_links);
	ADD("/beneath/render/a-slash-at-the-end", test_a_slash_at_the_end);
	ADD("/beneath/render/a-removal-through-a-link",
	    test_a_removal_through_a_link);
	ADD("/beneath/a-shared-persona-file", test_a_shared_persona_file);
	ADD("/beneath/who-is-confined", test_who_is_confined);
	ADD("/beneath/a-workspace-shared-with-a-walled-one",
	    test_a_workspace_shared_with_a_walled_one);
	ADD("/beneath/an-edit-is-seen-at-once", test_an_edit_is_seen_at_once);
	ADD("/beneath/read-named", test_read_named);
	ADD("/beneath/avatar", test_avatar);
	ADD("/beneath/media-image", test_media_image);
	ADD("/beneath/history", test_history);
	ADD("/beneath/held-by-mcp", test_held_by_mcp);
	ADD("/beneath/checkout", test_checkout);

	return g_test_run();
}
