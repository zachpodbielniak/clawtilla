/*
 * clawt-task-checkout.h - A checkout of its own for each piece of work
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * Two agents told to "work in ~/src/proj" work on top of each other, and
 * the operator cannot tell whose change is whose.  A task that names a
 * repository gets a checkout of its own instead, on a branch of its own
 * (`clawtilla/<task>`), in its assignee's workspace -- so the agent's own
 * tools can reach it whatever confines them -- and what it changed is a
 * diff against where it started.
 *
 * Two shapes, by what can see the repository:
 *
 * - A *worktree* (`git worktree add`) for an agent whose tools run on the
 *   host unconfined: cheap, and the branch is in the repository already.
 * - A *clone* (`git clone --local`, hard-linked) for one confined by
 *   bwrap or working in a container or VM: a worktree's `.git` points back
 *   into the repository, which a sandbox that binds only the workspace
 *   cannot follow.  Removing a clone first fetches its branch back into
 *   the repository, so no commit is lost with it.
 *
 * Agents on an ssh host or a remote podman connection have no workspace
 * the host can write into theirs, and get no checkout.
 */

#pragma once

#include <gio/gio.h>

#include "clawt-enums.h"
#include "clawt-types.h"
#include "config/clawt-config.h"

G_BEGIN_DECLS

/**
 * clawt_task_checkout_branch_for:
 * @task_id: a task id
 *
 * Returns: (transfer full): `clawtilla/<task id without its prefix>`
 */
gchar *clawt_task_checkout_branch_for(const gchar *task_id);

/**
 * clawt_git_launcher_new: (skip)
 * @flags: for the #GSubprocess
 *
 * A launcher for a git that is run in, or about, a directory an agent can
 * write, for a command that needs none of what a repository can name: no
 * hook, no fsmonitor, no external diff and no pager is started, nothing is
 * asked at a terminal, and no variable of this process names another
 * repository.  It does not override the filter and textconv drivers of
 * the repository, whose names are not known: a command that reads a work
 * tree goes through the checkout functions, which ask for them.
 *
 * Returns: (transfer full): the launcher
 *
 * Since: 0.106.0
 */
GSubprocessLauncher *clawt_git_launcher_new(GSubprocessFlags flags);

/**
 * clawt_task_checkout_create:
 * @repository: a host path inside the repository to check out
 * @base: (nullable): the ref to start from; %NULL for the repository's
 *   `HEAD`
 * @destination: where the checkout goes; must not exist yet
 * @branch: the branch to make, e.g. from clawt_task_checkout_branch_for()
 * @mode: %CLAWT_CHECKOUT_WORKTREE or %CLAWT_CHECKOUT_CLONE
 * @out_base: (out) (transfer full) (optional): the commit @base named,
 *   which every later diff is taken against
 * @error: (out) (optional): return location for a #GError
 *
 * Makes the checkout.  Both shapes are local operations (a clone
 * hard-links objects), so this blocks for a moment rather than a while.
 *
 * Returns: %TRUE when the checkout exists on @branch
 */
gboolean clawt_task_checkout_create(const gchar        *repository,
                                    const gchar        *base,
                                    const gchar        *destination,
                                    const gchar        *branch,
                                    ClawtCheckoutMode   mode,
                                    gchar             **out_base,
                                    GError            **error);

/**
 * clawt_task_checkout_create_full:
 * @repository: a host path inside the repository to check out
 * @base: (nullable): the ref to start from; %NULL for the repository's
 *   `HEAD`
 * @destination: where the checkout goes; must not exist yet
 * @branch: the branch to make
 * @mode: %CLAWT_CHECKOUT_WORKTREE or %CLAWT_CHECKOUT_CLONE
 * @share_objects: for a clone, whether it may hard-link the repository's
 *   objects; %FALSE copies them, so nothing written in the clone can
 *   reach the repository (a rehearsal's copy, VENTURE #148)
 * @out_base: (out) (transfer full) (optional): the commit @base named
 * @error: (out) (optional): return location for a #GError
 *
 * clawt_task_checkout_create(), saying whether a clone shares the
 * repository's object files.
 *
 * Returns: %TRUE when the checkout exists on @branch
 */
