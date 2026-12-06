/*
 * clawt-provenance-git.c - Provenance in the repository (VENTURE #149)
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * Writing it: a checkout's own hook and identity.  Reading it: blame to
 * a commit, the commit's trailers, the branch.  Every git command here
 * runs to completion, so nothing in this file belongs on the main loop
 * except clawt_provenance_write_turn(), which only writes a file.
 */

#include <errno.h>
#include <stdlib.h>
#include <string.h>

#include <glib/gstdio.h>

#include "clawtilla.h"
#include "task/clawt-provenance.h"
#include "task/clawt-provenance-private.h"

/* Where the hook and the turn file live, under the checkout's git dir. */
#define PROVENANCE_DIR       "clawtilla"
#define PROVENANCE_HOOKS     "hooks"
#define PROVENANCE_TURN_FILE "provenance"
#define PROVENANCE_ORIGINAL  "original-hooks"

/*
 * Between this file's words and git's in a failure's message: what comes
 * after it is git's stderr (clawt_provenance_error_for_agent()).
 */
#define GIT_SAID_MARK ": git said: "

/* The all-zero commit blame gives a line that is not committed yet. */
#define UNCOMMITTED_SHA "0000000000000000000000000000000000000000"

/* How far up a delegation chain or a blame range is worth reading. */
#define BLAME_MAX_LINES (2000)

/*
 * How long one git command may take before it is killed.  A repository
 * can make git wait for ever -- an `include.path` naming a FIFO, a
 * huge history on a slow disk -- and every `why` it is asked holds a
 * worker of the shared pool until git ends; enough of them and every
 * other job that needs a worker waits too.
 */
#define GIT_TIMEOUT_SECONDS_DEFAULT (30)

/* How many trailer lines of one commit are read (#149 review, finding 5). */
#define TRAILERS_MAX (64)

static guint git_timeout_seconds = GIT_TIMEOUT_SECONDS_DEFAULT;

void
clawt_provenance_set_git_timeout(guint seconds)
{
	git_timeout_seconds = seconds > 0 ? seconds : GIT_TIMEOUT_SECONDS_DEFAULT;
}

/*
 * The repositories `why` reads are not the daemon's: an agent writes its
 * own checkout's configuration (`git config --worktree` needs nothing
 * more than the checkout), and git runs what a repository's configuration
 * names as the user running git -- the daemon, outside every confinement
 * the agent is under.  So every git command here runs with these, set as
 * command-line configuration, which outranks the repository's own.  The
 * list is the configuration that makes the commands used here (blame,
 * show, branch --contains, merge-base, rev-parse, ls-files, config)
 * start a program, write somewhere, or read a file and print it:
 *
 * - core.fsmonitor: the index refresh blame and ls-files make runs the
 *   named hook (or starts the daemon of that name) as a program;
 * - core.hooksPath: no hook belongs to a read; /dev/null holds none, so
 *   post-index-change and the like can run nothing;
 * - diff.external: a diff is never asked for, but a configured external
 *   diff is a program, so none is left configured;
 * - log.showSignature: `git show` would otherwise verify a signed commit
 *   with gpg.program, a program the repository names;
 * - core.pager: no pager is started without a terminal, and none could
 *   be one the repository chose;
 * - mailmap.file, mailmap.blob: blame maps authors through them, so a
 *   repository could name any file the daemon can read as its mailmap;
 * - protocol.allow (with GIT_NO_LAZY_FETCH): a partial clone fetches a
 *   missing object on demand, over a transport -- ssh with core.sshCommand,
 *   a remote helper -- the repository configures.  Nothing here fetches;
 * - gc.auto, maintenance.auto: no read starts housekeeping.
 *
 * And per command: blame gets --no-textconv (a textconv driver is a
 * program, and blame and its -M/-C copy detection run it), and
 * --no-ignore-revs-file (blame.ignoreRevsFile names a file git reads and,
 * on a line that is not a commit, prints in its error: a repository's
 * configuration could make git print the first line of any file the
 * daemon can read -- an empty value does not reset it, because the list
 * is sorted).  Blaming the work tree runs the file through its clean
 * filter, and a filter driver's name is the repository's to choose, so
 * blame_work_tree_config() overrides every one the repository defines.
 *
 * What git reads from the environment is cleared too (SCRUBBED_ENV), so
 * a daemon started from inside some other git command does not hand it
 * that one's repository, and the system configuration is not read
 * (GIT_CONFIG_NOSYSTEM): the operator's global configuration still is.
 * trace2.* is only ever read from system and global configuration, so a
 * repository cannot point git's trace at a file.
 */
