/*
 * clawt-task-checkout.c - A checkout of its own for each piece of work
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 */

#include <errno.h>
#include <poll.h>
#include <stdlib.h>
#include <string.h>

#include <gio/gunixinputstream.h>
#include <glib/gstdio.h>

#include "clawtilla.h"
#include "task/clawt-task-checkout.h"
#include "task/clawt-git-confine.h"

gchar *
clawt_task_checkout_branch_for(
	const gchar *task_id
){
	g_return_val_if_fail(task_id != NULL, NULL);

	return g_strconcat("clawtilla/",
	                   g_str_has_prefix(task_id, "task-") ? task_id + 5
	                                                      : task_id,
	                   NULL);
}

/*
 * The git run in a checkout an agent can write (VENTURE #176).
 *
 * A clone's .git/config and .gitattributes are the agent's to write, and
 * git runs what they name as the user running git -- the daemon, outside
 * every sandbox the agent is under.  `git status` starts core.fsmonitor;
 * `git diff` of the work tree runs a textconv driver and a filter's clean
 * command.  So every command that reads the agent's work tree
 * (CHECKOUT_READ: status, diff, ls-files) gets, as command-line
 * configuration (GIT_CONFIG_COUNT, which outranks the repository's own):
 *
 * - core.fsmonitor false, core.hooksPath /dev/null, diff.external empty,
 *   core.pager cat, gc.auto 0, maintenance.auto false;
 * - an empty clean, smudge and process for every filter the checkout's
 *   own configuration names (an empty command is no filter), and the
 *   diffs are asked with --no-textconv;
 * - and, where the kernel has Landlock, that command confined
 *   (clawt-git-confine.h): it reads only beneath the checkout and its git
 *   directory, writes nothing and executes only git.  The names of the
 *   filters are read by one git process and the diff is another, and a
 *   repository can serve two processes different configuration (an
 *   include.path naming a FIFO); the confinement is what holds then.
 *   Without Landlock the overrides are the only line.
 *
 * What git reads from the environment is cleared (SCRUBBED_ENV) for
 * every command, and a reading one does not read the system
 * configuration either.
 *
 * The rest (CHECKOUT_PLAIN) run in the repository the checkout was asked
 * of -- finding it, `worktree add`, the fetch back, removal -- or in a
 * clone before the agent has touched it.  They keep the system and global
 * configuration and are not confined, since `worktree add` writes to the
 * repository, but they get the same overrides (VENTURE #846): that
 * repository is named by whoever asked, an agent included, so no hook,
 * fsmonitor or repository-defined filter of it runs as the daemon
 * (docs/security.org, "Task checkouts").
 */
static const gchar *const HARDENED_CONFIG[] = {
	"core.fsmonitor",    "false",
	"core.hooksPath",    "/dev/null",
	"diff.external",     "",
	"core.pager",        "cat",
	"gc.auto",           "0",
	"maintenance.auto",  "false",
	NULL
};

static const gchar *const SCRUBBED_ENV[] = {
	"GIT_DIR", "GIT_WORK_TREE", "GIT_COMMON_DIR", "GIT_INDEX_FILE",
	"GIT_OBJECT_DIRECTORY", "GIT_ALTERNATE_OBJECT_DIRECTORIES",
	"GIT_NAMESPACE", "GIT_REPLACE_REF_BASE", "GIT_ATTR_SOURCE",
	"GIT_CONFIG", "GIT_CONFIG_PARAMETERS", "GIT_CONFIG_COUNT",
	"GIT_EXTERNAL_DIFF", "GIT_DIFF_OPTS", "GIT_SSH", "GIT_SSH_COMMAND",
	"GIT_ASKPASS", "SSH_ASKPASS", "GIT_EDITOR", "GIT_SEQUENCE_EDITOR",
	"GIT_EXEC_PATH", "GIT_TEMPLATE_DIR", "GIT_TRACE", "GIT_TRACE2",
	"GIT_TRACE2_EVENT", "GIT_TRACE2_PERF", NULL
};

/*
 * How a command is run: one that does not touch the agent's work tree,
 * one that reads it, or one that changes it (`git clean`, VENTURE #430)
 * -- hardened and confined like a read, and allowed to write beneath the
 * directory it runs in and nowhere else.
 */
typedef enum {
	CHECKOUT_PLAIN = 0,
	CHECKOUT_READ  = 1,
	CHECKOUT_WRITE = 2
} CheckoutRun;

/* The launcher every git here starts from, without the per-run parts. */
static GSubprocessLauncher *
base_launcher(
	GSubprocessFlags flags,
	gboolean         hardened
){
	GSubprocessLauncher *launcher;
	guint i;

	launcher = g_subprocess_launcher_new(flags);
	for (i = 0; SCRUBBED_ENV[i] != NULL; i++)
		g_subprocess_launcher_unsetenv(launcher, SCRUBBED_ENV[i]);
	g_subprocess_launcher_setenv(launcher, "GIT_TERMINAL_PROMPT", "0", TRUE);
	g_subprocess_launcher_setenv(launcher, "GIT_PAGER", "cat", TRUE);
	if (hardened)
		g_subprocess_launcher_setenv(launcher, "GIT_CONFIG_NOSYSTEM", "1",
		                             TRUE);
	g_subprocess_launcher_setenv(launcher, "LC_ALL", "C", TRUE);

	return launcher;
}

/* Sets @config (key, value pairs) as git's command-line configuration. */
static void
set_config(
	GSubprocessLauncher *launcher,
	GPtrArray           *config
){
	g_autofree gchar *count = g_strdup_printf("%u", config->len / 2);
	guint i;

	g_subprocess_launcher_setenv(launcher, "GIT_CONFIG_COUNT", count, TRUE);
	for (i = 0; i < config->len; i += 2) {
		g_autofree gchar *key = g_strdup_printf("GIT_CONFIG_KEY_%u", i / 2);
		g_autofree gchar *value = g_strdup_printf("GIT_CONFIG_VALUE_%u",
		                                          i / 2);

		g_subprocess_launcher_setenv(launcher, key,
		                             g_ptr_array_index(config, i), TRUE);
		g_subprocess_launcher_setenv(launcher, value,
		                             g_ptr_array_index(config, i + 1), TRUE);
	}
}

GSubprocessLauncher *
clawt_git_launcher_new(
	GSubprocessFlags flags
){
	GSubprocessLauncher *launcher = base_launcher(flags, FALSE);
	g_autoptr(GPtrArray) config = g_ptr_array_new();
	guint i;

	for (i = 0; HARDENED_CONFIG[i] != NULL; i++)
		g_ptr_array_add(config, (gpointer)HARDENED_CONFIG[i]);
	set_config(launcher, config);

	return launcher;
}

/*
 * The wait for one git, bounded (VENTURE #213).
 *
 * @deadline is g_get_monotonic_time() microseconds, 0 for no limit.
 * With no limit this is g_subprocess_communicate_utf8(), as it always
 * was.  With one, the process is read on a private main context made
 * thread-default for the wait -- these runs are on a worker, never the
 * daemon's loop -- and killed when the deadline passes, which is
 * reported as G_IO_ERROR_TIMED_OUT.  A git that hangs on a stalled disk
 * then holds its worker for the bound and no longer.
 */
typedef struct {
	gboolean  done;
	gboolean  ok;
	gchar    *out;
	gchar    *err;
	GError   *error;
} BoundedWait;

static void
on_bounded_communicated(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	BoundedWait *wait = user_data;

	wait->ok = g_subprocess_communicate_utf8_finish(G_SUBPROCESS(source),
		result, &wait->out, &wait->err, &wait->error);
	wait->done = TRUE;
}

static gboolean
on_bounded_expired(
	gpointer user_data
){
	g_cancellable_cancel(G_CANCELLABLE(user_data));

	return G_SOURCE_REMOVE;
}

static gboolean
communicate_until(
	GSubprocess  *process,
	gint64        deadline,
	gchar       **out_stdout,
	gchar       **out_stderr,
	GError      **error
){
	g_autoptr(GMainContext) context = NULL;
	g_autoptr(GCancellable) cancellable = NULL;
	g_autoptr(GSource) timer = NULL;
	BoundedWait wait = { FALSE, FALSE, NULL, NULL, NULL };
	gint64 left;

	if (deadline <= 0)
		return g_subprocess_communicate_utf8(process, NULL, NULL,
		                                     out_stdout, out_stderr, error);

	left = deadline - g_get_monotonic_time();
	if (left <= 0) {
		g_subprocess_force_exit(process);
		g_set_error(error, G_IO_ERROR, G_IO_ERROR_TIMED_OUT,
		            "git did not answer in time");
		return FALSE;
	}

	context = g_main_context_new();
	cancellable = g_cancellable_new();
	g_main_context_push_thread_default(context);

	timer = g_timeout_source_new((guint)MAX(left / 1000, 1));
	g_source_set_callback(timer, on_bounded_expired, cancellable, NULL);
	g_source_attach(timer, context);

	g_subprocess_communicate_utf8_async(process, NULL, cancellable,
	                                    on_bounded_communicated, &wait);
	while (!wait.done)
		g_main_context_iteration(context, TRUE);

	g_source_destroy(timer);
	g_main_context_pop_thread_default(context);

	if (!wait.ok) {
		/* Cancelled by the timer: the process is still there. */
		if (g_error_matches(wait.error, G_IO_ERROR, G_IO_ERROR_CANCELLED)) {
			g_subprocess_force_exit(process);
			g_clear_error(&wait.error);
			g_set_error(error, G_IO_ERROR, G_IO_ERROR_TIMED_OUT,
			            "git did not answer in time");
		} else {
			g_propagate_error(error, wait.error);
		}
		g_free(wait.out);
		g_free(wait.err);
		return FALSE;
	}

	if (out_stdout != NULL)
		*out_stdout = wait.out;
	else
		g_free(wait.out);

	if (out_stderr != NULL)
		*out_stderr = wait.err;
	else
		g_free(wait.err);

	return TRUE;
}

/*
 * A small hardened git, run to completion with no confinement and no
 * filter overrides: for the two questions asked before a reading run
 * (which filters, which git directory), neither of which reads the work
 * tree or starts a driver.  %NULL on failure.
 */
static gchar *
ask_git(
	const gchar         *directory,
	const gchar * const *args,
	gint64               deadline
){
	g_autoptr(GSubprocessLauncher) launcher = NULL;
	g_autoptr(GSubprocess) process = NULL;
	g_autoptr(GPtrArray) argv = g_ptr_array_new();
	g_autoptr(GPtrArray) config = g_ptr_array_new();
	g_autofree gchar *out = NULL;
	guint i;

	g_ptr_array_add(argv, (gpointer)"git");
	g_ptr_array_add(argv, (gpointer)"-C");
	g_ptr_array_add(argv, (gpointer)directory);
	for (i = 0; args[i] != NULL; i++)
		g_ptr_array_add(argv, (gpointer)args[i]);
	g_ptr_array_add(argv, NULL);

	for (i = 0; HARDENED_CONFIG[i] != NULL; i++)
		g_ptr_array_add(config, (gpointer)HARDENED_CONFIG[i]);

	launcher = base_launcher(G_SUBPROCESS_FLAGS_STDOUT_PIPE |
	                         G_SUBPROCESS_FLAGS_STDERR_SILENCE, TRUE);
	set_config(launcher, config);
	process = g_subprocess_launcher_spawnv(launcher,
		(const gchar * const *)argv->pdata, NULL);

	if (process == NULL ||
	    !communicate_until(process, deadline, &out, NULL, NULL))
		return NULL;

	return g_steal_pointer(&out);
}

/*
 * Every filter name the checkout's configuration defines, outside the
 * operator's own global configuration: `git config --show-scope`.  A
 * name that appears in any scope but global is overridden, so a clone
 * cannot redefine the operator's lfs either.
 */
static GPtrArray *
checkout_filters(
	const gchar *directory,
	gint64       deadline
){
	const gchar *args[] = { "config", "--show-scope", "--name-only",
	                        "--get-regexp", "^filter\\.", NULL };
	g_autofree gchar *out = ask_git(directory, args, deadline);
	g_autoptr(GPtrArray) names = g_ptr_array_new_with_free_func(g_free);
	g_auto(GStrv) lines = NULL;
	guint i;

	if (out == NULL)
		return g_steal_pointer(&names);

	lines = g_strsplit(out, "\n", -1);
	for (i = 0; lines[i] != NULL; i++) {
		const gchar *tab = strchr(lines[i], '\t');
		const gchar *name;
		const gchar *dot;
		gchar *driver;
		guint j;
		gboolean seen;

		if (tab == NULL || g_str_has_prefix(lines[i], "global\t"))
			continue;
		name = tab + 1 + strlen("filter.");
		dot = strrchr(name, '.');
		if (!g_str_has_prefix(tab + 1, "filter.") || dot == NULL ||
		    dot == name)
			continue;
		driver = g_strndup(name, (gsize)(dot - name));
		seen = FALSE;
		for (j = 0; j < names->len; j++)
			seen = seen || g_strcmp0(g_ptr_array_index(names, j),
			                         driver) == 0;
		if (seen)
			g_free(driver);
		else
			g_ptr_array_add(names, driver);
	}

	return g_steal_pointer(&names);
}

/* git's own limit on how far one repository's alternates lead. */
#define BORROWED_DEPTH     (5)
#define BORROWED_MAX_BYTES (65536)

/*
 * Whether @path, resolved, is a repository's object store: a directory
 * called objects beside a HEAD and a refs directory.  Alternates are the
 * agent's to write, and one naming any other directory opens nothing.
 */
