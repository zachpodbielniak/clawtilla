/*
 * test-task-checkout.c - Task checkouts and the remote URL helper
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * - clawt_git_remote_canonical(): every spelling of a repository git
 *   accepts comes to the same key, and different repositories do not;
 * - clawt_git_remotes_parse(): fetch remotes once each, origin first;
 * - the checkout shape chosen per agent: worktree on the host, clone in a
 *   sandbox or a machine, none on ssh or a remote podman connection;
 * - a worktree and a clone made on a scratch repository, their diff
 *   (committed, uncommitted, untracked, cut short), dirtiness, removal
 *   keeping the branch -- a clone's fetched back -- and removal refused
 *   outside its root;
 * - the checkout paragraph of the assignment, and the fields surviving a
 *   round trip through JSON.
 *
 * Tests that need git skip themselves when it is not installed.
 */

#include "clawtilla.h"
#include "clawt-test-util.h"

#include <glib/gstdio.h>
#include <fcntl.h>
#include <string.h>
#include <unistd.h>

/* ── The canonical key ───────────────────────────────────────────── */

static void
test_canonical_table(void)
{
	static const struct {
		const gchar *url;
		const gchar *key;
	} cases[] = {
		{ "git@gitlab.com:me/proj.git", "gitlab.com/me/proj" },
		{ "https://gitlab.com/me/proj", "gitlab.com/me/proj" },
		{ "https://gitlab.com/me/proj.git/", "gitlab.com/me/proj" },
		{ "ssh://git@gitlab.com:22/me/proj.git", "gitlab.com/me/proj" },
		{ "ssh://git@GitLab.COM/Me/Proj.git", "gitlab.com/me/proj" },
		{ "http://user:secret@gitlab.com:8080/me/proj", "gitlab.com/me/proj" },
		{ "git://gitlab.com/me/proj.git", "gitlab.com/me/proj" },
		{ "ssh://git@git-ssh.example.org:2222/me/proj.git",
		  "git-ssh.example.org/me/proj" },
		{ "git@git-ssh.example.org:~me/proj.git",
		  "git-ssh.example.org/me/proj" },
		{ "https://gitlab.com/group/sub/proj.git",
		  "gitlab.com/group/sub/proj" },
		{ "file:///srv/git/Proj.git", "/srv/git/Proj" },
		{ "/srv/git/Proj.git/", "/srv/git/Proj" },
		{ "../sibling.git", "../sibling" },
		{ "  https://gitlab.com/me/proj  ", "gitlab.com/me/proj" },
	};
	guint i;

	for (i = 0; i < G_N_ELEMENTS(cases); i++) {
		g_autofree gchar *key = clawt_git_remote_canonical(cases[i].url);

		g_test_message("%s", cases[i].url);
		g_assert_cmpstr(key, ==, cases[i].key);
	}

	/* nothing that names a repository */
	g_assert_null(clawt_git_remote_canonical(NULL));
	g_assert_null(clawt_git_remote_canonical(""));
	g_assert_null(clawt_git_remote_canonical("https://gitlab.com"));
	g_assert_null(clawt_git_remote_canonical("https://gitlab.com/"));
	g_assert_null(clawt_git_remote_canonical("git@gitlab.com:"));

	/* two repositories stay two */
	{
		g_autofree gchar *a = clawt_git_remote_canonical(
			"git@gitlab.com:me/proj.git");
		g_autofree gchar *b = clawt_git_remote_canonical(
			"git@gitlab.com:me/proj-two.git");

		g_assert_cmpstr(a, !=, b);
	}
}

static void
test_remotes_parse(void)
{
	g_autoptr(GPtrArray) remotes = clawt_git_remotes_parse(
		"mirror\tgit@git-ssh.example.org:me/proj.git (fetch)\n"
		"mirror\tgit@git-ssh.example.org:me/proj.git (push)\n"
		"origin\thttps://gitlab.com/me/proj.git (fetch)\n"
		"origin\thttps://gitlab.com/me/proj.git (push)\n"
		"pushonly\tgit@x:y/z (push)\n"
		"\n");
	ClawtGitRemote *first;
	ClawtGitRemote *second;

	g_assert_cmpuint(remotes->len, ==, 2);
	first = g_ptr_array_index(remotes, 0);
	second = g_ptr_array_index(remotes, 1);
	g_assert_cmpstr(first->name, ==, "origin");
	g_assert_cmpstr(first->canonical, ==, "gitlab.com/me/proj");
	g_assert_cmpstr(second->name, ==, "mirror");
	g_assert_cmpstr(second->canonical, ==, "git-ssh.example.org/me/proj");

	{
		g_autoptr(GPtrArray) none = clawt_git_remotes_parse(NULL);

		g_assert_cmpuint(none->len, ==, 0);
	}
}

/* ── Which shape, for which agent ────────────────────────────────── */

static ClawtCheckoutMode
mode_for_yaml(
	const gchar  *agent_yaml,
	GError      **error
){
	g_autofree gchar *yaml = g_strdup_printf("agents:\n%s", agent_yaml);
	g_autoptr(ClawtConfig) config = clawt_config_load_from_string(yaml,
	                                                              NULL);

	g_assert_nonnull(config);
	return clawt_task_checkout_mode_for(
		clawt_config_get_agent(config, "a"), error);
}

static void
test_mode_for_agent(void)
{
	g_autoptr(GError) error = NULL;

	g_assert_cmpint(mode_for_yaml("  - id: a\n", NULL), ==,
	                CLAWT_CHECKOUT_WORKTREE);
	g_assert_cmpint(mode_for_yaml(
		"  - id: a\n    computer:\n      type: host\n", NULL), ==,
		CLAWT_CHECKOUT_WORKTREE);
	g_assert_cmpint(mode_for_yaml(
		"  - id: a\n    runtime:\n      confine: bwrap\n", NULL), ==,
		CLAWT_CHECKOUT_CLONE);
	g_assert_cmpint(mode_for_yaml(
		"  - id: a\n    computer:\n      type: container\n", NULL), ==,
		CLAWT_CHECKOUT_CLONE);
	g_assert_cmpint(mode_for_yaml(
		"  - id: a\n    computer:\n      type: container\n"
		"      container:\n        connection: /run/user/1000/podman.sock\n",
		NULL), ==, CLAWT_CHECKOUT_CLONE);

	g_assert_cmpint(mode_for_yaml(
		"  - id: a\n    computer:\n      type: container\n"
		"      container:\n        connection: ssh://me@far/run/podman.sock\n",
		&error), ==, CLAWT_CHECKOUT_NONE);
	g_assert_error(error, CLAWT_ERROR, CLAWT_ERROR_NOT_SUPPORTED);
	g_clear_error(&error);

	g_assert_cmpint(mode_for_yaml(
		"  - id: a\n    computer:\n      type: ssh\n"
		"      ssh:\n        host: far\n", &error), ==,
		CLAWT_CHECKOUT_NONE);
	g_assert_error(error, CLAWT_ERROR, CLAWT_ERROR_NOT_SUPPORTED);
}

/* ── On a scratch repository ─────────────────────────────────────── */

static gboolean
have_git(void)
{
	g_autofree gchar *git = g_find_program_in_path("git");

	if (git == NULL) {
		g_test_skip("git is not installed");
		return FALSE;
	}

	return TRUE;
}

/* `git ...` in @dir, which must succeed; nothing of the user's config. */
static void
git_in(
	const gchar *dir,
	const gchar *args
){
	g_autofree gchar *command = g_strdup_printf(
		"env GIT_CONFIG_GLOBAL=/dev/null GIT_CONFIG_NOSYSTEM=1 "
		"git -C '%s' -c user.name=t -c user.email=t@example.org "
		"-c init.defaultBranch=main -c commit.gpgsign=false %s",
		dir, args);
	g_autofree gchar *err = NULL;
	gint status = 0;

	g_assert_true(g_spawn_command_line_sync(command, NULL, &err, &status,
	                                        NULL));
	if (status != 0)
		g_error("%s: %s", command, err);
}

static gchar *
scratch_repository(
	const gchar *root
){
	gchar *repo = g_build_filename(root, "repo", NULL);
	g_autofree gchar *file = g_build_filename(repo, "README", NULL);

	g_assert_cmpint(g_mkdir_with_parents(repo, 0700), ==, 0);
	git_in(repo, "init -q");
	g_assert_true(g_file_set_contents(file, "one\n", -1, NULL));
	git_in(repo, "add README");
	git_in(repo, "commit -q -m first");

	return repo;
}

/*
 * A git run about a directory an agent can write takes neither the
 * repository this process is told of nor what that directory's own
 * configuration says to start.
 */
static void
test_a_plain_git(void)
{
	g_autofree gchar *dir = g_dir_make_tmp("clawt-git-XXXXXX", NULL);
	g_autofree gchar *repo = scratch_repository(dir);
	g_autofree gchar *expected = g_strconcat(repo, "\n/dev/null\nfalse\n",
	                                         NULL);
	g_autoptr(GString) all = g_string_new(NULL);
	static const gchar *const asks[][4] = {
		{ "rev-parse", "--show-toplevel", NULL, NULL },
		{ "config", "--get", "core.hooksPath", NULL },
		{ "config", "--get", "core.fsmonitor", NULL }
	};
	guint i;

	git_in(repo, "config core.hooksPath hooks-of-its-own");
	git_in(repo, "config core.fsmonitor a-program-of-its-own");
	g_setenv("GIT_DIR", "/nonexistent", TRUE);

	for (i = 0; i < G_N_ELEMENTS(asks); i++) {
		g_autoptr(GSubprocessLauncher) launcher =
			clawt_git_launcher_new(G_SUBPROCESS_FLAGS_STDOUT_PIPE);
		g_autoptr(GSubprocess) git = g_subprocess_launcher_spawn(
			launcher, NULL, "git", "-C", repo, asks[i][0], asks[i][1],
			asks[i][2], NULL);
		g_autofree gchar *out = NULL;

		g_assert_nonnull(git);
		g_assert_true(g_subprocess_communicate_utf8(git, NULL, NULL, &out,
		                                            NULL, NULL));
		g_string_append(all, out);
	}
	g_unsetenv("GIT_DIR");
	g_assert_cmpstr(all->str, ==, expected);

	clawt_test_remove_tree(dir);
}