static const gchar *const HARDENED_CONFIG[] = {
	"core.fsmonitor",    "false",
	"core.hooksPath",    "/dev/null",
	"diff.external",     "",
	"log.showSignature", "false",
	"core.pager",        "cat",
	"mailmap.file",      "",
	"mailmap.blob",      "",
	"protocol.allow",    "never",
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

/* One run: what the worker's private loop waits on. */
typedef struct {
	GSubprocess  *process;
	GCancellable *cancellable;
	gchar        *out;
	gchar        *err;
	GError       *error;
	gboolean      done;
	gboolean      timed_out;
} GitRun;

static void
on_git_communicated(GObject *source, GAsyncResult *result, gpointer data)
{
	GitRun *run = data;

	(void)g_subprocess_communicate_utf8_finish(G_SUBPROCESS(source), result,
	                                           &run->out, &run->err,
	                                           &run->error);
	run->done = TRUE;
}

static gboolean
on_git_timeout(gpointer data)
{
	GitRun *run = data;

	run->timed_out = TRUE;
	g_subprocess_force_exit(run->process);
	g_cancellable_cancel(run->cancellable);

	return G_SOURCE_REMOVE;
}

/*
 * One git command, run to completion or for git_timeout_seconds:
 * `git --no-pager -c safe.directory=<dir> -C <dir> <args>`, with
 * HARDENED_CONFIG and @extra_config (key, value pairs; nullable) as
 * command-line configuration, through GIT_CONFIG_COUNT so a key or a
 * value may hold any character.  @keep_hooks_path leaves core.hooksPath
 * alone, for the one question that is about it (installing the hook).
 * Nothing can prompt or page.
 *
 * A failure's message carries what git said on stderr, after
 * GIT_SAID_MARK: the operator's doors show it; an agent's never does
 * (clawt_provenance_error_for_agent()).
 */
static gboolean
run_git_full(
	const gchar         *directory,
	gboolean             keep_hooks_path,
	GPtrArray           *extra_config,
	const gchar * const *args,
	gchar              **out_stdout,
	GError             **error
){
	g_autoptr(GSubprocessLauncher) launcher = NULL;
	g_autoptr(GMainContext) context = NULL;
	g_autoptr(GPtrArray) argv = g_ptr_array_new();
	g_autoptr(GPtrArray) config = g_ptr_array_new();
	g_autofree gchar *safe = g_strdup_printf("safe.directory=%s", directory);
	g_autofree gchar *count = NULL;
	GitRun run = { 0 };
	GSource *timer;
	gboolean ok = FALSE;
	guint i;

	g_ptr_array_add(argv, (gpointer)"git");
	g_ptr_array_add(argv, (gpointer)"--no-pager");
	g_ptr_array_add(argv, (gpointer)"-c");
	g_ptr_array_add(argv, safe);
	g_ptr_array_add(argv, (gpointer)"-C");
	g_ptr_array_add(argv, (gpointer)directory);
	for (i = 0; args[i] != NULL; i++)
		g_ptr_array_add(argv, (gpointer)args[i]);
	g_ptr_array_add(argv, NULL);

	for (i = 0; HARDENED_CONFIG[i] != NULL; i += 2) {
		if (keep_hooks_path &&
		    g_strcmp0(HARDENED_CONFIG[i], "core.hooksPath") == 0)
			continue;
		g_ptr_array_add(config, (gpointer)HARDENED_CONFIG[i]);
		g_ptr_array_add(config, (gpointer)HARDENED_CONFIG[i + 1]);
	}
	for (i = 0; extra_config != NULL && i + 1 < extra_config->len; i += 2) {
		g_ptr_array_add(config, g_ptr_array_index(extra_config, i));
		g_ptr_array_add(config, g_ptr_array_index(extra_config, i + 1));
	}

	launcher = g_subprocess_launcher_new(G_SUBPROCESS_FLAGS_STDIN_PIPE |
	                                     G_SUBPROCESS_FLAGS_STDOUT_PIPE |
	                                     G_SUBPROCESS_FLAGS_STDERR_PIPE);
	for (i = 0; SCRUBBED_ENV[i] != NULL; i++)
		g_subprocess_launcher_unsetenv(launcher, SCRUBBED_ENV[i]);
	g_subprocess_launcher_setenv(launcher, "GIT_TERMINAL_PROMPT", "0", TRUE);
	g_subprocess_launcher_setenv(launcher, "GIT_PAGER", "cat", TRUE);
	g_subprocess_launcher_setenv(launcher, "GIT_CONFIG_NOSYSTEM", "1", TRUE);
	g_subprocess_launcher_setenv(launcher, "GIT_NO_LAZY_FETCH", "1", TRUE);
	g_subprocess_launcher_setenv(launcher, "LC_ALL", "C", TRUE);

	count = g_strdup_printf("%u", config->len / 2);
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

	run.process = g_subprocess_launcher_spawnv(launcher,
		(const gchar * const *)argv->pdata, error);

	if (run.process == NULL)
		return FALSE;

	/*
	 * A loop of this call's own, so the deadline holds on a worker
	 * thread and on the main one alike, and nothing else runs inside it.
	 */
	context = g_main_context_new();
	g_main_context_push_thread_default(context);

	run.cancellable = g_cancellable_new();
	g_subprocess_communicate_utf8_async(run.process, "", run.cancellable,
	                                    on_git_communicated, &run);

	timer = g_timeout_source_new_seconds(git_timeout_seconds);
	g_source_set_callback(timer, on_git_timeout, &run, NULL);
	g_source_attach(timer, context);

	while (!run.done)
		g_main_context_iteration(context, TRUE);

	g_source_destroy(timer);
	g_source_unref(timer);
	g_main_context_pop_thread_default(context);

	if (run.timed_out) {
		g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_TIMEOUT,
		            "git %s in %s took longer than %u seconds and was "
		            "stopped", args[0], directory, git_timeout_seconds);
	} else if (run.error != NULL) {
		g_propagate_error(error, g_steal_pointer(&run.error));
	} else if (!g_subprocess_get_successful(run.process)) {
		g_autofree gchar *said = g_strstrip(g_strdup(run.err != NULL
		                                             ? run.err : ""));

		g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_FAILED,
		            "git %s in %s failed" GIT_SAID_MARK "%s", args[0],
		            directory, *said != '\0' ? said : "no reason given");
	} else {
		if (out_stdout != NULL)
			*out_stdout = g_steal_pointer(&run.out);
		ok = TRUE;
	}

	g_clear_error(&run.error);
	g_free(run.out);
	g_free(run.err);
	g_clear_object(&run.cancellable);
	g_clear_object(&run.process);

	return ok;
}

/* The hardened run, every reading command's. */
static gboolean
run_git(
	const gchar         *directory,
	const gchar * const *args,
	gchar              **out_stdout,
	GError             **error
){
	return run_git_full(directory, FALSE, NULL, args, out_stdout, error);
}

gchar *
clawt_provenance_error_for_agent(const GError *error)
{
	const gchar *mark;

	if (error == NULL)
		return g_strdup("no answer");

	/*
	 * What git printed is never an agent's to read: with a revision or
	 * a configuration chosen to make it, git prints a line of whatever
	 * file it was pointed at.  The part before the mark is this file's
	 * own words.
	 */
	mark = strstr(error->message, GIT_SAID_MARK);

	if (mark == NULL)
		return g_strdup(error->message);

	return g_strdup_printf("%.*s (what git said is in the daemon's log)",
	                       (int)(mark - error->message), error->message);
}

gchar *
clawt_provenance_git_dir(const gchar *checkout)
{
	g_autofree gchar *dot_git = NULL;
	g_autofree gchar *contents = NULL;
	gchar *pointer;

	g_return_val_if_fail(checkout != NULL, NULL);

	dot_git = g_build_filename(checkout, ".git", NULL);

	if (g_file_test(dot_git, G_FILE_TEST_IS_DIR))
		return g_steal_pointer(&dot_git);

	/* A worktree: `.git` is a file saying `gitdir: <path>`. */
	if (!g_file_get_contents(dot_git, &contents, NULL, NULL))
		return NULL;

	if (!g_str_has_prefix(contents, "gitdir:"))
		return NULL;

	pointer = g_strstrip(contents + strlen("gitdir:"));

	if (*pointer == '\0')
		return NULL;

	if (g_path_is_absolute(pointer))
		return g_strdup(pointer);

	return g_build_filename(checkout, pointer, NULL);
}

/* ── Installing ──────────────────────────────────────────────────── */