gboolean clawt_task_checkout_create_full(const gchar        *repository,
                                         const gchar        *base,
                                         const gchar        *destination,
                                         const gchar        *branch,
                                         ClawtCheckoutMode   mode,
                                         gboolean            share_objects,
                                         gchar             **out_base,
                                         GError            **error);

/**
 * clawt_task_checkout_remove:
 * @repository: the repository it was made from
 * @root: the directory @destination must be inside (the workspace's
 *   `tasks/`); anything else is refused rather than removed
 * @destination: the checkout
 * @branch: its branch
 * @mode: how it was made
 * @error: (out) (optional): return location for a #GError
 *
 * Takes the checkout away and keeps the work: a worktree's branch is in
 * the repository already, and a clone's is fetched back into it first
 * (as @branch) -- refused, with the clone left alone, if that fails, or
 * if the repository's copy of @branch holds a commit made there, which
 * the fetch would replace.  The branch itself is never deleted here.
 *
 * Only @branch is kept.  What else the checkout holds -- another branch, a
 * detached HEAD, a stash -- goes with it; ask
 * clawt_task_checkout_find_unkept() first unless that is wanted.
 *
 * Returns: %TRUE when the checkout is gone
 */
gboolean clawt_task_checkout_remove(const gchar        *repository,
                                    const gchar        *root,
                                    const gchar        *destination,
                                    const gchar        *branch,
                                    ClawtCheckoutMode   mode,
                                    GError            **error);

/**
 * clawt_task_checkout_find_unkept:
 * @repository: the repository it was made from
 * @destination: the checkout, a directory that exists
 * @branch: its branch, which clawt_task_checkout_remove() keeps
 * @mode: how it was made
 * @out_what: (out) (transfer full) (nullable): what would be lost, for a
 *   sentence ("branch fix/parser, a stash"), or %NULL when nothing would
 * @error: (out) (optional): return location for a #GError
 *
 * Whether the checkout holds committed work that removing it would take:
 * a clone's other branches, tags and stash, a detached HEAD in either
 * shape, and a submodule's commit (on any branch, or stashed) no remote
 * has.  What @branch, a ref of
 * @repository or a remote the clone knows already holds is not lost.
 * Uncommitted work is clawt_task_checkout_status()'s question.  Runs git
 * and blocks: call it on a worker.
 *
 * Returns: %TRUE when that could be told, %FALSE with @error when not
 */
gboolean clawt_task_checkout_find_unkept(const gchar        *repository,
                                         const gchar        *destination,
                                         const gchar        *branch,
                                         ClawtCheckoutMode   mode,
                                         gchar             **out_what,
                                         GError            **error);

/**
 * clawt_task_checkout_diff_async:
 * @destination: the checkout, or with @head the repository
 * @base: the commit it started from
 * @head: (nullable): %NULL to diff the checkout as it stands; a branch to
 *   diff `<base> <head>` in @destination instead -- for a checkout that
 *   was removed, whose branch the repository kept
 * @max_bytes: how much diff to return at most
 * @cancellable: (nullable): a #GCancellable
 * @callback: (scope async): called with the diff
 * @user_data: (closure): passed to @callback
 *
 * What the work changed: `git diff <base>` -- committed and uncommitted
 * changes to tracked files together -- then the files git does not track
 * yet, by name.  Off the main loop.
 */
void clawt_task_checkout_diff_async(const gchar         *destination,
                                    const gchar         *base,
                                    const gchar         *head,
                                    gsize                max_bytes,
                                    GCancellable        *cancellable,
                                    GAsyncReadyCallback  callback,
                                    gpointer             user_data);

/**
 * clawt_task_checkout_diff_either_async:
 * @checkout: the checkout
 * @repository: (nullable): the repository its branch lives in
 * @base: the commit it started from
 * @branch: (nullable): the checkout's branch
 * @max_bytes: how much diff to return at most
 * @cancellable: (nullable): a #GCancellable
 * @callback: (scope async): called with the diff
 * @user_data: (closure): passed to @callback
 *
 * clawt_task_checkout_diff_async() on @checkout as it stands, or, when
 * it is no longer a directory and @repository is given, on `<base>
 * <branch>` in @repository.  Which one is decided on the worker, so the
 * caller does no file I/O at all; ask
 * clawt_task_checkout_diff_was_from_branch() which it was.  Finish with
 * clawt_task_checkout_diff_finish().
 */