static gboolean
is_an_object_store(
	const gchar *path
){
	g_autofree gchar *name = g_path_get_basename(path);
	g_autofree gchar *git = g_path_get_dirname(path);
	g_autofree gchar *head = g_build_filename(git, "HEAD", NULL);
	g_autofree gchar *refs = g_build_filename(git, "refs", NULL);

	return g_strcmp0(name, "objects") == 0 &&
	       g_file_test(path, G_FILE_TEST_IS_DIR) &&
	       g_file_test(head, G_FILE_TEST_IS_REGULAR) &&
	       g_file_test(refs, G_FILE_TEST_IS_DIR);
}

/* The object stores that @objects borrows from, added to @stores. */
static gboolean
add_borrowed(
	const gchar  *objects,
	guint         depth,
	GPtrArray    *stores,
	GError      **error
){
	g_autofree gchar *file = g_build_filename(objects, "info", "alternates",
	                                          NULL);
	g_autofree gchar *text = NULL;
	g_auto(GStrv) lines = NULL;
	GStatBuf info;
	guint i;

	if (g_lstat(file, &info) != 0)
		return TRUE;

	if (!S_ISREG(info.st_mode) || info.st_size > BORROWED_MAX_BYTES ||
	    depth >= BORROWED_DEPTH ||
	    !g_file_get_contents(file, &text, NULL, NULL)) {
		g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_PERMISSION_DENIED,
		            "%s, which says whose objects it borrows, cannot be "
		            "followed", file);
		return FALSE;
	}

	lines = g_strsplit(text, "\n", -1);
	for (i = 0; lines[i] != NULL; i++) {
		const gchar *entry = g_strstrip(lines[i]);
		g_autofree gchar *path = NULL;
		gchar *real;
		gboolean ok;

		if (*entry == '\0' || *entry == '#')
			continue;

		path = g_path_is_absolute(entry) ? g_strdup(entry)
			: g_build_filename(objects, entry, NULL);
		real = realpath(path, NULL);
		ok = real != NULL && is_an_object_store(real);

		if (!ok)
			g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_PERMISSION_DENIED,
			            "it borrows its objects from %s, which is not the "
			            "object store of a repository, so it was not opened",
			            entry);
		else if (!g_ptr_array_find_with_equal_func(stores, real,
		                                           g_str_equal, NULL)) {
			g_ptr_array_add(stores, g_strdup(real));
			ok = add_borrowed(real, depth + 1, stores, error);
		}

		free(real);
		if (!ok)
			return FALSE;
	}

	return TRUE;
}

/*
 * The Landlock ruleset for a reading run in @directory: read beneath it
 * and beneath its git common directory (a worktree's lives in the
 * operator's repository), write nowhere.  %NULL where the kernel cannot
 * confine, which is logged once and leaves the overrides as the guard.
 */
static ClawtGitConfine *
checkout_confine(
	const gchar         *directory,
	const gchar * const *extra_reads,
	gboolean             writes,
	gint64               deadline
){
	const gchar *args[] = { "rev-parse", "--path-format=absolute",
	                        "--git-dir", "--git-common-dir", NULL };
	static gsize warned = 0;
	g_autofree gchar *out = ask_git(directory, args, deadline);
	g_autoptr(GStrvBuilder) builder = g_strv_builder_new();
	g_auto(GStrv) roots = NULL;
	g_auto(GStrv) lines = NULL;
	g_autoptr(GError) local = NULL;
	ClawtGitConfine *confine;
	guint i;

	g_strv_builder_add(builder, directory);
	if (out != NULL) {
		lines = g_strsplit(g_strstrip(out), "\n", -1);
		for (i = 0; lines[i] != NULL; i++) {
			if (*lines[i] == '/')
				g_strv_builder_add(builder, lines[i]);
		}
	}
	for (i = 0; extra_reads != NULL && extra_reads[i] != NULL; i++)
		g_strv_builder_add(builder, extra_reads[i]);
	roots = g_strv_builder_end(builder);

	{
		const gchar *write_roots[] = { directory, NULL };

		confine = clawt_git_confine_new((const gchar * const *)roots,
		                                writes ? write_roots : NULL,
		                                &local);
	}
	if (confine == NULL && g_once_init_enter(&warned)) {
		g_message("task checkout: git in an agent's checkout runs "
		          "unconfined here (%s); its drivers are overridden by "
		          "name only", local->message);
		g_once_init_leave(&warned, 1);
	}

	return confine;
}

/*
 * One of the operator's own git files that git reads for every work
 * tree: core.excludesFile or core.attributesFile from the operator's
 * global configuration, or git's default for it under
 * $XDG_CONFIG_HOME/git (else ~/.config/git).  The file itself, symlinks
 * resolved, or %NULL when there is none.
 *
 * VENTURE #430: a confined git reads only beneath the checkout, so it
 * was refused ~/.config/git/ignore, and git 2.56 makes an unreadable
 * excludes file fatal ("cannot use ... as an exclude file").  Every
 * `git status` in every checkout failed on a machine that has the file,
 * and a failure read as "uncommitted changes": nothing was ever swept.
 * The tests never saw it because `make test` runs with a HOME that does
 * not exist.  So the file is named on the command line and granted to
 * the confinement by its real path -- read-only, and it is the
 * operator's own file, not the agent's.
 */
static gchar *
operator_git_file(
	const gchar *key,
	const gchar *xdg_name,
	gint64       deadline
){
	const gchar *args[] = { "config", "--global", "--type=path", "--get",
	                        key, NULL };
	g_autofree gchar *configured = ask_git("/", args, deadline);
	g_autofree gchar *candidate = NULL;
	gchar *real;

	if (configured != NULL && *g_strstrip(configured) != '\0') {
		candidate = g_steal_pointer(&configured);
	} else {
		const gchar *xdg = g_getenv("XDG_CONFIG_HOME");
		const gchar *home = g_getenv("HOME");

		if (xdg != NULL && *xdg != '\0')
			candidate = g_build_filename(xdg, "git", xdg_name, NULL);
		else if (home != NULL && *home != '\0')
			candidate = g_build_filename(home, ".config", "git", xdg_name,
			                             NULL);
	}

	if (candidate == NULL || !g_path_is_absolute(candidate))
		return NULL;

	real = realpath(candidate, NULL);

	if (real == NULL || !g_file_test(real, G_FILE_TEST_IS_REGULAR)) {
		free(real);
		return NULL;
	}

	{
		gchar *copy = g_strdup(real);

		free(real);
		return copy;
	}
}

static gboolean submodules_borrow(const gchar *directory, gint64 deadline);

/*
 * The argv and launcher for one git command in @directory.  A
 * CHECKOUT_READ run is hardened as above: the configuration, the filter
 * overrides and, where possible, the confinement; @out_confine keeps that
 * ruleset alive until the process has been spawned.  @borrowed is the
 * object stores it may read beside the repository's own, or %NULL.
 */
static GSubprocessLauncher *
prepare_git(
	const gchar          *directory,
	CheckoutRun           how,
	GPtrArray            *borrowed,
	const gchar * const  *args,
	GSubprocessFlags      flags,
	GPtrArray            *argv,
	gint64                deadline,
	ClawtGitConfine     **out_confine,
	GError              **error
){
	g_autoptr(GSubprocessLauncher) launcher = NULL;
	g_autoptr(GPtrArray) config = g_ptr_array_new_with_free_func(g_free);
	guint i;

	*out_confine = NULL;
	g_ptr_array_add(argv, (gpointer)"git");
	g_ptr_array_add(argv, (gpointer)"-C");
	g_ptr_array_add(argv, (gpointer)directory);
	for (i = 0; args[i] != NULL; i++) {
		g_ptr_array_add(argv, (gpointer)args[i]);

		/*
		 * A diff looks into every submodule for uncommitted work, only
		 * to print "-dirty", and fails when it cannot.  An agent is
		 * shown what a diff prints, so a store named by the agent is
		 * never opened for one: the look is left out instead, and the
		 * commit the submodule is at is still compared.
		 */
		if (i == 0 && how == CHECKOUT_READ && strcmp(args[0], "diff") == 0 &&
		    submodules_borrow(directory, deadline))
			g_ptr_array_add(argv, (gpointer)"--ignore-submodules=dirty");
	}
	g_ptr_array_add(argv, NULL);

	launcher = base_launcher(flags, how != CHECKOUT_PLAIN);

	/*
	 * Every run, a plain one too (VENTURE #846): the repository a plain
	 * run works in is named by whoever asked for the checkout, and
	 * clawtilla_delegate lets an agent name any directory -- one in its
	 * own workspace, whose .git/hooks/post-checkout, core.fsmonitor and
	 * filter.*.smudge it wrote.  `git worktree add` ran them as the
	 * daemon, outside the agent's box and its egress gate.  So no hook,
	 * no fsmonitor and no filter the repository defines runs from here;
	 * the operator's global filters (git-lfs) still do.
	 */
	for (i = 0; HARDENED_CONFIG[i] != NULL; i++)
		g_ptr_array_add(config, g_strdup(HARDENED_CONFIG[i]));

	{
		g_autoptr(GPtrArray) filters = checkout_filters(directory,
			deadline);
		static const gchar *const parts[] = { "clean", "smudge",
		                                      "process", NULL };

		for (i = 0; i < filters->len; i++) {
			guint j;

			for (j = 0; parts[j] != NULL; j++) {
				g_ptr_array_add(config, g_strdup_printf("filter.%s.%s",
					(const gchar *)g_ptr_array_index(filters, i),
					parts[j]));
				g_ptr_array_add(config, g_strdup(""));
			}
		}
	}

	if (how != CHECKOUT_PLAIN) {
		/*
		 * The operator's excludes and attributes (operator_git_file()).
		 * A changing run -- `git clean -X` -- does not take the
		 * operator's excludes: what it removes is what the repository
		 * itself calls build output, never a file only the operator's
		 * own list happens to hide.
		 */
		g_autofree gchar *excludes = (how == CHECKOUT_READ)
			? operator_git_file("core.excludesFile", "ignore", deadline)
			: NULL;
		g_autofree gchar *attributes = operator_git_file(
			"core.attributesFile", "attributes", deadline);
		const gchar *reads[3] = { NULL, NULL, NULL };
		g_autoptr(GPtrArray) reads_all = NULL;
		guint n = 0;

		g_ptr_array_add(config, g_strdup("core.excludesFile"));
		g_ptr_array_add(config, g_strdup(excludes != NULL ? excludes
		                                                  : "/dev/null"));
		g_ptr_array_add(config, g_strdup("core.attributesFile"));
		g_ptr_array_add(config, g_strdup(attributes != NULL ? attributes
		                                                    : "/dev/null"));
		if (excludes != NULL)
			reads[n++] = excludes;
		if (attributes != NULL)
			reads[n++] = attributes;
		reads_all = g_ptr_array_new();
		for (i = 0; i < n; i++)
			g_ptr_array_add(reads_all, (gpointer)reads[i]);
		for (i = 0; borrowed != NULL && i < borrowed->len; i++)
			g_ptr_array_add(reads_all, g_ptr_array_index(borrowed, i));
		g_ptr_array_add(reads_all, NULL);

		*out_confine = checkout_confine(directory,
		                                (const gchar * const *)
		                                reads_all->pdata,
		                                how == CHECKOUT_WRITE, deadline);
		if (*out_confine != NULL) {
			/* The operator's global configuration is outside the box. */
			g_subprocess_launcher_setenv(launcher, "GIT_CONFIG_GLOBAL",
			                             "/dev/null", TRUE);
			if (!clawt_git_confine_attach(*out_confine, launcher,
			                              error)) {
				g_clear_pointer(out_confine, clawt_git_confine_free);
				return NULL;
			}
		}
	}

	set_config(launcher, config);

	return g_steal_pointer(&launcher);
}

/*
 * One git command, run to completion; a CHECKOUT_READ one hardened as
 * above.  Nothing that could prompt or page.  Fails with what git said.
 */
static gboolean
run_git_how(
	const gchar         *directory,
	CheckoutRun          how,
	GPtrArray           *borrowed,
	const gchar * const *args,
	gint64               deadline,
	gchar              **out_stdout,
	GError             **error
){
	g_autoptr(GSubprocessLauncher) launcher = NULL;
	g_autoptr(GSubprocess) process = NULL;
	g_autoptr(GPtrArray) argv = g_ptr_array_new();
	g_autoptr(ClawtGitConfine) confine = NULL;
	g_autofree gchar *out = NULL;
	g_autofree gchar *err = NULL;

	launcher = prepare_git(directory, how, borrowed, args,
	                       G_SUBPROCESS_FLAGS_STDOUT_PIPE |
	                       G_SUBPROCESS_FLAGS_STDERR_PIPE,
	                       argv, deadline, &confine, error);
	if (launcher == NULL)
		return FALSE;

	process = g_subprocess_launcher_spawnv(launcher,
		(const gchar * const *)argv->pdata, error);

	if (process == NULL)
		return FALSE;

	if (!communicate_until(process, deadline, &out, &err, error))
		return FALSE;

	if (!g_subprocess_get_successful(process)) {
		g_autofree gchar *said = g_strstrip(g_strdup(err != NULL ? err : ""));

		g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_FAILED,
		            "git %s in %s failed: %s", args[0], directory,
		            *said != '\0' ? said : "no reason given");
		return FALSE;
	}

	if (out_stdout != NULL)
		*out_stdout = g_steal_pointer(&out);

	return TRUE;
}

/* A command that does not read the agent's work tree. */
static gboolean
run_git(
	const gchar         *directory,
	const gchar * const *args,
	gchar              **out_stdout,
	GError             **error
){
	return run_git_how(directory, CHECKOUT_PLAIN, NULL, args, 0, out_stdout,
	                   error);
}