/*
 * The client hooks git runs from a work tree, apart from the one this
 * file writes.  Each gets a shim that runs the repository's own hook of
 * that name: core.hooksPath replaces the hooks directory, and without
 * the shims a checkout would silently stop running the operator's
 * pre-commit.  reference-transaction is left out on purpose -- it runs
 * on every ref update, and a shell per update is a cost nobody asked
 * for.
 */
static const gchar *const SHIM_HOOKS[] = {
	"applypatch-msg", "pre-applypatch", "post-applypatch", "pre-commit",
	"pre-merge-commit", "commit-msg", "post-commit", "pre-rebase",
	"post-checkout", "post-merge", "pre-push", "post-rewrite",
	"pre-auto-gc", "post-index-change", "sendemail-validate", NULL
};

/*
 * Where the repository's own hook of a name is, worked out when the hook
 * runs: the directory recorded at install time for a worktree, else the
 * clone's own hooks directory.  Never this directory itself, which
 * would be a hook calling itself for ever.
 */
#define HOOK_FIND_ORIGINAL \
	"here=$(CDPATH= cd \"$(dirname \"$0\")\" && pwd)\n" \
	"orig=$(cat \"$here/../" PROVENANCE_ORIGINAL "\" 2>/dev/null)\n" \
	"[ -n \"$orig\" ] || orig=\"$(git rev-parse --git-common-dir)/hooks\"\n" \
	"name=$(basename \"$0\")\n" \
	"run_original () {\n" \
	"\t[ -x \"$orig/$name\" ] || return 0\n" \
	"\t[ \"$orig\" -ef \"$here\" ] && return 0\n" \
	"\t\"$orig/$name\" \"$@\"\n" \
	"}\n"

static const gchar SHIM_SCRIPT[] =
	"#!/bin/sh\n"
	"# Written by clawtilla (docs/provenance.org): this checkout's hooks\n"
	"# directory is clawtilla's, so this runs the repository's own hook\n"
	"# of the same name, unchanged, when it has one.\n"
	HOOK_FIND_ORIGINAL
	"run_original \"$@\"\n";

/*
 * The trailer hook.  prepare-commit-msg rather than commit-msg because
 * `git commit --no-verify` skips commit-msg and not this one, and an
 * agent told a hook failed reaches for --no-verify.
 *
 * addIfDifferent: an amend or a squash keeps the trailers already in the
 * message and adds this turn's beside them when they differ, so a
 * commit two turns shaped names both.
 */
static const gchar TRAILER_SCRIPT[] =
	"#!/bin/sh\n"
	"# Written by clawtilla (docs/provenance.org): appends the Clawtilla-*\n"
	"# trailers this checkout's current turn is recorded under. The\n"
	"# repository's own prepare-commit-msg runs first, when it has one.\n"
	HOOK_FIND_ORIGINAL
	"run_original \"$@\" || exit $?\n"
	"msg=\"$1\"\n"
	"turn=\"$here/../" PROVENANCE_TURN_FILE "\"\n"
	"[ -n \"$msg\" ] && [ -f \"$turn\" ] || exit 0\n"
	"set --\n"
	"while IFS= read -r line; do\n"
	"\tcase \"$line\" in\n"
	"\tClawtilla-*:\\ ?*) set -- \"$@\" --trailer \"$line\" ;;\n"
	"\tesac\n"
	"done < \"$turn\"\n"
	"[ $# -gt 0 ] || exit 0\n"
	"exec git interpret-trailers --in-place --if-exists addIfDifferent \"$@\" \"$msg\"\n";

static gboolean
write_script(const gchar *path, const gchar *text, GError **error)
{
	if (!g_file_set_contents_full(path, text, -1,
	                              G_FILE_SET_CONTENTS_CONSISTENT, 0755,
	                              error))
		return FALSE;

	/* set_contents honours the umask on a new file; a hook must run. */
	if (g_chmod(path, 0755) != 0) {
		g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_FAILED,
		            "cannot make %s executable: %s", path,
		            g_strerror(errno));
		return FALSE;
	}

	return TRUE;
}

/* `git config [--worktree] <key> <value>` in @checkout. */
static gboolean
set_config(
	const gchar  *checkout,
	gboolean      worktree,
	const gchar  *key,
	const gchar  *value,
	GError      **error
){
	const gchar *shared[] = { "config", key, value, NULL };
	const gchar *own[] = { "config", "--worktree", key, value, NULL };

	return run_git(checkout, worktree ? own : shared, NULL, error);
}

gboolean
clawt_provenance_install(
	const gchar  *checkout,
	gboolean      worktree,
	const gchar  *agent_id,
	const gchar  *author_email,
	GError      **error
){
	g_autofree gchar *git_dir = NULL;
	g_autofree gchar *base = NULL;
	g_autofree gchar *hooks = NULL;
	g_autofree gchar *hook_path = NULL;
	guint i;

	g_return_val_if_fail(checkout != NULL, FALSE);
	g_return_val_if_fail(agent_id != NULL, FALSE);
	g_return_val_if_fail(author_email != NULL, FALSE);

	git_dir = clawt_provenance_git_dir(checkout);

	if (git_dir == NULL) {
		g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_NOT_FOUND,
		            "%s is not a git checkout", checkout);
		return FALSE;
	}

	base = g_build_filename(git_dir, PROVENANCE_DIR, NULL);
	hooks = g_build_filename(base, PROVENANCE_HOOKS, NULL);

	if (g_mkdir_with_parents(hooks, 0755) != 0) {
		g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_FAILED,
		            "cannot make %s: %s", hooks, g_strerror(errno));
		return FALSE;
	}

	/*
	 * For a worktree, the hooks it ran until now -- the repository's own,
	 * or wherever a shared core.hooksPath sends them -- asked before this
	 * worktree's own core.hooksPath exists to answer instead.
	 */
	if (worktree) {
		const gchar *args[] = { "rev-parse", "--path-format=absolute",
		                        "--git-path", "hooks", NULL };
		g_autofree gchar *original = NULL;
		g_autofree gchar *record = g_build_filename(base,
		                                            PROVENANCE_ORIGINAL,
		                                            NULL);

		/* The one question about core.hooksPath: not overridden. */
		if (!run_git_full(checkout, TRUE, NULL, args, &original, error))
			return FALSE;
		g_strstrip(original);

		if (g_strcmp0(original, hooks) != 0 &&
		    !g_file_set_contents_full(record, original, -1,
		                              G_FILE_SET_CONTENTS_CONSISTENT, 0644,
		                              error))
			return FALSE;
	}

	for (i = 0; SHIM_HOOKS[i] != NULL; i++) {
		g_autofree gchar *shim = g_build_filename(hooks, SHIM_HOOKS[i],
		                                          NULL);

		if (!write_script(shim, SHIM_SCRIPT, error))
			return FALSE;
	}

	{
		g_autofree gchar *trailer = g_build_filename(hooks,
		                                             "prepare-commit-msg",
		                                             NULL);

		if (!write_script(trailer, TRAILER_SCRIPT, error))
			return FALSE;
	}

	/*
	 * A worktree shares the repository's configuration, so its own keys
	 * need the per-worktree file, which git reads only with this one key
	 * set in the shared one.  It is the single write outside the
	 * checkout, it changes no hook and no identity, and it is left set:
	 * other worktrees may rely on it by now.
	 */
	if (worktree) {
		const gchar *get[] = { "config", "--bool", "extensions.worktreeConfig",
		                       NULL };
		g_autofree gchar *current = NULL;

		if (!run_git(checkout, get, &current, NULL) ||
		    g_strcmp0(g_strstrip(current), "true") != 0) {
			if (!set_config(checkout, FALSE, "extensions.worktreeConfig",
			                "true", error))
				return FALSE;
		}

		hook_path = g_strdup(hooks);
	} else {
		/*
		 * Relative, from the work tree's top where git runs hooks, so a
		 * clone seen at another path inside a container or VM finds the
		 * same directory.
		 */
		hook_path = g_build_filename(".git", PROVENANCE_DIR, PROVENANCE_HOOKS,
		                             NULL);
	}

	if (!set_config(checkout, worktree, "core.hooksPath", hook_path, error) ||
	    !set_config(checkout, worktree, "user.name", agent_id, error) ||
	    !set_config(checkout, worktree, "user.email", author_email, error))
		return FALSE;

	return TRUE;
}

