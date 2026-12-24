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
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/stat.h>

#include <glib/gstdio.h>

#include "clawtilla.h"
#include "task/clawt-provenance.h"
#include "task/clawt-provenance-private.h"
#include "task/clawt-git-confine.h"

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
 * is sorted).
 *
 * Filters are not in that list, because no list can hold them: a filter
 * driver's name is the repository's to choose, and a repository can
 * serve each git process a different configuration (an include.path
 * naming a FIFO), so names read by one process say nothing about the
 * next (#149 round 2, finding 1).  Instead no command here ever runs a
 * filter: git applies one only when it converts between a work-tree file
 * and a blob (blame, diff or add of the work tree, checkout), and every
 * command here reads commits and blobs from the object store -- blame
 * is always given a commit, and what the work tree changed is worked out
 * in C (work_tree_lines()).  GIT_INDEX_FILE names an index that cannot
 * exist, so not even diff's shortcut of reading an unchanged blob from
 * the work tree has a file to take.
 *
 * What git reads from the environment is cleared too (SCRUBBED_ENV), so
 * a daemon started from inside some other git command does not hand it
 * that one's repository, and the system configuration is not read
 * (GIT_CONFIG_NOSYSTEM): the operator's global configuration still is,
 * except for an agent's question, where it is not read either.  trace2.*
 * is only ever read from system and global configuration, so a
 * repository cannot point git's trace at a file.  Replace refs are
 * ignored (GIT_NO_REPLACE_OBJECTS): an object name means what it hashes.
 *
 * Nor does any command after the repository is found read a file of the
 * work tree (#149 round 3): mailmap.file and mailmap.blob do not switch
 * off the work tree's own .mailmap, which blame and show read even of a
 * commit -- a FIFO there held git to its deadline, and a crafted one
 * renamed the author of any line -- and .gitattributes is read the same
 * way.  So once rev-parse has named the repository's git directory,
 * every later run gets it as GIT_DIR, with GIT_WORK_TREE (and its
 * directory) an empty one the daemon made for the question (GitRead
 * @git_dir, @work_tree): there is no work-tree file for git to open.
 * The two discovery runs (rev-parse --show-toplevel and --git-dir) read
 * no work-tree file.
 *
 * And every reading run is confined where the kernel can (GitRead,
 * clawt-git-confine.h): it writes nothing, creates no socket, executes
 * only git and ld.so -- which runs any ELF it can read, so what holds is
 * that whatever runs is under the same rules -- and, for an agent's
 * question, reads only beneath the directories the agent may ask about,
 * the repositories they belong to and the empty work tree.  That last is what makes the checks in
 * clawt_provenance_blame_confined() hold against a repository changed
 * between the check and git's read (#149 round 2, finding 2).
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

/*
 * How a reading run is made.  @confine is the Landlock ruleset its git
 * runs under (NULL: none, where the kernel has none and the operator is
 * asking); @isolated leaves the operator's global configuration unread,
 * for an agent's question -- it is outside what the agent's git may read.
 *
 * @git_dir, once the repository is found, is its git directory, and
 * @work_tree the empty directory git is given as its work tree and runs
 * in: from then on no run reads a file of the real work tree.  Both
 * %NULL for the runs that find the repository.
 */
typedef struct {
	ClawtGitConfine *confine;
	gboolean         isolated;
	const gchar     *git_dir;
	const gchar     *work_tree;
} GitRead;

/*
 * The empty work tree of one question: a directory of the daemon's own,
 * made private and then read-only, removed when the question is
 * answered.  git needs nothing in it -- every command given it reads
 * commits and blobs -- and finds nothing there.
 */
typedef gchar EmptyTree;

/*
 * The daemon's state directory, for empty_tree_parent() when the session
 * has no XDG_RUNTIME_DIR.  Set once at start-up, read from the workers
 * that answer questions, hence the lock.
 */
G_LOCK_DEFINE_STATIC(empty_tree_state);
static gchar *empty_tree_state_dir = NULL;

void
clawt_provenance_set_state_dir(const gchar *state_dir)
{
	G_LOCK(empty_tree_state);
	g_free(empty_tree_state_dir);
	empty_tree_state_dir = state_dir != NULL
		? clawt_expand_path(state_dir) : NULL;
	G_UNLOCK(empty_tree_state);
}

/*
 * Where the empty work trees are made (#149 round 4): a 0700 directory of
 * the daemon's own, never the shared temporary directory.  In /tmp any
 * process running as the daemon's user -- an agent's tool, which may write
 * /tmp -- could remove the tree (it is the owner; the sticky bit does not
 * stop it) and put a symlink to a directory under the roots in its place,
 * so git -C and GIT_WORK_TREE would follow it and read that directory's
 * .mailmap.  Under $XDG_RUNTIME_DIR/clawtilla/why, or <state_dir>/why
 * when the session has no runtime directory, nothing confined can write.
 *
 * XDG_RUNTIME_DIR is read directly rather than through
 * g_get_user_runtime_dir(), which falls back to the cache directory when
 * it is unset; and it is read on every call, so a test may change it.
 */
static gchar *
empty_tree_parent(GError **error)
{
	const gchar *runtime = g_getenv("XDG_RUNTIME_DIR");
	g_autofree gchar *dir = NULL;
	struct stat st;

	/* The session's runtime directory, then the daemon's state. */
	if (runtime != NULL && g_path_is_absolute(runtime)) {
		dir = g_build_filename(runtime, "clawtilla", "why", NULL);
	} else {
		G_LOCK(empty_tree_state);
		if (empty_tree_state_dir != NULL)
			dir = g_build_filename(empty_tree_state_dir, "why", NULL);
		G_UNLOCK(empty_tree_state);
		if (dir == NULL)
			dir = g_build_filename(g_get_user_state_dir(), "clawtilla",
			                       "why", NULL);
	}

	/*
	 * Made 0700 (clawt_ensure_dir() sets the mode past the umask), then
	 * checked to be a real directory of this user's: a symlink or
	 * somebody else's directory is refused, not followed.
	 */
	if (!clawt_ensure_dir(dir, 0700, error))
		return NULL;
	if (lstat(dir, &st) != 0 || !S_ISDIR(st.st_mode) ||
	    st.st_uid != getuid() || (st.st_mode & 0077) != 0) {
		g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_PERMISSION_DENIED,
		            "%s is not a private directory of this user's, so no "
		            "work tree is made there", dir);
		return NULL;
	}

	return g_steal_pointer(&dir);
}

gchar *
clawt_provenance_empty_tree_parent(GError **error)
{
	return empty_tree_parent(error);
}

static EmptyTree *
empty_tree_new(GError **error)
{
	g_autofree gchar *parent = NULL;
	gchar *path;

	parent = empty_tree_parent(error);
	if (parent == NULL)
		return NULL;

	path = g_build_filename(parent, "clawtilla-why-XXXXXX", NULL);
	if (g_mkdtemp_full(path, 0700) == NULL) {
		gint saved = errno;

		g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_FAILED,
		            "cannot make a work tree in %s: %s", parent,
		            g_strerror(saved));
		g_free(path);
		return NULL;
	}

	if (g_chmod(path, 0500) != 0) {
		gint saved = errno;

		g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_FAILED,
		            "cannot make %s read-only: %s", path,
		            g_strerror(saved));
		(void)g_rmdir(path);
		g_free(path);
		return NULL;
	}

	return path;
}

