/*
 * clawt-task-scope.h - A cgroup per task, ended with the task
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 */

#pragma once

#if !defined(CLAWT_INSIDE) && !defined(CLAWT_COMPILATION)
#error "Only <clawtilla.h> can be included directly."
#endif

#include <glib-object.h>

G_BEGIN_DECLS

/**
 * CLAWT_TASK_SCOPE_END_SECONDS:
 *
 * How long an ended scope may stay populated after cgroup.kill before
 * a warning names it.  It is not given up: cgroup.kill is written
 * again on every check, and the directory goes once it is empty.
 *
 * Since: 0.84.0
 */
#define CLAWT_TASK_SCOPE_END_SECONDS (5)

#define CLAWT_TYPE_TASK_SCOPES (clawt_task_scopes_get_type())

G_DECLARE_FINAL_TYPE(ClawtTaskScopes, clawt_task_scopes,
                     CLAWT, TASK_SCOPES, GObject)

/**
 * ClawtTaskScopesOwnsFunc:
 * @task_id: the task a scope directory is named for
 * @user_data: data passed to clawt_task_scopes_end_leftovers()
 *
 * Returns: %TRUE when @task_id is a task of this daemon's
 *
 * Since: 0.84.0
 */
typedef gboolean (*ClawtTaskScopesOwnsFunc)(const gchar *task_id,
                                            gpointer     user_data);

/**
 * clawt_task_scopes_new:
 * @context: (nullable): the main context an ended scope is watched
 *   on, or %NULL for the global default
 *
 * The scopes live under this process's own cgroup, read from the v2 line
 * of /proc/self/cgroup: one directory per task, `clawtilla-task-<id>`,
 * or `clawtilla-task-<id>.<n>` while an earlier one of the same task is
 * still ending.  The process itself stays outside all of them, so
 * ending one cannot reach it or another task.
 *
 * Returns: (transfer full): a new #ClawtTaskScopes
 *
 * Since: 0.84.0
 */
ClawtTaskScopes *clawt_task_scopes_new(GMainContext *context);

/**
 * clawt_task_scopes_set_owner:
 * @self: a #ClawtTaskScopes
 * @owner: (nullable): what tells this daemon from another one that may
 *   know the same tasks, the same after a restart
 *
 * Every scope made from now on is marked with @owner, in the extended
 * attribute `user.clawtilla.owner`, and only a scope with that mark is
 * ended as a leftover.  Without an owner none is marked, and none that
 * an earlier run left is ended.
 *
 * Since: 0.110.8
 */
void clawt_task_scopes_set_owner(ClawtTaskScopes *self, const gchar *owner);

/**
 * clawt_task_scopes_probe:
 * @self: a #ClawtTaskScopes
 * @base: (nullable): the directory to try instead of this process's own
 *   cgroup, or %NULL
 *
 * Finds out before the first task whether scopes can be made here, by
 * making a child cgroup and removing it, on a worker thread.  The answer
 * arrives on the context given to clawt_task_scopes_new().  Until then
 * the scopes are not available and clawt_task_scopes_enter() makes none.
 * A host that cannot have them is logged once, as a message rather than
 * a warning.  Must not be called again while a probe is running.
 *
 * Since: 0.86.1
 */
void clawt_task_scopes_probe(ClawtTaskScopes *self, const gchar *base);

/**
 * clawt_task_scopes_get_probing:
 * @self: a #ClawtTaskScopes
 *
 * Returns: %TRUE while clawt_task_scopes_probe() has not answered
 *
 * Since: 0.86.1
 */
gboolean clawt_task_scopes_get_probing(ClawtTaskScopes *self);

/**
 * clawt_task_scopes_enter:
 * @self: a #ClawtTaskScopes
 * @task_id: the task
 * @error: return location for a #GError, or %NULL
 *
 * The cgroup @task_id's processes are to start in, when one has already
 * been made.  This does not make one and does not touch the filesystem:
 * clawt_task_scopes_enter_async() does, on the worker.  A directory of
 * the task's that is still there makes the task get a new generation, so
 * a task that outlives a restart starts without its old processes.  The
 * old one is ended in the background when it carries this owner's mark
 * (clawt_task_scopes_set_owner()), and left alone otherwise.
 *
 * Fails with %G_IO_ERROR_INVALID_ARGUMENT when @task_id is not an id
 * this tree makes (letters, digits, `-` and `_`).  Fails with
 * %G_IO_ERROR_CANCELLED when clawt_task_scopes_stop() has started.
 * Fails with %G_IO_ERROR_NOT_SUPPORTED when this process has no cgroup
 * v2 path, or its cgroup cannot have a child made in it or that child
 * has no cgroup.kill; those hold for every task, so the scopes then
 * report themselves unavailable and fail at once.  Fails with
 * %G_IO_ERROR_PENDING while clawt_task_scopes_probe() has not answered.
 * Fails with %G_IO_ERROR_NOT_FOUND when @task_id has no scope yet.
 *
 * Returns: (transfer none) (nullable): the cgroup directory, or %NULL
 *   with @error set
 *
 * Since: 0.84.0
 */
const gchar *clawt_task_scopes_enter(ClawtTaskScopes  *self,
                                     const gchar      *task_id,
                                     GError          **error);