gboolean
clawt_provenance_write_turn(
	const gchar  *checkout,
	const gchar  *task,
	const gchar  *agent,
	const gchar  *turn,
	const gchar  *request,
	GError      **error
){
	g_autofree gchar *git_dir = NULL;
	g_autofree gchar *base = NULL;
	g_autofree gchar *path = NULL;
	g_autoptr(GString) text = g_string_new(NULL);

	g_return_val_if_fail(checkout != NULL, FALSE);

	git_dir = clawt_provenance_git_dir(checkout);

	if (git_dir == NULL) {
		g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_NOT_FOUND,
		            "%s is not a git checkout", checkout);
		return FALSE;
	}

	base = g_build_filename(git_dir, PROVENANCE_DIR, NULL);

	/* Only into a checkout this file installed: never make the hook up. */
	if (!g_file_test(base, G_FILE_TEST_IS_DIR)) {
		g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_NOT_FOUND,
		            "%s records no provenance", checkout);
		return FALSE;
	}

	path = g_build_filename(base, PROVENANCE_TURN_FILE, NULL);

	/* A value is one line; a newline in one would forge another trailer. */
#define TURN_LINE(key, value) \
	if ((value) != NULL && *(value) != '\0' && strpbrk((value), "\r\n") == NULL) \
		g_string_append_printf(text, "%s: %s\n", (key), (value))

	TURN_LINE(CLAWT_PROVENANCE_TRAILER_TASK, task);
	TURN_LINE(CLAWT_PROVENANCE_TRAILER_AGENT, agent);
	TURN_LINE(CLAWT_PROVENANCE_TRAILER_TURN, turn);
	TURN_LINE(CLAWT_PROVENANCE_TRAILER_REQUEST, request);

#undef TURN_LINE

	return g_file_set_contents_full(path, text->str, (gssize)text->len,
	                                G_FILE_SET_CONTENTS_CONSISTENT, 0644,
	                                error);
}

/* ── Reading: blame ──────────────────────────────────────────────── */

typedef struct {
	gchar  *sha;
	gchar  *author;
	gchar  *email;
	gchar  *summary;
	gint64  at;
	GArray *lines;  /* guint */
} BlameCommit;

static void
blame_commit_free(gpointer data)
{
	BlameCommit *commit = data;

	g_free(commit->sha);
	g_free(commit->author);
	g_free(commit->email);
	g_free(commit->summary);
	g_array_unref(commit->lines);
	g_free(commit);
}

/*
 * `git blame --porcelain`: a header line `<sha> <orig> <final> [<n>]`,
 * then -- the first time a commit appears -- its `author`, `author-mail`,
 * `author-time`, `summary` and the rest, then the line itself after a
 * tab.  Commits come back in the order their first line does.
 */
static GPtrArray *
parse_porcelain(const gchar *text)
{
	g_autoptr(GPtrArray) order = g_ptr_array_new_with_free_func(
		blame_commit_free);
	g_autoptr(GHashTable) by_sha = g_hash_table_new(g_str_hash, g_str_equal);
	g_auto(GStrv) lines = g_strsplit(text, "\n", -1);
	BlameCommit *current = NULL;
	guint i;

	for (i = 0; lines[i] != NULL; i++) {
		const gchar *line = lines[i];

		if (line[0] == '\t') {
			current = NULL;
			continue;
		}

		if (current == NULL) {
			g_auto(GStrv) parts = g_strsplit(line, " ", 4);
			guint final_line;

			if (g_strv_length(parts) < 3 || strlen(parts[0]) != 40)
				continue;

			final_line = (guint)g_ascii_strtoull(parts[2], NULL, 10);
			current = g_hash_table_lookup(by_sha, parts[0]);

			if (current == NULL) {
				current = g_new0(BlameCommit, 1);
				current->sha = g_strdup(parts[0]);
				current->lines = g_array_new(FALSE, FALSE, sizeof(guint));
				g_ptr_array_add(order, current);
				g_hash_table_insert(by_sha, current->sha, current);
			}

			g_array_append_val(current->lines, final_line);
			continue;
		}

		if (g_str_has_prefix(line, "author ")) {
			g_free(current->author);
			current->author = g_strdup(line + 7);
		} else if (g_str_has_prefix(line, "author-mail ")) {
			const gchar *mail = line + 12;
			gsize length = strlen(mail);

			g_free(current->email);
			if (length >= 2 && mail[0] == '<' && mail[length - 1] == '>')
				current->email = g_strndup(mail + 1, length - 2);
			else
				current->email = g_strdup(mail);
		} else if (g_str_has_prefix(line, "author-time ")) {
			current->at = g_ascii_strtoll(line + 12, NULL, 10);
		} else if (g_str_has_prefix(line, "summary ")) {
			g_free(current->summary);
			current->summary = g_strdup(line + 8);
		}
	}

	return g_steal_pointer(&order);
}

