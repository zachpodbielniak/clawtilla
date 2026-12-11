/*
 * clawt-session-dir.h - A directory of its own for each conversation
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * Two sessions of one agent can run at once -- a forge trigger's room
 * and a task's room, say -- and both work in the agent's one workspace.
 * When both reach for the same ad-hoc worktree name, one removes or
 * cleans the other's tree in the middle of its build (VENTURE #213).
 * Routing cannot help: the two sessions are meant.
 *
 * So each room an agent talks in gets a directory of its own under
 * `<workspace>/<agents.sessions.scratch_dir>/`, named for the room, which
 * the turn's CLI sees as `CLAWT_SESSION_DIR`.  The daemon makes it before
 * the room's first delivery, and when the room's session ends it moves
 * it to the trash -- unless it holds work git would lose: uncommitted
 * changes, or commits no remote has.
 *
 * The functions here come in two kinds.  The naming ones are pure and
 * may be called anywhere.  The ones that touch the disk or run git say
 * so and belong on a worker thread: the daemon's own use is in
 * daemon-session-dir.c, which never calls them from its main context.
 */

#pragma once

#if !defined(CLAWT_INSIDE) && !defined(CLAWT_COMPILATION)
#error "Only <clawtilla.h> can be included directly."
#endif

#include <glib.h>

#include "config/clawt-config.h"

G_BEGIN_DECLS

/**
 * CLAWT_SESSION_DIR_KEY_MAX:
 *
 * The longest directory name clawt_session_dir_key_for_room() produces.
 * Well under NAME_MAX (255), so the trash's own suffixes still fit.
 *
 * Since: 0.86.0
 */
#define CLAWT_SESSION_DIR_KEY_MAX (200)

/**
 * CLAWT_SESSION_DIR_ENV:
 *
 * The variable the turn's CLI finds its directory in.
 *
 * Since: 0.86.0
 */
#define CLAWT_SESSION_DIR_ENV "CLAWT_SESSION_DIR"

/**
 * clawt_session_dir_key_for_room:
 * @room_id: a room id, such as `task:task-01abc` or `dm:user:chief`
 *
 * The directory name for @room_id: safe on any filesystem, and one room
 * to one name.
 *
 * Letters, digits, `_` and `-` stand for themselves, and so does `.`
 * except as the first character.  Every other byte -- `:`, `/`, `%`, a
 * space, a leading `.` -- is written `%XX` in upper-case hex.  The name
 * therefore never contains a separator, is never `.` or `..`, never
 * starts with a dot (the sweep passes hidden entries over), and decodes
 * back to exactly one room, so two rooms cannot share a directory.
 *
 * Returns: (transfer full) (nullable): the name, or %NULL for an empty
 *   room id or one whose name would be longer than
 *   %CLAWT_SESSION_DIR_KEY_MAX
 *
 * Since: 0.86.0
 */
gchar *clawt_session_dir_key_for_room(const gchar *room_id);

/**
 * clawt_session_dir_room_for_key:
 * @key: a directory name
 *
 * The room clawt_session_dir_key_for_room() named @key for.  Anything
 * that function could not have produced -- a stray `%`, a byte it would
 * have escaped, a leading dot -- is not a key, so a directory somebody
 * else made under the root is never mistaken for a room's.
 *
 * Returns: (transfer full) (nullable): the room id, or %NULL
 *
 * Since: 0.86.0
 */
gchar *clawt_session_dir_room_for_key(const gchar *key);

/**
 * clawt_session_dir_root_for:
 * @config: an agent's configuration
 *
 * Where @config's session directories go: its workspace joined with
 * `agents.sessions.scratch_dir`.  Pure: nothing is read from the disk.
 *
 * The setting is a path *relative to the workspace* -- that is what keeps
 * it inside every place the workspace is shared, a bwrap box or a
 * computer's `/mnt/clawtilla/workspace` -- so an absolute one, or one
 * with a `..` in it, is refused here and the feature is off for the
 * agent.  `none` turns it off on purpose.
 *
 * Returns: (transfer full) (nullable): the root, or %NULL when the agent
 *   has no workspace or no session directories
 *
 * Since: 0.86.0
 */
gchar *clawt_session_dir_root_for(ClawtAgentConfig *config);

/**
 * clawt_session_dir_path_for:
 * @config: an agent's configuration
 * @room_id: the room
 *
 * @room_id's directory for @config, on the host, which is also where a
 * bwrap box sees it: the box binds the workspace at the same path.
 *
 * Returns: (transfer full) (nullable): the path, or %NULL when there is
 *   none (see clawt_session_dir_root_for() and
 *   clawt_session_dir_key_for_room())
 *
 * Since: 0.86.0
 */