void clawt_task_checkout_diff_either_async(const gchar         *checkout,
                                           const gchar         *repository,
                                           const gchar         *base,
                                           const gchar         *branch,
                                           gsize                max_bytes,
                                           GCancellable        *cancellable,
                                           GAsyncReadyCallback  callback,
                                           gpointer             user_data);

/**
 * clawt_task_checkout_diff_was_from_branch:
 * @result: the #GAsyncResult of clawt_task_checkout_diff_either_async()
 *
 * Returns: whether the checkout was gone and the branch was diffed
 */
gboolean clawt_task_checkout_diff_was_from_branch(GAsyncResult *result);

/**
 * clawt_task_checkout_diff_finish:
 * @result: the #GAsyncResult
 * @out_truncated: (out) (optional): whether the diff was cut at max_bytes
 * @out_untracked: (out) (transfer full) (optional) (array zero-terminated=1):
 *   new files git does not track yet
 * @error: (out) (optional): return location for a #GError
 *
 * Returns: (transfer full) (nullable): the diff, possibly empty
 */
gchar *clawt_task_checkout_diff_finish(GAsyncResult   *result,
                                       gboolean       *out_truncated,
                                       gchar        ***out_untracked,
                                       GError        **error);

/**
 * clawt_task_checkout_diff_finish_full:
 * @result: the #GAsyncResult
 * @out_truncated: (out) (optional): whether the diff was cut at max_bytes
 * @out_untracked: (out) (transfer full) (optional) (array zero-terminated=1):
 *   new files git does not track yet
 * @out_diffstat: (out) (transfer full) (optional): `git diff --stat`
 * @out_full: (out) (transfer full) (optional): the diff past the message
 *   cap, up to 64 MiB, or %NULL when nothing was cut
 * @error: (out) (optional): return location for a #GError
 *
 * clawt_task_checkout_diff_finish() plus the stat and the held copy.
 * The worker stops reading and kills git once 64 MiB has been read.
 *
 * Returns: (transfer full) (nullable): the diff, possibly empty
 * Since: 0.82.0
 */
gchar *clawt_task_checkout_diff_finish_full(GAsyncResult   *result,
                                            gboolean       *out_truncated,
                                            gchar        ***out_untracked,
                                            gchar         **out_diffstat,
                                            gchar         **out_full,
                                            GError        **error);

/**
 * clawt_task_checkout_diffstat_sync:
 * @destination: the checkout
 * @base: the commit it started from
 * @error: (out) (optional): return location for a #GError
 *
 * `git diff --stat <base>` on the calling thread, with the names of
 * untracked files appended.  Callers that are already off the main loop.
 * A best-of ranking uses the async job and a cache instead.
 *
 * Returns: (transfer full) (nullable): the stat, or %NULL on failure
 */
gchar *clawt_task_checkout_diffstat_sync(const gchar  *destination,
                                         const gchar  *base,
                                         GError      **error);

/**
 * clawt_task_checkout_diff_sync:
 * @destination: the checkout
 * @base: the commit it started from
 * @max_bytes: how much diff to return at most; cut on a newline
 * @out_truncated: (out) (optional): whether the diff was cut
 * @error: (out) (optional): return location for a #GError
 *
 * `git diff <base>` on the calling thread.  Reading stops and git is
 * killed once 64 MiB has been read; the returned text is cut at
 * @max_bytes and then the names of untracked files are appended.
 *
 * Returns: (transfer full) (nullable): the diff, or %NULL on failure
 */
gchar *clawt_task_checkout_diff_sync(const gchar  *destination,
                                     const gchar  *base,
                                     gsize         max_bytes,
                                     gboolean     *out_truncated,
                                     GError      **error);

/**
 * ClawtCheckoutStatus:
 * @CLAWT_CHECKOUT_STATUS_CLEAN: git ran and reported nothing uncommitted
 * @CLAWT_CHECKOUT_STATUS_DIRTY: git ran and reported changed or new files
 * @CLAWT_CHECKOUT_STATUS_UNKNOWN: git did not answer; the error says why
 *
 * What clawt_task_checkout_status() found.  "It has changes" and "git
 * failed" are different answers (VENTURE #430): both keep a checkout,
 * but only the first is the agent's work.
 *
 * Since: 0.89.0
 */
