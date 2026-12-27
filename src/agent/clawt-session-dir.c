/*
 * clawt-session-dir.c - A directory of its own for each conversation
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 */

#include <errno.h>
#include <string.h>
#include <sys/stat.h>

#include <gio/gio.h>
#include <glib/gstdio.h>

#include "clawtilla.h"
#include "agent/clawt-session-dir.h"
#include "agent/clawt-session-dir-private.h"
#include "computer/clawt-computer.h"
#include "task/clawt-task-checkout.h"

/*
 * How far clawt_session_dir_holds_work() looks.  A tree past either
 * bound is kept, not guessed at: a build tree that size is somebody's
 * afternoon, and the operator can remove it by hand.
 */
#define SESSION_DIR_WALK_MAX_ENTRIES (200000)
#define SESSION_DIR_WALK_MAX_DEPTH   (32)

/* ── The test seam ───────────────────────────────────────────────── */

static GMutex                io_hook_lock;
static ClawtSessionDirIoHook io_hook;
static gpointer              io_hook_data;

void
clawt_session_dir_set_io_hook(
	ClawtSessionDirIoHook hook,
	gpointer              user_data
){
	g_mutex_lock(&io_hook_lock);
	io_hook = hook;
	io_hook_data = user_data;
	g_mutex_unlock(&io_hook_lock);
}

/*
 * Whether session directories are off in this process whatever the
 * configuration says: set by the shared test harness, so the tests whose
 * subject is something else keep their first deliveries synchronous.
 */
static gint feature_off_for_tests;

void
clawt_session_dir_set_off_for_tests(
	gboolean off
){
	g_atomic_int_set(&feature_off_for_tests, off ? 1 : 0);
}

/* Tells the hook, if there is one, what is about to touch the disk. */
static void
io_note(
	const gchar *what,
	const gchar *path
){
	ClawtSessionDirIoHook hook;
	gpointer data;

	g_mutex_lock(&io_hook_lock);
	hook = io_hook;
	data = io_hook_data;
	g_mutex_unlock(&io_hook_lock);

	if (hook != NULL)
		hook(what, path, data);
}

/* ── Names ───────────────────────────────────────────────────────── */

/* Whether @c stands for itself in a key, at @position. */
static gboolean
key_char_is_plain(
	guchar c,
	gsize  position
){
	if (g_ascii_isalnum(c) || c == '_' || c == '-')
		return TRUE;

	/* A dot, but never first: no ".", "..", or hidden name. */
	return c == '.' && position > 0;
}

gchar *
clawt_session_dir_key_for_room(
	const gchar *room_id
){
	g_autoptr(GString) key = NULL;
	gsize i;

	if (room_id == NULL || *room_id == '\0')
		return NULL;

	key = g_string_new(NULL);

	for (i = 0; room_id[i] != '\0'; i++) {
		guchar c = (guchar)room_id[i];

		if (key_char_is_plain(c, key->len))
			g_string_append_c(key, (gchar)c);
		else
			g_string_append_printf(key, "%%%02X", (guint)c);

		if (key->len > CLAWT_SESSION_DIR_KEY_MAX)
			return NULL;
	}

	return g_string_free(g_steal_pointer(&key), FALSE);
}

gchar *
clawt_session_dir_room_for_key(
	const gchar *key
){
	g_autoptr(GString) room = NULL;
	g_autofree gchar *again = NULL;
	gsize i;

	if (key == NULL || *key == '\0' ||
	    strlen(key) > CLAWT_SESSION_DIR_KEY_MAX)
		return NULL;

	room = g_string_new(NULL);

	for (i = 0; key[i] != '\0'; i++) {
		gint high;
		gint low;

		if (key[i] != '%') {
			if (!key_char_is_plain((guchar)key[i], i))
				return NULL;
			g_string_append_c(room, key[i]);
			continue;
		}

		high = g_ascii_xdigit_value(key[i + 1]);
		low = (high >= 0) ? g_ascii_xdigit_value(key[i + 2]) : -1;
		if (high < 0 || low < 0 || (high == 0 && low == 0))
			return NULL;

		g_string_append_c(room, (gchar)((high << 4) | low));
		i += 2;
	}

	/*
	 * The one spelling: "%3a" for "%3A", or "%41" for "A", decodes to a
	 * room whose own key is different, and two names for one room is
	 * the collision the scheme exists to rule out.
	 */
	again = clawt_session_dir_key_for_room(room->str);
	if (g_strcmp0(again, key) != 0)
		return NULL;

	return g_string_free(g_steal_pointer(&room), FALSE);
}