static void
empty_tree_free(EmptyTree *path)
{
	if (path == NULL)
		return;

	(void)g_rmdir(path);
	g_free(path);
}

G_DEFINE_AUTOPTR_CLEANUP_FUNC(EmptyTree, empty_tree_free)

/*
 * An index file that cannot exist: a missing index is an empty one to
 * git, and an empty index gives no command a way to the work tree.
 * Nothing can create a file in /proc/self, and the lookup fails before
 * any confinement is asked.
 */
#define NO_INDEX_FILE "/proc/self/clawtilla-no-index"

/* One run: what the worker's private loop waits on. */
typedef struct {
	GSubprocess  *process;
	GCancellable *cancellable;
	GBytes       *out;
	GBytes       *err;
	GError       *error;
	gboolean      done;
	gboolean      timed_out;
} GitRun;

static void
on_git_communicated(GObject *source, GAsyncResult *result, gpointer data)
{
	GitRun *run = data;

	(void)g_subprocess_communicate_finish(G_SUBPROCESS(source), result,
	                                      &run->out, &run->err, &run->error);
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
 * `git --no-pager -C <dir> <args>` -- or, once @read knows the git
 * directory, `-C <empty work tree>` with GIT_DIR and GIT_WORK_TREE set,
 * @directory then naming the repository only in messages -- with
 * HARDENED_CONFIG as command-line
 * configuration, through GIT_CONFIG_COUNT so a key or a value may hold
 * any character.  @keep_hooks_path leaves core.hooksPath alone, for the
 * one question that is about it (installing the hook).  Nothing can
 * prompt or page.
 *
 * @read is a reading run's (GitRead); %NULL is the installer's, which
 * writes the checkout's configuration and so is neither confined nor
 * kept from the index.
 *
 * No `-c safe.directory`: git's ownership check stays on.  It refuses a
 * repository another user owns, and nothing here needs one -- a task's
 * checkout is the daemon's, made by the daemon's user -- while switching
 * it off is what let a repository's configuration apply at all to a git
 * that never asked for it (#149 round 2, item 3).
 *
 * stdout comes back as bytes, NUL-terminated, with its length in
 * @out_length (nullable): a blob need not be text.
 *
 * A failure's message carries what git said on stderr, after
 * GIT_SAID_MARK: the operator's doors show it; an agent's never does
 * (clawt_provenance_error_for_agent()).
 */
static gboolean
run_git_full(
	const gchar         *directory,
	gboolean             keep_hooks_path,
	const GitRead       *read,
	const gchar * const *args,
	gchar              **out_stdout,
	gsize               *out_length,
	GError             **error
){
	g_autoptr(GSubprocessLauncher) launcher = NULL;
	g_autoptr(GMainContext) context = NULL;
	g_autoptr(GPtrArray) argv = g_ptr_array_new();
	g_autoptr(GPtrArray) config = g_ptr_array_new();
	g_autofree gchar *count = NULL;
	g_autoptr(GBytes) nothing = NULL;
	GitRun run = { 0 };
	GSource *timer;
	gboolean ok = FALSE;
	gboolean found;
	guint i;

	/* Found already: git runs in the empty work tree, at that git dir. */
	found = read != NULL && read->git_dir != NULL && read->work_tree != NULL;

	g_ptr_array_add(argv, (gpointer)"git");
	g_ptr_array_add(argv, (gpointer)"--no-pager");
	g_ptr_array_add(argv, (gpointer)"-C");
	g_ptr_array_add(argv, (gpointer)(found ? read->work_tree : directory));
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

	launcher = g_subprocess_launcher_new(G_SUBPROCESS_FLAGS_STDIN_PIPE |
	                                     G_SUBPROCESS_FLAGS_STDOUT_PIPE |
	                                     G_SUBPROCESS_FLAGS_STDERR_PIPE);
	for (i = 0; SCRUBBED_ENV[i] != NULL; i++)
		g_subprocess_launcher_unsetenv(launcher, SCRUBBED_ENV[i]);
	g_subprocess_launcher_setenv(launcher, "GIT_TERMINAL_PROMPT", "0", TRUE);
	g_subprocess_launcher_setenv(launcher, "GIT_PAGER", "cat", TRUE);
	g_subprocess_launcher_setenv(launcher, "GIT_CONFIG_NOSYSTEM", "1", TRUE);
	g_subprocess_launcher_setenv(launcher, "GIT_NO_LAZY_FETCH", "1", TRUE);
	g_subprocess_launcher_setenv(launcher, "GIT_NO_REPLACE_OBJECTS", "1",
	                             TRUE);
	g_subprocess_launcher_setenv(launcher, "LC_ALL", "C", TRUE);

	if (read != NULL) {
		g_subprocess_launcher_setenv(launcher, "GIT_INDEX_FILE",
		                             NO_INDEX_FILE, TRUE);
		/*
		 * Set after SCRUBBED_ENV cleared both.  An explicit GIT_DIR skips
		 * the ownership check discovery makes, so it is only ever set from
		 * what a discovery run under that check printed.
		 */
		if (found) {
			g_subprocess_launcher_setenv(launcher, "GIT_DIR", read->git_dir,
			                             TRUE);
			g_subprocess_launcher_setenv(launcher, "GIT_WORK_TREE",
			                             read->work_tree, TRUE);
		}
		if (read->isolated)
			g_subprocess_launcher_setenv(launcher, "GIT_CONFIG_GLOBAL",
			                             "/dev/null", TRUE);
		if (read->confine != NULL &&
		    !clawt_git_confine_attach(read->confine, launcher, error))
			return FALSE;
	}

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
	nothing = g_bytes_new_static("", 0);
	g_subprocess_communicate_async(run.process, nothing, run.cancellable,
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
		gsize size = 0;
		const gchar *raw = run.err != NULL
			? g_bytes_get_data(run.err, &size) : NULL;
		g_autofree gchar *said = g_utf8_make_valid(raw != NULL ? raw : "",
		                                           (gssize)size);

		g_strstrip(said);
		g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_FAILED,
		            "git %s in %s failed" GIT_SAID_MARK "%s", args[0],
		            directory, *said != '\0' ? said : "no reason given");
	} else {
		gsize size = 0;
		const gchar *raw = run.out != NULL
			? g_bytes_get_data(run.out, &size) : NULL;

		if (out_stdout != NULL) {
			gchar *copy = g_malloc(size + 1);

			if (size > 0)
				memcpy(copy, raw, size);
			copy[size] = '\0';
			*out_stdout = copy;
		}
		if (out_length != NULL)
			*out_length = size;
		ok = TRUE;
	}

	g_clear_error(&run.error);
	g_clear_pointer(&run.out, g_bytes_unref);
	g_clear_pointer(&run.err, g_bytes_unref);
	g_clear_object(&run.cancellable);
	g_clear_object(&run.process);

	return ok;
}

/*
 * A reading run whose stdout is text: valid UTF-8 whatever git printed
 * (an author's name is anybody's bytes), ready for JSON.
 */
static gboolean
run_git_read(
	const GitRead       *read,
	const gchar         *directory,
	const gchar * const *args,
	gchar              **out_stdout,
	GError             **error
){
	g_autofree gchar *raw = NULL;
	gsize length = 0;

	if (!run_git_full(directory, FALSE, read, args,
	                  out_stdout != NULL ? &raw : NULL, &length, error))
		return FALSE;

	if (out_stdout != NULL)
		*out_stdout = g_utf8_make_valid(raw, (gssize)length);

	return TRUE;
}

/* The installer's run: hardened, but it writes, so not a reading one. */
static gboolean
run_git(
	const gchar         *directory,
	const gchar * const *args,
	gchar              **out_stdout,
	GError             **error
){
	return run_git_full(directory, FALSE, NULL, args, out_stdout, NULL,
	                    error);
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
	if (!clawt_beneath_read(checkout, dot_git, FALSE, CLAWT_BENEATH_TEXT_MAX,
	                        &contents, NULL, NULL))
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

/*
 * Whether @git_dir says that it is @checkout's.  Git keeps the way back
 * from a worktree's directory in its `gitdir` file.
 */
static gboolean
is_own_worktree(const gchar *checkout, const gchar *git_dir)
{
	g_autofree gchar *dot_git = g_build_filename(checkout, ".git", NULL);
	g_autofree gchar *path = g_build_filename(git_dir, "gitdir", NULL);
	g_autofree gchar *back = NULL;
	g_autofree gchar *absolute = NULL;
	struct stat ours;
	struct stat theirs;

	/* followed: it is only compared with what is ours */
	if (!clawt_beneath_read(git_dir, path, TRUE, CLAWT_BENEATH_TEXT_MAX,
	                        &back, NULL, NULL))
		return FALSE;

	/* relative with worktree.useRelativePaths */
	absolute = g_canonicalize_filename(g_strchomp(back), git_dir);

	return stat(dot_git, &ours) == 0 && stat(absolute, &theirs) == 0 &&
	       ours.st_dev == theirs.st_dev && ours.st_ino == theirs.st_ino;
}

/*
 * The same for the two that write in it.  Its `.git` is never a link in a
 * checkout clawtilla made, and the agent it was made for can have put one
 * there since: what they write would land where it leads (VENTURE #1021).
 * A worktree's `.git` is a file the agent can edit just as well, so the
 * directory it names has to name this checkout back: another agent's does
 * not, nor does any that is no worktree's.
 */
static gchar *
own_git_dir(const gchar *checkout, GError **error)
{
	g_autofree gchar *dot_git = g_build_filename(checkout, ".git", NULL);
	gchar *dir;

	if (g_file_test(dot_git, G_FILE_TEST_IS_SYMLINK)) {
		g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_CONFINEMENT,
		            "%s is a link, so nothing is written there", dot_git);
		return NULL;
	}

	dir = clawt_provenance_git_dir(checkout);
	if (dir == NULL)
		g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_NOT_FOUND,
		            "%s is not a git checkout", checkout);
	else if (!g_file_test(dot_git, G_FILE_TEST_IS_DIR) &&
	         !is_own_worktree(checkout, dir)) {
		g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_CONFINEMENT,
		            "%s names %s, which is not this checkout's, so nothing is "
		            "written there", dot_git, dir);
		g_clear_pointer(&dir, g_free);
	}

	return dir;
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
write_script(const gchar *git_dir, const gchar *path, const gchar *text,
             GError **error)
{
	/* its mode set whatever the umask: a hook must run */
	return clawt_beneath_write(git_dir, path, FALSE, text, -1, 0755, error);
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
	const gchar  *author_name,
	const gchar  *author_email,
	gboolean      trailers,
	GError      **error
){
	g_autofree gchar *git_dir = NULL;
	g_autofree gchar *base = NULL;
	g_autofree gchar *hooks = NULL;
	g_autofree gchar *hook_path = NULL;
	guint i;

	g_return_val_if_fail(checkout != NULL, FALSE);
	g_return_val_if_fail((author_name == NULL) == (author_email == NULL),
	                     FALSE);

	git_dir = own_git_dir(checkout, error);

	if (git_dir == NULL)
		return FALSE;

	base = g_build_filename(git_dir, PROVENANCE_DIR, NULL);
	hooks = g_build_filename(base, PROVENANCE_HOOKS, NULL);

	if (!clawt_beneath_mkdir(git_dir, hooks, FALSE, 0755, error))
		return FALSE;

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
		if (!run_git_full(checkout, TRUE, NULL, args, &original, NULL,
		                  error))
			return FALSE;
		g_strstrip(original);

		if (g_strcmp0(original, hooks) != 0 &&
		    !clawt_beneath_write(git_dir, record, FALSE, original, -1, 0644,
		                         error))
			return FALSE;
	}

	for (i = 0; SHIM_HOOKS[i] != NULL; i++) {
		g_autofree gchar *shim = g_build_filename(hooks, SHIM_HOOKS[i],
		                                          NULL);

		if (!write_script(git_dir, shim, SHIM_SCRIPT, error))
			return FALSE;
	}

	{
		g_autofree gchar *trailer = g_build_filename(hooks,
		                                             "prepare-commit-msg",
		                                             NULL);

		if (!write_script(git_dir, trailer, trailers ? TRAILER_SCRIPT : SHIM_SCRIPT,
		                  error))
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

	if (!set_config(checkout, worktree, "core.hooksPath", hook_path, error))
		return FALSE;

	if (author_name == NULL)
		return TRUE;

	return set_config(checkout, worktree, "user.name", author_name, error) &&
	       set_config(checkout, worktree, "user.email", author_email, error);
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

	git_dir = own_git_dir(checkout, error);

	if (git_dir == NULL)
		return FALSE;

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

	return clawt_beneath_write(git_dir, path, FALSE, text->str,
	                           (gssize)text->len, 0644, error);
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

static gboolean is_object_name(const gchar *text);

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

			/* SHA-1 or SHA-256 names, as everywhere else here. */
			if (g_strv_length(parts) < 3 || !is_object_name(parts[0]))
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
add_trailers(JsonBuilder *builder, const GitRead *read, const gchar *top,
             const gchar *sha, gboolean *out_any)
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

	if (!run_git_read(read, top, args, &out, NULL))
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

		/* No line at all when git printed nothing (or failed). */
		for (i = 1; lines[0] != NULL && lines[i] != NULL; i++) {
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
add_branch_tasks(JsonBuilder *builder, const GitRead *read, const gchar *top,
                 const gchar *sha)
{
	const gchar *args[] = { "branch", "--list", "clawtilla/*", "--contains",
	                        sha, "--format=%(refname:short)", NULL };
	g_autofree gchar *out = NULL;
	g_auto(GStrv) lines = NULL;
	guint i;

	json_builder_set_member_name(builder, "branch_tasks");
	json_builder_begin_array(builder);

	if (run_git_read(read, top, args, &out, NULL)) {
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
toplevel_of(const GitRead *read, const gchar *path, GError **error)
{
	const gchar *args[] = { "rev-parse", "--show-toplevel", NULL };
	g_autofree gchar *directory = NULL;
	g_autofree gchar *out = NULL;

	directory = g_file_test(path, G_FILE_TEST_IS_DIR)
		? g_strdup(path) : g_path_get_dirname(path);

	if (!g_file_test(directory, G_FILE_TEST_IS_DIR) ||
	    !run_git_read(read, directory, args, &out, NULL)) {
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

/* Whether @path (resolved) is one of @roots itself. */
static gboolean
is_a_root(const gchar *path, const gchar * const *roots)
{
	guint i;

	for (i = 0; roots != NULL && roots[i] != NULL; i++) {
		g_autofree gchar *real_root = NULL;

		if (!g_path_is_absolute(roots[i]))
			continue;
		real_root = resolve_path(roots[i], NULL);
		if (g_strcmp0(path, real_root) == 0)
			return TRUE;
	}

	return FALSE;
}

static gboolean
refuse_not_yours(GError **error)
{
	g_set_error_literal(error, CLAWT_ERROR, CLAWT_ERROR_PERMISSION_DENIED,
	                    CLAWT_PROVENANCE_NOT_YOURS);
	return FALSE;
}

/*
 * Up to @limit bytes of the regular file @path, never following a final
 * symbolic link and never waiting on a FIFO (O_NONBLOCK, then refused
 * for not being a regular file).  @roots (nullable): the file, as the
 * kernel opened it, must be under one of them -- a directory swapped for
 * a link after the path was checked lands somewhere else, and that is
 * caught here.  Returns NULL and sets @error otherwise; @out_too_big
 * says the file was bigger than @limit.
 */
static gchar *
read_regular_file(const gchar *path, gsize limit, const gchar * const *roots,
                  gsize *out_length, gboolean *out_too_big, GError **error)
{
	g_autofree gchar *data = NULL;
	struct stat st;
	gsize have = 0;
	gint fd;

	if (out_too_big != NULL)
		*out_too_big = FALSE;

	fd = open(path, O_RDONLY | O_NONBLOCK | O_NOFOLLOW | O_NOCTTY |
	          O_CLOEXEC);

	if (fd < 0) {
		g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_INVALID_ARGUMENT,
		            "cannot read %s: %s", path, g_strerror(errno));
		return NULL;
	}

	if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode)) {
		close(fd);
		g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_INVALID_ARGUMENT,
		            "%s is not a regular file", path);
		return NULL;
	}

	if (roots != NULL) {
		g_autofree gchar *link = g_strdup_printf("/proc/self/fd/%d", fd);
		g_autofree gchar *opened = g_file_read_link(link, NULL);

		if (opened == NULL || !within_any(opened, roots)) {
			close(fd);
			(void)refuse_not_yours(error);
			return NULL;
		}
	}

	if ((guint64)st.st_size > (guint64)limit) {
		close(fd);
		if (out_too_big != NULL)
			*out_too_big = TRUE;
		g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_INVALID_ARGUMENT,
		            "%s is larger than %" G_GSIZE_FORMAT " bytes", path,
		            limit);
		return NULL;
	}

	data = g_malloc((gsize)st.st_size + 1);

	/* It can shrink while read; it is never read past what was sized. */
	while (have < (gsize)st.st_size) {
		gssize got = read(fd, data + have, (gsize)st.st_size - have);

		if (got < 0 && errno == EINTR)
			continue;
		if (got <= 0)
			break;
		have += (gsize)got;
	}

	close(fd);
	data[have] = '\0';
	*out_length = have;

	return g_steal_pointer(&data);
}

/*
 * Whether the object directory @objects (resolved) and every alternate it
 * names, to ALTERNATES_DEPTH (git's own limit), are under @git_roots.
 * objects/info/alternates lets a repository read another's objects as
 * its own: an agent's checkout naming the operator's private repository
 * would answer `why` from that repository's history.  A quoted entry is
 * refused rather than unquoted; nobody needs one.
 */
#define ALTERNATES_DEPTH     (5)
#define ALTERNATES_MAX_BYTES (65536)

static gboolean
objects_within(const gchar *objects, const gchar * const *git_roots,
               guint depth, GError **error)
{
	g_autofree gchar *file = NULL;
	g_autofree gchar *text = NULL;
	g_auto(GStrv) lines = NULL;
	struct stat st;
	gsize length = 0;
	guint i;

	if (!within_any(objects, git_roots))
		return refuse_not_yours(error);

	file = g_build_filename(objects, "info", "alternates", NULL);

	if (lstat(file, &st) != 0)
		return TRUE;

	if (depth >= ALTERNATES_DEPTH || !S_ISREG(st.st_mode))
		return refuse_not_yours(error);

	text = read_regular_file(file, ALTERNATES_MAX_BYTES, NULL, &length, NULL,
	                         NULL);
	if (text == NULL)
		return refuse_not_yours(error);

	lines = g_strsplit(text, "\n", -1);

	for (i = 0; lines[i] != NULL; i++) {
		g_autofree gchar *real = NULL;
		const gchar *entry = g_strstrip(lines[i]);

		if (*entry == '\0' || *entry == '#')
			continue;

		if (*entry == '"')
			return refuse_not_yours(error);

		real = resolve_path(entry, objects);

		if (!objects_within(real, git_roots, depth + 1, error))
			return FALSE;
	}

	return TRUE;
}

/*
 * The git directory and the common directory of the repository found
 * from @directory, both resolved, or FALSE.  A discovery run: @read has
 * no git directory yet, so git finds the repository itself, with its
 * ownership check.
 */
static gboolean
git_dirs_of(const GitRead *read, const gchar *directory,
            gchar **out_git_dir, gchar **out_common)
{
	const gchar *args[] = { "rev-parse", "--path-format=absolute",
	                        "--absolute-git-dir", "--git-common-dir", NULL };
	g_autofree gchar *out = NULL;
	g_auto(GStrv) lines = NULL;

	if (!run_git_read(read, directory, args, &out, NULL))
		return FALSE;

	lines = g_strsplit(g_strstrip(out), "\n", -1);

	if (g_strv_length(lines) != 2 || *g_strstrip(lines[0]) == '\0' ||
	    *g_strstrip(lines[1]) == '\0')
		return FALSE;

	*out_git_dir = resolve_path(lines[0], NULL);
	*out_common = resolve_path(lines[1], NULL);

	return TRUE;
}

/*
 * Whether the repository git found at @top, with @git_dir and @common
 * (git_dirs_of()), is one an agent may read (#149 round 2, finding 2):
 * the work tree's top was checked already; this is where its history
 * comes from.  Its git directory and common directory must each be
 * under @git_roots, the top must be a root itself or have a `.git`
 * directory -- a `.git` *file* below a root points anywhere -- and its
 * objects, alternates included, must be under @git_roots too.
 *
 * These are checks made before git runs; a repository changed between
 * them and git's read is what the confinement of every reading run is
 * for (its reads are limited to the same directories).
 */
static gboolean
repository_within(const gchar *top, const gchar *git_dir,
                  const gchar *common, const gchar * const *roots,
                  const gchar * const *git_roots, GError **error)
{
	g_autofree gchar *objects = NULL;
	g_autofree gchar *real_objects = NULL;

	if (!within_any(git_dir, git_roots) || !within_any(common, git_roots))
		return refuse_not_yours(error);

	if (!is_a_root(top, roots)) {
		g_autofree gchar *dot_git = g_build_filename(top, ".git", NULL);
		struct stat st;

		if (lstat(dot_git, &st) != 0 || !S_ISDIR(st.st_mode))
			return refuse_not_yours(error);
	}

	objects = g_build_filename(common, "objects", NULL);
	real_objects = resolve_path(objects, NULL);

	return objects_within(real_objects, git_roots, 0, error);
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
resolve_rev(const GitRead *read, const gchar *top, const gchar *rev,
            GError **error)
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

	if (!run_git_read(read, top, args, &out, NULL) ||
	    strspn(g_strstrip(out), "0123456789abcdef") != strlen(out) ||
	    (strlen(out) != 40 && strlen(out) != 64)) {
		g_set_error_literal(error, CLAWT_ERROR, CLAWT_ERROR_INVALID_ARGUMENT,
		                    "rev names no commit in that repository");
		return NULL;
	}

	return g_steal_pointer(&out);
}

/* ── Reading: the work tree, in C ────────────────────────────────── */

/*
 * The largest work-tree file, or blob, compared line by line.  Bigger
 * than any source file anybody asks `why` about, and small enough that
 * holding both in memory on a worker is nothing.
 */
#define WORK_TREE_MAX_BYTES (16 * 1024 * 1024)

/*
 * How many lines may change between the commit and the work tree before
 * the comparison stops looking for the lines they still share: Myers'
 * algorithm keeps one row per edit, so this bounds its memory (about
 * 8 MiB at worst).  Past it, the changed middle of the file reads as
 * uncommitted -- which most of it is.
 */
#define DIFF_EDIT_LIMIT (1024)

/*
 * @data's lines as ids, equal ids for lines equal once whitespace is
 * ignored -- as `git blame -w` compares them, and so that a CRLF work
 * tree over an LF blob still matches.  The ids come from @intern, which
 * both sides share.  A last line with no newline is a line; an empty
 * file has none.
 */
static GArray *
line_ids(const gchar *data, gsize length, GHashTable *intern)
{
	GArray *ids = g_array_new(FALSE, FALSE, sizeof(guint));
	gsize start = 0;
	gsize i;

	for (i = 0; i <= length; i++) {
		GString *key;
		gpointer found;
		guint id;
		gsize j;

		if (i < length && data[i] != '\n')
			continue;

		/* The end of the data closes a line only when it has text. */
		if (i == length && start == length)
			break;

		key = g_string_new(NULL);
		for (j = start; j < i; j++)
			if (!g_ascii_isspace(data[j]))
				g_string_append_c(key, data[j]);

		found = g_hash_table_lookup(intern, key->str);

		if (found != NULL) {
			id = GPOINTER_TO_UINT(found);
			g_string_free(key, TRUE);
		} else {
			id = g_hash_table_size(intern) + 1;
			g_hash_table_insert(intern, g_string_free(key, FALSE),
			                    GUINT_TO_POINTER(id));
		}

		g_array_append_val(ids, id);
		start = i + 1;
	}

	return ids;
}

/*
 * For each line of @b, the line of @a it is (from 1), or 0 when it is
 * new: the longest common subsequence by Myers' O(ND) algorithm, after
 * the common head and tail are taken off.  Returns FALSE (with the
 * middle left unmatched) when more than DIFF_EDIT_LIMIT edits separate
 * them.
 */
static gboolean
match_lines(const guint *a, gint n, const guint *b, gint m, guint *match)
{
	g_autoptr(GPtrArray) trace = NULL;
	g_autofree gint *v = NULL;
	gint head = 0;
	gint tail = 0;
	gint limit;
	gint off;
	gint d;
	gint k;
	gint x;
	gint y;
	gint an;
	gint bm;
	gboolean found = FALSE;
	gint i;

	for (i = 0; i < m; i++)
		match[i] = 0;

	while (head < n && head < m && a[head] == b[head]) {
		match[head] = (guint)head + 1;
		head++;
	}

	while (tail < n - head && tail < m - head &&
	       a[n - 1 - tail] == b[m - 1 - tail]) {
		match[m - 1 - tail] = (guint)(n - tail);
		tail++;
	}

	a += head;
	b += head;
	an = n - head - tail;
	bm = m - head - tail;

	if (an == 0 || bm == 0)
		return TRUE;

	limit = MIN(an + bm, DIFF_EDIT_LIMIT);
	off = limit + 1;
	v = g_new0(gint, 2 * limit + 3);
	trace = g_ptr_array_new_with_free_func(g_free);

	/* Forward: v[k] is the furthest x on diagonal k after d edits. */
	for (d = 0; d <= limit && !found; d++) {
		g_ptr_array_add(trace, g_memdup2(v, sizeof(gint) *
		                                    (gsize)(2 * limit + 3)));

		for (k = -d; k <= d; k += 2) {
			if (k == -d || (k != d && v[off + k - 1] < v[off + k + 1]))
				x = v[off + k + 1];
			else
				x = v[off + k - 1] + 1;
			y = x - k;

			while (x < an && y < bm && a[x] == b[y]) {
				x++;
				y++;
			}

			v[off + k] = x;

			if (x >= an && y >= bm) {
				found = TRUE;
				break;
			}
		}
	}

	if (!found)
		return FALSE;

	/* Back: each step's snake is a run of shared lines. */
	x = an;
	y = bm;

	for (d = (gint)trace->len - 1; d >= 0; d--) {
		const gint *row = g_ptr_array_index(trace, d);
		gint prev_k;
		gint prev_x;
		gint prev_y;

		k = x - y;

		if (d == 0) {
			prev_x = 0;
			prev_y = 0;
		} else {
			if (k == -d || (k != d && row[off + k - 1] < row[off + k + 1]))
				prev_k = k + 1;
			else
				prev_k = k - 1;
			prev_x = row[off + prev_k];
			prev_y = prev_x - prev_k;
		}

		while (x > prev_x && y > prev_y) {
			x--;
			y--;
			match[head + y] = (guint)(head + x) + 1;
		}

		x = prev_x;
		y = prev_y;
	}

	return TRUE;
}

/* Orders blame commits by the first line each holds. */
static gint
compare_first_line(gconstpointer left, gconstpointer right)
{
	const BlameCommit *a = *(BlameCommit * const *)left;
	const BlameCommit *b = *(BlameCommit * const *)right;
	guint first_a = a->lines->len > 0 ? g_array_index(a->lines, guint, 0) : 0;
	guint first_b = b->lines->len > 0 ? g_array_index(b->lines, guint, 0) : 0;

	return first_a < first_b ? -1 : (first_a > first_b ? 1 : 0);
}

/*
 * The object @spec names, or NULL in *@out_name when there is none: an
 * unborn HEAD, a path HEAD lacks.  `rev-parse --verify --quiet` says
 * "none" by exiting 1 with nothing on stderr; anything else -- a
 * timeout, a configuration git could not read, an error it printed --
 * is a failure and comes back as one.  Before this, a failed read and a
 * missing file were the same NULL, so a git that timed out or broke
 * made every line of the file look uncommitted.
 */
static gboolean
git_object_or_none(const GitRead *read, const gchar *top, const gchar *spec,
                   gchar **out_name, GError **error)
{
	const gchar *args[] = { "rev-parse", "--verify", "--quiet",
	                        "--end-of-options", NULL, NULL };
	g_autoptr(GError) local = NULL;
	g_autofree gchar *out = NULL;

	*out_name = NULL;
	args[4] = spec;

	if (!run_git_read(read, top, args, &out, &local)) {
		if (g_error_matches(local, CLAWT_ERROR, CLAWT_ERROR_FAILED) &&
		    g_str_has_suffix(local->message,
		                     GIT_SAID_MARK "no reason given"))
			return TRUE;

		g_propagate_error(error, g_steal_pointer(&local));
		return FALSE;
	}

	g_strstrip(out);
	if (strspn(out, "0123456789abcdef") != strlen(out) ||
	    (strlen(out) != 40 && strlen(out) != 64)) {
		g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_FAILED,
		            "git rev-parse in %s gave no object name for %s", top,
		            spec);
		return FALSE;
	}

	*out_name = g_steal_pointer(&out);
	return TRUE;
}