typedef enum {
	CLAWT_CHECKOUT_STATUS_CLEAN = 0,
	CLAWT_CHECKOUT_STATUS_DIRTY,
	CLAWT_CHECKOUT_STATUS_UNKNOWN
} ClawtCheckoutStatus;

/**
 * clawt_task_checkout_status:
 * @destination: the checkout
 * @error: (out) (optional): set when the answer is
 *   %CLAWT_CHECKOUT_STATUS_UNKNOWN, with what git said
 *
 * Whether the checkout holds work that is not committed: changed or new
 * files, in it or in a populated submodule, as `git status --porcelain
 * --ignore-submodules=none` sees them with the operator's own excludes
 * file.  Hardened and confined like every read of an agent's checkout.
 * Blocks on git: call it from a worker.
 *
 * Returns: clean, dirty, or unknown with @error set
 *
 * Since: 0.89.0
 */
ClawtCheckoutStatus clawt_task_checkout_status(const gchar  *destination,
                                               GError      **error);

/**
 * clawt_task_checkout_is_dirty:
 * @destination: the checkout
 *
 * Whether the checkout holds work that is not committed: changed or new
 * files.  Committed work survives clawt_task_checkout_remove() on the
 * branch; this does not, so cleaning up after
 * `orchestration.checkout_keep_days` leaves a dirty checkout to the
 * operator.  A checkout git cannot read counts as dirty, and the failure
 * is logged with its path; clawt_task_checkout_status() tells the two
 * apart.
 *
 * Returns: %TRUE when removing it would lose something, or that cannot
 *   be told
 */
gboolean clawt_task_checkout_is_dirty(const gchar *destination);

/**
 * clawt_task_checkout_clean_ignored:
 * @destination: the checkout
 * @out_freed: (out) (optional): bytes the removed files held
 * @out_paths: (out) (optional): how many paths git removed
 * @error: (out) (optional): return location for a #GError
 *
 * `git clean -fdX` in the checkout and in every populated submodule,
 * recursively: only files the repository itself ignores (its
 * .gitignore files and .git/info/exclude, never the operator's own
 * excludes file) -- build output.  Commits, the branch, changes to
 * tracked files and untracked files that are not ignored all stay.  The
 * git is hardened like a read of the checkout and confined to write only
 * beneath the directory it cleans.  Blocks: call it from a worker.
 *
 * Returns: %TRUE when every level was cleaned
 *
 * Since: 0.89.0
 */
gboolean clawt_task_checkout_clean_ignored(const gchar  *destination,
                                           guint64      *out_freed,
                                           guint        *out_paths,
                                           GError      **error);

/**
 * clawt_task_checkout_release_submodules:
 * @destination: the checkout
 * @out_freed: (out) (optional): bytes released
 * @out_released: (out) (optional): how many populated submodules were
 *   emptied
 * @out_kept: (out) (optional): how many were kept because their
 *   HEAD, a branch or a stash of theirs is on no remote-tracking ref --
 *   a commit made there and nowhere else
 * @error: (out) (optional): return location for a #GError
 *
 * Gives back what the checkout's submodules hold: each populated one is
 * emptied (its directory kept, so the gitlink reads as uninitialised and
 * the checkout stays clean), and the checkout's own modules directory --
 * `.git/modules` of a clone, `.git/worktrees/<name>/modules` of a
 * worktree -- is removed.  Done by hand rather than with `git submodule
 * deinit`, which in a worktree would unset the submodule in the
 * configuration it shares with the operator's repository.  A submodule
 * whose git directory is not inside the checkout's own is emptied but
 * its git directory is left alone, and one holding a commit that is
 * on no remote it knows is kept whole (counted in @out_kept): that
 * commit would otherwise go with it.  The superproject's gitlinks, the
 * branch and every commit are untouched; `git submodule update --init`
 * brings them back.  Blocks: call it from a worker.
 *
 * Returns: %TRUE when the release ran; @out_kept says what it left
 *
 * Since: 0.89.0
 */
