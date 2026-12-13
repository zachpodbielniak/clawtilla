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
 * The rest (CHECKOUT_PLAIN) run in the operator's repository -- finding
 * it, `worktree add`, the fetch back, removal -- or in a clone before the
 * agent has touched it, and keep the operator's configuration and hooks:
 * a post-checkout hook runs for a task's worktree as it would for the
 * operator's own (docs/security.org, "Task checkouts").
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

/*
 * The argv and launcher for one git command in @directory.  A
 * CHECKOUT_READ run is hardened as above: the configuration, the filter
 * overrides and, where possible, the confinement; @out_confine keeps that ruleset alive until
 * the process has been spawned.
 */
static GSubprocessLauncher *
prepare_git(
	const gchar          *directory,
	CheckoutRun           how,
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
	for (i = 0; args[i] != NULL; i++)
		g_ptr_array_add(argv, (gpointer)args[i]);
	g_ptr_array_add(argv, NULL);

	launcher = base_launcher(flags, how != CHECKOUT_PLAIN);

	if (how != CHECKOUT_PLAIN) {
		for (i = 0; HARDENED_CONFIG[i] != NULL; i++)
			g_ptr_array_add(config, g_strdup(HARDENED_CONFIG[i]));
	}

	if (how != CHECKOUT_PLAIN) {
		g_autoptr(GPtrArray) filters = checkout_filters(directory,
			deadline);
		static const gchar *const parts[] = { "clean", "smudge",
		                                      "process", NULL };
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

		for (i = 0; i < filters->len; i++) {
			guint j;

			for (j = 0; parts[j] != NULL; j++) {
				g_ptr_array_add(config, g_strdup_printf("filter.%s.%s",
					(const gchar *)g_ptr_array_index(filters, i),
					parts[j]));
				g_ptr_array_add(config, g_strdup(""));
			}
		}

		*out_confine = checkout_confine(directory,
		                                (const gchar * const *)reads,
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

	launcher = prepare_git(directory, how, args,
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
	return run_git_how(directory, CHECKOUT_PLAIN, args, 0, out_stdout,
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
	return run_git_how(directory, CHECKOUT_READ, args, 0, out_stdout,
	                   error);
}

static gchar *cap_diff_text(gchar *text, gsize max_bytes, gboolean *out_truncated);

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

	launcher = prepare_git(directory, CHECKOUT_READ, args,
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

		if (err_bytes->len < 65536) {
			gssize e = read_ready(stderr_pipe, buf,
			                      MIN(sizeof buf,
			                          (gsize)(65536 - err_bytes->len)),
			                      &err_done, NULL);

			if (e > 0)
				g_byte_array_append(err_bytes, buf, (guint)e);
		}

		if (hit_hard || out_done)
			break;

		fds[0].fd = out_fd;
		fds[0].events = POLLIN;
		fds[1].fd = err_fd;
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

	g_byte_array_append(all, (const guint8 *)"", 1);
	text = (gchar *)all->data;
	length = all->len - 1;

	if (length > keep_bytes || hit_hard) {
		if (out_full != NULL)
			*out_full = g_strdup(text);

		if (out_truncated != NULL)
			*out_truncated = TRUE;

		text = cap_diff_text(g_strdup(text), keep_bytes, NULL);
	} else {
		text = g_strdup(text);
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
		const gchar *args[] = { "worktree", "add", "-b", branch,
		                        destination, commit, NULL };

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

		return run_git(repository, args, NULL, error);
	}

	/*
	 * A clone's commits live only in the clone until they are fetched
	 * back.  `+` because the branch belongs to this task alone and the
	 * clone's copy is the newer one; refused outright if it cannot be
	 * fetched, since then the delete would be the only copy going.
	 */
	{
		g_autofree gchar *refspec = g_strdup_printf("+%s:%s", branch, branch);
		const gchar *fetch[] = { "fetch", "--quiet", destination, refspec,
		                         NULL };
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

	if (!read_git(destination, args, &out, error))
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

	return run_git_how(directory, CHECKOUT_READ, args, deadline,
	                   out_stdout, error);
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

	read_git(job->destination, stat_args, &result->diffstat, NULL);

	/* Untracked files exist only in a working checkout, not on a branch. */
	if (job->head == NULL &&
	    read_git(job->destination, new_args, &untracked, NULL)) {
		g_auto(GStrv) lines = g_strsplit(g_strstrip(untracked), "\n", -1);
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

	if (cut != NULL)
		cut[1] = '\0';
	else
		text[max_bytes] = '\0';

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

	return g_string_free(g_steal_pointer(&block), FALSE);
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
	gchar *out = NULL;

	g_return_val_if_fail(destination != NULL, NULL);
	g_return_val_if_fail(base != NULL, NULL);

	args[5] = base;

	if (!read_git(destination, args, &out, error))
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

	/* A rehearsal's copy shares no file with the live repository. */
	if (!clawt_task_checkout_create_full(
	        expanded, base, destination, branch, mode,
	        clawt_agent_config_get_rehearsal_id(assignee) == NULL, &commit,
	        error))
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
	fleet = clawt_agent_config_get_config(assignee);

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
		"checkout as a diff against where it started.",
		clawt_task_get_checkout_branch(task),
		base != NULL ? base : "",
		clawt_task_get_checkout_repo(task),
		clawt_task_get_checkout_repo(task));

	return g_string_free(g_steal_pointer(&out), FALSE);
}