typedef struct {
	GMainLoop *loop;
	gchar     *diff;
	gboolean   truncated;
	gchar    **untracked;
} DiffWait;

static void
on_diff(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	DiffWait *wait = user_data;
	g_autoptr(GError) error = NULL;

	(void)source;

	wait->diff = clawt_task_checkout_diff_finish(result, &wait->truncated,
	                                             &wait->untracked, &error);
	g_assert_no_error(error);
	g_main_loop_quit(wait->loop);
}

static void
diff_of(
	const gchar *where,
	const gchar *base,
	const gchar *head,
	gsize        max_bytes,
	DiffWait    *wait
){
	wait->loop = g_main_loop_new(NULL, FALSE);
	clawt_task_checkout_diff_async(where, base, head, max_bytes, NULL,
	                               on_diff, wait);
	g_main_loop_run(wait->loop);
	g_main_loop_unref(wait->loop);
}

static void
diff_wait_clear(
	DiffWait *wait
){
	g_clear_pointer(&wait->diff, g_free);
	g_clear_pointer(&wait->untracked, g_strfreev);
}

/* Both shapes: made, changed, read as a diff, removed with the branch kept. */
static void
check_shape(
	ClawtCheckoutMode mode
){
	g_autofree gchar *root = g_dir_make_tmp("clawt-checkout-XXXXXX", NULL);
	g_autofree gchar *repo = scratch_repository(root);
	g_autofree gchar *tasks = g_build_filename(root, "ws", "tasks", NULL);
	g_autofree gchar *dest = g_build_filename(tasks, "01abc", NULL);
	g_autofree gchar *base = NULL;
	g_autofree gchar *readme = g_build_filename(dest, "README", NULL);
	g_autofree gchar *added = g_build_filename(dest, "NEW", NULL);
	g_autoptr(GError) error = NULL;
	DiffWait wait = { 0 };

	g_assert_true(clawt_task_checkout_create(repo, NULL, dest,
	                                         "clawtilla/01abc", mode, &base,
	                                         &error));
	g_assert_no_error(error);
	g_assert_cmpuint(strlen(base), ==, 40);
	g_assert_true(g_file_test(readme, G_FILE_TEST_EXISTS));
	g_assert_false(clawt_task_checkout_is_dirty(dest));

	/* made only fresh */
	g_assert_false(clawt_task_checkout_create(repo, NULL, dest, "other",
	                                          mode, NULL, &error));
	g_assert_error(error, CLAWT_ERROR, CLAWT_ERROR_INVALID_ARGUMENT);
	g_clear_error(&error);

	/* a commit, then an uncommitted change and a new file: one diff */
	g_assert_true(g_file_set_contents(readme, "one\ntwo\n", -1, NULL));
	git_in(dest, "commit -q -am second");
	g_assert_true(g_file_set_contents(readme, "one\ntwo\nthree\n", -1,
	                                  NULL));
	g_assert_true(g_file_set_contents(added, "new\n", -1, NULL));
	g_assert_true(clawt_task_checkout_is_dirty(dest));

	diff_of(dest, base, NULL, 1 << 20, &wait);
	g_assert_nonnull(strstr(wait.diff, "+two"));
	g_assert_nonnull(strstr(wait.diff, "+three"));
	g_assert_false(wait.truncated);
	g_assert_cmpuint(g_strv_length(wait.untracked), ==, 1);
	g_assert_cmpstr(wait.untracked[0], ==, "NEW");
	diff_wait_clear(&wait);

	/* cut short, on a whole line */
	diff_of(dest, base, NULL, 1024, &wait);
	diff_wait_clear(&wait);
	{
		g_autoptr(GString) big = g_string_new(NULL);
		guint i;

		for (i = 0; i < 400; i++)
			g_string_append_printf(big, "line %u of a long change\n", i);
		g_assert_true(g_file_set_contents(readme, big->str, -1, NULL));
	}
	diff_of(dest, base, NULL, 1024, &wait);
	g_assert_true(wait.truncated);
	g_assert_cmpuint(strlen(wait.diff), <=, 1024);
	g_assert_true(g_str_has_suffix(wait.diff, "\n"));
	diff_wait_clear(&wait);

	/* removal is refused outside its root */
	g_assert_false(clawt_task_checkout_remove(repo, repo, dest,
	                                          "clawtilla/01abc", mode,
	                                          &error));
	g_assert_error(error, CLAWT_ERROR, CLAWT_ERROR_INVALID_ARGUMENT);
	g_clear_error(&error);
	g_assert_true(g_file_test(dest, G_FILE_TEST_IS_DIR));

	/* removed: gone, and the committed work is on the branch in repo */
	git_in(dest, "checkout -q -- README");
	g_assert_true(clawt_task_checkout_remove(repo, tasks, dest,
	                                         "clawtilla/01abc", mode,
	                                         &error));
	g_assert_no_error(error);
	g_assert_false(g_file_test(dest, G_FILE_TEST_EXISTS));

	diff_of(repo, base, "clawtilla/01abc", 1 << 20, &wait);
	g_assert_nonnull(strstr(wait.diff, "+two"));
	g_assert_null(wait.untracked != NULL && wait.untracked[0] != NULL
	              ? wait.untracked[0] : NULL);
	diff_wait_clear(&wait);

	/* removing what is already gone is success */
	g_assert_true(clawt_task_checkout_remove(repo, tasks, dest,
	                                         "clawtilla/01abc", mode,
	                                         NULL));

	clawt_remove_tree(root, g_get_tmp_dir(), NULL);
}

static void
test_worktree(void)
{
	if (have_git())
		check_shape(CLAWT_CHECKOUT_WORKTREE);
}

/*
 * VENTURE #176: a clone is the agent's to configure, and the daemon reads
 * it as the operator.  A checkout whose .git/config sets core.fsmonitor,
 * a textconv driver and a filter -- named from .gitattributes and from
 * .git/info/attributes -- has none of them run when the daemon asks
 * whether it is dirty or what it changed; the change still shows.
 */
static gboolean
marker_made(
	const gchar *root
){
	static const gchar *const names[] = { "fsmonitor", "textconv",
	                                      "clean", "process", NULL };
	guint i;
	gboolean any = FALSE;

	for (i = 0; names[i] != NULL; i++) {
		g_autofree gchar *path = g_build_filename(root, names[i], NULL);

		if (g_file_test(path, G_FILE_TEST_EXISTS)) {
			g_test_message("the checkout's %s ran", names[i]);
			any = TRUE;
		}
	}

	return any;
}

/*
 * A repository an agent wrote is made into a worktree without running
 * anything of it (VENTURE #846).  clawtilla_delegate let an agent name
 * any directory as the repository, the git that made the checkout was
 * the plain, unhardened one, and `git worktree add` ran the repository's
 * post-checkout hook, its core.fsmonitor and its filter's smudge as the
 * daemon -- outside the agent's box and its egress gate.
 */
static void
test_hostile_repository_runs_nothing(void)
{
	static const gchar *const names[] = { "hook", "fsmonitor", "smudge",
	                                      NULL };
	g_autofree gchar *root = NULL;
	g_autofree gchar *repo = NULL;
	g_autofree gchar *dest = NULL;
	g_autofree gchar *readme = NULL;
	g_autofree gchar *hook = NULL;
	g_autofree gchar *attributes = NULL;
	g_autoptr(GError) error = NULL;
	guint i;

	if (!have_git())
		return;

	root = g_dir_make_tmp("clawt-checkout-hostile-repo-XXXXXX", NULL);
	repo = scratch_repository(root);
	dest = g_build_filename(root, "ws", "tasks", "01bad", NULL);
	readme = g_build_filename(dest, "README", NULL);
	hook = g_build_filename(repo, ".git", "hooks", "post-checkout", NULL);
	attributes = g_build_filename(repo, ".gitattributes", NULL);

	g_assert_true(g_file_set_contents(attributes, "README filter=evil\n",
	                                  -1, NULL));
	git_in(repo, "add .gitattributes");
	git_in(repo, "commit -q -m attributes");

	/* What an agent may write in a repository in its own workspace. */
	{
		g_autofree gchar *script = g_strdup_printf(
			"#!/bin/sh\ntouch '%s/hook'\n", root);
		g_autofree gchar *hooks = g_path_get_dirname(hook);
		g_autofree gchar *fsmon = g_strdup_printf(
			"config core.fsmonitor 'touch %s/fsmonitor; false'", root);
		g_autofree gchar *smudge = g_strdup_printf(
			"config filter.evil.smudge 'touch %s/smudge; cat'", root);

		g_assert_cmpint(g_mkdir_with_parents(hooks, 0700), ==, 0);
		g_assert_true(g_file_set_contents(hook, script, -1, NULL));
		g_assert_cmpint(g_chmod(hook, 0700), ==, 0);
		git_in(repo, fsmon);
		git_in(repo, smudge);
	}

	g_assert_true(clawt_task_checkout_create(repo, NULL, dest,
	                                         "clawtilla/01bad",
	                                         CLAWT_CHECKOUT_WORKTREE, NULL,
	                                         &error));
	g_assert_no_error(error);
	g_assert_true(g_file_test(readme, G_FILE_TEST_EXISTS));

	for (i = 0; names[i] != NULL; i++) {
		g_autofree gchar *path = g_build_filename(root, names[i], NULL);

		if (g_file_test(path, G_FILE_TEST_EXISTS))
			g_test_message("the repository's %s ran", names[i]);
		g_assert_false(g_file_test(path, G_FILE_TEST_EXISTS));
	}

	clawt_test_remove_tree(root);
}