gboolean clawt_task_checkout_release_submodules(const gchar  *destination,
                                                guint64      *out_freed,
                                                guint        *out_released,
                                                guint        *out_kept,
                                                GError      **error);

/**
 * clawt_task_checkout_holds_submodules:
 * @destination: the checkout
 *
 * Whether clawt_task_checkout_release_submodules() has anything to do:
 * a populated submodule, or a modules directory in the checkout's own
 * git directory.  Blocks: call it from a worker.
 *
 * Returns: %TRUE when there is something to release
 *
 * Since: 0.89.0
 */
gboolean clawt_task_checkout_holds_submodules(const gchar *destination);

/**
 * clawt_task_checkout_read_git_bounded: (skip)
 * @directory: a work tree an agent may have written
 * @args: (array zero-terminated=1): git's arguments, after `-C @directory`
 * @timeout_ms: how long the run may take, 0 for no limit
 * @out_stdout: (out) (optional): what git printed
 * @error: (out) (optional): return location for a #GError
 *
 * One git command that reads an agent's work tree, hardened the way
 * clawt_task_checkout_is_dirty()'s is -- the operator's configuration
 * outside the run, the agent's hooks, fsmonitor and filter drivers
 * overridden, and Landlock where the kernel has it -- and killed once
 * @timeout_ms has passed, which fails with %G_IO_ERROR_TIMED_OUT.
 *
 * Blocking: it waits on the calling thread, so call it from a worker and
 * never from the daemon's main context (VENTURE #213's session
 * directories run it from their own worker).
 *
 * Returns: %TRUE when git ran and exited 0
 */
gboolean clawt_task_checkout_read_git_bounded(const gchar         *directory,
                                              const gchar * const *args,
                                              guint                timeout_ms,
                                              gchar              **out_stdout,
                                              GError             **error);

/**
 * clawt_task_checkout_read_git_borrowing: (skip)
 * @directory: a work tree an agent may have written
 * @args: (array zero-terminated=1): git's arguments, after `-C @directory`
 * @timeout_ms: how long the run may take, 0 for no limit
 * @out_stdout: (out) (optional): what git printed
 * @error: (out) (optional): return location for a #GError
 *
 * clawt_task_checkout_read_git_bounded(), which may also read the objects
 * the repository borrows: a `git clone --shared` has none of its own, and
 * a confined git that cannot open the others calls them corrupt (VENTURE
 * #1053).  For `status`, which looks into every submodule, that is the
 * objects each of those borrows too (VENTURE #1077).
 *
 * Whose objects those are is written in the repository, where the agent
 * can write it.  So only the object store of a repository is opened, and
 * this is for a question whose answer is a yes or a count and stays with
 * the daemon; never hand an agent what it printed.  An entry that names
 * anything else fails with %CLAWT_ERROR_PERMISSION_DENIED, saying which.
 *
 * Returns: %TRUE when git ran and exited 0
 *
 * Since: 0.110.4
 */
gboolean clawt_task_checkout_read_git_borrowing(
	const gchar         *directory,
	const gchar * const *args,
	guint                timeout_ms,
	gchar              **out_stdout,
	GError             **error);

/**
 * clawt_task_checkout_mode_for:
 * @config: the assignee's configuration
 * @error: (out) (optional): return location for a #GError
 *
 * Which shape of checkout this agent can use: a worktree for tools on the
 * host unconfined, a clone for a sandbox or a container, VM or distrobox,
 * none for an ssh host or a remote podman connection
 * (%CLAWT_ERROR_NOT_SUPPORTED says which).
 *
 * Returns: the shape, or %CLAWT_CHECKOUT_NONE with @error set
 */
ClawtCheckoutMode clawt_task_checkout_mode_for(ClawtAgentConfig  *config,
                                               GError           **error);

/**
 * CLAWT_CHECKOUT_DEFAULT_AUTHOR_NAME:
 *
 * `checkout.author_name`'s default: `{agent}` is the assignee's id.
 */
#define CLAWT_CHECKOUT_DEFAULT_AUTHOR_NAME "{agent}"

/**
 * CLAWT_CHECKOUT_DEFAULT_AUTHOR_EMAIL:
 *
 * `checkout.author_email`'s default: `{agent}` is the assignee's id.
 */