/*
 * Blame of the work tree without git ever reading the work tree (#149
 * round 2, finding 1).  The file's bytes are read here; the committed
 * file is HEAD's blob, read raw; the two are compared line by line in C,
 * and only the lines HEAD still has are blamed -- in HEAD, through their
 * line numbers there.  The rest are uncommitted.  Nothing converts the
 * work tree's bytes, so no filter a repository defines ever has a reason
 * to run.  A file HEAD lacks (or no HEAD at all) is uncommitted whole;
 * a git that fails while reading HEAD is an error, never that.
 *
 * Returns the commits in blame_commits()'s shape, in work-tree lines.
 */
static GPtrArray *
work_tree_commits(const GitRead *read, const gchar *top,
                  const gchar *absolute, const gchar *relative, guint first,
                  guint last, const gchar * const *roots, GError **error)
{
	g_autoptr(GHashTable) intern = g_hash_table_new_full(g_str_hash,
	                                                     g_str_equal, g_free,
	                                                     NULL);
	g_autoptr(GPtrArray) commits = NULL;
	g_autoptr(GPtrArray) args = g_ptr_array_new();
	g_autoptr(GPtrArray) owned = g_ptr_array_new_with_free_func(g_free);
	g_autoptr(GArray) wt = NULL;
	g_autoptr(GArray) committed = NULL;
	g_autofree gchar *data = NULL;
	g_autofree gchar *blob = NULL;
	g_autofree gchar *head = NULL;
	g_autofree guint *match = NULL;
	g_autofree guint *back = NULL;
	BlameCommit *uncommitted = NULL;
	gsize length = 0;
	gsize blob_length = 0;
	guint n;
	guint i;

	data = read_regular_file(absolute, WORK_TREE_MAX_BYTES, roots, &length,
	                         NULL, error);
	if (data == NULL)
		return NULL;

	wt = line_ids(data, length, intern);

	if (first > wt->len || last > wt->len) {
		g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_INVALID_ARGUMENT,
		            "%s has only %u lines", relative, wt->len);
		return NULL;
	}

	/*
	 * HEAD's blob of the file, raw: `cat-file blob` converts nothing.
	 * No HEAD, or no such file in it, is a file uncommitted whole; a
	 * git that fails on the way is an error, never that.
	 */
	if (!git_object_or_none(read, top, "HEAD^{commit}", &head, error))
		return NULL;

	if (head != NULL) {
		g_autofree gchar *object = g_strdup_printf("%s:%s", head, relative);
		g_autofree gchar *name = NULL;
		g_autofree gchar *size = NULL;

		if (!git_object_or_none(read, top, object, &name, error))
			return NULL;

		if (name != NULL) {
			const gchar *size_args[] = { "cat-file", "-s", name, NULL };
			const gchar *blob_args[] = { "cat-file", "blob", name, NULL };

			if (!run_git_read(read, top, size_args, &size, error))
				return NULL;

			/* Bigger than any work-tree file compared: nothing matches. */
			if (g_ascii_strtoull(g_strstrip(size), NULL, 10) <=
			        WORK_TREE_MAX_BYTES &&
			    !run_git_full(top, FALSE, read, blob_args, &blob,
			                  &blob_length, error))
				return NULL;
		}
	}

	committed = blob != NULL ? line_ids(blob, blob_length, intern)
	                         : g_array_new(FALSE, FALSE, sizeof(guint));

	match = g_new0(guint, wt->len + 1);
	(void)match_lines((const guint *)committed->data, (gint)committed->len,
	                  (const guint *)wt->data, (gint)wt->len, match);

	/* The committed line each blamed one came from, and back again. */
	back = g_new0(guint, committed->len + 1);
	for (i = 0; i < wt->len; i++)
		if (match[i] != 0)
			back[match[i]] = i + 1;

	/* -L for each run of lines HEAD still has, in HEAD's numbering. */
	for (n = first; n <= last; ) {
		guint from;
		guint to;

		if (match[n - 1] == 0) {
			n++;
			continue;
		}

		from = to = match[n - 1];
		n++;
		while (n <= last && match[n - 1] == to + 1) {
			to++;
			n++;
		}

		g_ptr_array_add(args, (gpointer)"-L");
		g_ptr_array_add(owned, g_strdup_printf("%u,%u", from, to));
		g_ptr_array_add(args, g_ptr_array_index(owned, owned->len - 1));
	}

	if (args->len > 0) {
		g_autoptr(GPtrArray) argv = g_ptr_array_new();
		g_autofree gchar *out = NULL;

		g_ptr_array_add(argv, (gpointer)"blame");
		g_ptr_array_add(argv, (gpointer)"--no-textconv");
		g_ptr_array_add(argv, (gpointer)"--no-ignore-revs-file");
		g_ptr_array_add(argv, (gpointer)"-w");
		g_ptr_array_add(argv, (gpointer)"-M");
		g_ptr_array_add(argv, (gpointer)"-C");
		g_ptr_array_add(argv, (gpointer)"--porcelain");
		for (i = 0; i < args->len; i++)
			g_ptr_array_add(argv, g_ptr_array_index(args, i));
		g_ptr_array_add(argv, head);
		g_ptr_array_add(argv, (gpointer)"--");
		g_ptr_array_add(argv, (gpointer)relative);
		g_ptr_array_add(argv, NULL);

		if (!run_git_read(read, top, (const gchar * const *)argv->pdata,
		                  &out, error))
			return NULL;

		commits = parse_porcelain(out);

		/* HEAD's line numbers become the work tree's. */
		for (i = 0; i < commits->len; i++) {
			BlameCommit *commit = g_ptr_array_index(commits, i);
			guint j;

			for (j = 0; j < commit->lines->len; j++) {
				guint *line = &g_array_index(commit->lines, guint, j);

				*line = *line <= committed->len ? back[*line] : 0;
			}
		}
	} else {
		commits = g_ptr_array_new_with_free_func(blame_commit_free);
	}

	for (n = first; n <= last; n++) {
		if (match[n - 1] != 0)
			continue;

		if (uncommitted == NULL) {
			uncommitted = g_new0(BlameCommit, 1);
			uncommitted->sha = g_strdup(UNCOMMITTED_SHA);
			uncommitted->lines = g_array_new(FALSE, FALSE, sizeof(guint));
			g_ptr_array_add(commits, uncommitted);
		}

		g_array_append_val(uncommitted->lines, n);
	}

	g_ptr_array_sort(commits, compare_first_line);

	return g_steal_pointer(&commits);
}