gchar *clawt_session_dir_path_for(ClawtAgentConfig *config,
                                  const gchar      *room_id);

/**
 * clawt_session_dir_guest_root_for:
 * @config: an agent's configuration
 *
 * Where clawt_session_dir_root_for() is *inside* the agent's computer,
 * for a container or a VM that is given the workspace
 * (`computer.workspace`): under `/mnt/clawtilla/workspace`, or under
 * `/mnt/clawtilla/workspaces/<agent>` on a shared computer -- the rule a
 * task checkout's in-box path follows.
 *
 * Returns: (transfer full) (nullable): the in-box root, or %NULL for
 *   every other computer (the host path is the one to use, or there is
 *   no shared path at all)
 *
 * Since: 0.86.0
 */
gchar *clawt_session_dir_guest_root_for(ClawtAgentConfig *config);

/**
 * clawt_session_dir_make:
 * @workspace: the agent's workspace
 * @root: clawt_session_dir_root_for() of the agent
 * @key: the room's clawt_session_dir_key_for_room()
 * @error: (out) (optional): return location for a #GError
 *
 * Makes `@root/@key` (mode 0700), and @root first if need be.  A
 * directory that is already there is success.
 *
 * Refused when @root, once resolved, is not inside @workspace, or when
 * @root or the entry is a symbolic link or not a directory: the agent
 * writes its workspace, and a link planted there must not have the
 * daemon make -- or later trash -- something elsewhere.
 *
 * Blocking: call it from a worker, never the daemon's main context.
 *
 * Returns: %TRUE when the directory is there
 *
 * Since: 0.86.0
 */
gboolean clawt_session_dir_make(const gchar  *workspace,
                                const gchar  *root,
                                const gchar  *key,
                                GError      **error);

/**
 * clawt_session_dir_holds_work:
 * @path: a session directory
 * @timeout_ms: how long one git command may take
 * @out_why: (out) (optional) (transfer full): why it must be kept
 *
 * Whether removing @path could lose somebody's work.
 *
 * Walks @path without following links, looking for git repositories --
 * a `.git` directory, or a `.git` file as a worktree or a submodule
 * has -- and asks each one, through
 * clawt_task_checkout_read_git_bounded():
 *
 * - *uncommitted work*: `git status --porcelain` says anything, an
 *   untracked file included;
 * - *unpushed commits*: a commit no remote-tracking ref reaches.  For a
 *   worktree (a `.git` file) that is its HEAD, since the branches it
 *   can see are its repository's, not its own.  For a repository whose
 *   `.git` is a directory it is HEAD and every local branch, all of
 *   which go with it.  A repository with no remote at all therefore
 *   keeps any commit it has: there is nowhere it was pushed to.
 *
 * Anything that cannot be answered counts as work: git failing or not
 * answering within @timeout_ms, a directory that cannot be read, or a
 * tree larger than the walk will look at.  Plain files and directories
 * with no repository are not work.
 *
 * Blocking: call it from a worker, never the daemon's main context.
 *
 * Returns: %TRUE when @path must be kept
 *
 * Since: 0.86.0
 */
gboolean clawt_session_dir_holds_work(const gchar  *path,
                                      guint         timeout_ms,
                                      gchar       **out_why);

/**
 * clawt_session_dir_trash:
 * @workspace: the agent's workspace
 * @path: the session directory
 * @error: (out) (optional): return location for a #GError
 *
 * Moves @path to the trash (g_file_trash()): the freedesktop trash of
 * the user the daemon runs as, so a removal is never final.  Refused
 * under the same rules as clawt_session_dir_make().  Where the
 * filesystem has no trash the move fails and the directory stays: it is
 * never unlinked instead.  A @path that is already gone is success.
 *
 * Blocking: call it from a worker, never the daemon's main context.
 *
 * Returns: %TRUE when nothing is left at @path
 *
 * Since: 0.86.0
 */
gboolean clawt_session_dir_trash(const gchar  *workspace,
                                 const gchar  *path,
                                 GError      **error);

/**
 * clawt_session_dir_list_keys:
 * @root: clawt_session_dir_root_for() of an agent
 *
 * The session directories under @root: real directories (not links)
 * whose names clawt_session_dir_room_for_key() accepts.  A missing or
 * unreadable @root is an empty list.
 *
 * Blocking: call it from a worker, never the daemon's main context.
 *
 * Returns: (transfer full) (element-type utf8): the names
 *
 * Since: 0.86.0
 */
GPtrArray *clawt_session_dir_list_keys(const gchar *root);

G_END_DECLS