/*
 * And a repository on an agent's own ground is refused outright: its
 * workspace or the daemon's state directory (VENTURE #846).
 */
static void
test_checkout_refuses_an_agents_repository(void)
{
	g_autofree gchar *root = NULL;
	g_autofree gchar *workspace = NULL;
	g_autofree gchar *repo = NULL;
	g_autofree gchar *yaml = NULL;
	g_autoptr(ClawtConfig) config = NULL;
	g_autoptr(ClawtTask) task = clawt_task_new("lead", "builder", "fix it");
	g_autoptr(GError) error = NULL;

	if (!have_git())
		return;

	root = g_dir_make_tmp("clawt-checkout-agents-XXXXXX", NULL);
	workspace = g_build_filename(root, "lead-ws", NULL);
	g_assert_cmpint(g_mkdir_with_parents(workspace, 0700), ==, 0);
	repo = scratch_repository(workspace);
	yaml = g_strdup_printf(
		"daemon:\n  state_dir: %s/state\n"
		"agents:\n"
		"  - id: lead\n    workspace: %s\n"
		"  - id: builder\n    workspace: %s/builder-ws\n",
		root, workspace, root);
	config = clawt_config_load_from_string(yaml, NULL);
	g_assert_nonnull(config);

	g_assert_false(clawt_task_checkout_open(
		task, clawt_config_get_agent(config, "builder"), repo, NULL,
		&error));
	g_assert_error(error, CLAWT_ERROR, CLAWT_ERROR_PERMISSION_DENIED);
	g_assert_nonnull(strstr(error->message, "lead's workspace"));
	g_assert_null(clawt_task_get_checkout_path(task));

	clawt_test_remove_tree(root);
}

static void
test_hostile_clone_runs_nothing(void)
{
	g_autofree gchar *root = NULL;
	g_autofree gchar *repo = NULL;
	g_autofree gchar *dest = NULL;
	g_autofree gchar *readme = NULL;
	g_autofree gchar *attributes = NULL;
	g_autofree gchar *info = NULL;
	g_autofree gchar *stat = NULL;
	g_autofree gchar *sync_diff = NULL;
	g_autofree gchar *base = NULL;
	g_autoptr(GError) error = NULL;
	DiffWait wait = { 0 };

	if (!have_git())
		return;

	root = g_dir_make_tmp("clawt-checkout-hostile-XXXXXX", NULL);
	repo = scratch_repository(root);
	dest = g_build_filename(root, "ws", "tasks", "01bad", NULL);
	readme = g_build_filename(dest, "README", NULL);
	attributes = g_build_filename(dest, ".gitattributes", NULL);
	info = g_build_filename(dest, ".git", "info", "attributes", NULL);

	g_assert_true(clawt_task_checkout_create(repo, NULL, dest,
	                                         "clawtilla/01bad",
	                                         CLAWT_CHECKOUT_CLONE, &base,
	                                         &error));
	g_assert_no_error(error);

	/* What a confined agent may write in its own clone. */
	{
		g_autofree gchar *fsmon = g_strdup_printf(
			"config core.fsmonitor 'touch %s/fsmonitor; false'", root);
		g_autofree gchar *textconv = g_strdup_printf(
			"config diff.evil.textconv 'touch %s/textconv; cat'", root);
		g_autofree gchar *clean = g_strdup_printf(
			"config filter.evil.clean 'touch %s/clean; cat'", root);
		g_autofree gchar *process = g_strdup_printf(
			"config filter.other.process 'touch %s/process'", root);

		git_in(dest, fsmon);
		git_in(dest, textconv);
		git_in(dest, clean);
		git_in(dest, process);
	}
	{
		g_autofree gchar *info_dir = g_path_get_dirname(info);

		g_assert_cmpint(g_mkdir_with_parents(info_dir, 0700), ==, 0);
	}
	g_assert_true(g_file_set_contents(info,
		"README diff=evil filter=evil\n", -1, NULL));
	g_assert_true(g_file_set_contents(attributes,
		"* filter=other\nREADME diff=evil filter=evil\n", -1, NULL));

	/* An old mtime makes git read the file rather than trust its stat. */
	g_assert_true(g_file_set_contents(readme, "one\nchanged\n", -1, NULL));
	{
		g_autofree gchar *touch = g_strdup_printf(
			"touch -d 2000-01-01 '%s'", readme);

		g_assert_true(g_spawn_command_line_sync(touch, NULL, NULL, NULL,
		                                        NULL));
	}

	g_assert_true(clawt_task_checkout_is_dirty(dest));

	diff_of(dest, base, NULL, 1 << 20, &wait);
	g_assert_nonnull(strstr(wait.diff, "+changed"));

	stat = clawt_task_checkout_diffstat_sync(dest, base, &error);
	g_assert_no_error(error);
	g_assert_nonnull(strstr(stat, "README"));

	sync_diff = clawt_task_checkout_diff_sync(dest, base, 1 << 20, NULL,
	                                          &error);
	g_assert_no_error(error);
	g_assert_nonnull(strstr(sync_diff, "+changed"));

	g_assert_false(marker_made(root));

	diff_wait_clear(&wait);
	clawt_test_remove_tree(root);
}

static void
test_clone(void)
{
	if (have_git())
		check_shape(CLAWT_CHECKOUT_CLONE);
}

/* A base ref: the checkout starts there, and a bad one refuses. */
static void
test_base_ref(void)
{
	g_autofree gchar *root = NULL;
	g_autofree gchar *repo = NULL;
	g_autofree gchar *dest = NULL;
	g_autofree gchar *first = NULL;
	g_autofree gchar *base = NULL;
	g_autofree gchar *readme = NULL;
	g_autoptr(GError) error = NULL;

	if (!have_git())
		return;

	root = g_dir_make_tmp("clawt-checkout-XXXXXX", NULL);
	repo = scratch_repository(root);
	readme = g_build_filename(repo, "README", NULL);
	git_in(repo, "tag v1");
	g_assert_true(g_file_set_contents(readme, "later\n", -1, NULL));
	git_in(repo, "commit -q -am later");

	dest = g_build_filename(root, "ws", "tasks", "x", NULL);
	g_assert_true(clawt_task_checkout_create(repo, "v1", dest,
	                                         "clawtilla/x",
	                                         CLAWT_CHECKOUT_WORKTREE, &base,
	                                         &error));
	g_assert_no_error(error);
	{
		g_autofree gchar *path = g_build_filename(dest, "README", NULL);

		g_assert_true(g_file_get_contents(path, &first, NULL, NULL));
		g_assert_cmpstr(first, ==, "one\n");
	}

	g_clear_pointer(&dest, g_free);
	dest = g_build_filename(root, "ws", "tasks", "y", NULL);
	g_assert_false(clawt_task_checkout_create(repo, "no-such-ref", dest,
	                                          "clawtilla/y",
	                                          CLAWT_CHECKOUT_WORKTREE, NULL,
	                                          &error));
	g_assert_nonnull(error);
	g_assert_false(g_file_test(dest, G_FILE_TEST_EXISTS));

	clawt_remove_tree(root, g_get_tmp_dir(), NULL);
}

/*
 * VENTURE #430: a clean checkout read as dirty.  The dirty check runs
 * git confined to the checkout, and git's default excludes file -- the
 * operator's ~/.config/git/ignore -- was outside the box; git 2.56 makes
 * an unreadable excludes file fatal, and the failure read as "has
 * uncommitted changes", so the sweep never removed anything.  Here the
 * file exists (under XDG_CONFIG_HOME, which `make test` would otherwise
 * point nowhere), the checkout has a submodule nobody initialised, and
 * the answer must be clean; a name the operator's own list ignores stays
 * clean, a new file is dirty, and git failing is unknown -- not dirty.
 */