/* ── Reading: the answer ─────────────────────────────────────────── */

/* The answer, from the blamed commits (BlameCommit) in file lines. */
static JsonNode *
blame_answer(const GitRead *read, const gchar *top, const gchar *relative,
             guint first, guint last, const gchar *rev, GPtrArray *commits)
{
	g_autoptr(JsonBuilder) builder = json_builder_new();
	guint i;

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

			add_trailers(builder, read, top, commit->sha, &any);

			/* The branch is the fallback, and only when there is no trailer. */
			if (!any)
				add_branch_tasks(builder, read, top, commit->sha);
		}

		json_builder_end_object(builder);
	}

	json_builder_end_array(builder);
	json_builder_end_object(builder);

	return json_builder_get_root(builder);
}

/* Whether reading runs are confined; the test door turns it off. */
static gboolean confine_reads = TRUE;

void
clawt_provenance_set_confine(gboolean confine)
{
	confine_reads = confine;
}

/*
 * The confinement of one question's reading runs.  @read_roots NULL is
 * the operator's question: everything may be read, and a kernel with no
 * Landlock leaves it unconfined.  An agent's question is never answered
 * unconfined -- its checks hold only because git cannot read past them.
 * @work_tree, the question's empty work tree, is readable too: git runs
 * in it.
 */