/*
 * agents.sessions.scratch_dir, checked: relative, non-empty, not "none",
 * and with no component that is "..".  %NULL otherwise.
 */
static const gchar *
scratch_setting(
	ClawtAgentConfig *config
){
	const gchar *relative = clawt_agent_config_get_string(config,
		"sessions.scratch_dir");
	g_auto(GStrv) parts = NULL;
	guint i;

	/* The test harness turned it off for this process. */
	if (g_atomic_int_get(&feature_off_for_tests))
		return NULL;

	/*
	 * "none" turns the feature off.  An empty string would read more
	 * naturally, but YAML hands `""` back as no value at all, which is
	 * the default.
	 */
	if (relative == NULL || *relative == '\0' ||
	    g_strcmp0(relative, "none") == 0 || g_path_is_absolute(relative))
		return NULL;

	parts = g_strsplit(relative, G_DIR_SEPARATOR_S, -1);
	for (i = 0; parts[i] != NULL; i++) {
		if (g_strcmp0(parts[i], "..") == 0)
			return NULL;
	}

	return relative;
}

gchar *
clawt_session_dir_root_for(
	ClawtAgentConfig *config
){
	g_autofree gchar *workspace = NULL;
	const gchar *relative;

	g_return_val_if_fail(config != NULL, NULL);

	relative = scratch_setting(config);
	if (relative == NULL)
		return NULL;

	workspace = clawt_agent_config_get_workspace(config);
	if (workspace == NULL || *workspace == '\0')
		return NULL;

	return g_build_filename(workspace, relative, NULL);
}

gchar *
clawt_session_dir_path_for(
	ClawtAgentConfig *config,
	const gchar      *room_id
){
	g_autofree gchar *root = NULL;
	g_autofree gchar *key = NULL;

	g_return_val_if_fail(config != NULL, NULL);

	root = clawt_session_dir_root_for(config);
	key = clawt_session_dir_key_for_room(room_id);

	if (root == NULL || key == NULL)
		return NULL;

	return g_build_filename(root, key, NULL);
}

gchar *
clawt_session_dir_guest_root_for(
	ClawtAgentConfig *config
){
	ClawtComputerType type;
	const gchar *relative;
	const gchar *shared;

	g_return_val_if_fail(config != NULL, NULL);

	relative = scratch_setting(config);
	if (relative == NULL)
		return NULL;

	/* The same rule as a task checkout's in-box path (guest_path_for()). */
	type = (ClawtComputerType)clawt_agent_config_get_enum(config,
		"computer.type");
	if (type != CLAWT_COMPUTER_CONTAINER && type != CLAWT_COMPUTER_VM)
		return NULL;

	if (!clawt_agent_config_get_boolean(config, "computer.workspace"))
		return NULL;

	shared = clawt_agent_config_get_string(config, "computer.use");
	if (shared != NULL && *shared != '\0')
		return g_build_filename(CLAWT_SHARED_WORKSPACES_ROOT,
		                        clawt_agent_config_get_id(config), relative,
		                        NULL);

	return g_build_filename(CLAWT_WORKSPACE_MOUNT_POINT, relative, NULL);
}

/* ── On the disk (workers only) ──────────────────────────────────── */

/*
 * Whether @path is a directory itself, not a link to one.  The agent
 * writes everything under its workspace, so every entry the daemon acts
 * on is checked this way first.
 */
static gboolean
is_real_directory(
	const gchar *path
){
	GStatBuf info;

	if (g_lstat(path, &info) != 0)
		return FALSE;

	return S_ISDIR(info.st_mode);
}

/*
 * @root resolved is inside @workspace resolved, and @root is not itself
 * a link.  What stops a link planted at the root -- or above it, in the
 * workspace -- from pointing the daemon's mkdir and trash elsewhere.
 */