#define CLAWT_CHECKOUT_DEFAULT_AUTHOR_EMAIL "{agent}@clawtilla.invalid"

/**
 * clawt_task_checkout_author_email:
 * @assignee: the assignee's configuration
 *
 * The e-mail address @assignee's checkouts commit as:
 * `checkout.author_email` with `{agent}` replaced by its id.
 *
 * Returns: (transfer full): the address
 *
 * Since: 0.82.0
 */
gchar *clawt_task_checkout_author_email(ClawtAgentConfig *assignee);

/**
 * clawt_task_checkout_author_name:
 * @assignee: the assignee's configuration
 *
 * The name @assignee's checkouts commit as: `checkout.author_name`
 * with `{agent}` replaced by its id.
 *
 * Returns: (transfer full): the name
 *
 * Since: 0.84.0
 */
gchar *clawt_task_checkout_author_name(ClawtAgentConfig *assignee);

/**
 * clawt_task_checkout_author_suffix:
 * @config: (nullable): the fleet's configuration
 *
 * What every checkout identity's address ends with -- the part of
 * `checkout.author_email` after `{agent}` -- so an author can be
 * recognised as an agent's when nothing else about a commit says so.
 *
 * Returns: (transfer full) (nullable): the suffix, or %NULL for a
 *   template that does not end in a fixed part
 *
 * Since: 0.82.0
 */
gchar *clawt_task_checkout_author_suffix(ClawtConfig *config);

/**
 * clawt_task_checkout_root_for:
 * @config: an agent's configuration
 *
 * Returns: (transfer full) (nullable): `<workspace>/tasks`, where its
 *   checkouts go, or %NULL without a workspace
 */
gchar *clawt_task_checkout_root_for(ClawtAgentConfig *config);

/**
 * clawt_task_checkout_open:
 * @task: the task, with its id
 * @assignee: (nullable): who does it; a task without one cannot have one
 * @repository: the repository, an absolute host path (`~` is expanded)
 * @base: (nullable): the ref to start from; %NULL for its `HEAD`
 * @error: (out) (optional): return location for a #GError
 *
 * Makes @task's checkout in @assignee's workspace and records it on the
 * task.  Saving the task is the caller's.  Unless `checkout.provenance`
 * is false, the checkout is also given its provenance hooks path and
 * identity (clawt_provenance_install()).
 *
 * Blocks on git.  A main loop uses clawt_task_checkout_open_async().
 *
 * Returns: %TRUE when the task has its checkout
 */
gboolean clawt_task_checkout_open(ClawtTask         *task,
                                  ClawtAgentConfig  *assignee,
                                  const gchar       *repository,
                                  const gchar       *base,
                                  GError           **error);

/**
 * clawt_task_checkout_open_async:
 * @task: the task, with its id.  Copied; the live task is not touched
 * @assignee: (nullable): who does it; a task without one cannot have one
 * @repository: the repository, an absolute host path (`~` is expanded)
 * @base: (nullable): the ref to start from; %NULL for its `HEAD`
 * @cancellable: (nullable): a #GCancellable
 * @callback: (scope async): called on the thread-default main context
 * @user_data: (closure): passed to @callback
 *
 * clawt_task_checkout_open() on a worker thread.  The same git, with no
 * deadline: making a checkout writes, and the time-limited reader cannot.
 * The callback applies the result to the live task; this call does not.
 *
 * Since: 0.86.0
 */
void clawt_task_checkout_open_async(ClawtTask           *task,
                                    ClawtAgentConfig    *assignee,
                                    const gchar         *repository,
                                    const gchar         *base,
                                    GCancellable        *cancellable,
                                    GAsyncReadyCallback  callback,
                                    gpointer             user_data);

/**
 * clawt_task_checkout_open_finish:
 * @result: the #GAsyncResult
 * @out_repository: (out) (transfer full) (optional): the repository, expanded
 * @out_path: (out) (transfer full) (optional): the checkout
 * @out_branch: (out) (transfer full) (optional): its branch
 * @out_base: (out) (transfer full) (optional): the commit it started from
 * @out_guest: (out) (transfer full) (optional): the path inside the computer
 * @out_mode: (out) (optional): how it was made
 * @error: (out) (optional): return location for a #GError
 *
 * The outs are set only on success.  An out left %NULL is freed here.
 *
 * Returns: %TRUE when a checkout was made
 * Since: 0.86.0
 */