static ClawtGitConfine *
confine_for(const gchar * const *roots, const gchar * const *git_roots,
            const gchar *work_tree, GError **error)
{
	g_autoptr(GStrvBuilder) builder = NULL;
	g_auto(GStrv) read_roots = NULL;
	g_autoptr(GError) local = NULL;
	ClawtGitConfine *confine;
	guint i;

	if (!confine_reads)
		return NULL;

	if (roots != NULL) {
		builder = g_strv_builder_new();
		for (i = 0; roots[i] != NULL; i++)
			g_strv_builder_add(builder, roots[i]);
		for (i = 0; git_roots != NULL && git_roots[i] != NULL; i++)
			g_strv_builder_add(builder, git_roots[i]);
		if (work_tree != NULL)
			g_strv_builder_add(builder, work_tree);
		read_roots = g_strv_builder_end(builder);
	}

	confine = clawt_git_confine_new((const gchar * const *)read_roots, NULL,
	                                &local);

	if (confine == NULL && roots != NULL) {
		g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_NOT_SUPPORTED,
		            "an agent's why is only answered with git confined, "
		            "and here it cannot be: %s", local->message);
		return NULL;
	}

	if (confine == NULL)
		g_debug("provenance: git runs unconfined for the operator: %s",
		        local->message);

	return confine;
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
	return clawt_provenance_blame_confined(path, repo, rev, first, last,
	                                       NULL, NULL, error);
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
	return clawt_provenance_blame_confined(path, repo, rev, first, last,
	                                       roots, roots, error);
}