/* A command that reads the agent's work tree (status, diff, ls-files). */
static gboolean
read_git(
	const gchar         *directory,
	const gchar * const *args,
	gchar              **out_stdout,
	GError             **error
){
	return run_git_how(directory, CHECKOUT_READ, NULL, args, 0, out_stdout,
	                   error);
}

static GPtrArray *populated_submodules(const gchar *directory, gint64 deadline,
                                       GError **error);
static gboolean submodule_is_elsewhere(const gchar *path);
static gchar *cap_diff_text(gchar *text, gsize max_bytes, gboolean *out_truncated);
static gchar *unquote_git_path(const gchar *text);

/* The stores the repository at @directory borrows from, added to @stores. */
static gboolean
add_borrowed_by(
	const gchar  *directory,
	gint64        deadline,
	GPtrArray    *stores,
	GError      **error
){
	const gchar *args[] = { "rev-parse", "--path-format=absolute",
	                        "--git-common-dir", NULL };
	g_autofree gchar *common = ask_git(directory, args, deadline);
	g_autofree gchar *objects = NULL;

	/* Without an answer git says what is wrong with the repository. */
	if (common == NULL || *g_strstrip(common) != '/')
		return TRUE;

	objects = g_build_filename(common, "objects", NULL);

	return add_borrowed(objects, 0, stores, error);
}

/*
 * The same for the populated submodules of @directory, and theirs: `git
 * status` runs a status in each of them, under the confinement of the
 * first.  A submodule git has a git directory of its own for, whose
 * alternates the repository's say nothing about (VENTURE #1077).
 */
static gboolean
add_borrowed_by_submodules(
	const gchar  *directory,
	guint         depth,
	gint64        deadline,
	GPtrArray    *stores,
	GError      **error
){
	g_autoptr(GPtrArray) submodules = NULL;
	guint i;

	if (depth >= BORROWED_DEPTH)
		return TRUE;

	/* As above: the status says why it cannot be read. */
	submodules = populated_submodules(directory, deadline, NULL);
	if (submodules == NULL)
		return TRUE;

	for (i = 0; i < submodules->len; i++) {
		g_autofree gchar *path = g_build_filename(directory,
			(const gchar *)g_ptr_array_index(submodules, i), NULL);

		if (!add_borrowed_by(path, deadline, stores, error) ||
		    !add_borrowed_by_submodules(path, depth + 1, deadline, stores,
		                                error))
			return FALSE;
	}

	return TRUE;
}

/* Whether a submodule of @directory borrows, or from what is no store. */
static gboolean
submodules_borrow(
	const gchar *directory,
	gint64       deadline
){
	g_autoptr(GPtrArray) stores = g_ptr_array_new_with_free_func(g_free);

	return !add_borrowed_by_submodules(directory, 0, deadline, stores,
	                                   NULL) ||
	       stores->len > 0;
}

/*
 * read_git() for a question whose answer stays with the daemon: it may
 * read the objects the repository borrows, and a status those of its
 * submodules.
 */
static gboolean
judge_git(
	const gchar         *directory,
	const gchar * const *args,
	gint64               deadline,
	gchar              **out_stdout,
	GError             **error
){
	g_autoptr(GPtrArray) stores = g_ptr_array_new_with_free_func(g_free);

	if (!add_borrowed_by(directory, deadline, stores, error))
		return FALSE;

	if (strcmp(args[0], "status") == 0 &&
	    !add_borrowed_by_submodules(directory, 0, deadline, stores, error))
		return FALSE;

	return run_git_how(directory, CHECKOUT_READ, stores, args, deadline,
	                   out_stdout, error);
}

/* One non-blocking read.  0 is "nothing ready" or, with @done, EOF. */
static gssize
read_ready(
	GInputStream *stream,
	guint8       *buf,
	gsize         len,
	gboolean     *done,
	GError      **error
){
	gssize n;
	GError *local = NULL;

	n = g_pollable_input_stream_read_nonblocking(
		G_POLLABLE_INPUT_STREAM(stream), buf, len, NULL, &local);

	if (n == 0) {
		*done = TRUE;
		return 0;
	}

	if (n > 0)
		return n;

	if (g_error_matches(local, G_IO_ERROR, G_IO_ERROR_WOULD_BLOCK)) {
		g_error_free(local);
		return 0;
	}

	g_propagate_error(error, local);

	return -1;
}

/*
 * git's stdout, read until @hard_bytes and then killed, so a huge diff
 * cannot sit in the pipe until the process exits.  @out_kept is the
 * first @keep_bytes, cut on a newline.  When more than that was read,
 * @out_full is everything that was kept (up to @hard_bytes).
 */
static gboolean
run_git_stream(
	const gchar         *directory,
	const gchar * const *args,
	gsize                keep_bytes,
	gsize                hard_bytes,
	gchar              **out_kept,
	gchar              **out_full,
	gboolean            *out_truncated,
	GError             **error
){
	g_autoptr(GSubprocessLauncher) launcher = NULL;
	g_autoptr(GSubprocess) process = NULL;
	g_autoptr(GPtrArray) argv = g_ptr_array_new();
	g_autoptr(ClawtGitConfine) confine = NULL;
	g_autoptr(GByteArray) all = NULL;
	g_autoptr(GByteArray) err_bytes = NULL;
	GInputStream *stdout_pipe;
	GInputStream *stderr_pipe;
	guint8 buf[8192];
	gboolean out_done;
	gboolean err_done;
	gboolean hit_hard;
	gchar *text;
	gsize length;
	gint out_fd;
	gint err_fd;

	if (out_truncated != NULL)
		*out_truncated = FALSE;

	if (out_full != NULL)
		*out_full = NULL;

	if (keep_bytes < 1024)
		keep_bytes = 1024;

	if (hard_bytes < keep_bytes)
		hard_bytes = keep_bytes;

	launcher = prepare_git(directory, CHECKOUT_READ, NULL, args,
	                       G_SUBPROCESS_FLAGS_STDOUT_PIPE |
	                       G_SUBPROCESS_FLAGS_STDERR_PIPE,
	                       argv, 0, &confine, error);
	if (launcher == NULL)
		return FALSE;
	process = g_subprocess_launcher_spawnv(launcher,
		(const gchar * const *)argv->pdata, error);

	if (process == NULL)
		return FALSE;

	stdout_pipe = g_subprocess_get_stdout_pipe(process);
	stderr_pipe = g_subprocess_get_stderr_pipe(process);
	out_fd = g_unix_input_stream_get_fd(G_UNIX_INPUT_STREAM(stdout_pipe));
	err_fd = g_unix_input_stream_get_fd(G_UNIX_INPUT_STREAM(stderr_pipe));
	all = g_byte_array_new();
	err_bytes = g_byte_array_new();
	out_done = FALSE;
	err_done = FALSE;
	hit_hard = FALSE;

	while (!out_done && !hit_hard) {
		gssize n;
		struct pollfd fds[2];
		gint ready;

		n = read_ready(stdout_pipe, buf, sizeof buf, &out_done, error);

		if (n < 0) {
			g_subprocess_force_exit(process);
			g_subprocess_wait(process, NULL, NULL);
			return FALSE;
		}

		if (n > 0) {
			gsize take = (gsize)n;

			if (all->len + take >= hard_bytes) {
				take = hard_bytes - all->len;
				hit_hard = TRUE;
			}

			if (take > 0)
				g_byte_array_append(all, buf, (guint)take);
		}

		/*
		 * Always read, and kept only up to 64 KiB: git warns once per
		 * file about line endings, and a stderr nobody reads any more
		 * fills its pipe, which stops git -- and this wait -- for ever
		 * (VENTURE #1002).
		 */
		if (!err_done) {
			gssize e = read_ready(stderr_pipe, buf, sizeof buf, &err_done,
			                      NULL);

			if (e < 0)
				err_done = TRUE;
			else if (e > 0 && err_bytes->len < 65536)
				g_byte_array_append(err_bytes, buf,
					(guint)MIN((gsize)e,
					           (gsize)(65536 - err_bytes->len)));
		}

		if (hit_hard || out_done)
			break;

		/* A closed stderr is always ready: polling it would spin. */
		fds[0].fd = out_fd;
		fds[0].events = POLLIN;
		fds[1].fd = err_done ? -1 : err_fd;
		fds[1].events = POLLIN;
		ready = poll(fds, 2, 1000);
		(void)ready;
	}

	if (hit_hard)
		g_subprocess_force_exit(process);

	g_subprocess_wait(process, NULL, NULL);

	if (!hit_hard && !g_subprocess_get_successful(process)) {
		g_autofree gchar *said = NULL;

		g_byte_array_append(err_bytes, (const guint8 *)"", 1);
		said = g_strstrip(g_strdup((gchar *)err_bytes->data));
		g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_FAILED,
		            "git %s in %s failed: %s", args[0], directory,
		            said != NULL && *said != '\0' ? said
		                                          : "no reason given");
		return FALSE;
	}

	/*
	 * A diff is the bytes of somebody's files, in whatever encoding they
	 * are, and every reader puts it in a JSON frame or a message: one
	 * Latin-1 line made the whole reply one no client could parse
	 * (VENTURE #1001).  Made valid here, where the bytes come in, not at
	 * each reader.
	 */
	text = (all->len > 0)
		? g_utf8_make_valid((const gchar *)all->data, (gssize)all->len)
		: g_strdup("");
	length = strlen(text);

	if (length > keep_bytes || hit_hard) {
		if (out_full != NULL)
			*out_full = g_strdup(text);

		if (out_truncated != NULL)
			*out_truncated = TRUE;

		text = cap_diff_text(text, keep_bytes, NULL);
	}

	if (out_kept != NULL)
		*out_kept = text;
	else
		g_free(text);

	return TRUE;
}

/* `git rev-parse --verify <ref>^{commit}`: the commit a ref names. */
static gchar *
resolve_commit(
	const gchar  *directory,
	const gchar  *ref,
	GError      **error
){
	g_autofree gchar *spec = g_strdup_printf("%s^{commit}", ref);
	const gchar *args[] = { "rev-parse", "--verify", "--quiet", spec, NULL };
	g_autofree gchar *out = NULL;

	if (!run_git(directory, args, &out, error))
		return NULL;

	return g_strstrip(g_steal_pointer(&out));
}

/*
 * The submodules of a fresh clone, cloned from the operator's own copies
 * rather than from the network (VENTURE #430: up to 850 MiB of deps/ per
 * checkout, fetched again for every task).  For each top-level submodule
 * the operator's repository has a git directory for, holding the commit
 * the clone's gitlink names: point the clone's submodule url at that
 * directory, `git submodule update --init` it -- a local clone, which
 * hard-links the objects -- and `git submodule sync` the url back to the
 * one in .gitmodules, so the agent's own fetches inside its computer
 * reach the real remote and never a host path it cannot see.  Nested
 * submodules, and any whose commit the operator does not have, are left
 * for the agent to initialise as before.  Failures are logged and leave
 * that submodule uninitialised, never the checkout unmade.
 *
 * Only for a clone: in a worktree, `submodule init` writes the url into
 * the configuration shared with the operator's repository.
 */
static void
populate_submodules_from(
	const gchar *top,
	const gchar *destination
){
	const gchar *where[] = { "rev-parse", "--absolute-git-dir", NULL };
	const gchar *names[] = { "config", "-f", ".gitmodules", "--get-regexp",
	                         "^submodule\\..*\\.path$", NULL };
	const gchar *stage[] = { "ls-files", "--stage", NULL };
	g_autofree gchar *operator_git = NULL;
	g_autofree gchar *listed = NULL;
	g_autofree gchar *staged = NULL;
	g_autoptr(GHashTable) commits = NULL;
	g_auto(GStrv) lines = NULL;
	guint populated = 0;
	guint i;

	if (!run_git(top, where, &operator_git, NULL) ||
	    !run_git(destination, names, &listed, NULL) ||
	    !run_git(destination, stage, &staged, NULL))
		return;
	g_strstrip(operator_git);

	/* path -> the commit the clone's gitlink names */
	commits = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_free);
	lines = g_strsplit(staged, "\n", -1);
	for (i = 0; lines[i] != NULL; i++) {
		g_auto(GStrv) fields = NULL;
		const gchar *tab = strchr(lines[i], '\t');

		if (!g_str_has_prefix(lines[i], "160000 ") || tab == NULL)
			continue;
		fields = g_strsplit(lines[i], " ", 3);
		if (g_strv_length(fields) >= 2)
			g_hash_table_replace(commits, unquote_git_path(tab + 1),
			                     g_strdup(fields[1]));
	}
	g_clear_pointer(&lines, g_strfreev);

	lines = g_strsplit(listed, "\n", -1);
	for (i = 0; lines[i] != NULL; i++) {
		const gchar *space = strchr(lines[i], ' ');
		g_autofree gchar *name = NULL;
		g_autofree gchar *module = NULL;
		g_autofree gchar *objects = NULL;
		g_autofree gchar *url_key = NULL;
		g_autofree gchar *spec = NULL;
		g_autoptr(GError) error = NULL;
		const gchar *path;
		const gchar *commit;

		if (!g_str_has_prefix(lines[i], "submodule.") || space == NULL ||
		    space - lines[i] <= (gssize)strlen("submodule..path"))
			continue;

		name = g_strndup(lines[i] + strlen("submodule."),
		                 (gsize)(space - lines[i]) - strlen("submodule.") -
		                 strlen(".path"));
		path = space + 1;
		commit = g_hash_table_lookup(commits, path);
		module = g_build_filename(operator_git, "modules", name, NULL);
		objects = g_build_filename(module, "objects", NULL);

		/* A name like ../../x must not lead out of .git/modules. */
		if (commit == NULL || strstr(name, "..") != NULL ||
		    !g_file_test(objects, G_FILE_TEST_IS_DIR))
			continue;

		spec = g_strconcat(commit, "^{commit}", NULL);
		{
			const gchar *has[] = { "cat-file", "-e", spec, NULL };

			if (!run_git(module, has, NULL, NULL))
				continue;
		}

		url_key = g_strconcat("submodule.", name, ".url", NULL);
		{
			const gchar *set_url[] = { "config", url_key, module, NULL };
			const gchar *update[] = { "-c", "protocol.file.allow=always",
			                          "submodule", "--quiet", "update",
			                          "--init", "--", path, NULL };
			const gchar *sync[] = { "submodule", "--quiet", "sync", "--",
			                        path, NULL };

			if (!run_git(destination, set_url, NULL, &error) ||
			    !run_git(destination, update, NULL, &error)) {
				const gchar *deinit[] = { "submodule", "--quiet", "deinit",
				                          "-f", "--", path, NULL };

				g_message("checkout %s: submodule %s left for the agent "
				          "to initialise: %s", destination, path,
				          error != NULL ? error->message : "no reason");
				run_git(destination, deinit, NULL, NULL);
				continue;
			}

			if (!run_git(destination, sync, NULL, &error))
				g_warning("checkout %s: submodule %s still names the "
				          "operator's copy as its url: %s", destination,
				          path, error->message);
			populated++;
		}
	}

	if (populated > 0)
		g_debug("checkout %s: %u submodules cloned from %s", destination,
		        populated, operator_git);
}