gboolean clawt_task_checkout_open_finish(GAsyncResult       *result,
                                         gchar             **out_repository,
                                         gchar             **out_path,
                                         gchar             **out_branch,
                                         gchar             **out_base,
                                         gchar             **out_guest,
                                         ClawtCheckoutMode  *out_mode,
                                         GError            **error);

/**
 * clawt_task_checkout_open_waiting:
 * @task: the live task; given its checkout on success
 * @assignee: (nullable): who does it
 * @repository: the repository, an absolute host path (`~` is expanded)
 * @base: (nullable): the ref to start from; %NULL for its `HEAD`
 * @context: (nullable): the main context to run while git works; %NULL
 *   for the global default
 * @error: (out) (optional): return location for a #GError
 *
 * clawt_task_checkout_open() for a caller that must answer now but runs
 * on a main context (VENTURE #411): the git goes to a worker through
 * clawt_task_checkout_open_async(), and @context is iterated until it
 * finishes, so its timers and sockets are still served meanwhile.  The
 * result is applied to @task as the synchronous open applies it, and an
 * error has the same words.  Only for callers that cannot defer their
 * answer -- an in-process request, a synchronous tool call -- and never
 * from a thread that does not own @context.
 *
 * Returns: %TRUE when the task has its checkout
 */
gboolean clawt_task_checkout_open_waiting(ClawtTask         *task,
                                          ClawtAgentConfig  *assignee,
                                          const gchar       *repository,
                                          const gchar       *base,
                                          GMainContext      *context,
                                          GError           **error);

/**
 * clawt_task_checkout_discard_async:
 * @repository: the repository it was made from
 * @path: the checkout.  Its parent directory is the tasks root
 * @branch: its branch
 * @mode: how it was made
 * @cancellable: (nullable): a #GCancellable
 * @callback: (scope async) (nullable): called when the remove finishes
 * @user_data: (closure): passed to @callback
 *
 * clawt_task_checkout_remove() on a worker, for a checkout whose task
 * was cancelled or whose daemon stopped before the result could be
 * applied.  The tasks root is the parent of @path.
 *
 * Since: 0.86.0
 */
void clawt_task_checkout_discard_async(const gchar         *repository,
                                       const gchar         *path,
                                       const gchar         *branch,
                                       ClawtCheckoutMode    mode,
                                       GCancellable        *cancellable,
                                       GAsyncReadyCallback  callback,
                                       gpointer             user_data);

/**
 * clawt_task_checkout_discard_finish:
 * @result: the #GAsyncResult
 * @error: (out) (optional): return location for a #GError
 *
 * Returns: %TRUE when the checkout is gone
 * Since: 0.86.0
 */
gboolean clawt_task_checkout_discard_finish(GAsyncResult  *result,
                                            GError       **error);

/**
 * clawt_task_checkout_moved:
 * @repository: the operator's repository, where it is now
 * @from: where one of its worktrees was
 * @to: where it is now
 * @error: (out) (optional): return location for a #GError
 *
 * Tells @repository its worktree has moved.  Left with the old path it
 * reads as one whose directory is gone, and the next `git worktree prune`
 * (or `git gc`) drops its record, after which nothing in the checkout is
 * a repository any more.  Waits on git: not for the main context.
 *
 * Returns: %TRUE when the record names @to
 *
 * Since: 0.104.0
 */
gboolean clawt_task_checkout_moved(const gchar  *repository,
                                   const gchar  *from,
                                   const gchar  *to,
                                   GError      **error);

/**
 * clawt_task_checkout_guidance:
 * @task: a task
 *
 * The genuine `[clawtilla]` paragraph that tells its assignee where the
 * checkout is, on which branch, and the rules for it.  Part of the
 * assignment contract (clawt_task_assignment_guidance_for()).
 *
 * Returns: (transfer full): the paragraph, or "" without a checkout
 */
gchar *clawt_task_checkout_guidance(ClawtTask *task);

G_END_DECLS