JsonNode *
clawt_provenance_blame_confined(
	const gchar         *path,
	const gchar         *repo,
	const gchar         *rev,
	guint                first,
	guint                last,
	const gchar * const *roots,
	const gchar * const *git_roots,
	GError             **error
){
	g_autoptr(ClawtGitConfine) confine = NULL;
	g_autoptr(EmptyTree) empty = NULL;
	g_autofree gchar *absolute = NULL;
	g_autofree gchar *top = NULL;
	g_autofree gchar *git_dir = NULL;
	g_autofree gchar *common = NULL;
	g_autofree gchar *relative = NULL;
	g_autofree gchar *sha = NULL;
	g_autoptr(GPtrArray) commits = NULL;
	g_autoptr(GError) local = NULL;
	GitRead read = { NULL, FALSE, NULL, NULL };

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

	if (roots != NULL && git_roots == NULL)
		git_roots = roots;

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
			(void)refuse_not_yours(error);
			return NULL;
		}
	}

	empty = empty_tree_new(error);
	if (empty == NULL)
		return NULL;

	confine = confine_for(roots, git_roots, empty, &local);
	if (confine == NULL && local != NULL) {
		g_propagate_error(error, g_steal_pointer(&local));
		return NULL;
	}
	read.confine = confine;
	read.isolated = roots != NULL;

	top = toplevel_of(&read, absolute, error);

	if (top == NULL)
		return NULL;

	if (!git_dirs_of(&read, top, &git_dir, &common)) {
		if (roots != NULL)
			(void)refuse_not_yours(error);
		else
			g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_FAILED,
			            "cannot find the history of the repository at %s",
			            top);
		return NULL;
	}

	/*
	 * And the repository git found: core.worktree can put the top level
	 * somewhere else, and a `.git` file -- at the top or in any
	 * directory below it -- can put the history somewhere else.
	 */
	if (roots != NULL &&
	    (!within_any(top, roots) ||
	     !repository_within(top, git_dir, common, roots, git_roots,
	                        error))) {
		if (error != NULL && *error == NULL)
			(void)refuse_not_yours(error);
		return NULL;
	}

	/* A path named against one repository may not reach into another. */
	if (repo != NULL) {
		g_autofree gchar *repo_path = resolve_path(repo, NULL);
		g_autofree gchar *repo_top = toplevel_of(&read, repo_path, NULL);

		if (repo_top == NULL || g_strcmp0(repo_top, top) != 0) {
			g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_INVALID_ARGUMENT,
			            "%s is not inside %s", path, repo);
			return NULL;
		}
	}

	/* Found: from here on git reads no file of the work tree. */
	read.git_dir = git_dir;
	read.work_tree = empty;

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
		g_autofree gchar *range = g_strdup_printf("%u,%u", first, last);
		g_autofree gchar *out = NULL;

		sha = resolve_rev(&read, top, rev, error);
		if (sha == NULL)
			return NULL;

		/*
		 * -w ignores whitespace-only rewrites, -M and -C follow a line
		 * moved within the file or copied from another -- including a
		 * merge that rewrote it, which would otherwise take the credit.
		 */
		{
			const gchar *args[] = { "blame", "--no-textconv",
			                        "--no-ignore-revs-file", "-w", "-M",
			                        "-C", "--porcelain", "-L", range, sha,
			                        "--", relative, NULL };

			if (!run_git_read(&read, top, args, &out, error))
				return NULL;
		}

		commits = parse_porcelain(out);
	} else {
		commits = work_tree_commits(&read, top, absolute, relative, first,
		                            last, roots, error);
		if (commits == NULL)
			return NULL;
	}

	return blame_answer(&read, top, relative, first, last, rev, commits);
}