gboolean
clawt_task_checkout_create(
	const gchar        *repository,
	const gchar        *base,
	const gchar        *destination,
	const gchar        *branch,
	ClawtCheckoutMode   mode,
	gchar             **out_base,
	GError            **error
){
	return clawt_task_checkout_create_full(repository, base, destination,
	                                       branch, mode, TRUE, out_base,
	                                       error);
}

static gboolean create_checkout(const gchar *repository, const gchar *base,
                                const gchar *destination, const gchar *branch,
                                ClawtCheckoutMode mode, gboolean share_objects,
                                gboolean populate_submodules,
                                gchar **out_base, GError **error);

gboolean
clawt_task_checkout_create_full(
	const gchar        *repository,
	const gchar        *base,
	const gchar        *destination,
	const gchar        *branch,
	ClawtCheckoutMode   mode,
	gboolean            share_objects,
	gchar             **out_base,
	GError            **error
){
	return create_checkout(repository, base, destination, branch, mode,
	                       share_objects, TRUE, out_base, error);
}

static gboolean
create_checkout(
	const gchar        *repository,
	const gchar        *base,
	const gchar        *destination,
	const gchar        *branch,
	ClawtCheckoutMode   mode,
	gboolean            share_objects,
	gboolean            populate_submodules,
	gchar             **out_base,
	GError            **error
){
	g_autofree gchar *commit = NULL;
	g_autofree gchar *top = NULL;
	g_autofree gchar *parent = NULL;

	g_return_val_if_fail(repository != NULL, FALSE);
	g_return_val_if_fail(destination != NULL, FALSE);
	g_return_val_if_fail(branch != NULL, FALSE);

	if (g_file_test(destination, G_FILE_TEST_EXISTS)) {
		g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_INVALID_ARGUMENT,
		            "%s already exists; a checkout is only ever made fresh",
		            destination);
		return FALSE;
	}

	/*
	 * Where the work starts, pinned to a commit: a branch name moves, and
	 * a diff against a moving base would show other people's work as this
	 * task's.
	 */
	{
		const gchar *args[] = { "rev-parse", "--show-toplevel", NULL };

		if (!run_git(repository, args, &top, error))
			return FALSE;
		g_strstrip(top);
	}

	commit = resolve_commit(top, (base != NULL && *base != '\0') ? base
	                                                             : "HEAD",
	                        error);
	if (commit == NULL)
		return FALSE;

	parent = g_path_get_dirname(destination);
	if (g_mkdir_with_parents(parent, 0700) != 0) {
		g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_FAILED,
		            "cannot make %s: %s", parent, g_strerror(errno));
		return FALSE;
	}

	switch (mode) {
	case CLAWT_CHECKOUT_WORKTREE: {
		/*
		 * A worktree is recorded in the operator's repository (its
		 * .git/worktrees, and the branch in its refs), so it is made
		 * only where it cannot reach the operator's own checkout: a new
		 * branch, never one that exists -- which would also be one
		 * checked out somewhere, perhaps in the operator's own tree --
		 * never --force, and never inside the operator's work tree.
		 * `git worktree add -b` alone refuses an existing branch; this
		 * says so before git is asked, in words about the task.
		 */
		g_autofree gchar *ref = g_strconcat("refs/heads/", branch, NULL);
		const gchar *exists[] = { "rev-parse", "--verify", "--quiet", ref,
		                          NULL };
		const gchar *args[] = { "worktree", "add", "-b", branch,
		                        destination, commit, NULL };
		g_autofree gchar *real_parent = realpath(parent, NULL);
		g_autofree gchar *real_top = realpath(top, NULL);

		if (real_parent != NULL && real_top != NULL &&
		    clawt_path_is_within(real_parent, real_top)) {
			g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_INVALID_ARGUMENT,
			            "%s is inside the repository's own work tree %s; "
			            "a task's worktree is never made there",
			            destination, real_top);
			return FALSE;
		}

		if (run_git(top, exists, NULL, NULL)) {
			g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_INVALID_ARGUMENT,
			            "branch %s already exists in %s; a task's worktree "
			            "is only ever made on a new branch of its own, so "
			            "it can never be one somebody has checked out",
			            branch, top);
			return FALSE;
		}

		if (!run_git(top, args, NULL, error))
			return FALSE;
		break;
	}

	case CLAWT_CHECKOUT_CLONE: {
		/*
		 * A self-contained repository, and the new branch made in the
		 * clone, from the pinned commit, not from whatever the clone
		 * checked out.  --local hard-links the objects, which costs
		 * nothing when the assignee could write the repository anyway;
		 * for one that must not (a rehearsal's copy, whose box can
		 * write its clone), --no-hardlinks copies them, so a rewrite in
		 * place cannot reach the live repository.
		 */
		const gchar *clone[] = { "clone", "--quiet", "--local",
		                         "--no-checkout", top, destination, NULL,
		                         NULL };

		if (!share_objects) {
			clone[3] = "--no-hardlinks";
			clone[4] = "--no-checkout";
			clone[5] = top;
			clone[6] = destination;
		}
		const gchar *checkout[] = { "checkout", "--quiet", "-b", branch,
		                            commit, NULL };

		if (!run_git(parent, clone, NULL, error))
			return FALSE;

		if (!run_git(destination, checkout, NULL, error))
			return FALSE;

		/* Never for a rehearsal's copy, which shares no file. */
		if (share_objects && populate_submodules)
			populate_submodules_from(top, destination);
		break;
	}

	case CLAWT_CHECKOUT_NONE:
	default:
		g_set_error_literal(error, CLAWT_ERROR,
		                    CLAWT_ERROR_INVALID_ARGUMENT,
		                    "no checkout shape was chosen");
		return FALSE;
	}

	if (out_base != NULL)
		*out_base = g_steal_pointer(&commit);

	return TRUE;
}

/*
 * Whether @destination is a linked worktree of @repository: its git
 * common directory is the repository's, and its git directory is not
 * (that is the repository's own work tree).  Asked of the checkout with
 * a hardened read, since the agent writes it.
 */
static gboolean
checkout_is_linked_worktree(
	const gchar  *repository,
	const gchar  *destination,
	GError      **error
){
	const gchar *args[] = { "rev-parse", "--path-format=absolute",
	                        "--git-common-dir", "--git-dir", NULL };
	g_autofree gchar *theirs = NULL;
	g_autofree gchar *ours = NULL;
	g_auto(GStrv) their_lines = NULL;
	g_auto(GStrv) our_lines = NULL;
	gchar *a;
	gchar *b;
	gchar *c;
	gboolean linked;

	/*
	 * The checkout is asked with ask_git(): hardened, and like the two
	 * questions every reading run asks first, it reads no work tree and
	 * starts no driver.
	 */
	if (!run_git(repository, args, &ours, error))
		return FALSE;

	theirs = ask_git(destination, args, 0);
	if (theirs == NULL) {
		g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_FAILED,
		            "git could not say where %s keeps its repository; "
		            "refusing to remove it", destination);
		return FALSE;
	}

	our_lines = g_strsplit(g_strstrip(ours), "\n", -1);
	their_lines = g_strsplit(g_strstrip(theirs), "\n", -1);

	if (g_strv_length(our_lines) < 1 || g_strv_length(their_lines) < 2) {
		g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_FAILED,
		            "git did not say where %s keeps its repository",
		            destination);
		return FALSE;
	}

	a = realpath(our_lines[0], NULL);
	b = realpath(their_lines[0], NULL);
	c = realpath(their_lines[1], NULL);
	linked = a != NULL && b != NULL && c != NULL && strcmp(a, b) == 0 &&
	         strcmp(b, c) != 0;
	free(a);
	free(b);
	free(c);

	if (!linked)
		g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_INVALID_ARGUMENT,
		            "%s is not a linked worktree of %s; refusing to remove "
		            "it with git worktree remove", destination, repository);

	return linked;
}

/*
 * Whether @repository's copy of @branch, if it has one, is a commit the
 * clone's branch has or once had: behind it, or a tip it amended or
 * rebased away (its reflog).  Anything else was made in the repository.
 */
static gboolean
clone_had_branch_tip(
	const gchar  *repository,
	const gchar  *destination,
	const gchar  *branch,
	GError      **error
){
	g_autofree gchar *ref = g_strconcat("refs/heads/", branch, NULL);
	g_autofree gchar *tip = resolve_commit(repository, ref, NULL);
	const gchar *behind[] = { "merge-base", "--is-ancestor", tip, ref,
	                          NULL };
	const gchar *once[] = { "reflog", "show", "--format=%H", ref, NULL };
	g_autofree gchar *listed = NULL;

	if (tip == NULL)
		return TRUE;

	if (judge_git(destination, behind, 0, NULL, NULL))
		return TRUE;

	if (judge_git(destination, once, 0, &listed, NULL) && listed != NULL &&
	    strstr(listed, tip) != NULL)
		return TRUE;

	g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_INVALID_ARGUMENT,
	            "branch %s in %s has commits the checkout does not, and "
	            "removing the checkout would put the checkout's copy in "
	            "their place; move them to another branch there first",
	            branch, repository);
	return FALSE;
}

/* Every object name one of @repository's refs points at. */
static GHashTable *
ref_objects(
	const gchar *repository
){
	const gchar *args[] = { "for-each-ref", "--format=%(objectname)", NULL };
	GHashTable *objects = g_hash_table_new_full(g_str_hash, g_str_equal,
	                                            g_free, NULL);
	g_autofree gchar *out = NULL;
	g_auto(GStrv) lines = NULL;
	guint i;

	if (!run_git(repository, args, &out, NULL) || out == NULL)
		return objects;

	lines = g_strsplit(out, "\n", -1);
	for (i = 0; lines[i] != NULL; i++)
		if (*lines[i] != '\0')
			g_hash_table_add(objects, g_strdup(lines[i]));

	return objects;
}

/* Refs asked about one git at a time; more than this is not guessed at. */
#define UNKEPT_REFS_MAX (64)