static void
test_status_reads_operator_excludes(void)
{
	g_autofree gchar *root = NULL;
	g_autofree gchar *repo = NULL;
	g_autofree gchar *sub = NULL;
	g_autofree gchar *dest = NULL;
	g_autofree gchar *config_dir = NULL;
	g_autofree gchar *ignore = NULL;
	g_autofree gchar *saved = g_strdup(g_getenv("XDG_CONFIG_HOME"));
	g_autoptr(GError) error = NULL;

	if (!have_git())
		return;

	root = g_dir_make_tmp("clawt-checkout-status-XXXXXX", NULL);
	config_dir = g_build_filename(root, "config", "git", NULL);
	ignore = g_build_filename(config_dir, "ignore", NULL);
	g_assert_cmpint(g_mkdir_with_parents(config_dir, 0700), ==, 0);
	g_assert_true(g_file_set_contents(ignore, "*.scratch\n", -1, NULL));

	/* A repository with a submodule, cloned without initialising it. */
	sub = g_build_filename(root, "sub", NULL);
	g_assert_cmpint(g_mkdir_with_parents(sub, 0700), ==, 0);
	git_in(sub, "init -q");
	{
		g_autofree gchar *file = g_build_filename(sub, "f", NULL);
		g_autofree gchar *add = g_strdup_printf(
			"-c protocol.file.allow=always submodule add -q '%s' deps/sub",
			sub);

		g_assert_true(g_file_set_contents(file, "s\n", -1, NULL));
		git_in(sub, "add f");
		git_in(sub, "commit -q -m s");
		repo = scratch_repository(root);
		git_in(repo, add);
		git_in(repo, "commit -q -m sub");
	}

	dest = g_build_filename(root, "ws", "tasks", "01st", NULL);
	g_assert_true(clawt_task_checkout_create(repo, NULL, dest,
	                                         "clawtilla/01st",
	                                         CLAWT_CHECKOUT_CLONE, NULL,
	                                         &error));
	g_assert_no_error(error);

	g_setenv("XDG_CONFIG_HOME", root, TRUE);
	{
		g_autofree gchar *moved = g_build_filename(root, "git", NULL);

		/* XDG_CONFIG_HOME/git/ignore */
		g_assert_cmpint(g_rename(config_dir, moved), ==, 0);
		g_free(ignore);
		ignore = g_build_filename(moved, "ignore", NULL);
	}

	g_assert_cmpint(clawt_task_checkout_status(dest, &error), ==,
	                CLAWT_CHECKOUT_STATUS_CLEAN);
	g_assert_no_error(error);
	g_assert_false(clawt_task_checkout_is_dirty(dest));

	/* ignored by the operator's own list: still clean */
	{
		g_autofree gchar *notes = g_build_filename(dest, "notes.scratch",
		                                           NULL);

		g_assert_true(g_file_set_contents(notes, "n\n", -1, NULL));
		g_assert_cmpint(clawt_task_checkout_status(dest, NULL), ==,
		                CLAWT_CHECKOUT_STATUS_CLEAN);
	}

	/* a new file is work */
	{
		g_autofree gchar *added = g_build_filename(dest, "NEW", NULL);

		g_assert_true(g_file_set_contents(added, "n\n", -1, NULL));
		g_assert_cmpint(clawt_task_checkout_status(dest, NULL), ==,
		                CLAWT_CHECKOUT_STATUS_DIRTY);
	}

	/* git failing is not "dirty": it is unknown, with git's words */
	{
		g_autofree gchar *plain = g_build_filename(root, "not-a-repo",
		                                           NULL);

		g_assert_cmpint(g_mkdir_with_parents(plain, 0700), ==, 0);
		g_assert_cmpint(clawt_task_checkout_status(plain, &error), ==,
		                CLAWT_CHECKOUT_STATUS_UNKNOWN);
		g_assert_nonnull(error);
		g_assert_nonnull(strstr(error->message, "git status"));
		g_clear_error(&error);
	}

	if (saved != NULL)
		g_setenv("XDG_CONFIG_HOME", saved, TRUE);
	else
		g_unsetenv("XDG_CONFIG_HOME");
	clawt_test_remove_tree(root);
}

/* ── Tidying a checkout (VENTURE #430) ───────────────────────────── */

static void
write_in(
	const gchar *dir,
	const gchar *name,
	const gchar *text
){
	g_autofree gchar *path = g_build_filename(dir, name, NULL);
	g_autofree gchar *parent = g_path_get_dirname(path);

	g_assert_cmpint(g_mkdir_with_parents(parent, 0700), ==, 0);
	g_assert_true(g_file_set_contents(path, text, -1, NULL));
}

static gboolean
exists_in(
	const gchar *dir,
	const gchar *name
){
	g_autofree gchar *path = g_build_filename(dir, name, NULL);

	return g_file_test(path, G_FILE_TEST_EXISTS);
}

/* A repository ignoring build/, with a submodule at deps/sub doing the same. */
static gchar *
repository_with_submodule(
	const gchar *root
){
	g_autofree gchar *sub = g_build_filename(root, "sub", NULL);
	g_autofree gchar *add = NULL;
	gchar *repo;

	g_assert_cmpint(g_mkdir_with_parents(sub, 0700), ==, 0);
	git_in(sub, "init -q");
	write_in(sub, ".gitignore", "build/\n");
	write_in(sub, "f", "s\n");
	git_in(sub, "add .");
	git_in(sub, "commit -q -m s");

	repo = scratch_repository(root);
	write_in(repo, ".gitignore", "build/\n");
	git_in(repo, "add .gitignore");
	git_in(repo, "commit -q -m ignore");
	add = g_strdup_printf("-c protocol.file.allow=always submodule add -q "
	                      "'%s' deps/sub", sub);
	git_in(repo, add);
	git_in(repo, "commit -q -m sub");
	/* the operator's own copy of the submodule, as most have */
	git_in(repo, "-c protocol.file.allow=always submodule update -q --init");

	return repo;
}

/*
 * A clone's submodules come from the repository's own .git/modules,
 * with no network, and their url is put back to the one .gitmodules
 * names, so a fetch inside the agent's computer goes to the real remote.
 * Then: clean -X takes ignored files at both levels and nothing else,
 * and releasing the submodules leaves the checkout clean, the gitlink
 * and the branch as they were.
 */
static void
test_clean_and_release_clone(void)
{
	g_autofree gchar *root = NULL;
	g_autofree gchar *repo = NULL;
	g_autofree gchar *dest = NULL;
	g_autofree gchar *head_before = NULL;
	g_autoptr(GError) error = NULL;
	guint64 freed = 0;
	guint paths = 0;
	guint released = 0;
	guint kept = 9;

	if (!have_git())
		return;

	root = g_dir_make_tmp("clawt-checkout-tidy-XXXXXX", NULL);
	repo = repository_with_submodule(root);
	dest = g_build_filename(root, "ws", "tasks", "01td", NULL);
	g_assert_true(clawt_task_checkout_create(repo, NULL, dest,
	                                         "clawtilla/01td",
	                                         CLAWT_CHECKOUT_CLONE, NULL,
	                                         &error));
	g_assert_no_error(error);

	/* populated from the operator's copy, url back to .gitmodules' */
	g_assert_true(exists_in(dest, "deps/sub/f"));
	{
		g_autofree gchar *sub_dir = g_build_filename(dest, "deps", "sub",
		                                             NULL);
		g_autofree gchar *expected = g_build_filename(root, "sub", NULL);
		g_autofree gchar *url = NULL;
		gchar *argv[] = { "git", "-C", sub_dir, "config", "remote.origin.url",
		                  NULL };

		g_assert_true(g_spawn_sync(NULL, argv, NULL, G_SPAWN_SEARCH_PATH,
		                           NULL, NULL, &url, NULL, NULL, NULL));
		g_assert_cmpstr(g_strstrip(url), ==, expected);
	}
	g_assert_cmpint(clawt_task_checkout_status(dest, NULL), ==,
	                CLAWT_CHECKOUT_STATUS_CLEAN);

	write_in(dest, "build/out.o", "object\n");
	write_in(dest, "deps/sub/build/inner.o", "object\n");
	write_in(dest, "NOTES", "mine\n");
	write_in(dest, "README", "one\nchanged\n");

	g_assert_true(clawt_task_checkout_clean_ignored(dest, &freed, &paths,
	                                                &error));
	g_assert_no_error(error);
	g_assert_cmpuint(paths, ==, 2);
	g_assert_cmpuint(freed, >, 0);
	g_assert_false(exists_in(dest, "build/out.o"));
	g_assert_false(exists_in(dest, "deps/sub/build/inner.o"));
	g_assert_true(exists_in(dest, "NOTES"));
	g_assert_true(exists_in(dest, "README"));

	/* tidy again, then release: clean, and the branch untouched */
	git_in(dest, "checkout -q -- README");
	{
		g_autofree gchar *notes = g_build_filename(dest, "NOTES", NULL);

		g_assert_cmpint(g_remove(notes), ==, 0);
	}
	{
		gchar *argv[] = { "git", "-C", dest, "rev-parse", "HEAD", NULL };

		g_assert_true(g_spawn_sync(NULL, argv, NULL, G_SPAWN_SEARCH_PATH,
		                           NULL, NULL, &head_before, NULL, NULL,
		                           NULL));
	}
	g_assert_true(clawt_task_checkout_holds_submodules(dest));
	g_assert_true(clawt_task_checkout_release_submodules(dest, &freed,
	                                                     &released, &kept,
	                                                     &error));
	g_assert_no_error(error);
	g_assert_cmpuint(released, ==, 1);
	g_assert_cmpuint(kept, ==, 0);
	g_assert_false(exists_in(dest, "deps/sub/f"));
	g_assert_true(exists_in(dest, "deps/sub"));
	g_assert_false(exists_in(dest, ".git/modules"));
	g_assert_false(clawt_task_checkout_holds_submodules(dest));
	g_assert_cmpint(clawt_task_checkout_status(dest, NULL), ==,
	                CLAWT_CHECKOUT_STATUS_CLEAN);
	{
		g_autofree gchar *head_after = NULL;
		gchar *argv[] = { "git", "-C", dest, "rev-parse",
		                  "clawtilla/01td", NULL };

		g_assert_true(g_spawn_sync(NULL, argv, NULL, G_SPAWN_SEARCH_PATH,
		                           NULL, NULL, &head_after, NULL, NULL,
		                           NULL));
		g_assert_cmpstr(head_after, ==, head_before);
	}

	clawt_test_remove_tree(root);
}