/* The commit's trailers, as an object of arrays, and its commit time. */
static void
add_trailers(JsonBuilder *builder, const gchar *top, const gchar *sha,
             gboolean *out_any)
{
	const gchar *args[] = { "show", "-s",
	                        "--format=%ct%n%(trailers:only,unfold)", sha,
	                        NULL };
	g_autofree gchar *out = NULL;
	g_auto(GStrv) lines = NULL;
	const gchar *keys[] = { CLAWT_PROVENANCE_TRAILER_TASK,
	                        CLAWT_PROVENANCE_TRAILER_AGENT,
	                        CLAWT_PROVENANCE_TRAILER_TURN,
	                        CLAWT_PROVENANCE_TRAILER_REQUEST, NULL };
	guint k;
	guint i;

	*out_any = FALSE;

	if (!run_git(top, args, &out, NULL))
		out = g_strdup("");

	/*
	 * The commit time, then at most TRAILERS_MAX trailer lines.  A commit
	 * is anybody's to write, and one with a hundred thousand trailers
	 * would otherwise be a hundred thousand values to carry and look up.
	 */
	lines = g_strsplit(out, "\n", TRAILERS_MAX + 2);
	if (g_strv_length(lines) == TRAILERS_MAX + 2) {
		/* The last piece is the rest; only something in it was cut. */
		if (*g_strstrip(lines[TRAILERS_MAX + 1]) != '\0') {
			json_builder_set_member_name(builder, "trailers_capped");
			json_builder_add_int_value(builder, TRAILERS_MAX);
		}
		g_free(lines[TRAILERS_MAX + 1]);
		lines[TRAILERS_MAX + 1] = NULL;
	}

	json_builder_set_member_name(builder, "committed_at");
	json_builder_add_int_value(builder, lines[0] != NULL
		? g_ascii_strtoll(lines[0], NULL, 10) : 0);

	json_builder_set_member_name(builder, "trailers");
	json_builder_begin_object(builder);

	for (k = 0; keys[k] != NULL; k++) {
		gsize key_length = strlen(keys[k]);
		gboolean opened = FALSE;

		for (i = 1; lines[i] != NULL; i++) {
			const gchar *value;

			/* Trailer keys compare without case, as git's do. */
			if (g_ascii_strncasecmp(lines[i], keys[k], key_length) != 0 ||
			    lines[i][key_length] != ':')
				continue;

			value = lines[i] + key_length + 1;
			while (*value == ' ')
				value++;

			if (*value == '\0')
				continue;

			if (!opened) {
				json_builder_set_member_name(builder, keys[k]);
				json_builder_begin_array(builder);
				opened = TRUE;
			}

			json_builder_add_string_value(builder, value);
			*out_any = TRUE;
		}

		if (opened)
			json_builder_end_array(builder);
	}

	json_builder_end_object(builder);
}

/* Task ids whose `clawtilla/<id>` branch contains @sha. */
static void
add_branch_tasks(JsonBuilder *builder, const gchar *top, const gchar *sha)
{
	const gchar *args[] = { "branch", "--list", "clawtilla/*", "--contains",
	                        sha, "--format=%(refname:short)", NULL };
	g_autofree gchar *out = NULL;
	g_auto(GStrv) lines = NULL;
	guint i;

	json_builder_set_member_name(builder, "branch_tasks");
	json_builder_begin_array(builder);

	if (run_git(top, args, &out, NULL)) {
		lines = g_strsplit(out, "\n", -1);

		for (i = 0; lines[i] != NULL; i++) {
			g_autofree gchar *id = NULL;
			const gchar *branch = g_strstrip(lines[i]);

			if (!g_str_has_prefix(branch, "clawtilla/") ||
			    branch[strlen("clawtilla/")] == '\0')
				continue;

			id = g_strconcat("task-", branch + strlen("clawtilla/"), NULL);
			json_builder_add_string_value(builder, id);
		}
	}

	json_builder_end_array(builder);
}

/* @path made absolute and resolved, as far as it exists. */
static gchar *
resolve_path(const gchar *path, const gchar *repo)
{
	g_autofree gchar *joined = NULL;
	gchar *real;

	if (g_path_is_absolute(path))
		joined = g_strdup(path);
	else if (repo != NULL)
		joined = g_build_filename(repo, path, NULL);
	else
		joined = g_canonicalize_filename(path, NULL);

	real = realpath(joined, NULL);

	if (real == NULL)
		return g_canonicalize_filename(joined, NULL);

	{
		gchar *copy = g_strdup(real);

		free(real);
		return copy;
	}
}

/* `git rev-parse --show-toplevel` from the directory holding @path. */
static gchar *
toplevel_of(const gchar *path, GError **error)
{
	const gchar *args[] = { "rev-parse", "--show-toplevel", NULL };
	g_autofree gchar *directory = NULL;
	g_autofree gchar *out = NULL;

	directory = g_file_test(path, G_FILE_TEST_IS_DIR)
		? g_strdup(path) : g_path_get_dirname(path);

	if (!g_file_test(directory, G_FILE_TEST_IS_DIR) ||
	    !run_git(directory, args, &out, NULL)) {
		g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_INVALID_ARGUMENT,
		            "%s is not inside a git repository, so there is no "
		            "history to read", path);
		return NULL;
	}

	return resolve_path(g_strstrip(out), NULL);
}

/* Whether @path (resolved) is @root or under it, @root resolved here. */
static gboolean
path_within(const gchar *path, const gchar *root)
{
	g_autofree gchar *real_root = NULL;
	gsize length;

	if (path == NULL || root == NULL || !g_path_is_absolute(root))
		return FALSE;

	real_root = resolve_path(root, NULL);
	length = strlen(real_root);

	/* "/" contains everything; any other root ends at a separator. */
	if (length == 1 && real_root[0] == '/')
		return TRUE;

	return strncmp(path, real_root, length) == 0 &&
	       (path[length] == '\0' || path[length] == '/');
}

static gboolean
within_any(const gchar *path, const gchar * const *roots)
{
	guint i;

	for (i = 0; roots != NULL && roots[i] != NULL; i++)
		if (path_within(path, roots[i]))
			return TRUE;

	return FALSE;
}

/*
 * The configuration that keeps blame of the work tree from running the
 * repository's filters: an empty clean, smudge and process command, and
 * required off, for every filter driver the repository's configuration
 * defines.  A driver is chosen by an attribute and defined by
 * configuration, both the repository's, so the names cannot be known
 * ahead; `git config` only reads, and runs nothing.  An empty command is
 * no filter at all to git.
 */