gboolean
clawt_provenance_is_ancestor(
	const gchar *repo,
	const gchar *commit,
	const gchar *of
){
	return clawt_provenance_is_ancestor_within(repo, commit, of, NULL);
}

gboolean
clawt_provenance_is_ancestor_within(
	const gchar         *repo,
	const gchar         *commit,
	const gchar         *of,
	const gchar * const *read_roots
){
	const gchar *args[] = { "merge-base", "--is-ancestor", commit, of, NULL };
	g_autoptr(ClawtGitConfine) confine = NULL;
	g_autoptr(EmptyTree) empty = NULL;
	g_autoptr(GError) local = NULL;
	g_autofree gchar *git_dir = NULL;
	g_autofree gchar *common = NULL;
	GitRead read = { NULL, FALSE, NULL, NULL };

	g_return_val_if_fail(repo != NULL, FALSE);

	if (commit == NULL || of == NULL || commit[0] == '-' || of[0] == '-')
		return FALSE;

	empty = empty_tree_new(NULL);
	if (empty == NULL)
		return FALSE;

	confine = confine_for(read_roots, NULL, empty, &local);
	if (confine == NULL && local != NULL)
		return FALSE;
	read.confine = confine;
	read.isolated = read_roots != NULL;

	/* Found first, then asked with no work tree to read. */
	if (!git_dirs_of(&read, repo, &git_dir, &common))
		return FALSE;
	read.git_dir = git_dir;
	read.work_tree = empty;

	/* Exit 1 is "no", anything else a failure: both read as no here. */
	return run_git_read(&read, repo, args, NULL, NULL);
}