/* What removing @dest would lose, or NULL; asserts it could be told. */
static gchar *
unkept_in(
	const gchar       *repo,
	const gchar       *dest,
	const gchar       *branch,
	ClawtCheckoutMode  mode
){
	g_autoptr(GError) error = NULL;
	gchar *what = NULL;

	g_assert_true(clawt_task_checkout_find_unkept(repo, dest, branch, mode,
	                                              &what, &error));
	g_assert_no_error(error);

	return what;
}

/* A commit made in a submodule and on no remote keeps that submodule. */
static void
test_release_keeps_local_commits(void)
{
	g_autofree gchar *what = NULL;
	g_autofree gchar *root = NULL;
	g_autofree gchar *repo = NULL;
	g_autofree gchar *dest = NULL;
	g_autofree gchar *inner = NULL;
	g_autoptr(GError) error = NULL;
	guint released = 9;
	guint kept = 0;

	if (!have_git())
		return;

	root = g_dir_make_tmp("clawt-checkout-local-XXXXXX", NULL);
	repo = repository_with_submodule(root);
	dest = g_build_filename(root, "ws", "tasks", "01lc", NULL);
	g_assert_true(clawt_task_checkout_create(repo, NULL, dest,
	                                         "clawtilla/01lc",
	                                         CLAWT_CHECKOUT_CLONE, NULL,
	                                         &error));
	g_assert_no_error(error);

	inner = g_build_filename(dest, "deps", "sub", NULL);

	/*
	 * On a branch of its own, the submodule back at the commit the
	 * checkout names: clean, its HEAD on a remote, and the branch goes
	 * with the modules directory all the same (VENTURE #998).
	 */
	git_in(inner, "checkout -q -b own");
	git_in(inner, "commit -q --allow-empty -m own");
	git_in(inner, "checkout -q --detach HEAD~1");
	g_assert_false(clawt_task_checkout_is_dirty(dest));
	what = unkept_in(repo, dest, "clawtilla/01lc", CLAWT_CHECKOUT_CLONE);
	g_assert_cmpstr(what, ==, "submodule deps/sub");
	g_assert_true(clawt_task_checkout_release_submodules(dest, NULL,
	                                                     &released, &kept,
	                                                     &error));
	g_assert_no_error(error);
	g_assert_cmpuint(released, ==, 0);
	g_assert_cmpuint(kept, ==, 1);
	git_in(inner, "branch -q -D own");
	released = 9;
	kept = 0;

	write_in(inner, "f", "local\n");
	git_in(inner, "commit -q -am local");
	git_in(dest, "commit -q -am bump");

	g_assert_true(clawt_task_checkout_release_submodules(dest, NULL,
	                                                     &released, &kept,
	                                                     &error));
	g_assert_no_error(error);
	g_assert_cmpuint(released, ==, 0);
	g_assert_cmpuint(kept, ==, 1);
	g_assert_true(exists_in(dest, "deps/sub/.git"));
	g_assert_true(exists_in(dest, ".git/modules"));

	clawt_test_remove_tree(root);
}

/*
 * A checkout of a repository whose submodule borrows its objects from the
 * operator's own copy (`submodule update --reference`), and whose nested
 * submodule does too.  file:// urls: from a plain path git hard-links the
 * objects, and nothing is borrowed.
 */
static gchar *
checkout_with_borrowed_submodules(
	const gchar  *root,
	gchar       **out_repo
){
	const gchar *file = "-c protocol.file.allow=always";
	g_autofree gchar *leaf = g_build_filename(root, "leaf", NULL);
	g_autofree gchar *sub = g_build_filename(root, "sub", NULL);
	g_autofree gchar *store = NULL;
	g_autofree gchar *line = NULL;
	g_autoptr(GError) error = NULL;
	gchar *dest;

	g_assert_cmpint(g_mkdir_with_parents(leaf, 0700), ==, 0);
	git_in(leaf, "init -q");
	write_in(leaf, "l", "leaf\n");
	git_in(leaf, "add .");
	git_in(leaf, "commit -q -m leaf");

	g_assert_cmpint(g_mkdir_with_parents(sub, 0700), ==, 0);
	git_in(sub, "init -q");
	write_in(sub, "f", "s\n");
	git_in(sub, "add .");
	line = g_strdup_printf("%s submodule add -q 'file://%s' nested", file,
	                       leaf);
	git_in(sub, line);
	git_in(sub, "commit -q -m s");
	g_clear_pointer(&line, g_free);

	*out_repo = scratch_repository(root);
	line = g_strdup_printf("%s submodule add -q 'file://%s' deps/sub", file,
	                       sub);
	git_in(*out_repo, line);
	git_in(*out_repo, "commit -q -m sub");
	g_clear_pointer(&line, g_free);

	dest = g_build_filename(root, "ws", "tasks", "01bo", NULL);
	g_assert_true(clawt_task_checkout_create(*out_repo, NULL, dest,
	                                         "clawtilla/01bo",
	                                         CLAWT_CHECKOUT_WORKTREE, NULL,
	                                         &error));
	g_assert_no_error(error);

	line = g_strdup_printf("%s submodule update -q --init --reference '%s'",
	                       file, sub);
	git_in(dest, line);
	g_clear_pointer(&line, g_free);
	store = g_build_filename(dest, "deps", "sub", NULL);
	line = g_strdup_printf("%s submodule update -q --init --reference '%s'",
	                       file, leaf);
	git_in(store, line);

	return dest;
}

/* A borrowed submodule is judged like any other (VENTURE #1077). */
static void
test_borrowed_submodules_are_judged(void)
{
	g_autofree gchar *root = NULL;
	g_autofree gchar *repo = NULL;
	g_autofree gchar *dest = NULL;
	g_autofree gchar *what = NULL;
	g_autofree gchar *stat = NULL;
	g_autofree gchar *tasks = NULL;
	g_autoptr(GError) error = NULL;
	ClawtCheckoutStatus status;
	guint released = 0;
	guint kept = 0;

	if (!have_git())
		return;

	root = g_dir_make_tmp("clawt-checkout-borrow-XXXXXX", NULL);
	dest = checkout_with_borrowed_submodules(root, &repo);
	g_assert_true(exists_in(repo, ".git/worktrees/01bo/modules/deps/sub/"
	                        "objects/info/alternates"));
	g_assert_true(exists_in(repo, ".git/worktrees/01bo/modules/deps/sub/"
	                        "modules/nested/objects/info/alternates"));

	status = clawt_task_checkout_status(dest, &error);
	g_assert_no_error(error);
	g_assert_cmpint(status, ==, CLAWT_CHECKOUT_STATUS_CLEAN);

	/* Work in either is still work, and a diff still comes. */
	write_in(dest, "deps/sub/nested/l", "changed\n");
	g_assert_cmpint(clawt_task_checkout_status(dest, NULL), ==,
	                CLAWT_CHECKOUT_STATUS_DIRTY);
	write_in(dest, "deps/sub/nested/l", "leaf\n");
	write_in(dest, "deps/sub/f", "changed\n");
	g_assert_cmpint(clawt_task_checkout_status(dest, NULL), ==,
	                CLAWT_CHECKOUT_STATUS_DIRTY);
	write_in(dest, "README", "mine\n");
	stat = clawt_task_checkout_diffstat_sync(dest, "HEAD", &error);
	g_assert_no_error(error);
	g_assert_nonnull(strstr(stat, "README"));
	git_in(dest, "checkout -q -- README");
	write_in(dest, "deps/sub/f", "s\n");

	/* What it ignores is cleaned out of it. */
	write_in(repo, ".git/worktrees/01bo/modules/deps/sub/info/exclude",
	         "built\n");
	write_in(dest, "deps/sub/built", "output\n");
	g_assert_true(clawt_task_checkout_clean_ignored(dest, NULL, NULL,
	                                                &error));
	g_assert_no_error(error);
	g_assert_false(exists_in(dest, "deps/sub/built"));

	/* Its commit is on its remote, so nothing is lost with it... */
	g_assert_true(clawt_task_checkout_find_unkept(repo, dest,
	                                              "clawtilla/01bo",
	                                              CLAWT_CHECKOUT_WORKTREE,
	                                              &what, &error));
	g_assert_no_error(error);
	g_assert_cmpstr(what, ==, NULL);

	/* ...and it is released, and the checkout removed. */
	g_assert_true(clawt_task_checkout_release_submodules(dest, NULL,
	                                                     &released, &kept,
	                                                     &error));
	g_assert_no_error(error);
	g_assert_cmpuint(released, ==, 1);
	g_assert_cmpuint(kept, ==, 0);
	tasks = g_build_filename(root, "ws", "tasks", NULL);
	g_assert_true(clawt_task_checkout_remove(repo, tasks, dest,
	                                         "clawtilla/01bo",
	                                         CLAWT_CHECKOUT_WORKTREE,
	                                         &error));
	g_assert_no_error(error);
	g_assert_false(g_file_test(dest, G_FILE_TEST_EXISTS));

	clawt_test_remove_tree(root);
}