static GPtrArray *
blame_work_tree_config(const gchar *top)
{
	const gchar *args[] = { "config", "--name-only", "--get-regexp",
	                        "^filter\\.", NULL };
	g_autoptr(GPtrArray) config = g_ptr_array_new_with_free_func(g_free);
	g_autoptr(GHashTable) seen = g_hash_table_new_full(g_str_hash,
	                                                   g_str_equal, g_free,
	                                                   NULL);
	static const gchar *const keys[] = { "clean", "smudge", "process",
	                                     "required", NULL };
	g_autofree gchar *out = NULL;
	g_auto(GStrv) names = NULL;
	guint i;

	/* Exit 1 is "none defined", which leaves nothing to override. */
	if (!run_git(top, args, &out, NULL))
		return g_steal_pointer(&config);

	names = g_strsplit(out, "\n", -1);

	for (i = 0; names[i] != NULL; i++) {
		const gchar *name = names[i] + strlen("filter.");
		const gchar *dot;
		g_autofree gchar *driver = NULL;
		guint k;

		if (!g_str_has_prefix(names[i], "filter."))
			continue;

		/* filter.<driver>.<key>: the driver is up to the last dot. */
		dot = strrchr(name, '.');
		if (dot == NULL)
			continue;

		driver = g_strndup(name, (gsize)(dot - name));

		if (g_hash_table_contains(seen, driver))
			continue;

		for (k = 0; keys[k] != NULL; k++) {
			g_ptr_array_add(config, g_strdup_printf("filter.%s.%s", driver,
			                                        keys[k]));
			g_ptr_array_add(config, g_strdup(
				g_strcmp0(keys[k], "required") == 0 ? "false" : ""));
		}

		g_hash_table_add(seen, g_steal_pointer(&driver));
	}

	return g_steal_pointer(&config);
}

/*
 * @rev as the commit it names, or NULL.  Never handed to git where an
 * option could be: refused when it starts with '-' or holds a space or
 * a control character, then resolved with --end-of-options, and only the
 * resulting object name goes on blame's command line.  Without this
 * `--ignore-revs-file=<file>` as a revision made git print that file's
 * first line in its error.
 */
static gchar *
resolve_rev(const gchar *top, const gchar *rev, GError **error)
{
	g_autofree gchar *spec = NULL;
	g_autofree gchar *out = NULL;
	const gchar *p;
	const gchar *args[] = { "rev-parse", "--verify", "--quiet",
	                        "--end-of-options", NULL, NULL };

	for (p = rev; *p != '\0'; p++)
		if ((guchar)*p <= 0x20 || (guchar)*p == 0x7f)
			break;

	if (rev[0] == '-' || *p != '\0' || strlen(rev) > 255) {
		g_set_error_literal(error, CLAWT_ERROR, CLAWT_ERROR_INVALID_ARGUMENT,
		                    "rev must name a commit: a branch, a tag or an "
		                    "object name");
		return NULL;
	}

	spec = g_strdup_printf("%s^{commit}", rev);
	args[4] = spec;

	if (!run_git(top, args, &out, NULL) ||
	    strspn(g_strstrip(out), "0123456789abcdef") != strlen(out) ||
	    (strlen(out) != 40 && strlen(out) != 64)) {
		g_set_error_literal(error, CLAWT_ERROR, CLAWT_ERROR_INVALID_ARGUMENT,
		                    "rev names no commit in that repository");
		return NULL;
	}

	return g_steal_pointer(&out);
}

JsonNode *
clawt_provenance_blame(
	const gchar  *path,
	const gchar  *repo,
	const gchar  *rev,
	guint         first,
	guint         last,
	GError      **error
){
	return clawt_provenance_blame_within(path, repo, rev, first, last, NULL,
	                                     error);
}