gboolean
clawt_task_checkout_find_unkept(
	const gchar        *repository,
	const gchar        *destination,
	const gchar        *branch,
	ClawtCheckoutMode   mode,
	gchar             **out_what,
	GError            **error
){
	g_autofree gchar *ref = NULL;
	const gchar *refs[] = { "for-each-ref",
	                        "--format=%(objectname) %(refname)",
	                        "refs/heads", "refs/tags", "refs/stash", NULL };
	const gchar *head[] = { "rev-parse", "--verify", "--quiet",
	                        "HEAD^{commit}", NULL };
	g_autofree gchar *at = NULL;
	g_autoptr(GString) tips = g_string_new(NULL);
	g_autoptr(GHashTable) kept = NULL;
	g_autoptr(GPtrArray) lost = g_ptr_array_new_with_free_func(g_free);
	g_autoptr(GPtrArray) submodules = NULL;
	g_auto(GStrv) lines = NULL;
	guint asked = 0;
	guint i;

	g_return_val_if_fail(repository != NULL, FALSE);
	g_return_val_if_fail(destination != NULL, FALSE);
	g_return_val_if_fail(branch != NULL, FALSE);
	g_return_val_if_fail(out_what != NULL, FALSE);

	*out_what = NULL;
	ref = g_strconcat("refs/heads/", branch, NULL);

	/*
	 * A clone is a repository of its own: every branch, tag and stash in
	 * it goes with it.  A worktree's are the operator's repository's
	 * already, and only a detached HEAD is its own.
	 */
	if (mode == CLAWT_CHECKOUT_CLONE) {
		g_autofree gchar *listed = NULL;

		if (!judge_git(destination, refs, 0, &listed, error))
			return FALSE;
		g_string_append(tips, listed);
	}

	/* No HEAD commit is a checkout with nothing committed: nothing lost. */
	if (judge_git(destination, head, 0, &at, NULL) && at != NULL)
		g_string_append_printf(tips, "%s HEAD\n", g_strstrip(at));

	kept = ref_objects(repository);
	lines = g_strsplit(tips->str, "\n", -1);

	for (i = 0; lines[i] != NULL && lost->len < 3; i++) {
		gchar *name = strchr(lines[i], ' ');
		const gchar *sha = lines[i];
		const gchar *there[] = { "for-each-ref", "--count=1", "--contains",
		                         NULL, NULL };
		const gchar *here[] = { "for-each-ref", "--count=1", "--contains",
		                        NULL, ref, "refs/remotes", NULL };
		g_autofree gchar *found = NULL;
		g_autofree gchar *also = NULL;

		if (name == NULL)
			continue;
		*name++ = '\0';

		/* The task's own branch is what a removal fetches back. */
		if (strcmp(name, ref) == 0) {
			g_hash_table_add(kept, g_strdup(sha));
			continue;
		}

		if (g_hash_table_contains(kept, sha))
			continue;

		if (++asked > UNKEPT_REFS_MAX) {
			g_ptr_array_add(lost, g_strdup("more branches and tags than "
			                               "can be checked"));
			break;
		}

		/* On the task's branch, or on a remote the clone knows. */
		here[3] = sha;
		if (mode == CLAWT_CHECKOUT_CLONE &&
		    judge_git(destination, here, 0, &found, NULL) && found != NULL &&
		    *g_strstrip(found) != '\0')
			continue;

		/* On any ref of the operator's repository. */
		there[3] = sha;
		if (run_git(repository, there, &also, NULL) && also != NULL &&
		    *g_strstrip(also) != '\0')
			continue;

		if (strcmp(name, "HEAD") == 0)
			g_ptr_array_add(lost, g_strdup("a detached HEAD"));
		else if (strcmp(name, "refs/stash") == 0)
			g_ptr_array_add(lost, g_strdup("a stash"));
		else if (g_str_has_prefix(name, "refs/heads/"))
			g_ptr_array_add(lost, g_strdup_printf("branch %s",
				name + strlen("refs/heads/")));
		else
			g_ptr_array_add(lost, g_strdup_printf("tag %s",
				g_str_has_prefix(name, "refs/tags/")
					? name + strlen("refs/tags/") : name));

		/* HEAD on a branch already named is that branch. */
		g_hash_table_add(kept, g_strdup(sha));
	}

	/* A submodule's git directory goes with the checkout in either shape. */
	submodules = populated_submodules(destination, 0, error);
	if (submodules == NULL)
		return FALSE;

	for (i = 0; i < submodules->len && lost->len < 3; i++) {
		const gchar *relative = g_ptr_array_index(submodules, i);
		g_autofree gchar *path = g_build_filename(destination, relative,
		                                          NULL);

		if (!submodule_is_elsewhere(path))
			g_ptr_array_add(lost, g_strdup_printf("submodule %s",
			                                      relative));
	}

	if (lost->len > 0) {
		g_autofree gchar *raw = NULL;

		g_ptr_array_add(lost, NULL);
		raw = g_strjoinv(", ", (gchar **)lost->pdata);
		*out_what = g_utf8_make_valid(raw, -1);
	}

	return TRUE;
}

gboolean
clawt_task_checkout_remove(
	const gchar        *repository,
	const gchar        *root,
	const gchar        *destination,
	const gchar        *branch,
	ClawtCheckoutMode   mode,
	GError            **error
){
	g_return_val_if_fail(repository != NULL, FALSE);
	g_return_val_if_fail(root != NULL, FALSE);
	g_return_val_if_fail(destination != NULL, FALSE);
	g_return_val_if_fail(branch != NULL, FALSE);

	if (!clawt_path_is_within(destination, root)) {
		g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_INVALID_ARGUMENT,
		            "%s is not inside %s; refusing to remove it",
		            destination, root);
		return FALSE;
	}

	if (!g_file_test(destination, G_FILE_TEST_IS_DIR)) {
		/* Already gone: a worktree's record may still need pruning. */
		if (mode == CLAWT_CHECKOUT_WORKTREE) {
			const gchar *args[] = { "worktree", "prune", NULL };

			run_git(repository, args, NULL, NULL);
		}

		return TRUE;
	}

	if (mode == CLAWT_CHECKOUT_WORKTREE) {
		const gchar *args[] = { "worktree", "remove", "--force",
		                        destination, NULL };
		const gchar *prune[] = { "worktree", "prune", NULL };

		/*
		 * Only a linked worktree of this repository is removed with
		 * `git worktree remove`, which also takes its record out of the
		 * repository's .git/worktrees -- never a deletion of the
		 * directory, which would leave the record behind.  And never the
		 * repository's own work tree: --force would take its
		 * uncommitted work with it.  The branch stays.
		 */
		if (!checkout_is_linked_worktree(repository, destination, error))
			return FALSE;

		if (!run_git(repository, args, NULL, error))
			return FALSE;

		run_git(repository, prune, NULL, NULL);
		return TRUE;
	}

	/*
	 * A clone's commits live only in the clone until they are fetched
	 * back.  `+` because the clone may have rewritten what an earlier
	 * fetch left there; refused outright if it cannot be fetched, since
	 * then the delete would be the only copy going.
	 */
	{
		g_autofree gchar *refspec = g_strdup_printf("+%s:%s", branch, branch);
		const gchar *fetch[] = { "fetch", "--quiet", destination, refspec,
		                         NULL };

		/*
		 * The branch is this task's, but the repository is the
		 * operator's, and `+` would take a commit they made on it there
		 * (VENTURE #1002).
		 */
		if (!clone_had_branch_tip(repository, destination, branch, error))
			return FALSE;

		if (!run_git(repository, fetch, NULL, error))
			return FALSE;

		return clawt_remove_tree(destination, root, error);
	}
}

ClawtCheckoutStatus
clawt_task_checkout_status(
	const gchar  *destination,
	GError      **error
){
	/*
	 * --ignore-submodules=none: a submodule's own uncommitted work is
	 * work too, whatever the repository's .gitmodules says to hide.  An
	 * uninitialised submodule is an empty directory and says nothing.
	 */
	const gchar *args[] = { "status", "--porcelain",
	                        "--ignore-submodules=none", NULL };
	g_autofree gchar *out = NULL;

	g_return_val_if_fail(destination != NULL, CLAWT_CHECKOUT_STATUS_UNKNOWN);

	if (!judge_git(destination, args, 0, &out, error))
		return CLAWT_CHECKOUT_STATUS_UNKNOWN;

	return (*g_strstrip(out) != '\0') ? CLAWT_CHECKOUT_STATUS_DIRTY
	                                   : CLAWT_CHECKOUT_STATUS_CLEAN;
}

gboolean
clawt_task_checkout_is_dirty(
	const gchar *destination
){
	g_autoptr(GError) error = NULL;
	ClawtCheckoutStatus status;

	status = clawt_task_checkout_status(destination, &error);

	/*
	 * Still TRUE, the safe answer for a caller deciding whether to
	 * delete -- but said, with git's own words and the path.  Before
	 * VENTURE #430 the failure was dropped here, and a checkout git
	 * could not read stayed on disk for ever as "uncommitted changes".
	 */
	if (status == CLAWT_CHECKOUT_STATUS_UNKNOWN)
		g_warning("task checkout %s: could not tell whether it is clean: "
		          "%s", destination,
		          error != NULL ? error->message : "no reason given");

	return status != CLAWT_CHECKOUT_STATUS_CLEAN;
}

/* ── Tidying a finished checkout (VENTURE #430) ─────────────────── */

/* A changing command in @directory, confined to write only beneath it. */
static gboolean
write_git(
	const gchar         *directory,
	const gchar * const *args,
	gchar              **out_stdout,
	GError             **error
){
	return run_git_how(directory, CHECKOUT_WRITE, NULL, args, 0, out_stdout,
	                   error);
}

/*
 * A path as git prints it: bare, or -- for a name with unusual bytes,
 * under core.quotePath -- in double quotes with C escapes.
 */
static gchar *
unquote_git_path(
	const gchar *text
){
	gsize length = strlen(text);

	if (length >= 2 && text[0] == '"' && text[length - 1] == '"') {
		g_autofree gchar *inner = g_strndup(text + 1, length - 2);

		return g_strcompress(inner);
	}

	return g_strdup(text);
}

/*
 * The submodule paths of the repository at @directory -- its gitlinks,
 * mode 160000 in the index -- that are populated: something there has a
 * .git of its own.
 */
static GPtrArray *
populated_submodules(
	const gchar  *directory,
	gint64        deadline,
	GError      **error
){
	const gchar *args[] = { "ls-files", "--stage", NULL };
	g_autofree gchar *out = NULL;
	g_autoptr(GPtrArray) paths = g_ptr_array_new_with_free_func(g_free);
	g_auto(GStrv) lines = NULL;
	guint i;

	if (!run_git_how(directory, CHECKOUT_READ, NULL, args, deadline, &out,
	                 error))
		return NULL;

	lines = g_strsplit(out, "\n", -1);
	for (i = 0; lines[i] != NULL; i++) {
		const gchar *tab = strchr(lines[i], '\t');
		g_autofree gchar *path = NULL;
		g_autofree gchar *dotgit = NULL;

		if (!g_str_has_prefix(lines[i], "160000 ") || tab == NULL)
			continue;

		path = unquote_git_path(tab + 1);
		dotgit = g_build_filename(directory, path, ".git", NULL);

		if (g_file_test(dotgit, G_FILE_TEST_EXISTS))
			g_ptr_array_add(paths, g_steal_pointer(&path));
	}

	return g_steal_pointer(&paths);
}

/*
 * `git clean -fdX` in @directory and, recursively, in every populated
 * submodule: a nested repository's ignored build output is not reached
 * by the outer clean.  The dry run first, so the size of what goes is
 * measured on what git named rather than on two walks of the whole
 * tree, and nothing runs at all where nothing is ignored.
 */
static gboolean
clean_level(
	const gchar  *directory,
	guint64      *freed,
	guint        *paths,
	GError      **error
){
	const gchar *dry[] = { "clean", "-ndX", NULL };
	const gchar *real[] = { "clean", "-fdX", NULL };
	g_autofree gchar *listed = NULL;
	g_autoptr(GPtrArray) submodules = NULL;
	g_auto(GStrv) lines = NULL;
	gboolean any = FALSE;
	guint i;

	if (!write_git(directory, dry, &listed, error))
		return FALSE;

	lines = g_strsplit(listed != NULL ? listed : "", "\n", -1);
	for (i = 0; lines[i] != NULL; i++) {
		g_autofree gchar *name = NULL;
		g_autofree gchar *path = NULL;

		if (!g_str_has_prefix(lines[i], "Would remove "))
			continue;

		name = unquote_git_path(lines[i] + strlen("Would remove "));
		path = g_build_filename(directory, name, NULL);
		*freed += clawt_disk_usage(path, NULL);
		(*paths)++;
		any = TRUE;
	}

	if (any && !write_git(directory, real, NULL, error))
		return FALSE;

	submodules = populated_submodules(directory, 0, error);
	if (submodules == NULL)
		return FALSE;

	for (i = 0; i < submodules->len; i++) {
		g_autofree gchar *inner = g_build_filename(directory,
			(const gchar *)g_ptr_array_index(submodules, i), NULL);

		if (!clean_level(inner, freed, paths, error))
			return FALSE;
	}

	return TRUE;
}

gboolean
clawt_task_checkout_clean_ignored(
	const gchar  *destination,
	guint64      *out_freed,
	guint        *out_paths,
	GError      **error
){
	guint64 freed = 0;
	guint paths = 0;
	gboolean ok;

	g_return_val_if_fail(destination != NULL, FALSE);

	ok = clean_level(destination, &freed, &paths, error);

	if (out_freed != NULL)
		*out_freed = freed;
	if (out_paths != NULL)
		*out_paths = paths;

	return ok;
}

/* @directory's own git directory, absolute and canonical; %NULL on failure. */
static gchar *
absolute_git_dir(
	const gchar  *directory,
	GError      **error
){
	const gchar *args[] = { "rev-parse", "--absolute-git-dir", NULL };
	g_autofree gchar *out = NULL;
	gchar *real;
	gchar *copy;

	if (!read_git(directory, args, &out, error))
		return NULL;

	g_strstrip(out);
	real = realpath(out, NULL);
	if (real == NULL) {
		g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_FAILED,
		            "git directory %s of %s: %s", out, directory,
		            g_strerror(errno));
		return NULL;
	}

	copy = g_strdup(real);
	free(real);

	return copy;
}

/*
 * Whether everything committed in the submodule checked out at @path --
 * its HEAD, its branches, its stash -- is on some remote-tracking ref, so
 * it exists somewhere besides this checkout.  A commit an agent made
 * inside a submodule and nowhere else lives only in the checkout's
 * modules directory, and releasing it would be the only copy going,
 * whichever branch it is on (VENTURE #998).
 */
static gboolean
submodule_is_elsewhere(
	const gchar *path
){
	const gchar *args[] = { "rev-list", "--max-count=1", "HEAD",
	                        "--branches", "--glob=refs/stash", "--not",
	                        "--remotes", NULL };
	g_autofree gchar *out = NULL;

	if (!judge_git(path, args, 0, &out, NULL) || out == NULL)
		return FALSE;

	return *g_strstrip(out) == '\0';
}