/* A store that is no repository's is not opened, and is said. */
static void
test_a_submodule_borrowing_from_elsewhere_is_said(void)
{
	g_autofree gchar *root = NULL;
	g_autofree gchar *repo = NULL;
	g_autofree gchar *dest = NULL;
	g_autofree gchar *secret = NULL;
	g_autofree gchar *line = NULL;
	g_autoptr(GError) error = NULL;

	if (!have_git())
		return;

	root = g_dir_make_tmp("clawt-checkout-borrow-XXXXXX", NULL);
	dest = checkout_with_borrowed_submodules(root, &repo);
	secret = g_build_filename(root, "private", "objects", NULL);
	g_assert_cmpint(g_mkdir_with_parents(secret, 0700), ==, 0);
	line = g_strdup_printf("%s\n", secret);
	write_in(repo, ".git/worktrees/01bo/modules/deps/sub/objects/info/"
	         "alternates", line);

	g_assert_cmpint(clawt_task_checkout_status(dest, &error), ==,
	                CLAWT_CHECKOUT_STATUS_UNKNOWN);
	g_assert_error(error, CLAWT_ERROR, CLAWT_ERROR_PERMISSION_DENIED);
	g_assert_nonnull(strstr(error->message, secret));
	g_assert_null(strstr(error->message, "corrupt"));

	clawt_test_remove_tree(root);
}

/*
 * A worktree is recorded in the operator's repository, so it is made
 * only on a new branch and outside the operator's tree, and removed only
 * if it really is one of that repository's linked worktrees -- never the
 * operator's own tree.  Releasing its submodules never touches the
 * configuration it shares with the operator.
 */
static void
test_worktree_guardrails(void)
{
	g_autofree gchar *root = NULL;
	g_autofree gchar *repo = NULL;
	g_autofree gchar *tasks = NULL;
	g_autofree gchar *dest = NULL;
	g_autofree gchar *inside = NULL;
	g_autofree gchar *config_before = NULL;
	g_autofree gchar *config_after = NULL;
	g_autofree gchar *config_path = NULL;
	g_autoptr(GError) error = NULL;

	if (!have_git())
		return;

	root = g_dir_make_tmp("clawt-checkout-guard-XXXXXX", NULL);
	repo = repository_with_submodule(root);
	tasks = g_build_filename(root, "ws", "tasks", NULL);
	dest = g_build_filename(tasks, "01gr", NULL);

	/* an existing branch is never taken */
	git_in(repo, "branch clawtilla/taken");
	g_assert_false(clawt_task_checkout_create(repo, NULL, dest,
	                                          "clawtilla/taken",
	                                          CLAWT_CHECKOUT_WORKTREE, NULL,
	                                          &error));
	g_assert_error(error, CLAWT_ERROR, CLAWT_ERROR_INVALID_ARGUMENT);
	g_clear_error(&error);
	g_assert_false(g_file_test(dest, G_FILE_TEST_EXISTS));

	/* nor a place inside the operator's tree */
	inside = g_build_filename(repo, "tasks", "01in", NULL);
	g_assert_false(clawt_task_checkout_create(repo, NULL, inside,
	                                          "clawtilla/01in",
	                                          CLAWT_CHECKOUT_WORKTREE, NULL,
	                                          &error));
	g_assert_error(error, CLAWT_ERROR, CLAWT_ERROR_INVALID_ARGUMENT);
	g_clear_error(&error);

	g_assert_true(clawt_task_checkout_create(repo, NULL, dest,
	                                         "clawtilla/01gr",
	                                         CLAWT_CHECKOUT_WORKTREE, NULL,
	                                         &error));
	g_assert_no_error(error);
	git_in(dest, "-c protocol.file.allow=always submodule update -q --init");

	/* release, and the operator's config is byte for byte the same */
	config_path = g_build_filename(repo, ".git", "config", NULL);
	g_assert_true(g_file_get_contents(config_path, &config_before, NULL,
	                                  NULL));
	g_assert_true(clawt_task_checkout_release_submodules(dest, NULL, NULL,
	                                                     NULL, &error));
	g_assert_no_error(error);
	g_assert_true(g_file_get_contents(config_path, &config_after, NULL,
	                                  NULL));
	g_assert_cmpstr(config_before, ==, config_after);
	g_assert_true(exists_in(repo, "deps/sub/f"));
	g_assert_cmpint(clawt_task_checkout_status(dest, NULL), ==,
	                CLAWT_CHECKOUT_STATUS_CLEAN);

	/* the operator's own tree is not a task's worktree to remove */
	g_assert_false(clawt_task_checkout_remove(repo, root, repo,
	                                          "clawtilla/01gr",
	                                          CLAWT_CHECKOUT_WORKTREE,
	                                          &error));
	g_assert_error(error, CLAWT_ERROR, CLAWT_ERROR_INVALID_ARGUMENT);
	g_clear_error(&error);
	g_assert_true(exists_in(repo, "README"));

	/* the real one goes with its record; the branch stays */
	g_assert_true(clawt_task_checkout_remove(repo, tasks, dest,
	                                         "clawtilla/01gr",
	                                         CLAWT_CHECKOUT_WORKTREE,
	                                         &error));
	g_assert_no_error(error);
	g_assert_false(g_file_test(dest, G_FILE_TEST_EXISTS));
	g_assert_false(exists_in(repo, ".git/worktrees/01gr"));
	git_in(repo, "rev-parse --verify -q clawtilla/01gr");

	clawt_test_remove_tree(root);
}

/*
 * The /tmp age-out: an entry with nothing newer than the cutoff goes,
 * one with something newer anywhere inside stays, and a name that is not
 * valid UTF-8 is measured and removed like any other, never a failure.
 */
static void
test_tmp_age_out(void)
{
	g_autofree gchar *root = g_dir_make_tmp("clawt-tmp-sweep-XXXXXX", NULL);
	g_autofree gchar *old_dir = g_build_filename(root, "rp-before", NULL);
	g_autofree gchar *busy = g_build_filename(root, "rp-now", NULL);
	g_autofree gchar *odd = g_build_filename(root, "v0.9.0", "bad\xff\xfe",
	                                         NULL);
	g_autofree gchar *odd_top = g_build_filename(root, "v0.9.0", NULL);
	gint64 now = g_get_real_time() / G_USEC_PER_SEC;
	guint64 freed = 0;
	guint removed = 0;
	guint skipped = 9;
	gint fd;

	write_in(old_dir, "build/big", "0123456789\n");
	write_in(busy, "old", "x\n");
	write_in(busy, "deep/fresh", "y\n");
	g_assert_cmpint(g_mkdir_with_parents(odd_top, 0700), ==, 0);
	fd = g_open(odd, O_CREAT | O_WRONLY, 0600);
	g_assert_cmpint(fd, >=, 0);
	g_assert_cmpint(write(fd, "z\n", 2), ==, 2);
	close(fd);
	g_assert_cmpuint(clawt_disk_usage(odd_top, NULL), >, 0);

	/* everything three days old, but for one file in rp-now */
	{
		g_autofree gchar *touch = g_strdup_printf(
			"sh -c 'find \"%s\" -exec touch -h -d @%" G_GINT64_FORMAT
			" {} +'", root, now - 3 * 24 * 60 * 60);
		g_autofree gchar *fresh = g_build_filename(busy, "deep", "fresh",
		                                           NULL);
		g_autofree gchar *again = g_strdup_printf("touch '%s'", fresh);

		g_assert_true(g_spawn_command_line_sync(touch, NULL, NULL, NULL,
		                                        NULL));
		g_assert_true(g_spawn_command_line_sync(again, NULL, NULL, NULL,
		                                        NULL));
	}

	g_assert_true(clawt_disk_age_out(root, now - 2 * 24 * 60 * 60, &freed,
	                                 &removed, &skipped));
	g_assert_cmpuint(removed, ==, 2);
	g_assert_cmpuint(skipped, ==, 0);
	g_assert_cmpuint(freed, >, 0);
	g_assert_false(g_file_test(old_dir, G_FILE_TEST_EXISTS));
	g_assert_false(g_file_test(odd_top, G_FILE_TEST_EXISTS));
	g_assert_true(g_file_test(busy, G_FILE_TEST_IS_DIR));
	g_assert_true(g_file_test(root, G_FILE_TEST_IS_DIR));

	/* the in-machine sweep's own summary line */
	{
		guint64 bytes = 0;
		guint n = 0;
		guint failed = 0;
		g_auto(GStrv) argv = clawt_disk_guest_age_out_argv(2880);

		g_assert_cmpstr(argv[0], ==, "sh");
		g_assert_cmpstr(argv[4], ==, "2880");
		g_assert_true(clawt_disk_parse_guest_age_out(
			"noise\nfreed 2048 3 1\n", &bytes, &n, &failed));
		g_assert_cmpuint(bytes, ==, 2048 * 1024);
		g_assert_cmpuint(n, ==, 3);
		g_assert_cmpuint(failed, ==, 1);
		g_assert_false(clawt_disk_parse_guest_age_out("nothing", NULL,
		                                              NULL, NULL));
	}

	/* a link where the directory was: what it names is not swept */
	{
		g_autofree gchar *aside = g_build_filename(root, "aside", NULL);
		g_autofree gchar *file = g_build_filename(aside, "old", NULL);
		g_autofree gchar *link = g_build_filename(root, "link", NULL);

		g_assert_cmpint(g_mkdir_with_parents(aside, 0700), ==, 0);
		g_assert_true(g_file_set_contents(file, "x", 1, NULL));
		g_assert_cmpint(symlink(aside, link), ==, 0);
		g_assert_false(clawt_disk_age_out(link, now + 60, &freed, &removed,
		                                  &skipped));
		g_assert_cmpuint(removed, ==, 0);
		g_assert_true(g_file_test(file, G_FILE_TEST_EXISTS));
	}

	clawt_test_remove_tree(root);
}