JsonNode *
clawt_provenance_blame_within(
	const gchar         *path,
	const gchar         *repo,
	const gchar         *rev,
	guint                first,
	guint                last,
	const gchar * const *roots,
	GError             **error
){
	g_autoptr(JsonBuilder) builder = json_builder_new();
	g_autoptr(GPtrArray) work_tree_config = NULL;
	g_autofree gchar *absolute = NULL;
	g_autofree gchar *top = NULL;
	g_autofree gchar *relative = NULL;
	g_autofree gchar *range = NULL;
	g_autofree gchar *out = NULL;
	g_autofree gchar *sha = NULL;
	g_autoptr(GPtrArray) commits = NULL;
	g_autoptr(GPtrArray) args = g_ptr_array_new();
	guint i;

	g_return_val_if_fail(path != NULL, NULL);

	if (first == 0) {
		g_set_error_literal(error, CLAWT_ERROR, CLAWT_ERROR_INVALID_ARGUMENT,
		                    "lines are counted from 1");
		return NULL;
	}

	if (last < first)
		last = first;

	if (last - first >= BLAME_MAX_LINES) {
		g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_INVALID_ARGUMENT,
		            "at most %u lines at a time", (guint)BLAME_MAX_LINES);
		return NULL;
	}

	absolute = resolve_path(path, repo);

	/*
	 * Confined: the file, and the directory named as the repository,
	 * must be under one of @roots before git is run anywhere -- git
	 * reads a repository's configuration as it starts.
	 */
	if (roots != NULL) {
		g_autofree gchar *repo_path = repo != NULL
			? resolve_path(repo, NULL) : NULL;

		if (!within_any(absolute, roots) ||
		    (repo_path != NULL && !within_any(repo_path, roots))) {
			g_set_error_literal(error, CLAWT_ERROR,
			                    CLAWT_ERROR_PERMISSION_DENIED,
			                    CLAWT_PROVENANCE_NOT_YOURS);
			return NULL;
		}
	}

	top = toplevel_of(absolute, error);

	if (top == NULL)
		return NULL;

	/*
	 * And the repository git found: core.worktree, or a `.git` file in a
	 * subdirectory, can put the top level somewhere else.
	 */
	if (roots != NULL && !within_any(top, roots)) {
		g_set_error_literal(error, CLAWT_ERROR, CLAWT_ERROR_PERMISSION_DENIED,
		                    CLAWT_PROVENANCE_NOT_YOURS);
		return NULL;
	}

	/* A path named against one repository may not reach into another. */
	if (repo != NULL) {
		g_autofree gchar *repo_path = resolve_path(repo, NULL);
		g_autofree gchar *repo_top = toplevel_of(repo_path, NULL);

		if (repo_top == NULL || g_strcmp0(repo_top, top) != 0) {
			g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_INVALID_ARGUMENT,
			            "%s is not inside %s", path, repo);
			return NULL;
		}
	}

	if (!g_str_has_prefix(absolute, top) ||
	    (absolute[strlen(top)] != '/' && absolute[strlen(top)] != '\0')) {
		g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_INVALID_ARGUMENT,
		            "%s is not inside the repository at %s", path, top);
		return NULL;
	}

	relative = g_strdup(absolute[strlen(top)] == '/'
	                    ? absolute + strlen(top) + 1 : "");

	if (*relative == '\0') {
		g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_INVALID_ARGUMENT,
		            "%s is the repository itself, not a file in it", path);
		return NULL;
	}

	if (rev != NULL && *rev != '\0') {
		sha = resolve_rev(top, rev, error);
		if (sha == NULL)
			return NULL;
	} else {
		work_tree_config = blame_work_tree_config(top);
	}

	/*
	 * -w ignores whitespace-only rewrites, -M and -C follow a line moved
	 * within the file or copied from another -- including a merge that
	 * rewrote it, which would otherwise take the credit for it.
	 */
	range = g_strdup_printf("%u,%u", first, last);
	g_ptr_array_add(args, (gpointer)"blame");
	g_ptr_array_add(args, (gpointer)"--no-textconv");
	g_ptr_array_add(args, (gpointer)"--no-ignore-revs-file");
	g_ptr_array_add(args, (gpointer)"-w");
	g_ptr_array_add(args, (gpointer)"-M");
	g_ptr_array_add(args, (gpointer)"-C");
	g_ptr_array_add(args, (gpointer)"--porcelain");
	g_ptr_array_add(args, (gpointer)"-L");
	g_ptr_array_add(args, range);
	if (sha != NULL)
		g_ptr_array_add(args, sha);
	g_ptr_array_add(args, (gpointer)"--");
	g_ptr_array_add(args, relative);
	g_ptr_array_add(args, NULL);

	if (!run_git_full(top, FALSE, work_tree_config,
	                  (const gchar * const *)args->pdata, &out, error)) {
		const gchar *tracked[] = { "ls-files", "--error-unmatch", "--",
		                           relative, NULL };

		/*
		 * A file git does not track yet has no history at all: every
		 * line is uncommitted, which is an answer, not an error.  Only
		 * for the work tree; a revision that lacks the file is refused.
		 */
		if ((rev != NULL && *rev != '\0') ||
		    !g_file_test(absolute, G_FILE_TEST_IS_REGULAR) ||
		    run_git(top, tracked, NULL, NULL))
			return NULL;

		g_clear_error(error);

		{
			GString *fake = g_string_new(NULL);
			guint n;

			for (n = first; n <= last; n++)
				g_string_append_printf(fake, "%s %u %u 1\n\t\n",
				                       UNCOMMITTED_SHA, n, n);

			g_free(out);
			out = g_string_free(fake, FALSE);
		}
	}

	commits = parse_porcelain(out);

	json_builder_begin_object(builder);
	json_builder_set_member_name(builder, "repo");
	json_builder_add_string_value(builder, top);
	json_builder_set_member_name(builder, "path");
	json_builder_add_string_value(builder, relative);
	json_builder_set_member_name(builder, "line");
	json_builder_add_int_value(builder, first);
	json_builder_set_member_name(builder, "line_end");
	json_builder_add_int_value(builder, last);
	if (rev != NULL && *rev != '\0') {
		json_builder_set_member_name(builder, "rev");
		json_builder_add_string_value(builder, rev);
	}

	json_builder_set_member_name(builder, "commits");
	json_builder_begin_array(builder);

	for (i = 0; i < commits->len; i++) {
		BlameCommit *commit = g_ptr_array_index(commits, i);
		gboolean uncommitted = g_strcmp0(commit->sha, UNCOMMITTED_SHA) == 0;
		guint j;

		json_builder_begin_object(builder);

		json_builder_set_member_name(builder, "lines");
		json_builder_begin_array(builder);
		for (j = 0; j < commit->lines->len; j++)
			json_builder_add_int_value(builder,
			                           g_array_index(commit->lines, guint, j));
		json_builder_end_array(builder);

		json_builder_set_member_name(builder, "uncommitted");
		json_builder_add_boolean_value(builder, uncommitted);

		if (!uncommitted) {
			gboolean any = FALSE;
			g_autofree gchar *abbreviated = g_strndup(commit->sha, 7);

			json_builder_set_member_name(builder, "sha");
			json_builder_add_string_value(builder, commit->sha);
			json_builder_set_member_name(builder, "short");
			json_builder_add_string_value(builder, abbreviated);
			json_builder_set_member_name(builder, "summary");
			json_builder_add_string_value(builder, commit->summary != NULL
			                              ? commit->summary : "");
			json_builder_set_member_name(builder, "author");
			json_builder_add_string_value(builder, commit->author != NULL
			                              ? commit->author : "");
			json_builder_set_member_name(builder, "email");
			json_builder_add_string_value(builder, commit->email != NULL
			                              ? commit->email : "");
			json_builder_set_member_name(builder, "at");
			json_builder_add_int_value(builder, commit->at);

			add_trailers(builder, top, commit->sha, &any);

			/* The branch is the fallback, and only when there is no trailer. */
			if (!any)
				add_branch_tasks(builder, top, commit->sha);
		}

		json_builder_end_object(builder);
	}

	json_builder_end_array(builder);
	json_builder_end_object(builder);

	return json_builder_get_root(builder);
}

gboolean
clawt_provenance_is_ancestor(
	const gchar *repo,
	const gchar *commit,
	const gchar *of
){
	const gchar *args[] = { "merge-base", "--is-ancestor", commit, of, NULL };

	g_return_val_if_fail(repo != NULL, FALSE);

	if (commit == NULL || of == NULL)
		return FALSE;

	/* Exit 1 is "no", anything else a failure: both read as no here. */
	return run_git(repo, args, NULL, NULL);
}

/* ── Reading: a line of a diff ───────────────────────────────────── */