static gboolean
root_is_contained(
	const gchar  *workspace,
	const gchar  *root,
	GError      **error
){
	g_autofree gchar *real_workspace = clawt_canonicalize_missing(workspace);
	g_autofree gchar *real_root = clawt_canonicalize_missing(root);

	if (!is_real_directory(root) ||
	    !clawt_path_is_within(real_root, real_workspace) ||
	    g_strcmp0(real_root, real_workspace) == 0) {
		g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_PERMISSION_DENIED,
		            "%s is not a directory inside %s", root, workspace);
		return FALSE;
	}

	return TRUE;
}

gboolean
clawt_session_dir_make(
	const gchar  *workspace,
	const gchar  *root,
	const gchar  *key,
	GError      **error
){
	g_autofree gchar *path = NULL;
	g_autofree gchar *room = NULL;
	g_autofree gchar *real_workspace = NULL;
	g_autofree gchar *real_root = NULL;
	g_autofree gchar *real_path = NULL;
	g_autoptr(GError) local = NULL;

	g_return_val_if_fail(workspace != NULL, FALSE);
	g_return_val_if_fail(root != NULL, FALSE);
	g_return_val_if_fail(key != NULL, FALSE);

	/* Only a name the scheme produced: no separator, no "..". */
	room = clawt_session_dir_room_for_key(key);
	if (room == NULL) {
		g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_INVALID_ARGUMENT,
		            "'%s' is not a session directory name", key);
		return FALSE;
	}

	path = g_build_filename(root, key, NULL);
	io_note("make", path);

	/*
	 * Resolved and judged before anything is made, then made below the
	 * workspace with no link followed: a directory the agent swaps for a
	 * link in between is refused, not made through (VENTURE #1021).
	 */
	real_workspace = clawt_canonicalize_missing(workspace);
	real_root = clawt_canonicalize_missing(root);
	if (g_file_test(root, G_FILE_TEST_IS_SYMLINK) ||
	    !clawt_path_is_within(real_root, real_workspace) ||
	    g_strcmp0(real_root, real_workspace) == 0) {
		g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_PERMISSION_DENIED,
		            "%s is not a directory inside %s", root, workspace);
		return FALSE;
	}

	if (!clawt_ensure_dir(real_workspace, 0700, error))
		return FALSE;

	real_path = g_build_filename(real_root, key, NULL);
	if (clawt_beneath_mkdir(real_workspace, real_path, FALSE, 0700, &local))
		return TRUE;

	if (clawt_beneath_exists(real_workspace, real_path, FALSE))
		g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_PERMISSION_DENIED,
		            "%s is there and is not a directory", path);
	else
		g_propagate_error(error, g_steal_pointer(&local));
	return FALSE;
}

/* A repository the walk found: its top, and whether `.git` is a file. */
typedef struct {
	gchar    *top;
	gboolean  gitfile;
} FoundRepo;

static void
found_repo_free(
	gpointer data
){
	FoundRepo *repo = data;

	g_free(repo->top);
	g_free(repo);
}

/*
 * Every repository under @path, breadth first, links not followed and
 * `.git` itself not entered.  %FALSE, with @out_why, when the walk could
 * not see everything: an unreadable directory, or past the bounds.
 */