/* ── On the task ─────────────────────────────────────────────────── */

static void
test_task_fields_and_guidance(void)
{
	g_autoptr(ClawtTask) task = clawt_task_new("chief", "builder", "fix it");
	g_autoptr(JsonNode) node = NULL;
	g_autoptr(ClawtTask) back = NULL;
	g_autofree gchar *none = NULL;
	g_autofree gchar *said = NULL;
	g_autofree gchar *whole = NULL;
	g_autofree gchar *branch = clawt_task_checkout_branch_for("task-01abc");

	g_assert_cmpstr(branch, ==, "clawtilla/01abc");

	none = clawt_task_checkout_guidance(task);
	g_assert_cmpstr(none, ==, "");

	clawt_task_set_checkout(task, "/src/proj", "/ws/tasks/01abc",
	                        "clawtilla/01abc",
	                        "0123456789abcdef0123456789abcdef01234567",
	                        CLAWT_CHECKOUT_CLONE);
	clawt_task_set_checkout_guest(task,
	                              "/mnt/clawtilla/workspace/tasks/01abc");

	said = clawt_task_checkout_guidance(task);
	g_assert_true(g_str_has_prefix(said, "\n\n[clawtilla] "));
	g_assert_nonnull(strstr(said, "/ws/tasks/01abc"));
	g_assert_nonnull(strstr(said, "/mnt/clawtilla/workspace/tasks/01abc"));
	g_assert_nonnull(strstr(said, "clawtilla/01abc"));
	g_assert_nonnull(strstr(said, "0123456789ab of /src/proj"));
	g_assert_null(strstr(said, "0123456789abc "));

	/* the contract still ends the assignment, as the daemon matches it */
	whole = clawt_task_assignment_guidance_for(task);
	{
		g_autofree gchar *contract = clawt_task_assignment_guidance(
			clawt_task_get_id(task));

		g_assert_true(g_str_has_prefix(whole, said));
		g_assert_true(g_str_has_suffix(whole, contract));
	}

	node = clawt_task_to_json(task);
	back = clawt_task_new_from_json(node, NULL);
	g_assert_cmpint(clawt_task_get_checkout_mode(back), ==,
	                CLAWT_CHECKOUT_CLONE);
	g_assert_cmpstr(clawt_task_get_checkout_repo(back), ==, "/src/proj");
	g_assert_cmpstr(clawt_task_get_checkout_path(back), ==,
	                "/ws/tasks/01abc");
	g_assert_cmpstr(clawt_task_get_checkout_branch(back), ==,
	                "clawtilla/01abc");
	g_assert_cmpstr(clawt_task_get_checkout_guest(back), ==,
	                "/mnt/clawtilla/workspace/tasks/01abc");

	/* cleared */
	clawt_task_set_checkout(task, NULL, NULL, NULL, NULL,
	                        CLAWT_CHECKOUT_WORKTREE);
	g_assert_cmpint(clawt_task_get_checkout_mode(task), ==,
	                CLAWT_CHECKOUT_NONE);
}

/* M3. A sync diff names an untracked file in the same sentence both
 * shapes use.  Absent on a build that only listed tracked changes. */
static void
test_sync_untracked(void)
{
	g_autofree gchar *root = NULL;
	g_autofree gchar *repo = NULL;
	g_autofree gchar *dest = NULL;
	g_autofree gchar *base = NULL;
	g_autofree gchar *stat = NULL;
	g_autofree gchar *diff = NULL;
	g_autofree gchar *neu = NULL;
	g_autoptr(GError) error = NULL;

	if (!have_git())
		return;

	root = g_dir_make_tmp("clawt-co-XXXXXX", NULL);
	g_assert_nonnull(root);
	repo = scratch_repository(root);
	dest = g_build_filename(root, "wt", NULL);
	g_assert_true(clawt_task_checkout_create(repo, "HEAD", dest,
	                                         "clawtilla/sync-untracked",
	                                         CLAWT_CHECKOUT_WORKTREE,
	                                         &base, &error));
	g_assert_no_error(error);
	neu = g_build_filename(dest, "NEW", NULL);
	g_assert_true(g_file_set_contents(neu, "fresh\n", -1, NULL));
	stat = clawt_task_checkout_diffstat_sync(dest, base, &error);
	g_assert_no_error(error);
	g_assert_nonnull(stat);
	g_assert_nonnull(strstr(stat, "new, not yet added: NEW"));
	diff = clawt_task_checkout_diff_sync(dest, base, 1024 * 1024, NULL,
	                                     &error);
	g_assert_no_error(error);
	g_assert_nonnull(diff);
	g_assert_nonnull(strstr(diff, "new, not yet added: NEW"));
	clawt_test_remove_tree(root);
}

/*
 * VENTURE #998: only the task's branch is fetched back, so a commit on
 * another branch, a stash or a tag in a clone, or on a detached HEAD in
 * either shape, is named before a removal takes it -- and what the
 * repository or the task's branch already holds is not.
 */
static void
test_unkept_commits(void)
{
	g_autofree gchar *root = NULL;
	g_autofree gchar *repo = NULL;
	g_autofree gchar *dest = NULL;
	g_autofree gchar *tree = NULL;
	g_autofree gchar *readme = NULL;
	g_autofree gchar *what = NULL;
	g_autoptr(GError) error = NULL;

	if (!have_git())
		return;

	root = g_dir_make_tmp("clawt-checkout-unkept-XXXXXX", NULL);
	repo = scratch_repository(root);
	git_in(repo, "tag v1");
	dest = g_build_filename(root, "ws", "tasks", "01un", NULL);
	readme = g_build_filename(dest, "README", NULL);
	g_assert_true(clawt_task_checkout_create(repo, NULL, dest,
	                                         "clawtilla/01un",
	                                         CLAWT_CHECKOUT_CLONE, NULL,
	                                         &error));
	g_assert_no_error(error);

	/* Fresh, and with work on its own branch: nothing would be lost. */
	what = unkept_in(repo, dest, "clawtilla/01un", CLAWT_CHECKOUT_CLONE);
	g_assert_cmpstr(what, ==, NULL);
	g_assert_true(g_file_set_contents(readme, "mine\n", -1, NULL));
	git_in(dest, "commit -q -am mine");
	git_in(dest, "branch merged");
	what = unkept_in(repo, dest, "clawtilla/01un", CLAWT_CHECKOUT_CLONE);
	g_assert_cmpstr(what, ==, NULL);

	/* A commit on a branch of the agent's own, the tree clean. */
	git_in(dest, "checkout -q -b fix/parser");
	g_assert_true(g_file_set_contents(readme, "parser\n", -1, NULL));
	git_in(dest, "commit -q -am parser");
	g_assert_false(clawt_task_checkout_is_dirty(dest));
	what = unkept_in(repo, dest, "clawtilla/01un", CLAWT_CHECKOUT_CLONE);
	g_assert_cmpstr(what, ==, "branch fix/parser");
	g_clear_pointer(&what, g_free);

	/* Pushed to the repository itself: held there now. */
	git_in(dest, "push -q origin fix/parser");
	what = unkept_in(repo, dest, "clawtilla/01un", CLAWT_CHECKOUT_CLONE);
	g_assert_cmpstr(what, ==, NULL);

	/* A stash is a commit nobody else has. */
	g_assert_true(g_file_set_contents(readme, "stashed\n", -1, NULL));
	git_in(dest, "stash -q");
	what = unkept_in(repo, dest, "clawtilla/01un", CLAWT_CHECKOUT_CLONE);
	g_assert_cmpstr(what, ==, "a stash");
	g_clear_pointer(&what, g_free);
	git_in(dest, "stash drop -q");

	/* A detached HEAD. */
	git_in(dest, "checkout -q --detach");
	git_in(dest, "commit -q --allow-empty -m loose");
	what = unkept_in(repo, dest, "clawtilla/01un", CLAWT_CHECKOUT_CLONE);
	g_assert_cmpstr(what, ==, "a detached HEAD");
	g_clear_pointer(&what, g_free);

	/* A worktree's branches are the repository's; a detached HEAD is not. */
	tree = g_build_filename(root, "ws", "tasks", "02un", NULL);
	g_assert_true(clawt_task_checkout_create(repo, NULL, tree,
	                                         "clawtilla/02un",
	                                         CLAWT_CHECKOUT_WORKTREE, NULL,
	                                         &error));
	g_assert_no_error(error);
	git_in(tree, "checkout -q -b other");
	git_in(tree, "commit -q --allow-empty -m other");
	what = unkept_in(repo, tree, "clawtilla/02un",
	                 CLAWT_CHECKOUT_WORKTREE);
	g_assert_cmpstr(what, ==, NULL);
	git_in(tree, "checkout -q --detach");
	git_in(tree, "commit -q --allow-empty -m loose");
	what = unkept_in(repo, tree, "clawtilla/02un",
	                 CLAWT_CHECKOUT_WORKTREE);
	g_assert_cmpstr(what, ==, "a detached HEAD");

	clawt_test_remove_tree(root);
}

/*
 * VENTURE #1002: fetching the branch back replaces the repository's copy
 * of it, so a commit the operator made there refuses the removal; a
 * commit the agent itself rewrote does not.
 */