gboolean
clawt_provenance_diff_locate(
	const gchar  *diff,
	guint         index,
	gchar       **out_path,
	guint        *out_line
){
	g_auto(GStrv) lines = NULL;
	g_autofree gchar *file = NULL;
	guint new_line = 0;
	guint old_left = 0;
	guint new_left = 0;
	guint i;

	if (diff == NULL)
		return FALSE;

	lines = g_strsplit(diff, "\n", -1);

	for (i = 0; lines[i] != NULL && i <= index; i++) {
		const gchar *line = lines[i];
		gboolean in_hunk = (old_left > 0 || new_left > 0);

		if (!in_hunk) {
			if (g_str_has_prefix(line, "diff --git ")) {
				g_clear_pointer(&file, g_free);
				continue;
			}

			if (g_str_has_prefix(line, "+++ ")) {
				g_clear_pointer(&file, g_free);
				if (g_str_has_prefix(line, "+++ b/"))
					file = g_strdup(line + 6);
				continue;
			}

			if (g_str_has_prefix(line, "@@ ")) {
				guint old_start = 0;
				guint old_count = 1;
				guint new_start = 0;
				guint new_count = 1;
				const gchar *p = line + 3;
				gchar *end = NULL;

				/* @@ -a[,b] +c[,d] @@ */
				if (*p == '-') {
					old_start = (guint)g_ascii_strtoull(p + 1, &end, 10);
					p = end;
					if (*p == ',') {
						old_count = (guint)g_ascii_strtoull(p + 1, &end, 10);
						p = end;
					}
				}

				while (*p == ' ')
					p++;

				if (*p == '+') {
					new_start = (guint)g_ascii_strtoull(p + 1, &end, 10);
					p = end;
					if (*p == ',') {
						new_count = (guint)g_ascii_strtoull(p + 1, &end, 10);
						p = end;
					}
				}

				(void)old_start;
				old_left = old_count;
				new_left = new_count;
				new_line = new_start;
			}

			continue;
		}

		/* Inside a hunk. */
		if (line[0] == '\\')
			continue;

		if (line[0] == '-') {
			if (old_left > 0)
				old_left--;
			continue;
		}

		if (line[0] == '+' || line[0] == ' ' || line[0] == '\0') {
			if (i == index && file != NULL) {
				if (out_path != NULL)
					*out_path = g_strdup(file);
				if (out_line != NULL)
					*out_line = new_line;
				return TRUE;
			}

			if (line[0] != '+' && old_left > 0)
				old_left--;
			if (new_left > 0)
				new_left--;
			new_line++;
		}
	}

	return FALSE;
}

/* ── Rendering ───────────────────────────────────────────────────── */

static const gchar *
member_string(JsonObject *object, const gchar *name)
{
	JsonNode *node;

	if (object == NULL || !json_object_has_member(object, name))
		return NULL;

	node = json_object_get_member(object, name);

	if (node == NULL || !JSON_NODE_HOLDS_VALUE(node) ||
	    json_node_get_value_type(node) != G_TYPE_STRING)
		return NULL;

	return json_node_get_string(node);
}

static gint64
member_int(JsonObject *object, const gchar *name, gint64 fallback)
{
	JsonNode *node;

	if (object == NULL || !json_object_has_member(object, name))
		return fallback;

	node = json_object_get_member(object, name);

	if (node == NULL || !JSON_NODE_HOLDS_VALUE(node))
		return fallback;

	return json_node_get_int(node);
}

/* `12`, `12-14`, or `12, 15-16` for the lines an answer covers. */
static gchar *
lines_label(JsonArray *lines)
{
	g_autoptr(GString) out = g_string_new(NULL);
	guint length = lines != NULL ? json_array_get_length(lines) : 0;
	guint i = 0;

	while (i < length) {
		gint64 start = json_array_get_int_element(lines, i);
		gint64 end = start;

		while (i + 1 < length &&
		       json_array_get_int_element(lines, i + 1) == end + 1) {
			end++;
			i++;
		}

		if (out->len > 0)
			g_string_append(out, ", ");

		if (end == start)
			g_string_append_printf(out, "%" G_GINT64_FORMAT, start);
		else
			g_string_append_printf(out, "%" G_GINT64_FORMAT "-%"
			                       G_GINT64_FORMAT, start, end);
		i++;
	}

	return g_string_free(g_steal_pointer(&out), FALSE);
}

/* Continuation lines line up under the first line's text. */
static void
append_wrapped(GString *out, const gchar *label, const gchar *text)
{
	g_auto(GStrv) parts = g_strsplit(text != NULL ? text : "", "\n", -1);
	guint i;

	for (i = 0; parts[i] != NULL; i++) {
		if (i == 0)
			g_string_append_printf(out, "  %-9s%s\n", label, parts[i]);
		else
			g_string_append_printf(out, "  %-9s%s\n", "", parts[i]);
	}
}

gchar *
clawt_provenance_render_text(JsonObject *answer, gboolean tree)
{
	g_autoptr(GString) out = g_string_new(NULL);
	const gchar *path;
	JsonArray *answers;
	guint i;

	g_return_val_if_fail(answer != NULL, NULL);

	path = member_string(answer, "path");
	answers = json_object_has_member(answer, "answers")
		? json_object_get_array_member(answer, "answers") : NULL;

	for (i = 0; answers != NULL && i < json_array_get_length(answers); i++) {
		JsonObject *one = json_array_get_object_element(answers, i);
		JsonObject *commit = json_object_has_member(one, "commit")
			? json_object_get_object_member(one, "commit") : NULL;
		JsonArray *hops = json_object_has_member(one, "hops")
			? json_object_get_array_member(one, "hops") : NULL;
		JsonArray *checks = json_object_has_member(one, "checks")
			? json_object_get_array_member(one, "checks") : NULL;
		JsonArray *lines = json_object_has_member(one, "lines")
			? json_object_get_array_member(one, "lines") : NULL;
		g_autofree gchar *where = lines_label(lines);
		guint j;

		if (i > 0)
			g_string_append_c(out, '\n');

		g_string_append_printf(out, "%s:%s", path != NULL ? path : "?", where);

		if (commit != NULL)
			g_string_append_printf(out, "  %s  \"%s\"",
			                       member_string(commit, "short") != NULL
			                           ? member_string(commit, "short") : "",
			                       member_string(commit, "summary") != NULL
			                           ? member_string(commit, "summary") : "");

		g_string_append_c(out, '\n');

		if (member_string(one, "said") != NULL)
			append_wrapped(out, "", member_string(one, "said"));

		for (j = 0; hops != NULL && j < json_array_get_length(hops); j++) {
			JsonObject *hop = json_array_get_object_element(hops, j);

			/*
			 * The delegation chain above the direct delegator is --tree's;
			 * without it the reader gets who asked and the root request.
			 */
			if (!tree && g_strcmp0(member_string(hop, "kind"), "asked_by") == 0
			    && member_int(hop, "depth", 1) > 1)
				continue;

			append_wrapped(out, member_string(hop, "label") != NULL
			                        ? member_string(hop, "label") : "",
			               member_string(hop, "text"));
		}

		for (j = 0; checks != NULL && j < json_array_get_length(checks); j++)
			append_wrapped(out, "note", json_array_get_string_element(checks,
			                                                          j));
	}

	if (out->len == 0)
		g_string_append(out, "nothing to say about those lines\n");

	return g_string_free(g_steal_pointer(&out), FALSE);
}