static gboolean
find_repositories(
	const gchar  *path,
	GPtrArray    *repos,
	gchar       **out_why
){
	g_autoptr(GQueue) pending = g_queue_new();
	g_autoptr(GQueue) depths = g_queue_new();
	guint seen = 0;
	gboolean complete = TRUE;

	g_queue_push_tail(pending, g_strdup(path));
	g_queue_push_tail(depths, GUINT_TO_POINTER(0));

	while (!g_queue_is_empty(pending)) {
		g_autofree gchar *dir_path = g_queue_pop_head(pending);
		guint depth = GPOINTER_TO_UINT(g_queue_pop_head(depths));
		g_autofree gchar *git = g_build_filename(dir_path, ".git", NULL);
		g_autoptr(GDir) dir = NULL;
		g_autoptr(GError) local = NULL;
		GStatBuf info;
		const gchar *name;

		/* A `.git` directory or file marks a repository's top. */
		if (g_lstat(git, &info) == 0 &&
		    (S_ISDIR(info.st_mode) || S_ISREG(info.st_mode))) {
			FoundRepo *repo = g_new0(FoundRepo, 1);

			repo->top = g_strdup(dir_path);
			repo->gitfile = S_ISREG(info.st_mode);
			g_ptr_array_add(repos, repo);
		}

		dir = g_dir_open(dir_path, 0, &local);
		if (dir == NULL) {
			if (out_why != NULL && *out_why == NULL)
				*out_why = g_strdup_printf("%s could not be read: %s",
				                           dir_path, local->message);
			complete = FALSE;
			break;
		}

		while ((name = g_dir_read_name(dir)) != NULL) {
			g_autofree gchar *child = NULL;

			if (++seen > SESSION_DIR_WALK_MAX_ENTRIES ||
			    depth + 1 > SESSION_DIR_WALK_MAX_DEPTH) {
				if (out_why != NULL && *out_why == NULL)
					*out_why = g_strdup_printf("it is larger than the %u "
						"entries and %u levels the check reads",
						SESSION_DIR_WALK_MAX_ENTRIES,
						SESSION_DIR_WALK_MAX_DEPTH);
				complete = FALSE;
				break;
			}

			if (g_strcmp0(name, ".git") == 0)
				continue;

			child = g_build_filename(dir_path, name, NULL);
			if (!is_real_directory(child))
				continue;

			g_queue_push_tail(pending, g_steal_pointer(&child));
			g_queue_push_tail(depths, GUINT_TO_POINTER(depth + 1));
		}

		if (!complete)
			break;
	}

	while (!g_queue_is_empty(pending))
		g_free(g_queue_pop_head(pending));

	return complete;
}

/*
 * What one repository holds: %TRUE, with @out_why, when it has
 * uncommitted work or commits no remote has, or cannot be asked.
 */
static gboolean
repository_holds_work(
	FoundRepo  *repo,
	guint       timeout_ms,
	gchar     **out_why
){
	const gchar *status[] = { "status", "--porcelain",
	                          "--ignore-submodules=none", NULL };
	const gchar *head[] = { "rev-parse", "-q", "--verify",
	                        "HEAD^{commit}", NULL };
	g_autoptr(GPtrArray) count = g_ptr_array_new();
	g_autofree gchar *out = NULL;
	g_autoptr(GError) local = NULL;
	gboolean has_head;
	gint64 commits;

	/* Uncommitted: anything status lists, an untracked file included. */
	if (!clawt_task_checkout_read_git_borrowing(repo->top, status,
	                                            timeout_ms, &out, &local)) {
		*out_why = g_strdup_printf("git could not say whether %s has "
		                           "uncommitted work: %s", repo->top,
		                           local->message);
		return TRUE;
	}

	if (*g_strstrip(out) != '\0') {
		*out_why = g_strdup_printf("%s has uncommitted work", repo->top);
		return TRUE;
	}

	g_clear_pointer(&out, g_free);

	/*
	 * Whether HEAD names a commit.  A plain failure is an unborn HEAD --
	 * a repository with no commits -- and anything else (a timeout, git
	 * missing) is not knowing.
	 */
	has_head = clawt_task_checkout_read_git_borrowing(repo->top, head,
	                                                  timeout_ms, NULL,
	                                                  &local);
	if (!has_head && !g_error_matches(local, CLAWT_ERROR,
	                                  CLAWT_ERROR_FAILED)) {
		*out_why = g_strdup_printf("git could not read %s's HEAD: %s",
		                           repo->top, local->message);
		return TRUE;
	}
	g_clear_error(&local);

	/*
	 * Unpushed: commits no remote-tracking ref reaches.  A worktree's
	 * branches are its repository's, so only its HEAD is its own; a
	 * repository with its `.git` here loses every branch with it.
	 */
	g_ptr_array_add(count, (gpointer)"rev-list");
	g_ptr_array_add(count, (gpointer)"--count");
	if (has_head)
		g_ptr_array_add(count, (gpointer)"HEAD");
	if (!repo->gitfile)
		g_ptr_array_add(count, (gpointer)"--branches");
	if (count->len == 2)
		return FALSE;
	g_ptr_array_add(count, (gpointer)"--not");
	g_ptr_array_add(count, (gpointer)"--remotes");
	g_ptr_array_add(count, NULL);

	if (!clawt_task_checkout_read_git_borrowing(repo->top,
	        (const gchar * const *)count->pdata, timeout_ms, &out, &local)) {
		*out_why = g_strdup_printf("git could not say whether %s has "
		                           "unpushed commits: %s", repo->top,
		                           local->message);
		return TRUE;
	}

	commits = g_ascii_strtoll(g_strstrip(out), NULL, 10);
	if (commits != 0) {
		*out_why = g_strdup_printf("%s has %" G_GINT64_FORMAT " commit%s "
		                           "no remote has", repo->top, commits,
		                           commits == 1 ? "" : "s");
		return TRUE;
	}

	return FALSE;
}