static void
test_remove_keeps_operator_commits(void)
{
	g_autofree gchar *root = NULL;
	g_autofree gchar *repo = NULL;
	g_autofree gchar *tasks = NULL;
	g_autofree gchar *dest = NULL;
	g_autofree gchar *file = NULL;
	g_autofree gchar *head = NULL;
	g_autoptr(GError) error = NULL;

	if (!have_git())
		return;

	root = g_dir_make_tmp("clawt-checkout-theirs-XXXXXX", NULL);
	repo = scratch_repository(root);
	tasks = g_build_filename(root, "ws", "tasks", NULL);
	dest = g_build_filename(tasks, "01th", NULL);
	g_assert_true(clawt_task_checkout_create(repo, NULL, dest,
	                                         "clawtilla/01th",
	                                         CLAWT_CHECKOUT_CLONE, NULL,
	                                         &error));
	g_assert_no_error(error);
	git_in(dest, "commit -q --allow-empty -m first-try");
	git_in(dest, "push -q origin clawtilla/01th");
	git_in(dest, "commit -q --amend --allow-empty -m second-try");

	/* The operator commits on the branch in their own repository. */
	git_in(repo, "checkout -q clawtilla/01th");
	git_in(repo, "commit -q --allow-empty -m by-the-operator");
	git_in(repo, "checkout -q main");
	g_assert_false(clawt_task_checkout_remove(repo, tasks, dest,
	                                          "clawtilla/01th",
	                                          CLAWT_CHECKOUT_CLONE, &error));
	g_test_message("%s", error->message);
	g_assert_error(error, CLAWT_ERROR, CLAWT_ERROR_INVALID_ARGUMENT);
	g_assert_nonnull(strstr(error->message, "clawtilla/01th"));
	g_clear_error(&error);
	g_assert_true(g_file_test(dest, G_FILE_TEST_IS_DIR));
	file = g_build_filename(repo, ".git", "logs", "refs", "heads",
	                        "clawtilla", "01th", NULL);
	g_assert_true(g_file_get_contents(file, &head, NULL, NULL));
	g_assert_true(g_str_has_suffix(head, "by-the-operator\n"));

	/* Back at what the agent pushed and then amended: its own to replace. */
	git_in(repo, "branch -q -f clawtilla/01th clawtilla/01th~1");
	g_assert_true(clawt_task_checkout_remove(repo, tasks, dest,
	                                         "clawtilla/01th",
	                                         CLAWT_CHECKOUT_CLONE, &error));
	g_assert_no_error(error);
	g_assert_false(g_file_test(dest, G_FILE_TEST_EXISTS));

	clawt_test_remove_tree(root);
}

/*
 * VENTURE #1001: a file that is not UTF-8 still gives a diff a client can
 * parse, whichever door it comes through.
 */
static void
test_diff_is_valid_utf8(void)
{
	g_autofree gchar *root = NULL;
	g_autofree gchar *repo = NULL;
	g_autofree gchar *dest = NULL;
	g_autofree gchar *base = NULL;
	g_autofree gchar *readme = NULL;
	g_autofree gchar *sync = NULL;
	g_autoptr(GString) wide = g_string_new(NULL);
	g_autoptr(GError) error = NULL;
	DiffWait wait = { 0 };
	guint i;

	if (!have_git())
		return;

	root = g_dir_make_tmp("clawt-checkout-latin-XXXXXX", NULL);
	repo = scratch_repository(root);
	dest = g_build_filename(root, "ws", "tasks", "01la", NULL);
	readme = g_build_filename(dest, "README", NULL);
	g_assert_true(clawt_task_checkout_create(repo, NULL, dest,
	                                         "clawtilla/01la",
	                                         CLAWT_CHECKOUT_CLONE, &base,
	                                         &error));
	g_assert_no_error(error);
	g_assert_true(g_file_set_contents(readme, "caf\xe9 au lait\n", -1,
	                                  NULL));

	diff_of(dest, base, NULL, 1 << 20, &wait);
	g_assert_true(g_utf8_validate(wait.diff, -1, NULL));
	g_assert_nonnull(strstr(wait.diff, " au lait"));
	diff_wait_clear(&wait);
	sync = clawt_task_checkout_diff_sync(dest, base, 1 << 20, NULL, &error);
	g_assert_no_error(error);
	g_assert_true(g_utf8_validate(sync, -1, NULL));

	/* One line past the limit is not cut inside a character. */
	for (i = 0; i < 2000; i++)
		g_string_append(wide, "\xe2\x82\xac");
	g_assert_true(g_file_set_contents(readme, wide->str, -1, NULL));
	for (i = 1024; i < 1027; i++) {
		diff_of(dest, base, NULL, i, &wait);
		g_assert_true(wait.truncated);
		g_assert_true(g_utf8_validate(wait.diff, -1, NULL));
		diff_wait_clear(&wait);
	}

	clawt_test_remove_tree(root);
}

static gboolean
on_diff_hung(
	gpointer user_data
){
	(void)user_data;
	g_error("the diff never came: git is stuck on a full stderr");
	return G_SOURCE_REMOVE;
}

/*
 * VENTURE #1002: git warns about line endings once per file, and past
 * 64 KiB nobody read stderr any more, so git stopped and so did we.
 */
static void
test_diff_noisy_stderr(void)
{
	g_autofree gchar *root = NULL;
	g_autofree gchar *repo = NULL;
	g_autofree gchar *dest = NULL;
	g_autofree gchar *base = NULL;
	g_autofree gchar *attributes = NULL;
	g_autoptr(GError) error = NULL;
	DiffWait wait = { 0 };
	guint watchdog;
	guint i;

	if (!have_git())
		return;

	root = g_dir_make_tmp("clawt-checkout-noisy-XXXXXX", NULL);
	repo = scratch_repository(root);
	attributes = g_build_filename(repo, ".gitattributes", NULL);
	g_assert_true(g_file_set_contents(attributes, "*.txt text eol=crlf\n",
	                                  -1, NULL));
	for (i = 0; i < 2000; i++) {
		g_autofree gchar *name = g_strdup_printf(
			"a-file-with-a-rather-long-name-to-warn-about-%04u.txt", i);
		g_autofree gchar *path = g_build_filename(repo, name, NULL);

		g_assert_true(g_file_set_contents(path, "x\r\n", -1, NULL));
	}
	git_in(repo, "add .");
	git_in(repo, "commit -q -m many");

	dest = g_build_filename(root, "ws", "tasks", "01no", NULL);
	g_assert_true(clawt_task_checkout_create(repo, NULL, dest,
	                                         "clawtilla/01no",
	                                         CLAWT_CHECKOUT_CLONE, &base,
	                                         &error));
	g_assert_no_error(error);
	for (i = 0; i < 2000; i++) {
		g_autofree gchar *name = g_strdup_printf(
			"a-file-with-a-rather-long-name-to-warn-about-%04u.txt", i);
		g_autofree gchar *path = g_build_filename(dest, name, NULL);

		g_assert_true(g_file_set_contents(path, "y\n", -1, NULL));
	}

	watchdog = g_timeout_add_seconds(60, on_diff_hung, NULL);
	diff_of(dest, base, NULL, 8 << 20, &wait);
	g_source_remove(watchdog);
	g_assert_nonnull(strstr(wait.diff, "-1999.txt"));
	diff_wait_clear(&wait);

	clawt_test_remove_tree(root);
}

int
main(
	int    argc,
	char **argv
){
	g_test_init(&argc, &argv, NULL);

	g_test_add_func("/git-remote/canonical", test_canonical_table);
	g_test_add_func("/git-remote/parse", test_remotes_parse);
	g_test_add_func("/task-checkout/borrowed-submodule-status",
	                test_borrowed_submodules_are_judged);
	g_test_add_func("/task-checkout/borrowed-from-elsewhere",
	                test_a_submodule_borrowing_from_elsewhere_is_said);
	g_test_add_func("/task-checkout/a-plain-git", test_a_plain_git);
	g_test_add_func("/task-checkout/mode-for-agent", test_mode_for_agent);
	g_test_add_func("/task-checkout/worktree", test_worktree);
	g_test_add_func("/task-checkout/clone", test_clone);
	g_test_add_func("/task-checkout/hostile-clone-runs-nothing",
	                test_hostile_clone_runs_nothing);
	g_test_add_func("/task-checkout/hostile-repository-runs-nothing",
	                test_hostile_repository_runs_nothing);
	g_test_add_func("/task-checkout/refuses-an-agents-repository",
	                test_checkout_refuses_an_agents_repository);
	g_test_add_func("/task-checkout/base-ref", test_base_ref);
	g_test_add_func("/task-checkout/task", test_task_fields_and_guidance);
	g_test_add_func("/task-checkout/sync-untracked", test_sync_untracked);
	g_test_add_func("/task-checkout/status-reads-operator-excludes",
	                test_status_reads_operator_excludes);
	g_test_add_func("/task-checkout/clean-and-release-clone",
	                test_clean_and_release_clone);
	g_test_add_func("/task-checkout/release-keeps-local-commits",
	                test_release_keeps_local_commits);
	g_test_add_func("/task-checkout/worktree-guardrails",
	                test_worktree_guardrails);
	g_test_add_func("/task-checkout/tmp-age-out", test_tmp_age_out);
	g_test_add_func("/task-checkout/unkept-commits", test_unkept_commits);
	g_test_add_func("/task-checkout/remove-keeps-operator-commits",
	                test_remove_keeps_operator_commits);
	g_test_add_func("/task-checkout/diff-is-valid-utf8",
	                test_diff_is_valid_utf8);
	g_test_add_func("/task-checkout/diff-noisy-stderr",
	                test_diff_noisy_stderr);

	return g_test_run();
}