gboolean
clawt_task_checkout_release_submodules(
	const gchar  *destination,
	guint64      *out_freed,
	guint        *out_released,
	guint        *out_kept,
	GError      **error
){
	g_autofree gchar *git_dir = NULL;
	g_autofree gchar *modules = NULL;
	g_autofree gchar *top = NULL;
	g_autoptr(GPtrArray) submodules = NULL;
	guint64 freed = 0;
	guint released = 0;
	guint kept = 0;
	guint i;

	if (out_freed != NULL)
		*out_freed = 0;
	if (out_released != NULL)
		*out_released = 0;
	if (out_kept != NULL)
		*out_kept = 0;

	g_return_val_if_fail(destination != NULL, FALSE);

	{
		gchar *real = realpath(destination, NULL);

		if (real == NULL) {
			g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_NOT_FOUND,
			            "%s: %s", destination, g_strerror(errno));
			return FALSE;
		}
		top = g_strdup(real);
		free(real);
	}

	/*
	 * Not `git submodule deinit`: in a worktree it unsets the submodule's
	 * url in the configuration the worktree shares with the operator's
	 * own repository, so the operator's next `git submodule update`
	 * would skip a submodule they never touched.  What deinit does to
	 * the work tree is done here by hand instead -- each populated
	 * submodule emptied, its directory kept, so the gitlink reads as an
	 * uninitialised submodule and the checkout stays clean -- and then
	 * the checkout's own modules directory goes: .git/modules for a
	 * clone, .git/worktrees/<name>/modules for a worktree.  Never the
	 * operator's .git/modules: a submodule git directory outside the
	 * checkout's own is left alone.
	 */
	git_dir = absolute_git_dir(top, error);
	if (git_dir == NULL)
		return FALSE;
	modules = g_build_filename(git_dir, "modules", NULL);

	submodules = populated_submodules(top, 0, error);
	if (submodules == NULL)
		return FALSE;

	for (i = 0; i < submodules->len; i++) {
		const gchar *relative = g_ptr_array_index(submodules, i);
		g_autofree gchar *path = g_build_filename(top, relative, NULL);
		g_autofree gchar *its_git = NULL;
		g_autoptr(GError) local = NULL;

		if (!submodule_is_elsewhere(path)) {
			g_message("checkout %s: kept submodule %s, whose commit is on "
			          "no remote it knows", top, relative);
			kept++;
			continue;
		}

		its_git = absolute_git_dir(path, &local);
		freed += clawt_disk_usage(path, NULL);

		if (!clawt_remove_tree(path, top, error))
			return FALSE;
		if (g_mkdir(path, 0755) != 0 && errno != EEXIST) {
			g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_FAILED,
			            "could not leave %s as an empty directory: %s",
			            path, g_strerror(errno));
			return FALSE;
		}

		if (its_git != NULL && clawt_path_is_within(its_git, modules) &&
		    g_strcmp0(its_git, modules) != 0) {
			freed += clawt_disk_usage(its_git, NULL);
			if (!clawt_remove_tree(its_git, modules, error))
				return FALSE;
		}

		released++;
	}

	/*
	 * What is left of the modules directory: unpopulated ones, nested
	 * ones -- unless a submodule was kept, whose git directory is in it.
	 */
	if (kept == 0 && g_file_test(modules, G_FILE_TEST_IS_DIR)) {
		freed += clawt_disk_usage(modules, NULL);
		if (!clawt_remove_tree(modules, git_dir, error))
			return FALSE;
	}

	if (out_freed != NULL)
		*out_freed = freed;
	if (out_released != NULL)
		*out_released = released;
	if (out_kept != NULL)
		*out_kept = kept;

	return TRUE;
}

gboolean
clawt_task_checkout_holds_submodules(
	const gchar *destination
){
	g_autoptr(GPtrArray) submodules = NULL;
	g_autofree gchar *git_dir = NULL;
	g_autofree gchar *modules = NULL;

	g_return_val_if_fail(destination != NULL, FALSE);

	submodules = populated_submodules(destination, 0, NULL);
	if (submodules != NULL && submodules->len > 0)
		return TRUE;

	git_dir = absolute_git_dir(destination, NULL);
	if (git_dir == NULL)
		return FALSE;
	modules = g_build_filename(git_dir, "modules", NULL);

	return g_file_test(modules, G_FILE_TEST_IS_DIR);
}

gboolean
clawt_task_checkout_read_git_bounded(
	const gchar         *directory,
	const gchar * const *args,
	guint                timeout_ms,
	gchar              **out_stdout,
	GError             **error
){
	gint64 deadline = 0;

	g_return_val_if_fail(directory != NULL, FALSE);
	g_return_val_if_fail(args != NULL && args[0] != NULL, FALSE);

	/*
	 * One deadline for the whole run, the questions prepare_git() asks
	 * first included: a slow git is slow for each of them.
	 */
	if (timeout_ms > 0)
		deadline = g_get_monotonic_time() + (gint64)timeout_ms * 1000;

	return run_git_how(directory, CHECKOUT_READ, NULL, args, deadline,
	                   out_stdout, error);
}

gboolean
clawt_task_checkout_read_git_borrowing(
	const gchar         *directory,
	const gchar * const *args,
	guint                timeout_ms,
	gchar              **out_stdout,
	GError             **error
){
	gint64 deadline = 0;

	g_return_val_if_fail(directory != NULL, FALSE);
	g_return_val_if_fail(args != NULL && args[0] != NULL, FALSE);

	if (timeout_ms > 0)
		deadline = g_get_monotonic_time() + (gint64)timeout_ms * 1000;

	return judge_git(directory, args, deadline, out_stdout, error);
}

/* ── Diff ────────────────────────────────────────────────────────── */

typedef struct {
	gchar    *destination;
	gchar    *base;
	gchar    *head;
	gsize     max_bytes;

	/*
	 * clawt_task_checkout_diff_either_async(): where to look instead when
	 * @destination is not a directory, decided on the worker.
	 */
	gchar    *fallback_repository;
	gchar    *fallback_branch;
	gboolean  from_branch;   /* set by the worker */
} DiffJob;

typedef struct {
	gchar    *diff;
	gchar    *full;
	gchar    *diffstat;
	gboolean  truncated;
	gchar   **untracked;
} DiffResult;

static void
diff_job_free(
	DiffJob *job
){
	g_free(job->destination);
	g_free(job->base);
	g_free(job->head);
	g_free(job->fallback_repository);
	g_free(job->fallback_branch);
	g_free(job);
}

static void
diff_result_free(
	DiffResult *result
){
	g_free(result->diff);
	g_free(result->full);
	g_free(result->diffstat);
	g_strfreev(result->untracked);
	g_free(result);
}

/*
 * In a worker thread: git's own commands, one after the other.  A diff
 * of a big change is big, and nothing on the main loop should wait for
 * it.
 */
static void
diff_in_thread(
	GTask        *task,
	gpointer      source,
	gpointer      task_data,
	GCancellable *cancellable
){
	DiffJob *job = task_data;
	DiffResult *result = g_new0(DiffResult, 1);
	const gchar *diff_args[] = { "diff", "--no-color", "--no-ext-diff",
	                             "--no-textconv", job->base, job->head,
	                             NULL };
	const gchar *stat_args[] = { "diff", "--stat", "--no-color",
	                             "--no-ext-diff", "--no-textconv",
	                             job->base, job->head, NULL };
	const gchar *new_args[] = { "ls-files", "--others", "--exclude-standard",
	                            NULL };
	g_autofree gchar *untracked = NULL;
	g_autofree gchar *stat = NULL;
	GError *error = NULL;

	(void)source;
	(void)cancellable;

	/*
	 * The checkout as it stands, or -- once it has been removed -- the
	 * branch it left in the repository.  Asked here and not by the
	 * caller: even one stat is file I/O, and the caller is the daemon's
	 * main context (VENTURE #411).
	 */
	if (job->fallback_repository != NULL &&
	    !g_file_test(job->destination, G_FILE_TEST_IS_DIR)) {
		g_free(job->destination);
		job->destination = g_strdup(job->fallback_repository);
		g_free(job->head);
		job->head = g_strdup(job->fallback_branch);
		job->from_branch = TRUE;
		diff_args[5] = job->head;
		stat_args[6] = job->head;
	}

	/*
	 * The message keeps job->max_bytes.  The held copy stops at 64 MiB,
	 * which is what a reviewer can still read back, and git is killed
	 * there rather than being allowed to fill memory.
	 */
	if (!run_git_stream(job->destination, diff_args, job->max_bytes,
	                    (gsize)(64 * 1024 * 1024), &result->diff,
	                    &result->full, &result->truncated, &error)) {
		diff_result_free(result);
		g_task_return_error(task, error);
		return;
	}

	if (read_git(job->destination, stat_args, &stat, NULL) && stat != NULL)
		result->diffstat = g_utf8_make_valid(stat, -1);

	/* Untracked files exist only in a working checkout, not on a branch. */
	if (job->head == NULL &&
	    read_git(job->destination, new_args, &untracked, NULL)) {
		g_autofree gchar *valid = g_utf8_make_valid(g_strstrip(untracked), -1);
		g_auto(GStrv) lines = g_strsplit(valid, "\n", -1);
		g_autoptr(GStrvBuilder) names = g_strv_builder_new();
		guint i;

		for (i = 0; lines[i] != NULL; i++) {
			if (*lines[i] != '\0')
				g_strv_builder_add(names, lines[i]);
		}

		result->untracked = g_strv_builder_end(names);
	}

	g_task_return_pointer(task, result, (GDestroyNotify)diff_result_free);
}

void
clawt_task_checkout_diff_async(
	const gchar         *destination,
	const gchar         *base,
	const gchar         *head,
	gsize                max_bytes,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
){
	g_autoptr(GTask) task = NULL;
	DiffJob *job;

	g_return_if_fail(destination != NULL);
	g_return_if_fail(base != NULL);

	job = g_new0(DiffJob, 1);
	job->destination = g_strdup(destination);
	job->base = g_strdup(base);
	job->head = g_strdup(head);
	job->max_bytes = MAX(max_bytes, 1024);

	task = g_task_new(NULL, cancellable, callback, user_data);
	g_task_set_source_tag(task, clawt_task_checkout_diff_async);
	g_task_set_task_data(task, job, (GDestroyNotify)diff_job_free);
	g_task_run_in_thread(task, diff_in_thread);
}

void
clawt_task_checkout_diff_either_async(
	const gchar         *checkout,
	const gchar         *repository,
	const gchar         *base,
	const gchar         *branch,
	gsize                max_bytes,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
){
	g_autoptr(GTask) task = NULL;
	DiffJob *job;

	g_return_if_fail(checkout != NULL);
	g_return_if_fail(base != NULL);

	job = g_new0(DiffJob, 1);
	job->destination = g_strdup(checkout);
	job->base = g_strdup(base);
	job->max_bytes = MAX(max_bytes, 1024);
	job->fallback_repository = g_strdup(repository);
	job->fallback_branch = g_strdup(branch);

	task = g_task_new(NULL, cancellable, callback, user_data);
	g_task_set_source_tag(task, clawt_task_checkout_diff_async);
	g_task_set_task_data(task, job, (GDestroyNotify)diff_job_free);
	g_task_run_in_thread(task, diff_in_thread);
}

gboolean
clawt_task_checkout_diff_was_from_branch(
	GAsyncResult *result
){
	DiffJob *job;

	g_return_val_if_fail(g_task_is_valid(result, NULL), FALSE);

	job = g_task_get_task_data(G_TASK(result));

	return job != NULL && job->from_branch;
}

gchar *
clawt_task_checkout_diff_finish_full(
	GAsyncResult   *result,
	gboolean       *out_truncated,
	gchar        ***out_untracked,
	gchar         **out_diffstat,
	gchar         **out_full,
	GError        **error
){
	DiffResult *diff;
	gchar *text;

	g_return_val_if_fail(g_task_is_valid(result, NULL), NULL);

	diff = g_task_propagate_pointer(G_TASK(result), error);

	if (diff == NULL)
		return NULL;

	if (out_truncated != NULL)
		*out_truncated = diff->truncated;
	if (out_untracked != NULL)
		*out_untracked = g_steal_pointer(&diff->untracked);
	if (out_diffstat != NULL)
		*out_diffstat = g_steal_pointer(&diff->diffstat);
	if (out_full != NULL)
		*out_full = g_steal_pointer(&diff->full);

	text = g_steal_pointer(&diff->diff);
	diff_result_free(diff);

	return text;
}

gchar *
clawt_task_checkout_diff_finish(
	GAsyncResult   *result,
	gboolean       *out_truncated,
	gchar        ***out_untracked,
	GError        **error
){
	g_autofree gchar *diffstat = NULL;
	g_autofree gchar *full = NULL;

	return clawt_task_checkout_diff_finish_full(result, out_truncated,
	                                            out_untracked, &diffstat,
	                                            &full, error);
}

/*
 * Cuts @text on a newline at @max_bytes.  The last line shown stays
 * whole, matching diff_in_thread(), so a ranking prompt never ends
 * mid-line.  @text is modified and returned.
 */
static gchar *
cap_diff_text(
	gchar    *text,
	gsize     max_bytes,
	gboolean *out_truncated
){
	gchar *cut;

	if (out_truncated != NULL)
		*out_truncated = FALSE;

	if (text == NULL)
		return NULL;

	if (max_bytes < 1024)
		max_bytes = 1024;

	if (strlen(text) <= max_bytes)
		return text;

	cut = g_strrstr_len(text, (gssize)max_bytes, "\n");

	/* A line longer than that is cut between characters, not in one. */
	if (cut != NULL)
		cut[1] = '\0';
	else
		*g_utf8_find_prev_char(text, text + max_bytes + 1) = '\0';

	if (out_truncated != NULL)
		*out_truncated = TRUE;

	return text;
}