gboolean
clawt_session_dir_holds_work(
	const gchar  *path,
	guint         timeout_ms,
	gchar       **out_why
){
	g_autoptr(GPtrArray) repos = NULL;
	g_autofree gchar *why = NULL;
	guint i;

	g_return_val_if_fail(path != NULL, TRUE);

	io_note("inspect", path);

	if (!is_real_directory(path)) {
		/* Nothing there is nothing to lose. */
		if (out_why != NULL)
			*out_why = NULL;
		return FALSE;
	}

	repos = g_ptr_array_new_with_free_func(found_repo_free);

	if (!find_repositories(path, repos, &why)) {
		if (out_why != NULL)
			*out_why = g_steal_pointer(&why);
		return TRUE;
	}

	for (i = 0; i < repos->len; i++) {
		if (repository_holds_work(g_ptr_array_index(repos, i), timeout_ms,
		                          &why)) {
			if (out_why != NULL)
				*out_why = g_steal_pointer(&why);
			return TRUE;
		}
	}

	if (out_why != NULL)
		*out_why = NULL;

	return FALSE;
}

gboolean
clawt_session_dir_trash(
	const gchar  *workspace,
	const gchar  *path,
	GError      **error
){
	g_autofree gchar *root = NULL;
	g_autofree gchar *real_root = NULL;
	g_autofree gchar *real_path = NULL;
	g_autoptr(GFile) file = NULL;
	GStatBuf info;

	g_return_val_if_fail(workspace != NULL, FALSE);
	g_return_val_if_fail(path != NULL, FALSE);

	io_note("trash", path);

	if (g_lstat(path, &info) != 0 && errno == ENOENT)
		return TRUE;

	root = g_path_get_dirname(path);
	if (!root_is_contained(workspace, root, error))
		return FALSE;

	if (!is_real_directory(path)) {
		g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_PERMISSION_DENIED,
		            "%s is not a directory", path);
		return FALSE;
	}

	/* The entry itself, resolved, is still directly under the root. */
	real_root = clawt_canonicalize_missing(root);
	real_path = clawt_canonicalize_missing(path);
	if (!clawt_path_is_within(real_path, real_root) ||
	    g_strcmp0(real_path, real_root) == 0) {
		g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_PERMISSION_DENIED,
		            "%s is not inside %s", path, root);
		return FALSE;
	}

	file = g_file_new_for_path(path);

	return g_file_trash(file, NULL, error);
}

GPtrArray *
clawt_session_dir_list_keys(
	const gchar *root
){
	GPtrArray *keys = g_ptr_array_new_with_free_func(g_free);
	g_autoptr(GDir) dir = NULL;
	const gchar *name;

	g_return_val_if_fail(root != NULL, keys);

	io_note("list", root);

	if (!is_real_directory(root))
		return keys;

	dir = g_dir_open(root, 0, NULL);
	if (dir == NULL)
		return keys;

	while ((name = g_dir_read_name(dir)) != NULL) {
		g_autofree gchar *room = clawt_session_dir_room_for_key(name);
		g_autofree gchar *child = NULL;

		if (room == NULL)
			continue;

		child = g_build_filename(root, name, NULL);
		if (is_real_directory(child))
			g_ptr_array_add(keys, g_strdup(name));
	}

	return keys;
}