/* ── Reading: what a turn committed (VENTURE #366) ────────────────── */

/* A full object name: 40 hex digits (SHA-1) or 64 (SHA-256), nothing else. */
static gboolean
is_object_name(const gchar *text)
{
	gsize length;
	gsize i;

	if (text == NULL)
		return FALSE;

	length = strlen(text);
	if (length != 40 && length != 64)
		return FALSE;

	for (i = 0; i < length; i++)
		if (!g_ascii_isxdigit(text[i]))
			return FALSE;

	return TRUE;
}

/*
 * A branch name as clawtilla makes them (`clawtilla/<id>`): what may go
 * into `--exclude=` without being read as anything but a name.
 */
static gboolean
is_branch_name(const gchar *text)
{
	const gchar *p;

	if (text == NULL || *text == '\0' || *text == '-')
		return FALSE;

	for (p = text; *p != '\0'; p++)
		if (!g_ascii_isalnum(*p) && strchr("._/-", *p) == NULL)
			return FALSE;

	return TRUE;
}

GPtrArray *
clawt_provenance_commits_between(
	const gchar         *checkout,
	const gchar         *base,
	const gchar         *branch,
	const gchar * const *read_roots,
	guint                max,
	GError             **error
){
	g_autoptr(ClawtGitConfine) confine = NULL;
	g_autofree gchar *exclude = NULL;
	g_autoptr(EmptyTree) empty = NULL;
	g_autoptr(GError) local = NULL;
	g_autofree gchar *git_dir = NULL;
	g_autofree gchar *common = NULL;
	g_autofree gchar *range = NULL;
	g_autofree gchar *limit = NULL;
	g_autofree gchar *out = NULL;
	g_auto(GStrv) lines = NULL;
	g_autoptr(GPtrArray) commits = NULL;
	GitRead read = { NULL, FALSE, NULL, NULL };
	guint i;

	g_return_val_if_fail(checkout != NULL, NULL);

	/*
	 * The base is the daemon's record, but it goes on git's command line,
	 * so it is held to the one shape that cannot be an option or a
	 * revision expression.
	 */
	if (!is_object_name(base)) {
		g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_INVALID_ARGUMENT,
		            "%s has no base commit to count from", checkout);
		return NULL;
	}

	if (branch != NULL && !is_branch_name(branch)) {
		g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_INVALID_ARGUMENT,
		            "%s is not a branch name this can pass to git", branch);
		return NULL;
	}

	empty = empty_tree_new(error);
	if (empty == NULL)
		return NULL;

	confine = confine_for(read_roots, NULL, empty, &local);
	if (confine == NULL && local != NULL) {
		g_propagate_error(error, g_steal_pointer(&local));
		return NULL;
	}
	read.confine = confine;
	read.isolated = read_roots != NULL;

	/* Found under git's ownership check, then asked with no work tree. */
	if (!git_dirs_of(&read, checkout, &git_dir, &common)) {
		g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_NOT_FOUND,
		            "cannot find the history of the checkout at %s",
		            checkout);
		return NULL;
	}
	read.git_dir = git_dir;
	read.work_tree = empty;

	range = g_strdup_printf("%s..HEAD", base);
	limit = g_strdup_printf("--max-count=%u", MAX(max, 1));

	/*
	 * `<committer time> <sha>` per line, newest first.  Less what any
	 * other local branch holds: an agent that merges or rebases onto the
	 * operator's master would otherwise bring master's commits since the
	 * base into the range, and each would be recorded as this turn's.
	 */
	if (branch != NULL) {
		const gchar *args[] = { "rev-list", "--timestamp", limit, range,
		                        "--not", NULL, "--branches", "--", NULL };

		exclude = g_strdup_printf("--exclude=%s", branch);
		args[5] = exclude;
		if (!run_git_read(&read, checkout, args, &out, error))
			return NULL;
	} else {
		const gchar *args[] = { "rev-list", "--timestamp", limit, range,
		                        "--", NULL };

		if (!run_git_read(&read, checkout, args, &out, error))
			return NULL;
	}

	commits = g_ptr_array_new_with_free_func(
		(GDestroyNotify)clawt_provenance_commit_free);
	lines = g_strsplit(out, "\n", -1);

	for (i = 0; lines[i] != NULL; i++) {
		gchar *space = strchr(lines[i], ' ');
		ClawtProvenanceCommit *commit;

		if (space == NULL)
			continue;

		*space = '\0';
		if (!is_object_name(g_strstrip(space + 1)))
			continue;

		commit = clawt_provenance_commit_new(space + 1);
		commit->at = g_ascii_strtoll(lines[i], NULL, 10);
		g_ptr_array_add(commits, commit);
	}

	return g_steal_pointer(&commits);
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