/**
 * ClawtTaskScopesEnterFunc:
 * @self: a #ClawtTaskScopes
 * @task_id: the task
 * @dir: (nullable): the scope directory, valid only for this call
 * @error: (nullable): why there is no directory
 * @user_data: what was passed to clawt_task_scopes_enter_async()
 *
 * Called on the context given to clawt_task_scopes_new() when the
 * scope exists or has failed.  May run with %G_IO_ERROR_CANCELLED
 * from clawt_task_scopes_stop(), or from the last completion if the
 * object is dropped with a job still queued.  Do not call
 * clawt_task_scopes_enter_async() again from a callback that is
 * running because the object is being dropped.
 *
 * Since: 0.86.1
 */
typedef void (*ClawtTaskScopesEnterFunc)(ClawtTaskScopes *self,
                                         const gchar     *task_id,
                                         const gchar     *dir,
                                         const GError    *error,
                                         gpointer         user_data);

/**
 * clawt_task_scopes_enter_async:
 * @self: a #ClawtTaskScopes
 * @task_id: the task
 * @func: (nullable) (scope notified) (closure user_data): called when
 *   the directory exists or has failed
 * @user_data: passed to @func
 * @notify: (nullable): frees @user_data after @func
 *
 * Makes @task_id's scope on the serial worker and calls @func on the
 * main context.  A scope already made, a bad id, or a host already
 * known to have no scopes, is handed back the same way on the next
 * iteration, so the caller can finish the delivery it has leased.
 * While clawt_task_scopes_probe() has not answered, the make waits
 * for that answer and then runs.
 *
 * Since: 0.86.1
 */
void clawt_task_scopes_enter_async(ClawtTaskScopes          *self,
                                   const gchar              *task_id,
                                   ClawtTaskScopesEnterFunc  func,
                                   gpointer                  user_data,
                                   GDestroyNotify            notify);

/**
 * clawt_task_scopes_get_available:
 * @self: a #ClawtTaskScopes
 *
 * Returns: %FALSE while clawt_task_scopes_probe() has not answered,
 *   and once the probe or a task has found a reason against scopes that
 *   holds for every task
 *
 * Since: 0.84.0
 */
gboolean clawt_task_scopes_get_available(ClawtTaskScopes *self);

/**
 * clawt_task_scopes_dup_ids:
 * @self: a #ClawtTaskScopes
 *
 * Returns: (transfer full) (element-type utf8): the tasks with a scope
 *   that has not been ended
 *
 * Since: 0.84.0
 */
GPtrArray *clawt_task_scopes_dup_ids(ClawtTaskScopes *self);

/**
 * clawt_task_scopes_end:
 * @self: a #ClawtTaskScopes
 * @task_id: a task
 *
 * Ends every process in @task_id's scope, background jobs included:
 * writes `1` to its cgroup.kill, and removes the directory, and any
 * cgroup made inside it, once cgroup.events says `populated 0`.  Until
 * then the kill is written again on every check, so a process that
 * joined after the first one ends too.  Nothing for a task without a
 * scope.
 *
 * Since: 0.84.0
 */
void clawt_task_scopes_end(ClawtTaskScopes *self, const gchar *task_id);

/**
 * clawt_task_scopes_end_leftovers:
 * @self: a #ClawtTaskScopes
 * @owns: (scope call) (closure user_data): which tasks are this daemon's
 * @user_data: data for @owns
 *
 * Ends the scope directories an earlier run left under this process's
 * cgroup, as clawt_task_scopes_end() does, for every task @owns claims
 * whose directory carries this owner's mark
 * (clawt_task_scopes_set_owner()).  Any other is left alone: two daemons
 * may share one cgroup, and one started on a copy of the other's state
 * claims the other's tasks too.
 *
 * Since: 0.84.0
 */
void clawt_task_scopes_end_leftovers(ClawtTaskScopes         *self,
                                     ClawtTaskScopesOwnsFunc  owns,
                                     gpointer                 user_data);

/**
 * clawt_task_scopes_stop:
 * @self: a #ClawtTaskScopes
 *
 * Ends every scope still live or still ending, on the worker, and
 * waits until that has finished or the bound has passed.  The bound is
 * about a second per directory, slept on the worker, plus a little
 * over.  This thread iterates a private context that receives only
 * these workers' replies, not the context given to
 * clawt_task_scopes_new(), so a source already attached there does not
 * run.  A second call waits for the same stop.  Dropping the object
 * without calling this does not remove directories and does not sleep;
 * callbacks still waiting are cancelled.
 *
 * Since: 0.86.1
 */
void clawt_task_scopes_stop(ClawtTaskScopes *self);

/**
 * clawt_task_scopes_set_delay_for_testing: (skip)
 * @self: a #ClawtTaskScopes
 * @delay_ms: how long each job already queued from now waits on the worker
 *
 * Copied into a job when it is queued.  A job already on the worker
 * keeps the delay it was given.
 */
void clawt_task_scopes_set_delay_for_testing(ClawtTaskScopes *self,
                                             guint            delay_ms);

/**
 * clawt_task_scopes_set_plain_for_testing: (skip)
 * @self: a #ClawtTaskScopes
 * @base: a directory that is not a cgroup
 *
 * Later jobs mkdir under @base and treat a directory as empty, with no
 * cgroup.kill and no cgroup.events.  Clears a probe that already
 * refused the host.  Call it after the probe has answered.
 */
void clawt_task_scopes_set_plain_for_testing(ClawtTaskScopes *self,
                                             const gchar     *base);

/**
 * clawt_task_scopes_get_pending_for_testing: (skip)
 * @self: a #ClawtTaskScopes
 *
 * Returns: jobs on the worker, plus enters not yet queued because the
 *   probe has not answered
 */
guint clawt_task_scopes_get_pending_for_testing(ClawtTaskScopes *self);

G_END_DECLS