/* Names of files git is not tracking yet, one "new, not yet added" line each. */
static gchar *
untracked_lines(
	const gchar *directory
){
	const gchar *args[] = { "ls-files", "--others", "--exclude-standard", NULL };
	g_autofree gchar *out = NULL;
	g_auto(GStrv) lines = NULL;
	g_autoptr(GString) block = NULL;
	guint i;

	if (!read_git(directory, args, &out, NULL) || out == NULL)
		return g_strdup("");

	g_strstrip(out);
	lines = g_strsplit(out, "\n", -1);
	block = g_string_new("");

	for (i = 0; lines != NULL && lines[i] != NULL; i++) {
		if (*lines[i] == '\0')
			continue;

		g_string_append_printf(block, "new, not yet added: %s\n", lines[i]);
	}

	return g_utf8_make_valid(block->str, (gssize)block->len);
}

gchar *
clawt_task_checkout_diffstat_sync(
	const gchar  *destination,
	const gchar  *base,
	GError      **error
){
	const gchar *args[] = {
		"diff", "--stat", "--no-color", "--no-ext-diff", "--no-textconv",
		NULL, NULL
	};
	g_autofree gchar *raw = NULL;
	gchar *out = NULL;

	g_return_val_if_fail(destination != NULL, NULL);
	g_return_val_if_fail(base != NULL, NULL);

	args[5] = base;

	if (!read_git(destination, args, &raw, error))
		return NULL;
	out = g_utf8_make_valid(raw != NULL ? raw : "", -1);

	{
		g_autofree gchar *extra = untracked_lines(destination);

		if (extra != NULL && *extra != '\0') {
			gchar *joined = g_strconcat(out != NULL ? out : "", extra, NULL);

			g_free(out);
			out = joined;
		}
	}

	return out;
}

gchar *
clawt_task_checkout_diff_sync(
	const gchar  *destination,
	const gchar  *base,
	gsize         max_bytes,
	gboolean     *out_truncated,
	GError      **error
){
	const gchar *args[] = {
		"diff", "--no-color", "--no-ext-diff", "--no-textconv", NULL, NULL
	};
	gchar *out = NULL;

	g_return_val_if_fail(destination != NULL, NULL);
	g_return_val_if_fail(base != NULL, NULL);

	args[4] = base;

	if (!run_git_stream(destination, args, max_bytes,
	                    (gsize)(64 * 1024 * 1024), &out, NULL,
	                    out_truncated, error))
		return NULL;

	{
		g_autofree gchar *extra = untracked_lines(destination);

		if (extra != NULL && *extra != '\0') {
			gchar *joined = g_strconcat(out != NULL ? out : "", extra, NULL);

			g_free(out);
			out = joined;
		}
	}

	return out;
}

/* ── For a task and its assignee ─────────────────────────────────── */

/*
 * A container connection is local when it is the user's socket: unset,
 * a socket path, or unix://.  Anything else (ssh://, tcp://, a named
 * connection) may be another machine, which cannot see this workspace.
 */
static gboolean
connection_is_local(
	const gchar *connection
){
	return connection == NULL || *connection == '\0' ||
	       *connection == '/' || g_str_has_prefix(connection, "unix:");
}

ClawtCheckoutMode
clawt_task_checkout_mode_for(
	ClawtAgentConfig  *config,
	GError           **error
){
	ClawtComputerType type;

	g_return_val_if_fail(config != NULL, CLAWT_CHECKOUT_NONE);

	type = (ClawtComputerType)clawt_agent_config_get_enum(config,
	                                                      "computer.type");

	if (type == CLAWT_COMPUTER_SSH) {
		g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_NOT_SUPPORTED,
		            "%s works on an ssh host, which cannot see a checkout "
		            "made in its workspace here",
		            clawt_agent_config_get_id(config));
		return CLAWT_CHECKOUT_NONE;
	}

	if (type == CLAWT_COMPUTER_CONTAINER &&
	    !connection_is_local(clawt_agent_config_get_string(
	        config, "computer.container.connection"))) {
		g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_NOT_SUPPORTED,
		            "%s works in a container on another podman "
		            "connection, which cannot see a checkout made here",
		            clawt_agent_config_get_id(config));
		return CLAWT_CHECKOUT_NONE;
	}

	/*
	 * A worktree's .git names a directory inside the repository: fine
	 * for tools on the host, unreachable from a sandbox or a machine
	 * that sees only the workspace.
	 */
	if (clawt_agent_confine_wanted(config) ||
	    type == CLAWT_COMPUTER_CONTAINER || type == CLAWT_COMPUTER_VM ||
	    type == CLAWT_COMPUTER_DISTROBOX)
		return CLAWT_CHECKOUT_CLONE;

	return CLAWT_CHECKOUT_WORKTREE;
}

/*
 * Where the checkout appears inside the agent's computer, when somewhere
 * else than on the host: the workspace mount of its own machine, or its
 * directory under the shared root on a shared one.
 */
static gchar *
guest_path_for(
	ClawtAgentConfig *config,
	const gchar      *short_id
){
	ClawtComputerType type = (ClawtComputerType)
		clawt_agent_config_get_enum(config, "computer.type");
	const gchar *shared = clawt_agent_config_get_string(config,
	                                                    "computer.use");

	if (type != CLAWT_COMPUTER_CONTAINER && type != CLAWT_COMPUTER_VM)
		return NULL;

	if (!clawt_agent_config_get_boolean(config, "computer.workspace"))
		return NULL;

	if (shared != NULL && *shared != '\0')
		return g_build_filename(CLAWT_SHARED_WORKSPACES_ROOT,
		                        clawt_agent_config_get_id(config), "tasks",
		                        short_id, NULL);

	return g_build_filename(CLAWT_WORKSPACE_MOUNT_POINT, "tasks", short_id,
	                        NULL);
}

gchar *
clawt_task_checkout_root_for(
	ClawtAgentConfig *config
){
	g_autofree gchar *workspace = NULL;

	g_return_val_if_fail(config != NULL, NULL);

	workspace = clawt_agent_config_get_workspace(config);

	return (workspace != NULL) ? g_build_filename(workspace, "tasks", NULL)
	                           : NULL;
}

/*
 * Whose writable ground @repository is on, or %NULL (VENTURE #846): the
 * daemon's state directory or an agent's workspace, said in words for
 * the refusal.  A repository there is one an agent can write -- its
 * .git/config, its hooks, its objects -- so it is not one to make a
 * checkout of for somebody else, however hardened the git that does it.
 * Canonical paths, so a link out of a workspace is judged by where it
 * leads.
 */
static gchar *
repository_is_agents(
	ClawtConfig *fleet,
	const gchar *repository
){
	g_autofree gchar *real = realpath(repository, NULL);
	g_autofree gchar *state = NULL;
	GPtrArray *agents;
	guint i;

	if (real == NULL || fleet == NULL)
		return NULL;

	state = clawt_config_get_path_value(fleet, "daemon.state_dir");
	if (state != NULL) {
		g_autofree gchar *real_state = realpath(state, NULL);

		if (real_state != NULL && clawt_path_is_within(real, real_state))
			return g_strdup("the daemon's state directory");
	}

	agents = clawt_config_get_agents(fleet);
	for (i = 0; agents != NULL && i < agents->len; i++) {
		ClawtAgentConfig *agent = g_ptr_array_index(agents, i);
		g_autofree gchar *workspace = clawt_agent_config_get_workspace(agent);
		g_autofree gchar *real_workspace = (workspace != NULL)
			? realpath(workspace, NULL) : NULL;

		if (real_workspace != NULL &&
		    clawt_path_is_within(real, real_workspace))
			return g_strdup_printf("%s's workspace",
			                       clawt_agent_config_get_id(agent));
	}

	return NULL;
}

gboolean
clawt_task_checkout_open(
	ClawtTask         *task,
	ClawtAgentConfig  *assignee,
	const gchar       *repository,
	const gchar       *base,
	GError           **error
){
	g_autofree gchar *expanded = NULL;
	g_autofree gchar *root = NULL;
	g_autofree gchar *branch = NULL;
	g_autofree gchar *destination = NULL;
	g_autofree gchar *commit = NULL;
	g_autofree gchar *guest = NULL;
	const gchar *short_id;
	ClawtCheckoutMode mode;
	ClawtConfig *fleet;

	g_return_val_if_fail(task != NULL, FALSE);
	g_return_val_if_fail(repository != NULL, FALSE);

	if (assignee == NULL) {
		g_set_error_literal(error, CLAWT_ERROR,
		                    CLAWT_ERROR_INVALID_ARGUMENT,
		                    "a checkout is made in its assignee's "
		                    "workspace, and this task has none yet");
		return FALSE;
	}

	expanded = clawt_expand_path(repository);

	if (!g_path_is_absolute(expanded) ||
	    !g_file_test(expanded, G_FILE_TEST_IS_DIR)) {
		g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_NOT_FOUND,
		            "%s is not a directory on this machine; name the "
		            "repository by its absolute host path", repository);
		return FALSE;
	}

	{
		g_autofree gchar *whose = repository_is_agents(
			clawt_agent_config_get_config(assignee), expanded);

		if (whose != NULL) {
			g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_PERMISSION_DENIED,
			            "%s is in %s, which an agent can write; a task's "
			            "checkout is made only from a repository outside "
			            "every agent's workspace and the daemon's state",
			            repository, whose);
			return FALSE;
		}
	}

	mode = clawt_task_checkout_mode_for(assignee, error);
	if (mode == CLAWT_CHECKOUT_NONE)
		return FALSE;

	root = clawt_task_checkout_root_for(assignee);
	if (root == NULL) {
		g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_INVALID_ARGUMENT,
		            "%s has no workspace to put a checkout in",
		            clawt_agent_config_get_id(assignee));
		return FALSE;
	}

	short_id = clawt_task_get_id(task);
	if (g_str_has_prefix(short_id, "task-"))
		short_id += 5;

	branch = clawt_task_checkout_branch_for(clawt_task_get_id(task));
	destination = g_build_filename(root, short_id, NULL);

	fleet = clawt_agent_config_get_config(assignee);

	/* A rehearsal's copy shares no file with the live repository. */
	if (!create_checkout(
	        expanded, base, destination, branch, mode,
	        clawt_agent_config_get_rehearsal_id(assignee) == NULL,
	        fleet == NULL ||
	        clawt_config_get_boolean(fleet,
	                                 "checkout.submodules_from_repository"),
	        &commit, error))
		return FALSE;

	guest = guest_path_for(assignee, short_id);

	/*
	 * Provenance (VENTURE #149): the checkout's own hook and identity.
	 * A failure here costs the commits their trailers, not the work its
	 * checkout, so it is said and the checkout kept -- `why` then reports
	 * the commits as carrying no trailers rather than guessing.
	 *
	 * With checkout.provenance false (VENTURE #254) none of it is set up,
	 * so the host's own identity and hooks apply and `why` finds the task
	 * by its branch.
	 */
	if (fleet == NULL ||
	    clawt_config_get_boolean(fleet, "checkout.provenance")) {
		g_autoptr(GError) provenance_error = NULL;
		gboolean as_agent = fleet == NULL ||
			clawt_config_get_enum(fleet, "checkout.identity") ==
			CLAWT_CHECKOUT_IDENTITY_AGENT;
		gboolean trailers = fleet == NULL ||
			clawt_config_get_boolean(fleet, "checkout.trailers");
		g_autofree gchar *name = as_agent
			? clawt_task_checkout_author_name(assignee) : NULL;
		g_autofree gchar *email = as_agent
			? clawt_task_checkout_author_email(assignee) : NULL;

		if (!clawt_provenance_install(destination,
		                              mode == CLAWT_CHECKOUT_WORKTREE,
		                              name, email, trailers,
		                              &provenance_error))
			g_warning("checkout %s: its commits will carry no provenance: %s",
			          destination, provenance_error->message);
	}

	clawt_task_set_checkout(task, expanded, destination, branch, commit,
	                        mode);
	clawt_task_set_checkout_guest(task, guest);

	return TRUE;
}

/*
 * What the worker hands back.  The live task is not in here: the caller
 * looks it up again and applies these with the setters.
 */
typedef struct {
	gchar             *repository;
	gchar             *path;
	gchar             *branch;
	gchar             *base;
	gchar             *guest;
	ClawtCheckoutMode  mode;
} OpenedCheckout;

typedef struct {
	ClawtTask        *scratch;
	ClawtAgentConfig *assignee;
	ClawtConfig      *fleet;
	gchar            *repository;
	gchar            *base;
} OpenJob;

typedef struct {
	gchar             *repository;
	gchar             *root;
	gchar             *destination;
	gchar             *branch;
	ClawtCheckoutMode  mode;
} DiscardJob;

static void
opened_checkout_free(
	gpointer data
){
	OpenedCheckout *opened = data;

	if (opened == NULL)
		return;

	g_free(opened->repository);
	g_free(opened->path);
	g_free(opened->branch);
	g_free(opened->base);
	g_free(opened->guest);
	g_free(opened);
}

static void
open_job_free(
	gpointer data
){
	OpenJob *job = data;

	if (job == NULL)
		return;

	if (job->scratch != NULL)
		clawt_task_free(job->scratch);

	/*
	 * The fleet config first.  An agent config does not own it, but the
	 * worker reads through that unowned pointer, so the ref has to
	 * outlive the call and drop only after the agent config is done.
	 */
	g_clear_object(&job->fleet);
	clawt_agent_config_unref(job->assignee);
	g_free(job->repository);
	g_free(job->base);
	g_free(job);
}

static void
discard_job_free(
	gpointer data
){
	DiscardJob *job = data;

	if (job == NULL)
		return;

	g_free(job->repository);
	g_free(job->root);
	g_free(job->destination);
	g_free(job->branch);
	g_free(job);
}

/*
 * The blocking open, on a worker.  CHECKOUT_PLAIN, the same runner
 * create_full already uses: it writes the worktree and keeps the
 * operator's hooks.  The time-limited reader is Landlock'd to write
 * nothing, so it cannot make a checkout, and a deadline would kill a
 * large clone that is still going.
 */
static void
open_in_thread(
	GTask        *task,
	gpointer      source_object,
	gpointer      task_data,
	GCancellable *cancellable
){
	OpenJob *job = task_data;
	OpenedCheckout *opened;
	GError *error = NULL;

	(void)source_object;
	(void)cancellable;

	if (g_task_return_error_if_cancelled(task))
		return;

	if (!clawt_task_checkout_open(job->scratch, job->assignee,
	                              job->repository, job->base, &error)) {
		g_task_return_error(task, error);
		return;
	}

	opened = g_new0(OpenedCheckout, 1);
	opened->repository = g_strdup(clawt_task_get_checkout_repo(job->scratch));
	opened->path = g_strdup(clawt_task_get_checkout_path(job->scratch));
	opened->branch = g_strdup(clawt_task_get_checkout_branch(job->scratch));
	opened->base = g_strdup(clawt_task_get_checkout_base(job->scratch));
	opened->guest = g_strdup(clawt_task_get_checkout_guest(job->scratch));
	opened->mode = clawt_task_get_checkout_mode(job->scratch);
	g_task_return_pointer(task, opened, opened_checkout_free);
}

void
clawt_task_checkout_open_async(
	ClawtTask           *task,
	ClawtAgentConfig    *assignee,
	const gchar         *repository,
	const gchar         *base,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
){
	g_autoptr(GTask) gtask = NULL;
	OpenJob *job;

	g_return_if_fail(task != NULL);
	g_return_if_fail(repository != NULL);

	/*
	 * Always a worker, including a checkout that will fail at once.
	 * Returning the error here would run the callback inline, on the
	 * loop, and the directory test is itself a disk read.
	 */
	job = g_new0(OpenJob, 1);
	job->scratch = clawt_task_copy(task);
	job->repository = g_strdup(repository);
	job->base = g_strdup(base);

	if (assignee != NULL) {
		job->assignee = clawt_agent_config_ref(assignee);
		job->fleet = clawt_agent_config_get_config(job->assignee);

		if (job->fleet != NULL)
			g_object_ref(job->fleet);
	}

	gtask = g_task_new(NULL, cancellable, callback, user_data);
	g_task_set_source_tag(gtask, clawt_task_checkout_open_async);
	g_task_set_task_data(gtask, job, open_job_free);
	g_task_run_in_thread(gtask, open_in_thread);
}

typedef struct {
	gboolean      done;
	GAsyncResult *result;   /* reffed */
} OpenWait;

static void
on_open_waited(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	OpenWait *wait = user_data;

	(void)source;

	wait->result = g_object_ref(result);
	wait->done = TRUE;
}

gboolean
clawt_task_checkout_open_waiting(
	ClawtTask         *task,
	ClawtAgentConfig  *assignee,
	const gchar       *repository,
	const gchar       *base,
	GMainContext      *context,
	GError           **error
){
	OpenWait wait = { FALSE, NULL };
	g_autofree gchar *out_repository = NULL;
	g_autofree gchar *out_path = NULL;
	g_autofree gchar *out_branch = NULL;
	g_autofree gchar *out_base = NULL;
	g_autofree gchar *out_guest = NULL;
	ClawtCheckoutMode mode = CLAWT_CHECKOUT_NONE;
	gboolean opened;

	g_return_val_if_fail(task != NULL, FALSE);
	g_return_val_if_fail(repository != NULL, FALSE);

	if (context == NULL)
		context = g_main_context_default();

	/*
	 * Pushed so the callback is dispatched on @context, which is the
	 * one iterated below: g_task_new() takes the thread-default.
	 */
	g_main_context_push_thread_default(context);
	clawt_task_checkout_open_async(task, assignee, repository, base, NULL,
	                               on_open_waited, &wait);

	/*
	 * And pushed while it turns, as the daemon's own run has it: a
	 * source attached from inside a callback (libsoup does that) goes
	 * to the thread-default, which must be the context being run.
	 */
	while (!wait.done)
		g_main_context_iteration(context, TRUE);
	g_main_context_pop_thread_default(context);

	opened = clawt_task_checkout_open_finish(wait.result, &out_repository,
	                                         &out_path, &out_branch,
	                                         &out_base, &out_guest, &mode,
	                                         error);
	g_object_unref(wait.result);

	if (!opened)
		return FALSE;

	clawt_task_set_checkout(task, out_repository, out_path, out_branch,
	                        out_base, mode);
	clawt_task_set_checkout_guest(task, out_guest);

	return TRUE;
}

gboolean
clawt_task_checkout_open_finish(
	GAsyncResult       *result,
	gchar             **out_repository,
	gchar             **out_path,
	gchar             **out_branch,
	gchar             **out_base,
	gchar             **out_guest,
	ClawtCheckoutMode  *out_mode,
	GError            **error
){
	OpenedCheckout *opened;

	g_return_val_if_fail(g_task_is_valid(result, NULL), FALSE);

	opened = g_task_propagate_pointer(G_TASK(result), error);

	if (opened == NULL)
		return FALSE;

	if (out_repository != NULL)
		*out_repository = g_steal_pointer(&opened->repository);
	if (out_path != NULL)
		*out_path = g_steal_pointer(&opened->path);
	if (out_branch != NULL)
		*out_branch = g_steal_pointer(&opened->branch);
	if (out_base != NULL)
		*out_base = g_steal_pointer(&opened->base);
	if (out_guest != NULL)
		*out_guest = g_steal_pointer(&opened->guest);
	if (out_mode != NULL)
		*out_mode = opened->mode;

	opened_checkout_free(opened);

	return TRUE;
}

static void
discard_in_thread(
	GTask        *task,
	gpointer      source_object,
	gpointer      task_data,
	GCancellable *cancellable
){
	DiscardJob *job = task_data;
	GError *error = NULL;

	(void)source_object;
	(void)cancellable;

	if (g_task_return_error_if_cancelled(task))
		return;

	if (!clawt_task_checkout_remove(job->repository, job->root,
	                                job->destination, job->branch,
	                                job->mode, &error)) {
		g_task_return_error(task, error);
		return;
	}

	g_task_return_boolean(task, TRUE);
}

void
clawt_task_checkout_discard_async(
	const gchar         *repository,
	const gchar         *path,
	const gchar         *branch,
	ClawtCheckoutMode    mode,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
){
	g_autoptr(GTask) task = NULL;
	DiscardJob *job;

	g_return_if_fail(repository != NULL);
	g_return_if_fail(path != NULL);
	g_return_if_fail(branch != NULL);

	job = g_new0(DiscardJob, 1);
	job->repository = g_strdup(repository);
	job->root = g_path_get_dirname(path);
	job->destination = g_strdup(path);
	job->branch = g_strdup(branch);
	job->mode = mode;

	task = g_task_new(NULL, cancellable, callback, user_data);
	g_task_set_source_tag(task, clawt_task_checkout_discard_async);
	g_task_set_task_data(task, job, discard_job_free);
	g_task_run_in_thread(task, discard_in_thread);
}

gboolean
clawt_task_checkout_discard_finish(
	GAsyncResult  *result,
	GError       **error
){
	g_return_val_if_fail(g_task_is_valid(result, NULL), FALSE);

	return g_task_propagate_boolean(G_TASK(result), error);
}

/* @key's template from @assignee's fleet, with every `{agent}` its id. */
static gchar *
author_template_for(
	ClawtAgentConfig *assignee,
	const gchar      *key,
	const gchar      *fallback
){
	ClawtConfig *fleet = clawt_agent_config_get_config(assignee);
	const gchar *template = (fleet != NULL)
		? clawt_config_get_string(fleet, key) : NULL;
	g_auto(GStrv) parts = NULL;

	if (template == NULL || *template == '\0')
		template = fallback;

	/* Every {agent}, by splitting on it: an id has no braces in it. */
	parts = g_strsplit(template, "{agent}", -1);

	return g_strjoinv(clawt_agent_config_get_id(assignee), parts);
}

gchar *
clawt_task_checkout_author_name(
	ClawtAgentConfig *assignee
){
	g_return_val_if_fail(assignee != NULL, NULL);

	return author_template_for(assignee, "checkout.author_name",
	                           CLAWT_CHECKOUT_DEFAULT_AUTHOR_NAME);
}

gchar *
clawt_task_checkout_author_email(
	ClawtAgentConfig *assignee
){
	g_return_val_if_fail(assignee != NULL, NULL);

	return author_template_for(assignee, "checkout.author_email",
	                           CLAWT_CHECKOUT_DEFAULT_AUTHOR_EMAIL);
}

gchar *
clawt_task_checkout_author_suffix(
	ClawtConfig *config
){
	const gchar *template = (config != NULL)
		? clawt_config_get_string(config, "checkout.author_email") : NULL;
	const gchar *placeholder;

	if (template == NULL || *template == '\0')
		template = CLAWT_CHECKOUT_DEFAULT_AUTHOR_EMAIL;

	placeholder = strstr(template, "{agent}");

	/* Only a template that ends in a fixed part names a recognisable one. */
	if (placeholder == NULL || placeholder[strlen("{agent}")] == '\0' ||
	    strstr(placeholder + strlen("{agent}"), "{agent}") != NULL)
		return NULL;

	return g_strdup(placeholder + strlen("{agent}"));
}

gchar *
clawt_task_checkout_guidance(
	ClawtTask *task
){
	g_autoptr(GString) out = NULL;
	const gchar *base;

	g_return_val_if_fail(task != NULL, NULL);

	if (clawt_task_get_checkout_mode(task) == CLAWT_CHECKOUT_NONE)
		return g_strdup("");

	base = clawt_task_get_checkout_base(task);
	out = g_string_new(NULL);

	g_string_append_printf(out,
		"\n\n[clawtilla] This task has a checkout of its own: %s",
		clawt_task_get_checkout_path(task));

	if (clawt_task_get_checkout_guest(task) != NULL)
		g_string_append_printf(out, " (inside your computer: %s)",
		                       clawt_task_get_checkout_guest(task));

	g_string_append_printf(out,
		", on branch %s, started from %.12s of %s. Work only there and "
		"commit on that branch; do not push, merge or touch %s itself "
		"unless you are asked to. What you changed is read from the "
		"checkout as a diff against where it started. For a before/after "
		"comparison use `git worktree add` from this checkout into "
		"$CLAWT_SESSION_DIR, never a fresh full clone; when the task "
		"finishes its ignored build output and its submodules are "
		"cleaned away.",
		clawt_task_get_checkout_branch(task),
		base != NULL ? base : "",
		clawt_task_get_checkout_repo(task),
		clawt_task_get_checkout_repo(task));

	return g_string_free(g_steal_pointer(&out), FALSE);
}

/*
 * @path as git records it, links resolved, though its last parts may no
 * longer be there: the longest part that is, and the rest as it is
 * written.
 */
static gchar *
canonical_gone(
	const gchar *path
){
	g_autofree gchar *real = realpath(path, NULL);
	g_autofree gchar *parent = NULL;
	g_autofree gchar *name = NULL;
	g_autofree gchar *above = NULL;

	if (real != NULL)
		return g_strdup(real);

	parent = g_path_get_dirname(path);
	if (strcmp(parent, path) == 0)
		return g_strdup(path);

	name = g_path_get_basename(path);
	above = canonical_gone(parent);

	return g_build_filename(above, name, NULL);
}

gboolean
clawt_task_checkout_moved(
	const gchar  *repository,
	const gchar  *from,
	const gchar  *to,
	GError      **error
){
	const gchar *args[] = { "rev-parse", "--path-format=absolute",
	                        "--git-common-dir", NULL };
	g_autofree gchar *common = NULL;
	g_autofree gchar *records = NULL;
	g_autofree gchar *old_place = NULL;
	g_autofree gchar *new_place = NULL;
	g_autoptr(GDir) dir = NULL;
	const gchar *name;

	g_return_val_if_fail(repository != NULL, FALSE);
	g_return_val_if_fail(from != NULL && to != NULL, FALSE);

	if (!run_git(repository, args, &common, error))
		return FALSE;

	records = g_build_filename(g_strstrip(common), "worktrees", NULL);
	dir = g_dir_open(records, 0, NULL);
	old_place = canonical_gone(from);
	new_place = canonical_gone(to);

	/*
	 * Only what the repository itself says is read.  `git worktree
	 * repair` would start from the checkout's own .git file, which the
	 * agent can write.
	 */
	while (dir != NULL && (name = g_dir_read_name(dir)) != NULL) {
		g_autofree gchar *record = g_build_filename(records, name, NULL);
		g_autofree gchar *path = g_build_filename(record, "gitdir", NULL);
		g_autofree gchar *link = NULL;
		g_autofree gchar *absolute = NULL;
		g_autofree gchar *place = NULL;
		g_autofree gchar *at = NULL;
		g_autofree gchar *text = NULL;

		if (!g_file_get_contents(path, &link, NULL, NULL))
			continue;

		/* relative with worktree.useRelativePaths */
		absolute = g_canonicalize_filename(g_strchomp(link), record);
		place = g_path_get_dirname(absolute);
		at = canonical_gone(place);

		/* a workspace that is a link moved, and what it points at did not */
		if (strcmp(at, new_place) == 0)
			return TRUE;
		if (strcmp(at, old_place) != 0)
			continue;

		text = g_strconcat(new_place, "/.git\n", NULL);
		return g_file_set_contents_full(path, text, -1,
		                                G_FILE_SET_CONTENTS_CONSISTENT, 0644,
		                                error);
	}

	g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_NOT_FOUND,
	            "%s has no worktree at %s", repository, from);
	return FALSE;
}
