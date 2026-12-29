/*
 * test-session-dir.c - Each room's own directory (VENTURE #213)
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * Two sessions of one agent could run at once and share one workspace,
 * so one could remove the other's ad-hoc tree mid-build.  Each room now
 * has a directory of its own.  Against the library and then a real
 * daemon with a socket standing in for the agent's libreclaw:
 *
 *   - the name: filesystem-safe, no traversal, one room to one name;
 *   - the root: relative to the workspace, refused otherwise, and where
 *     a container or VM sees it;
 *   - the dirty check: plain files are not work; uncommitted changes and
 *     commits no remote has are, in a clone and in a worktree;
 *   - two rooms of one agent get two directories on the wire, both
 *     under the root, and a file in one is not in the other;
 *   - a session that ends removes a clean directory, keeps a dirty or
 *     unpushed one and says so;
 *   - the cleanup runs off the main context: with a slow git, a 50 ms
 *     timer keeps firing, and no disk operation runs on the main thread;
 *   - the start-up sweep keeps a live or restored room's directory and
 *     removes an orphaned clean one;
 *   - a task turn whose room directory and task scope are both still
 *     being made is delivered once, with both set.
 */

#include <clawtilla.h>

#include <gio/gio.h>
#include <gio/gunixsocketaddress.h>
#include <glib/gstdio.h>
#include <string.h>

#include "clawt-test-util.h"

#include "agent/clawt-session-dir-private.h"
#include "core/clawt-daemon-private.h"

/* ── Helpers ─────────────────────────────────────────────────────── */

/* Runs a shell line in @dir; asserts it succeeded. */
static void
sh(const gchar *dir, const gchar *line)
{
	g_autofree gchar *out = NULL;
	g_autofree gchar *err = NULL;
	g_autoptr(GError) error = NULL;
	const gchar *argv[] = { "/bin/sh", "-c", line, NULL };
	gint status = 0;

	g_assert_true(g_spawn_sync(dir, (gchar **)argv, NULL,
		G_SPAWN_DEFAULT, NULL, NULL, &out, &err, &status, &error));
	g_assert_no_error(error);
	if (!g_spawn_check_wait_status(status, NULL))
		g_error("'%s' in %s failed: %s", line, dir, err);
}

/* Git with a fixed identity, so commits work in a bare test home. */
#define GIT "git -c user.name=t -c user.email=t@t -c init.defaultBranch=main " \
            "-c protocol.file.allow=always"

static gboolean
git_present(void)
{
	g_autofree gchar *git = g_find_program_in_path("git");

	if (git != NULL)
		return TRUE;

	g_test_skip("no git on PATH");
	return FALSE;
}

static ClawtConfig *
config_from(const gchar *agent_yaml)
{
	g_autofree gchar *yaml = g_strdup_printf(
		"agents:\n"
		"  - id: chief\n"
		"    workspace: /srv/ws/chief\n"
		"%s", agent_yaml != NULL ? agent_yaml : "");
	g_autoptr(GError) error = NULL;
	ClawtConfig *config = clawt_config_load_from_string(yaml, &error);

	g_assert_no_error(error);
	g_assert_nonnull(config);

	return config;
}

/* ── Names ───────────────────────────────────────────────────────── */

static void
test_key_is_safe_and_one_to_one(void)
{
	static const gchar *const rooms[] = {
		"task:task-01abc", "dm:user:chief", "session:chief:01x",
		"trigger:forge", "../../etc", "..", ".", ".hidden", "a/b",
		"a%3Ab", "a:b", "!room:matrix.org", "caf\xc3\xa9", "x y", NULL
	};
	g_autoptr(GHashTable) seen = g_hash_table_new_full(g_str_hash,
		g_str_equal, g_free, NULL);
	g_autofree gchar *long_room = g_strnfill(201, 'a');
	g_autofree gchar *long_colons = g_strnfill(80, ':');
	guint i;

	for (i = 0; rooms[i] != NULL; i++) {
		g_autofree gchar *key = clawt_session_dir_key_for_room(rooms[i]);
		g_autofree gchar *back = NULL;

		g_assert_nonnull(key);
		g_assert_null(strchr(key, '/'));
		g_assert_cmpint(key[0], !=, '.');
		g_assert_cmpstr(key, !=, "..");

		/* One room, one name, and the name gives the room back. */
		g_assert_false(g_hash_table_contains(seen, key));
		g_hash_table_add(seen, g_strdup(key));
		back = clawt_session_dir_room_for_key(key);
		g_assert_cmpstr(back, ==, rooms[i]);
	}

	{
		g_autofree gchar *colon = clawt_session_dir_key_for_room("a:b");
		g_autofree gchar *percent = clawt_session_dir_key_for_room("a%3Ab");

		g_assert_cmpstr(colon, ==, "a%3Ab");
		g_assert_cmpstr(percent, ==, "a%253Ab");
	}

	/* Not names the scheme makes: refused, so never taken for a room's. */
	g_assert_null(clawt_session_dir_room_for_key(".."));
	g_assert_null(clawt_session_dir_room_for_key(".x"));
	g_assert_null(clawt_session_dir_room_for_key("a/b"));
	g_assert_null(clawt_session_dir_room_for_key("a%3ab"));
	g_assert_null(clawt_session_dir_room_for_key("%41"));
	g_assert_null(clawt_session_dir_room_for_key("a%00"));
	g_assert_null(clawt_session_dir_room_for_key("a%4"));
	g_assert_null(clawt_session_dir_room_for_key("a:b"));
	g_assert_null(clawt_session_dir_room_for_key(""));

	/* Too long to name, rather than cut into a name another room has. */
	g_assert_null(clawt_session_dir_key_for_room(long_room));
	g_assert_null(clawt_session_dir_key_for_room(long_colons));
	g_assert_null(clawt_session_dir_key_for_room(""));
	g_assert_null(clawt_session_dir_key_for_room(NULL));
}

static void
test_root_is_inside_the_workspace(void)
{
	g_autoptr(ClawtConfig) plain = config_from(NULL);
	g_autoptr(ClawtConfig) moved = config_from(
		"    sessions:\n      scratch_dir: scratch/rooms\n");
	g_autoptr(ClawtConfig) absolute = config_from(
		"    sessions:\n      scratch_dir: /tmp/elsewhere\n");
	g_autoptr(ClawtConfig) escape = config_from(
		"    sessions:\n      scratch_dir: a/../../x\n");
	g_autoptr(ClawtConfig) off = config_from(
		"    sessions:\n      scratch_dir: none\n");
	g_autoptr(ClawtConfig) boxed = config_from(
		"    computer:\n      type: container\n");
	g_autoptr(ClawtConfig) vm = config_from(
		"    computer:\n      type: vm\n      workspace: false\n");
	g_autofree gchar *root = NULL;
	g_autofree gchar *path = NULL;
	g_autofree gchar *guest = NULL;

	root = clawt_session_dir_root_for(clawt_config_get_agent(plain, "chief"));
	g_assert_cmpstr(root, ==, "/srv/ws/chief/session-scratch");
	path = clawt_session_dir_path_for(clawt_config_get_agent(plain, "chief"),
		"task:task-01a");
	g_assert_cmpstr(path, ==, "/srv/ws/chief/session-scratch/task%3Atask-01a");
	g_clear_pointer(&root, g_free);

	root = clawt_session_dir_root_for(clawt_config_get_agent(moved, "chief"));
	g_assert_cmpstr(root, ==, "/srv/ws/chief/scratch/rooms");
	g_clear_pointer(&root, g_free);

	g_assert_null(clawt_session_dir_root_for(
		clawt_config_get_agent(absolute, "chief")));
	g_assert_null(clawt_session_dir_root_for(
		clawt_config_get_agent(escape, "chief")));
	g_assert_null(clawt_session_dir_root_for(
		clawt_config_get_agent(off, "chief")));

	/* Where a computer sees it: only one the workspace is shared into. */
	g_assert_null(clawt_session_dir_guest_root_for(
		clawt_config_get_agent(plain, "chief")));
	guest = clawt_session_dir_guest_root_for(
		clawt_config_get_agent(boxed, "chief"));
	g_assert_cmpstr(guest, ==, "/mnt/clawtilla/workspace/session-scratch");
	g_assert_null(clawt_session_dir_guest_root_for(
		clawt_config_get_agent(vm, "chief")));
}

/* ── The dirty check ─────────────────────────────────────────────── */

typedef struct {
	gchar *dir;        /* everything lives under here */
	gchar *workspace;
	gchar *root;
	gchar *remote;     /* a bare repository standing in for a remote */
} Disk;

static void
disk_setup(Disk *disk)
{
	disk->dir = g_dir_make_tmp("clawt-sdir-XXXXXX", NULL);
	g_assert_nonnull(disk->dir);
	disk->workspace = g_build_filename(disk->dir, "ws", NULL);
	disk->root = g_build_filename(disk->workspace, "session-scratch", NULL);
	disk->remote = g_build_filename(disk->dir, "remote.git", NULL);
	g_assert_cmpint(g_mkdir_with_parents(disk->root, 0700), ==, 0);
}

static void
disk_teardown(Disk *disk)
{
	clawt_test_remove_tree(disk->dir);
	g_free(disk->dir);
	g_free(disk->workspace);
	g_free(disk->root);
	g_free(disk->remote);
}

/* A bare remote with one commit on main. */
static void
disk_make_remote(Disk *disk)
{
	g_autofree gchar *seed = g_build_filename(disk->dir, "seed", NULL);
	g_autofree gchar *line = NULL;

	g_assert_cmpint(g_mkdir(seed, 0700), ==, 0);
	sh(seed, GIT " init -q && echo one > f && " GIT " add f && "
	         GIT " commit -qm one");
	line = g_strdup_printf(GIT " clone -q --bare %s %s", seed, disk->remote);
	sh(disk->dir, line);
}

/* @name under the root, made; returns its path. */
static gchar *
disk_room(Disk *disk, const gchar *name)
{
	gchar *path = g_build_filename(disk->root, name, NULL);

	g_assert_cmpint(g_mkdir(path, 0700), ==, 0);
	return path;
}

static void
test_plain_files_are_not_work(void)
{
	Disk disk = { 0 };
	g_autofree gchar *room = NULL;
	g_autofree gchar *why = NULL;

	disk_setup(&disk);
	room = disk_room(&disk, "dm%3Auser%3Achief");
	sh(room, "mkdir -p build/obj && echo x > build/obj/a.o && echo y > notes");

	g_assert_false(clawt_session_dir_holds_work(room, 10000, &why));
	g_assert_null(why);

	disk_teardown(&disk);
}

static void
test_uncommitted_and_unpushed_are_work(void)
{
	Disk disk = { 0 };
	g_autofree gchar *room = NULL;
	g_autofree gchar *line = NULL;
	g_autofree gchar *why = NULL;

	if (!git_present())
		return;

	disk_setup(&disk);
	disk_make_remote(&disk);
	room = disk_room(&disk, "task%3Atask-01a");

	/* A clone level with its remote: nothing to lose. */
	line = g_strdup_printf(GIT " clone -q %s deep/clone", disk.remote);
	sh(room, line);
	g_assert_false(clawt_session_dir_holds_work(room, 10000, &why));
	g_assert_null(why);

	/* An untracked file is uncommitted work. */
	sh(room, "echo two > deep/clone/new");
	g_assert_true(clawt_session_dir_holds_work(room, 10000, &why));
	g_assert_nonnull(strstr(why, "uncommitted"));
	g_clear_pointer(&why, g_free);

	/* Committed but not pushed: a commit no remote has. */
	sh(room, "cd deep/clone && " GIT " add new && " GIT " commit -qm two");
	g_assert_true(clawt_session_dir_holds_work(room, 10000, &why));
	g_assert_nonnull(strstr(why, "no remote has"));
	g_clear_pointer(&why, g_free);

	/* Pushed: clean again. */
	sh(room, "cd deep/clone && " GIT " push -q origin HEAD:main");
	g_assert_false(clawt_session_dir_holds_work(room, 10000, &why));

	/* A local branch with its own commit goes with the clone too. */
	sh(room, "cd deep/clone && " GIT " checkout -qb side && echo s > s && "
	         GIT " add s && " GIT " commit -qm side && "
	         GIT " checkout -q main");
	g_assert_true(clawt_session_dir_holds_work(room, 10000, &why));
	g_assert_nonnull(strstr(why, "no remote has"));
	g_clear_pointer(&why, g_free);

	disk_teardown(&disk);
}

static void
test_no_remote_keeps_any_commit(void)
{
	Disk disk = { 0 };
	g_autofree gchar *room = NULL;
	g_autofree gchar *why = NULL;

	if (!git_present())
		return;

	disk_setup(&disk);
	room = disk_room(&disk, "trigger%3Aforge");

	/* An empty repository has nothing to lose... */
	sh(room, GIT " init -q fresh");
	g_assert_false(clawt_session_dir_holds_work(room, 10000, &why));

	/* ...one with a commit and nowhere it was pushed to does. */
	sh(room, "cd fresh && echo a > a && " GIT " add a && " GIT " commit -qm a");
	g_assert_true(clawt_session_dir_holds_work(room, 10000, &why));
	g_assert_nonnull(strstr(why, "no remote has"));

	disk_teardown(&disk);
}

static void
test_a_worktree_is_judged_by_its_head(void)
{
	Disk disk = { 0 };
	g_autofree gchar *room = NULL;
	g_autofree gchar *main_repo = NULL;
	g_autofree gchar *line = NULL;
	g_autofree gchar *why = NULL;

	if (!git_present())
		return;

	disk_setup(&disk);
	disk_make_remote(&disk);
	room = disk_room(&disk, "task%3Atask-01w");

	/*
	 * The operator's repository, outside the room, with an unpushed
	 * branch of somebody else's: not this worktree's to keep.
	 */
	main_repo = g_build_filename(disk.dir, "main", NULL);
	line = g_strdup_printf(GIT " clone -q %s %s", disk.remote, main_repo);
	sh(disk.dir, line);
	sh(main_repo, GIT " checkout -qb other && echo o > o && " GIT " add o && "
	              GIT " commit -qm other && " GIT " checkout -q main");
	g_clear_pointer(&line, g_free);
	line = g_strdup_printf(GIT " -C %s worktree add -q --detach %s/tree main",
	                       main_repo, room);
	sh(disk.dir, line);

	g_assert_false(clawt_session_dir_holds_work(room, 10000, &why));
	g_assert_null(why);

	sh(room, "cd tree && echo w > w && " GIT " add w && " GIT " commit -qm w");
	g_assert_true(clawt_session_dir_holds_work(room, 10000, &why));
	g_assert_nonnull(strstr(why, "no remote has"));

	disk_teardown(&disk);
}

/*
 * Whose objects a clone borrows is the agent's to write.  A directory that
 * is not a repository's object store is not opened for it, and the reason
 * names it and does not call anything corrupt.
 */
static void
test_borrowing_from_anywhere_else_is_said(void)
{
	Disk disk = { 0 };
	g_autofree gchar *room = NULL;
	g_autofree gchar *line = NULL;
	g_autofree gchar *why = NULL;

	if (!git_present())
		return;

	disk_setup(&disk);
	disk_make_remote(&disk);
	room = disk_room(&disk, "task%3Atask-01t");
	line = g_strdup_printf(GIT " clone -q %s %s/clone && mkdir %s/objects && "
	                       "echo %s/objects > "
	                       "%s/clone/.git/objects/info/alternates",
	                       disk.remote, room, disk.dir, disk.dir, room);
	sh(disk.dir, line);

	g_assert_true(clawt_session_dir_holds_work(room, 10000, &why));
	g_assert_nonnull(strstr(why, "it borrows its objects from"));
	g_assert_null(strstr(why, "corrupt"));

	disk_teardown(&disk);
}

/* A clone whose submodule borrows from the operator's copy of it. */
static void
test_a_borrowed_submodule_is_judged(void)
{
	Disk disk = { 0 };
	g_autofree gchar *room = NULL;
	g_autofree gchar *line = NULL;
	g_autofree gchar *why = NULL;

	if (!git_present())
		return;

	disk_setup(&disk);
	disk_make_remote(&disk);
	room = disk_room(&disk, "task%3Atask-01u");
	line = g_strdup_printf(
		GIT " init -q outer && cd outer && "
		GIT " -c protocol.file.allow=always submodule add -q file://%s sub && "
		GIT " commit -qm sub && cd .. && "
		GIT " clone -q outer %s/clone && cd %s/clone && "
		GIT " -c protocol.file.allow=always submodule update -q --init "
		"--reference %s && test -s .git/modules/sub/objects/info/alternates",
		disk.remote, room, room, disk.remote);
	sh(disk.dir, line);

	if (clawt_session_dir_holds_work(room, 10000, &why))
		g_error("a clean clone is kept: %s", why);

	sh(room, "cd clone/sub && echo w > w");
	g_assert_true(clawt_session_dir_holds_work(room, 10000, &why));
	g_assert_null(strstr(why, "corrupt"));

	disk_teardown(&disk);
}

static void
test_a_shared_clone_is_judged_by_its_own_commits(void)
{
	Disk disk = { 0 };
	g_autofree gchar *room = NULL;
	g_autofree gchar *main_repo = NULL;
	g_autofree gchar *line = NULL;
	g_autofree gchar *why = NULL;

	if (!git_present())
		return;

	disk_setup(&disk);
	disk_make_remote(&disk);
	room = disk_room(&disk, "task%3Atask-01s");

	main_repo = g_build_filename(disk.dir, "main", NULL);
	line = g_strdup_printf(GIT " clone -q %s %s", disk.remote, main_repo);
	sh(disk.dir, line);
	g_clear_pointer(&line, g_free);
	line = g_strdup_printf(GIT " clone -q --shared %s %s/clone",
	                       main_repo, room);
	sh(disk.dir, line);

	/* git itself finds nothing to lose. */
	sh(room, "cd clone && test -z \"$(" GIT " status --porcelain)\" && "
	         "test $(" GIT " rev-list --count HEAD --branches "
	         "--not --remotes) = 0");

	if (clawt_session_dir_holds_work(room, 10000, &why))
		g_error("a clean shared clone is kept: %s", why);
	g_assert_null(why);

	sh(room, "cd clone && echo w > w && " GIT " add w && " GIT " commit -qm w");
	g_assert_true(clawt_session_dir_holds_work(room, 10000, &why));
	g_assert_nonnull(strstr(why, "no remote has"));

	disk_teardown(&disk);
}

/* ── On the disk: make, trash, list ──────────────────────────────── */

static void
test_make_and_trash_stay_inside(void)
{
	Disk disk = { 0 };
	g_autofree gchar *outside = NULL;
	g_autofree gchar *link_root = NULL;
	g_autofree gchar *path = NULL;
	g_autoptr(GError) error = NULL;
	g_autoptr(GPtrArray) keys = NULL;

	disk_setup(&disk);

	g_assert_true(clawt_session_dir_make(disk.workspace, disk.root,
		"task%3Atask-01a", &error));
	g_assert_no_error(error);
	path = g_build_filename(disk.root, "task%3Atask-01a", NULL);
	g_assert_true(g_file_test(path, G_FILE_TEST_IS_DIR));

	/* Made twice is still made. */
	g_assert_true(clawt_session_dir_make(disk.workspace, disk.root,
		"task%3Atask-01a", &error));
	g_assert_no_error(error);

	/* Not a name the scheme makes. */
	g_assert_false(clawt_session_dir_make(disk.workspace, disk.root, "..",
		&error));
	g_assert_error(error, CLAWT_ERROR, CLAWT_ERROR_INVALID_ARGUMENT);
	g_clear_error(&error);

	/* Listed, and a stray directory with another name is not. */
	sh(disk.root, "mkdir stray.d .hidden 'bad%zz'");
	keys = clawt_session_dir_list_keys(disk.root);
	g_assert_cmpuint(keys->len, ==, 2);

	/* Trashed: gone from the root, and not unlinked -- in the trash. */
	g_assert_true(clawt_session_dir_trash(disk.workspace, path, &error));
	g_assert_no_error(error);
	g_assert_false(g_file_test(path, G_FILE_TEST_EXISTS));
	{
		g_autofree gchar *trashed = g_build_filename(g_get_user_data_dir(),
			"Trash", "files", "task%3Atask-01a", NULL);

		g_assert_true(g_file_test(trashed, G_FILE_TEST_IS_DIR));
	}

	/* A root the agent replaced with a link out of the workspace. */
	outside = g_build_filename(disk.dir, "outside", NULL);
	g_assert_cmpint(g_mkdir(outside, 0700), ==, 0);
	sh(outside, "mkdir victim");
	clawt_test_remove_tree(disk.root);
	g_assert_cmpint(symlink(outside, disk.root), ==, 0);
	link_root = g_build_filename(disk.root, "victim", NULL);

	g_assert_false(clawt_session_dir_trash(disk.workspace, link_root,
		&error));
	g_assert_error(error, CLAWT_ERROR, CLAWT_ERROR_PERMISSION_DENIED);
	g_clear_error(&error);
	g_assert_false(clawt_session_dir_make(disk.workspace, disk.root,
		"victim2", &error));
	g_clear_error(&error);
	{
		g_autofree gchar *victim = g_build_filename(outside, "victim", NULL);

		g_assert_true(g_file_test(victim, G_FILE_TEST_IS_DIR));
	}

	g_unlink(disk.root);
	disk_teardown(&disk);
}

/* ── A real daemon ───────────────────────────────────────────────── */

typedef struct {
	gchar        *dir;
	gchar        *config_path;
	ClawtDaemon  *daemon;
	GMainContext *context;
} Fixture;

static const gchar *fixture_extra_agents = "";

static void
fixture_write_config(Fixture *fixture)
{
	g_autofree gchar *fake = g_build_filename(CLAWT_TEST_FIXTURES,
		"fake-libreclaw", NULL);
	g_autofree gchar *yaml = NULL;
	g_autoptr(GError) error = NULL;

	yaml = g_strdup_printf(
		"daemon:\n"
		"  tailscale: false\n"
		"  state_dir: \"%s/state\"\n"
		"  socket: \"%s/daemon.sock\"\n"
		"  automation_dir: \"%s/pods\"\n"
		"skills:\n  dir: \"%s/skills\"\n"
		"defaults:\n  workspace_root: \"%s/agents\"\n"
		"  libreclaw_binary: \"%s\"\n"
		"agents:\n"
		"  - id: chief\n"
		"    name: Chief\n"
		"    enabled: true\n"
		"    env:\n"
		"      FAKE_LIBRECLAW_SLEEP: \"600\"\n"
		"    computer:\n"
		"      type: none\n"
		"%s",
		fixture->dir, fixture->dir, fixture->dir, fixture->dir,
		fixture->dir, fake, fixture_extra_agents);

	g_file_set_contents(fixture->config_path, yaml, -1, &error);
	g_assert_no_error(error);
}

static void
fixture_start(Fixture *fixture)
{
	g_autoptr(GError) error = NULL;

	fixture->daemon = clawt_daemon_new(fixture->config_path,
		fixture->context);
	g_assert_true(clawt_daemon_start(fixture->daemon, &error));
	g_assert_no_error(error);
}

static void
fixture_setup(Fixture *fixture)
{
	fixture->dir = g_dir_make_tmp("clawt-sdird-XXXXXX", NULL);
	fixture->config_path = g_build_filename(fixture->dir, "config.yaml",
		NULL);
	fixture_write_config(fixture);

	fixture->context = g_main_context_new();
	g_main_context_push_thread_default(fixture->context);
	fixture_start(fixture);
}

static void
fixture_stop(Fixture *fixture)
{
	if (fixture->daemon != NULL) {
		clawt_daemon_stop(fixture->daemon);
		clawt_test_daemon_stopped();
		g_clear_object(&fixture->daemon);
	}

	while (g_main_context_iteration(fixture->context, FALSE))
		;
}

static void
fixture_teardown(Fixture *fixture)
{
	fixture_stop(fixture);

	if (fixture->context != NULL)
		g_main_context_pop_thread_default(fixture->context);
	g_clear_pointer(&fixture->context, g_main_context_unref);

	if (fixture->dir != NULL)
		clawt_test_remove_tree(fixture->dir);

	g_clear_pointer(&fixture->dir, g_free);
	g_clear_pointer(&fixture->config_path, g_free);
}

static gboolean
fake_present(void)
{
	g_autofree gchar *fake = g_build_filename(CLAWT_TEST_FIXTURES,
		"fake-libreclaw", NULL);

	if (g_file_test(fake, G_FILE_TEST_IS_EXECUTABLE))
		return TRUE;

	g_test_skip("the fake libreclaw fixture is not executable");
	return FALSE;
}

static void
pump(Fixture *fixture, guint rounds)
{
	guint i;

	for (i = 0; i < rounds; i++) {
		g_main_context_iteration(fixture->context, FALSE);
		g_usleep(1000);
	}
}

/* Pumps until no session-directory job is on a worker. */
static void
pump_until_idle(Fixture *fixture, guint rounds)
{
	guint spun;

	for (spun = 0; spun < rounds; spun++) {
		if (clawt_daemon_session_dirs_busy(fixture->daemon) == 0)
			break;
		pump(fixture, 1);
	}

	g_assert_cmpuint(clawt_daemon_session_dirs_busy(fixture->daemon), ==, 0);
}

static gchar *
chief_root(Fixture *fixture)
{
	return clawt_session_dir_root_for(clawt_config_get_agent(
		clawt_daemon_get_config(fixture->daemon), "chief"));
}

typedef struct {
	GSocketConnection *connection;
	GString           *pending;
} Agent;

/*
 * Starts chief and dials the daemon as its libreclaw would.
 * @features is the inside of the hello's features array, already quoted.
 */
static void
agent_connect_features(Fixture *fixture, Agent *out, const gchar *features)
{
	g_autofree gchar *socket_path = NULL;
	g_autofree gchar *state_dir = NULL;
	g_autofree gchar *token_path = NULL;
	g_autofree gchar *token = NULL;
	g_autofree gchar *hello = NULL;
	g_autoptr(GSocketClient) client = g_socket_client_new();
	g_autoptr(GSocketAddress) address = NULL;
	g_autoptr(GError) error = NULL;
	ClawtAgent *agent;
	guint spun;

	g_assert_true(clawt_daemon_start_agent(fixture->daemon, "chief",
		&error));
	g_assert_no_error(error);

	state_dir = clawt_config_agent_state_dir(
		clawt_daemon_get_config(fixture->daemon), "chief");
	token_path = g_build_filename(state_dir, "token", NULL);
	g_assert_true(g_file_get_contents(token_path, &token, NULL, NULL));
	g_strstrip(token);

	socket_path = g_build_filename(fixture->dir, "state", "agents.sock",
		NULL);
	address = g_unix_socket_address_new(socket_path);
	out->connection = g_socket_client_connect(client,
		G_SOCKET_CONNECTABLE(address), NULL, &error);
	g_assert_no_error(error);
	out->pending = g_string_new(NULL);

	hello = g_strdup_printf(
		"{\"v\":1,\"kind\":\"control.hello\",\"payload\":"
		"{\"agent_id\":\"chief\",\"token\":\"%s\",\"features\":"
		"[%s]}}\n", token, features);
	g_assert_true(g_output_stream_write_all(
		g_io_stream_get_output_stream(G_IO_STREAM(out->connection)),
		hello, strlen(hello), NULL, NULL, &error));
	g_assert_no_error(error);

	agent = clawt_agent_manager_get(clawt_daemon_get_agents(fixture->daemon),
		"chief");

	for (spun = 0; spun < 2000; spun++) {
		if (clawt_agent_get_state(agent) == CLAWT_AGENT_STATE_RUNNING)
			break;
		pump(fixture, 1);
	}

	g_assert_cmpint(clawt_agent_get_state(agent), ==,
		CLAWT_AGENT_STATE_RUNNING);
}

/* The features every other test in this file announces. */
static void
agent_connect(Fixture *fixture, Agent *out)
{
	agent_connect_features(fixture, out,
		"\"session_key\",\"session_drop\"");
}

static void
agent_close(Agent *agent)
{
	if (agent->connection != NULL)
		g_io_stream_close(G_IO_STREAM(agent->connection), NULL, NULL);
	g_clear_object(&agent->connection);
	if (agent->pending != NULL)
		g_string_free(agent->pending, TRUE);
	agent->pending = NULL;
}

/* The next chat.message_in for @room, pumping the daemon meanwhile. */
static JsonObject *
agent_expect_in(Fixture *fixture, Agent *agent, const gchar *room,
                guint rounds)
{
	GInputStream *input = g_io_stream_get_input_stream(
		G_IO_STREAM(agent->connection));
	guint spun;

	for (spun = 0; spun < rounds; spun++) {
		gchar buffer[4096];
		gssize got;
		gchar *newline;

		got = g_pollable_input_stream_read_nonblocking(
			G_POLLABLE_INPUT_STREAM(input), buffer, sizeof(buffer),
			NULL, NULL);

		if (got > 0)
			g_string_append_len(agent->pending, buffer, got);

		while ((newline = strchr(agent->pending->str, '\n')) != NULL) {
			g_autofree gchar *line = g_strndup(agent->pending->str,
				(gsize)(newline - agent->pending->str));
			g_autoptr(JsonParser) parser = json_parser_new();
			JsonObject *frame;
			JsonObject *payload;

			g_string_erase(agent->pending, 0,
				(gssize)(newline - agent->pending->str) + 1);

			if (!json_parser_load_from_data(parser, line, -1, NULL))
				continue;

			frame = json_node_get_object(json_parser_get_root(parser));
			if (g_strcmp0(json_object_get_string_member_with_default(
				    frame, "kind", NULL), "chat.message_in") != 0)
				continue;

			payload = json_object_get_object_member(frame, "payload");
			if (g_strcmp0(json_object_get_string_member_with_default(
				    payload, "room_id", NULL), room) == 0)
				return json_object_ref(payload);
		}

		pump(fixture, 1);
	}

	return NULL;
}

static JsonNode *
request(Fixture *fixture, const gchar *kind, const gchar *payload_json)
{
	g_autoptr(JsonNode) frame = clawt_ipc_request_new(kind, "t1");
	g_autoptr(JsonParser) parser = json_parser_new();

	g_assert_true(json_parser_load_from_data(parser, payload_json, -1,
		NULL));
	clawt_ipc_frame_set_payload(frame,
		json_node_copy(json_parser_get_root(parser)));

	return clawt_daemon_handle_request(fixture->daemon, frame);
}

static gchar *
new_session(Fixture *fixture)
{
	g_autoptr(JsonNode) reply = request(fixture, "session.new",
		"{\"agent\":\"chief\",\"name\":\"Work\"}");
	JsonObject *payload = clawt_ipc_frame_get_payload(reply);

	g_assert_nonnull(payload);
	return g_strdup(json_object_get_string_member(payload, "room"));
}

static void
say_to_chief(Fixture *fixture, const gchar *room, const gchar *body)
{
	g_autoptr(ClawtMessage) message = clawt_message_new(room, "user", body);
	g_autoptr(GError) error = NULL;

	g_assert_cmpint(clawt_mailbox_router_send(
		clawt_daemon_get_router(fixture->daemon), message, &error), >, 0);
	g_assert_no_error(error);
}

static void
test_two_rooms_get_two_dirs(void)
{
	Fixture fixture = { 0 };
	Agent agent = { 0 };
	g_autofree gchar *room_a = NULL;
	g_autofree gchar *room_b = NULL;
	g_autofree gchar *root = NULL;
	g_autofree gchar *made = NULL;
	g_autoptr(JsonObject) in_a = NULL;
	g_autoptr(JsonObject) in_b = NULL;
	const gchar *dir_a;
	const gchar *dir_b;

	if (!fake_present())
		return;

	fixture_setup(&fixture);
	agent_connect(&fixture, &agent);
	root = chief_root(&fixture);
	room_a = new_session(&fixture);
	room_b = new_session(&fixture);

	say_to_chief(&fixture, room_a, "build the thing");
	in_a = agent_expect_in(&fixture, &agent, room_a, 5000);
	g_assert_nonnull(in_a);
	say_to_chief(&fixture, room_b, "build the other thing");
	in_b = agent_expect_in(&fixture, &agent, room_b, 5000);
	g_assert_nonnull(in_b);

	dir_a = json_object_get_string_member_with_default(in_a, "session_dir",
		NULL);
	dir_b = json_object_get_string_member_with_default(in_b, "session_dir",
		NULL);

	/* Two values, both directly under the configured root, both there. */
	g_assert_nonnull(dir_a);
	g_assert_nonnull(dir_b);
	g_assert_cmpstr(dir_a, !=, dir_b);
	{
		g_autofree gchar *parent_a = g_path_get_dirname(dir_a);
		g_autofree gchar *parent_b = g_path_get_dirname(dir_b);

		g_assert_cmpstr(parent_a, ==, root);
		g_assert_cmpstr(parent_b, ==, root);
	}
	g_assert_true(g_file_test(dir_a, G_FILE_TEST_IS_DIR));
	g_assert_true(g_file_test(dir_b, G_FILE_TEST_IS_DIR));

	/* A file made in A's directory is not under B's. */
	made = g_build_filename(dir_a, "worktree-marker", NULL);
	g_assert_true(g_file_set_contents(made, "a", -1, NULL));
	g_assert_false(g_str_has_prefix(made, dir_b));
	{
		g_autofree gchar *in_b_dir = g_build_filename(dir_b,
			"worktree-marker", NULL);

		g_assert_false(g_file_test(in_b_dir, G_FILE_TEST_EXISTS));
	}

	agent_close(&agent);
	fixture_teardown(&fixture);
}

/*
 * The TOOLS.org line: the root relative to the workspace for every
 * agent (no agent's own absolute path, so agents with the same setting
 * read the same text), and the in-box path too for a container computer
 * given the workspace.
 */
static void
test_guidance_names_the_right_path(void)
{
	Fixture fixture = { 0 };
	g_autofree gchar *host = NULL;
	g_autofree gchar *boxed = NULL;
	g_autofree gchar *contained = NULL;
	g_autofree gchar *host_root = NULL;
	g_autofree gchar *boxed_root = NULL;
	g_autofree gchar *contained_root = NULL;
	ClawtConfig *config;

	fixture_extra_agents =
		"  - id: boxed\n"
		"    runtime:\n"
		"      confine: bwrap\n"
		"    computer:\n"
		"      type: none\n"
		"  - id: contained\n"
		"    computer:\n"
		"      type: container\n"
		"      workspace: true\n";
	fixture_setup(&fixture);
	fixture_extra_agents = "";
	config = clawt_daemon_get_config(fixture.daemon);

	host = clawt_mcp_tools_describe_for_agent(fixture.daemon->mcp_tools,
		"chief");
	boxed = clawt_mcp_tools_describe_for_agent(fixture.daemon->mcp_tools,
		"boxed");
	contained = clawt_mcp_tools_describe_for_agent(fixture.daemon->mcp_tools,
		"contained");
	host_root = clawt_session_dir_root_for(clawt_config_get_agent(config,
		"chief"));
	boxed_root = clawt_session_dir_root_for(clawt_config_get_agent(config,
		"boxed"));
	contained_root = clawt_session_dir_root_for(clawt_config_get_agent(
		config, "contained"));

	/* Every one names the variable. */
	g_assert_nonnull(strstr(host, "$CLAWT_SESSION_DIR"));
	g_assert_nonnull(strstr(boxed, "$CLAWT_SESSION_DIR"));
	g_assert_nonnull(strstr(contained, "$CLAWT_SESSION_DIR"));

	/* On the host and in a bwrap box: no in-box path to translate to. */
	g_assert_null(strstr(host, "/mnt/clawtilla/workspace"));
	g_assert_null(strstr(boxed, "/mnt/clawtilla/workspace"));

	/* A container: the in-box root, and the host one beside it. */
	g_assert_nonnull(strstr(contained,
		"~/mnt/clawtilla/workspace/session-scratch~"));

	/*
	 * The host root is named relative to the workspace, so the text is
	 * the same for every agent with the same setting: no agent's own
	 * absolute path is in it.
	 */
	g_assert_nonnull(strstr(host, "~session-scratch/~ in your workspace"));
	g_assert_nonnull(strstr(boxed, "~session-scratch/~ in your workspace"));
	g_assert_nonnull(strstr(contained,
		"~session-scratch/~ in your workspace"));
	g_assert_null(strstr(host, host_root));
	g_assert_null(strstr(boxed, boxed_root));
	g_assert_null(strstr(contained, contained_root));

	fixture_teardown(&fixture);
}

/* ── Ending a session ────────────────────────────────────────────── */

/* Counts g_message()s that say a session directory was kept. */
typedef struct {
	guint kept;
} LogCount;

static void
count_kept(const gchar *domain, GLogLevelFlags level, const gchar *message,
           gpointer user_data)
{
	LogCount *count = user_data;

	if (strstr(message, "session dir: kept") != NULL)
		count->kept++;

	g_log_default_handler(domain, level, message, NULL);
}

/* A room's directory under chief's root, made by hand; returns it. */
static gchar *
room_dir(Fixture *fixture, const gchar *room)
{
	g_autofree gchar *root = chief_root(fixture);
	g_autofree gchar *key = clawt_session_dir_key_for_room(room);
	gchar *path = g_build_filename(root, key, NULL);

	g_assert_cmpint(g_mkdir_with_parents(path, 0700), ==, 0);
	return path;
}

static void
test_ending_cleans_up_or_keeps(void)
{
	Fixture fixture = { 0 };
	LogCount count = { 0 };
	g_autofree gchar *clean = NULL;
	g_autofree gchar *dirty = NULL;
	g_autofree gchar *unpushed = NULL;
	guint handler;

	if (!git_present())
		return;

	fixture_setup(&fixture);
	handler = g_log_set_handler("Clawtilla", G_LOG_LEVEL_MESSAGE, count_kept,
		&count);

	clean = room_dir(&fixture, "task:task-clean");
	sh(clean, "mkdir -p build && echo o > build/a.o");
	dirty = room_dir(&fixture, "task:task-dirty");
	sh(dirty, GIT " init -q tree && echo x > tree/edited");
	unpushed = room_dir(&fixture, "task:task-unpushed");
	sh(unpushed, GIT " init -q tree && cd tree && echo a > a && "
	             GIT " add a && " GIT " commit -qm a");

	clawt_daemon_session_dir_release(fixture.daemon, "chief",
		"task:task-clean");
	clawt_daemon_session_dir_release(fixture.daemon, "chief",
		"task:task-dirty");
	clawt_daemon_session_dir_release(fixture.daemon, "chief",
		"task:task-unpushed");
	pump_until_idle(&fixture, 20000);

	/* Clean: in the trash.  Dirty and unpushed: kept, and said. */
	g_assert_false(g_file_test(clean, G_FILE_TEST_EXISTS));
	g_assert_true(g_file_test(dirty, G_FILE_TEST_IS_DIR));
	g_assert_true(g_file_test(unpushed, G_FILE_TEST_IS_DIR));
	g_assert_cmpuint(count.kept, ==, 2);

	g_log_remove_handler("Clawtilla", handler);
	fixture_teardown(&fixture);
}

/* A task that finishes ends its room: its directory is cleaned up. */
static void
test_a_finished_task_releases_its_room(void)
{
	Fixture fixture = { 0 };
	g_autoptr(GError) error = NULL;
	g_autofree gchar *room = NULL;
	g_autofree gchar *path = NULL;
	ClawtTaskManager *tasks;
	ClawtTask *task;

	fixture_setup(&fixture);
	tasks = clawt_daemon_get_tasks(fixture.daemon);
	task = clawt_task_manager_create(tasks, "user", "chief", "work", NULL,
		&error);
	g_assert_no_error(error);
	g_assert_nonnull(task);
	room = clawt_room_manager_task_room_id(clawt_task_get_id(task));
	path = room_dir(&fixture, room);

	/* Open: nothing happens to it. */
	pump(&fixture, 50);
	g_assert_true(g_file_test(path, G_FILE_TEST_IS_DIR));

	g_assert_cmpuint(clawt_task_manager_cancel(tasks,
		clawt_task_get_id(task), "done with it", "user"), >=, 1);
	pump_until_idle(&fixture, 20000);
	g_assert_false(g_file_test(path, G_FILE_TEST_EXISTS));

	fixture_teardown(&fixture);
}

/* A new task of chief's whose room's directory holds a plain file. */
static ClawtTask *
task_with_a_file(Fixture *fixture, gchar **out_file)
{
	g_autoptr(GError) error = NULL;
	g_autofree gchar *room = NULL;
	g_autofree gchar *path = NULL;
	ClawtTask *task;

	task = clawt_task_manager_create(clawt_daemon_get_tasks(fixture->daemon),
		"user", "chief", "work", NULL, &error);
	g_assert_no_error(error);
	g_assert_nonnull(task);

	room = clawt_room_manager_task_room_id(clawt_task_get_id(task));
	path = room_dir(fixture, room);
	*out_file = g_build_filename(path, "build.log", NULL);
	g_assert_true(g_file_set_contents(*out_file, "half built\n", -1,
		&error));
	g_assert_no_error(error);

	return task;
}

static gboolean
room_dir_exists(const gchar *file)
{
	g_autofree gchar *path = g_path_get_dirname(file);

	return g_file_test(path, G_FILE_TEST_IS_DIR);
}

static void
test_a_completed_task_releases_its_files(void)
{
	Fixture fixture = { 0 };
	g_autofree gchar *file = NULL;
	ClawtTask *task;

	fixture_setup(&fixture);
	task = task_with_a_file(&fixture, &file);

	g_assert_true(clawt_task_manager_complete(
		clawt_daemon_get_tasks(fixture.daemon), clawt_task_get_id(task),
		"built"));
	g_assert_cmpint(clawt_task_get_state(task), ==, CLAWT_TASK_COMPLETED);
	pump_until_idle(&fixture, 20000);
	g_assert_false(room_dir_exists(file));

	fixture_teardown(&fixture);
}

static void
test_a_cancelled_task_releases_its_files(void)
{
	Fixture fixture = { 0 };
	g_autofree gchar *file = NULL;
	ClawtTask *task;

	fixture_setup(&fixture);
	task = task_with_a_file(&fixture, &file);

	g_assert_cmpuint(clawt_task_manager_cancel(
		clawt_daemon_get_tasks(fixture.daemon), clawt_task_get_id(task),
		"not wanted", "user"), ==, 1);
	g_assert_cmpint(clawt_task_get_state(task), ==, CLAWT_TASK_CANCELLED);
	pump_until_idle(&fixture, 20000);
	g_assert_false(room_dir_exists(file));

	fixture_teardown(&fixture);
}

/*
 * Every release started so far has ended when this returns: a job counts
 * as busy from the task change that asked for it.  The completed task's
 * directory is gone, so a directory still there was kept, not missed.
 */
static void
complete_another_task_and_wait_for_the_cleanup(Fixture *fixture)
{
	g_autofree gchar *file = NULL;
	ClawtTask *task = task_with_a_file(fixture, &file);

	g_assert_true(clawt_task_manager_complete(
		clawt_daemon_get_tasks(fixture->daemon), clawt_task_get_id(task),
		"built"));
	pump_until_idle(fixture, 20000);
	g_assert_false(room_dir_exists(file));
}

/* A stalled task can be retried, so its room is not over. */
static void
test_a_stalled_task_keeps_its_files(void)
{
	Fixture fixture = { 0 };
	g_autoptr(GError) error = NULL;
	g_autofree gchar *file = NULL;
	ClawtTaskManager *tasks;
	ClawtTask *task;

	fixture_setup(&fixture);
	tasks = clawt_daemon_get_tasks(fixture.daemon);
	task = task_with_a_file(&fixture, &file);

	g_assert_true(clawt_task_manager_stall(tasks, clawt_task_get_id(task),
		"out of turns"));
	g_assert_cmpint(clawt_task_get_state(task), ==, CLAWT_TASK_STALLED);
	g_assert_true(clawt_task_manager_can_retry(tasks,
		clawt_task_get_id(task), &error));
	g_assert_no_error(error);

	complete_another_task_and_wait_for_the_cleanup(&fixture);
	g_assert_true(room_dir_exists(file));
	g_assert_true(g_file_test(file, G_FILE_TEST_IS_REGULAR));

	fixture_teardown(&fixture);
}

/* The same task after a restart, where the start-up sweep asks. */
static void
test_a_restart_keeps_a_stalled_tasks_files(void)
{
	Fixture fixture = { 0 };
	g_autoptr(GError) error = NULL;
	g_autofree gchar *task_id = NULL;
	g_autofree gchar *room = NULL;
	g_autofree gchar *path = NULL;
	g_autofree gchar *file = NULL;
	g_autofree gchar *orphan = NULL;
	ClawtTask *task;

	fixture_setup(&fixture);
	task = task_with_a_file(&fixture, &file);
	task_id = g_strdup(clawt_task_get_id(task));
	g_assert_true(clawt_task_manager_stall(
		clawt_daemon_get_tasks(fixture.daemon), task_id, "out of turns"));
	pump_until_idle(&fixture, 20000);

	/*
	 * The stall itself may have removed the directory, so it is put
	 * there again: this is about the sweep alone.
	 */
	room = clawt_room_manager_task_room_id(task_id);
	path = room_dir(&fixture, room);
	g_assert_true(g_file_set_contents(file, "half built\n", -1, &error));
	g_assert_no_error(error);
	orphan = room_dir(&fixture, "task:task-long-gone");

	fixture_stop(&fixture);
	fixture_start(&fixture);
	pump_until_idle(&fixture, 30000);

	task = clawt_task_manager_get(clawt_daemon_get_tasks(fixture.daemon),
		task_id);
	g_assert_nonnull(task);
	g_assert_cmpint(clawt_task_get_state(task), ==, CLAWT_TASK_STALLED);

	/* The orphan is gone, so the sweep ran. */
	g_assert_false(g_file_test(orphan, G_FILE_TEST_EXISTS));
	g_assert_true(g_file_test(path, G_FILE_TEST_IS_DIR));
	g_assert_true(g_file_test(file, G_FILE_TEST_IS_REGULAR));

	fixture_teardown(&fixture);
}

/* So can a failed one. */
static void
test_a_failed_task_keeps_its_files(void)
{
	Fixture fixture = { 0 };
	g_autoptr(GError) error = NULL;
	g_autofree gchar *file = NULL;
	ClawtTaskManager *tasks;
	ClawtTask *task;

	fixture_setup(&fixture);
	tasks = clawt_daemon_get_tasks(fixture.daemon);
	task = task_with_a_file(&fixture, &file);

	g_assert_true(clawt_task_manager_fail(tasks, clawt_task_get_id(task),
		"it broke"));
	g_assert_cmpint(clawt_task_get_state(task), ==, CLAWT_TASK_FAILED);
	g_assert_true(clawt_task_manager_can_retry(tasks,
		clawt_task_get_id(task), &error));
	g_assert_no_error(error);

	complete_another_task_and_wait_for_the_cleanup(&fixture);
	g_assert_true(room_dir_exists(file));
	g_assert_true(g_file_test(file, G_FILE_TEST_IS_REGULAR));

	fixture_teardown(&fixture);
}

/* What was kept for a retry is there for it, and goes when that ends. */
static void
test_a_retry_finds_the_files(void)
{
	Fixture fixture = { 0 };
	g_autoptr(GError) error = NULL;
	g_autofree gchar *file = NULL;
	ClawtTaskManager *tasks;
	const gchar *task_id;
	ClawtTask *task;

	fixture_setup(&fixture);
	tasks = clawt_daemon_get_tasks(fixture.daemon);
	task = task_with_a_file(&fixture, &file);
	task_id = clawt_task_get_id(task);

	g_assert_true(clawt_task_manager_stall(tasks, task_id, "out of turns"));
	complete_another_task_and_wait_for_the_cleanup(&fixture);
	g_assert_true(clawt_task_manager_retry(tasks, task_id, "user", &error));
	g_assert_no_error(error);
	pump_until_idle(&fixture, 20000);
	g_assert_true(g_file_test(file, G_FILE_TEST_IS_REGULAR));

	g_assert_true(clawt_task_manager_complete(tasks, task_id, "built"));
	pump_until_idle(&fixture, 20000);
	g_assert_false(room_dir_exists(file));

	fixture_teardown(&fixture);
}

/* A stalled task called off, or closed as done, needs its files no more. */
static void
test_a_decided_stall_releases_its_files(void)
{
	Fixture fixture = { 0 };
	g_autoptr(GError) error = NULL;
	g_autofree gchar *called_off = NULL;
	g_autofree gchar *closed = NULL;
	ClawtTaskManager *tasks;
	ClawtTask *first;
	ClawtTask *second;

	fixture_setup(&fixture);
	tasks = clawt_daemon_get_tasks(fixture.daemon);
	first = task_with_a_file(&fixture, &called_off);
	second = task_with_a_file(&fixture, &closed);
	g_assert_true(clawt_task_manager_stall(tasks, clawt_task_get_id(first),
		"out of turns"));
	g_assert_true(clawt_task_manager_stall(tasks, clawt_task_get_id(second),
		"out of turns"));
	complete_another_task_and_wait_for_the_cleanup(&fixture);
	g_assert_true(room_dir_exists(called_off));
	g_assert_true(room_dir_exists(closed));

	g_assert_cmpuint(clawt_task_manager_cancel(tasks,
		clawt_task_get_id(first), "not wanted", "user"), ==, 1);
	g_assert_true(clawt_task_manager_close_stalled(tasks,
		clawt_task_get_id(second), "user", "it is in the branch",
		&error));
	g_assert_no_error(error);
	pump_until_idle(&fixture, 20000);
	g_assert_false(room_dir_exists(called_off));
	g_assert_false(room_dir_exists(closed));

	fixture_teardown(&fixture);
}

/*
 * A failed task leaves memory after a day and can be retried from the
 * store for as long as it is there.  A sweep asks the store: its
 * directory stays, a completed one's goes, and so does the failed one's
 * once the task has been removed.
 */
static void
test_a_sweep_asks_the_store(void)
{
	Fixture fixture = { 0 };
	g_autofree gchar *kept = NULL;
	g_autofree gchar *done = NULL;
	g_autofree gchar *failed_id = NULL;
	g_autofree gchar *done_id = NULL;
	g_autofree gchar *done_room = NULL;
	g_autofree gchar *done_path = NULL;
	gint64 future = g_get_real_time() / G_USEC_PER_SEC + 1000;
	ClawtTaskManager *tasks;

	fixture_setup(&fixture);
	tasks = clawt_daemon_get_tasks(fixture.daemon);
	failed_id = g_strdup(clawt_task_get_id(task_with_a_file(&fixture,
		&kept)));
	done_id = g_strdup(clawt_task_get_id(task_with_a_file(&fixture,
		&done)));
	g_assert_true(clawt_task_manager_fail(tasks, failed_id, "it broke"));
	g_assert_true(clawt_task_manager_complete(tasks, done_id, "built"));
	pump_until_idle(&fixture, 20000);
	done_room = clawt_room_manager_task_room_id(done_id);
	done_path = room_dir(&fixture, done_room);

	g_assert_cmpuint(clawt_task_manager_forget_finished(tasks, future), >=,
		2);
	g_assert_null(clawt_task_manager_get(tasks, failed_id));
	clawt_daemon_session_dirs_sweep(fixture.daemon);
	pump_until_idle(&fixture, 20000);
	g_assert_false(g_file_test(done_path, G_FILE_TEST_EXISTS));
	g_assert_true(g_file_test(kept, G_FILE_TEST_IS_REGULAR));

	g_assert_cmpuint(clawt_task_store_prune(fixture.daemon->task_store,
		future, NULL), >=, 2);
	clawt_task_manager_forget_finished(tasks, future);
	clawt_daemon_session_dirs_sweep(fixture.daemon);
	pump_until_idle(&fixture, 20000);
	g_assert_false(room_dir_exists(kept));

	fixture_teardown(&fixture);
}

/*
 * A task completed from inside its own turn keeps its directory until
 * that turn is over: what the turn started still works in it.
 */
static void
test_a_running_turn_keeps_its_files(void)
{
	Fixture fixture = { 0 };
	g_autofree gchar *file = NULL;
	g_autofree gchar *room = NULL;
	ClawtTaskManager *tasks;
	ClawtAgent *agent;
	ClawtTask *task;

	fixture_setup(&fixture);
	tasks = clawt_daemon_get_tasks(fixture.daemon);
	task = task_with_a_file(&fixture, &file);
	room = clawt_room_manager_task_room_id(clawt_task_get_id(task));
	agent = clawt_agent_manager_get(clawt_daemon_get_agents(fixture.daemon),
		"chief");
	clawt_agent_note_typing(agent, room, TRUE);

	g_assert_true(clawt_task_manager_complete(tasks, clawt_task_get_id(task),
		"built"));
	complete_another_task_and_wait_for_the_cleanup(&fixture);
	g_assert_true(g_file_test(file, G_FILE_TEST_IS_REGULAR));

	clawt_agent_note_typing(agent, room, FALSE);
	clawt_daemon_task_scope_sweep(fixture.daemon);
	pump_until_idle(&fixture, 20000);
	g_assert_false(room_dir_exists(file));

	fixture_teardown(&fixture);
}

/* ── Off the main context ────────────────────────────────────────── */

typedef struct {
	GThread *main_thread;
	guint    on_main;
	guint    calls;
} IoScan;

static void
scan_io(const gchar *what, const gchar *path, gpointer user_data)
{
	IoScan *scan = user_data;

	(void)what;
	(void)path;
	g_atomic_int_inc(&scan->calls);
	if (g_thread_self() == scan->main_thread)
		g_atomic_int_inc(&scan->on_main);
}

static gboolean
on_tick(gpointer user_data)
{
	guint *ticks = user_data;

	(*ticks)++;
	return G_SOURCE_CONTINUE;
}

static void
test_cleanup_runs_off_the_main_context(void)
{
	Fixture fixture = { 0 };
	IoScan scan = { 0 };
	g_autofree gchar *bin = NULL;
	g_autofree gchar *slow = NULL;
	g_autofree gchar *real = NULL;
	g_autofree gchar *script = NULL;
	g_autofree gchar *old_path = NULL;
	g_autofree gchar *new_path = NULL;
	g_autofree gchar *path = NULL;
	g_autoptr(GSource) timer = NULL;
	guint ticks = 0;
	gint64 started;
	gint64 took;

	if (!git_present())
		return;

	fixture_setup(&fixture);
	path = room_dir(&fixture, "task:task-slow");
	sh(path, GIT " init -q tree && cd tree && echo a > a && "
	         GIT " add a && " GIT " commit -qm a");

	/* A git that takes 300 ms per call, first on PATH. */
	real = g_find_program_in_path("git");
	bin = g_build_filename(fixture.dir, "slowbin", NULL);
	g_assert_cmpint(g_mkdir(bin, 0700), ==, 0);
	slow = g_build_filename(bin, "git", NULL);
	script = g_strdup_printf("#!/bin/sh\nsleep 0.3\nexec %s \"$@\"\n", real);
	g_assert_true(g_file_set_contents(slow, script, -1, NULL));
	g_assert_cmpint(g_chmod(slow, 0700), ==, 0);
	old_path = g_strdup(g_getenv("PATH"));
	new_path = g_strdup_printf("%s:%s", bin, old_path);
	g_setenv("PATH", new_path, TRUE);

	scan.main_thread = g_thread_self();
	clawt_session_dir_set_io_hook(scan_io, &scan);

	timer = g_timeout_source_new(50);
	g_source_set_callback(timer, on_tick, &ticks, NULL);
	g_source_attach(timer, fixture.context);

	/*
	 * A release (the dirty check runs git, slowly), a sweep (a listing)
	 * and a make (the router's first delivery would ask for it): every
	 * kind of job.
	 */
	started = g_get_monotonic_time();
	clawt_daemon_session_dir_release(fixture.daemon, "chief",
		"task:task-slow");
	clawt_daemon_session_dirs_sweep(fixture.daemon);
	pump_until_idle(&fixture, 30000);
	took = g_get_monotonic_time() - started;

	g_source_destroy(timer);
	clawt_session_dir_set_io_hook(NULL, NULL);
	g_setenv("PATH", old_path, TRUE);

	/* It was slow, the loop kept turning, and no I/O was on this thread. */
	g_assert_cmpint(took, >=, 600 * 1000);
	g_assert_cmpuint(ticks, >=, (guint)(took / (50 * 1000)) / 2);
	g_assert_cmpuint(ticks, >=, 6);
	g_assert_cmpuint(scan.calls, >=, 2);
	g_assert_cmpuint(scan.on_main, ==, 0);

	/* An unpushed commit: kept. */
	g_assert_true(g_file_test(path, G_FILE_TEST_IS_DIR));

	fixture_teardown(&fixture);
}

/* A delivery's make is off the main context too, and waits for it. */
static void
test_first_delivery_waits_for_the_make(void)
{
	Fixture fixture = { 0 };
	Agent agent = { 0 };
	IoScan scan = { 0 };
	g_autofree gchar *room = NULL;
	g_autoptr(JsonObject) in = NULL;
	const gchar *dir;

	if (!fake_present())
		return;

	fixture_setup(&fixture);
	agent_connect(&fixture, &agent);
	room = new_session(&fixture);

	scan.main_thread = g_thread_self();
	clawt_session_dir_set_io_hook(scan_io, &scan);

	say_to_chief(&fixture, room, "go");
	in = agent_expect_in(&fixture, &agent, room, 5000);
	clawt_session_dir_set_io_hook(NULL, NULL);

	g_assert_nonnull(in);
	dir = json_object_get_string_member_with_default(in, "session_dir",
		NULL);
	g_assert_nonnull(dir);

	/* There before the delivery went, and made on a worker. */
	g_assert_true(g_file_test(dir, G_FILE_TEST_IS_DIR));
	g_assert_cmpuint(scan.calls, >=, 1);
	g_assert_cmpuint(scan.on_main, ==, 0);

	agent_close(&agent);
	fixture_teardown(&fixture);
}

/* ── The start-up sweep ──────────────────────────────────────────── */

static void
test_startup_sweep_keeps_live_rooms(void)
{
	Fixture fixture = { 0 };
	g_autoptr(GError) error = NULL;
	g_autofree gchar *session_room = NULL;
	g_autofree gchar *task_room = NULL;
	g_autofree gchar *session_dir = NULL;
	g_autofree gchar *task_dir = NULL;
	g_autofree gchar *direct_dir = NULL;
	g_autofree gchar *gone_task_dir = NULL;
	g_autofree gchar *gone_session_dir = NULL;
	g_autofree gchar *dirty_gone_dir = NULL;
	g_autofree gchar *live_room = NULL;
	g_autofree gchar *live_dir = NULL;
	g_autofree gchar *worked_room = NULL;
	g_autofree gchar *worked_dir = NULL;
	ClawtTask *task;
	ClawtTask *worked;
	ClawtTask *live;

	if (!git_present())
		return;

	/*
	 * The first run: a session, to be restored, and a task whose turn
	 * nothing will carry on after the restart.
	 */
	fixture_setup(&fixture);
	session_room = new_session(&fixture);
	task = clawt_task_manager_create(clawt_daemon_get_tasks(fixture.daemon),
		"user", "chief", "keep going", NULL, &error);
	g_assert_no_error(error);
	task_room = clawt_room_manager_task_room_id(clawt_task_get_id(task));
	worked = clawt_task_manager_create(clawt_daemon_get_tasks(fixture.daemon),
		"user", "chief", "half done", NULL, &error);
	g_assert_no_error(error);
	worked_room = clawt_room_manager_task_room_id(clawt_task_get_id(worked));

	session_dir = room_dir(&fixture, session_room);
	worked_dir = room_dir(&fixture, worked_room);
	sh(worked_dir, GIT " init -q tree && echo half > tree/edited");
	task_dir = room_dir(&fixture, task_room);
	direct_dir = room_dir(&fixture, "dm:user:chief");
	gone_task_dir = room_dir(&fixture, "task:task-long-gone");
	gone_session_dir = room_dir(&fixture, "session:chief:01gone");
	dirty_gone_dir = room_dir(&fixture, "task:task-gone-dirty");
	sh(dirty_gone_dir, "echo x > f && " GIT " init -q t && echo y > t/u");
	pump_until_idle(&fixture, 20000);
	fixture_stop(&fixture);

	/* The second: the sweep runs as it starts, after the restore. */
	fixture_start(&fixture);
	pump_until_idle(&fixture, 30000);

	/* The restored session keeps its directory; nothing says a dm ended. */
	g_assert_true(g_file_test(session_dir, G_FILE_TEST_IS_DIR));
	g_assert_true(g_file_test(direct_dir, G_FILE_TEST_IS_DIR));

	/*
	 * Since VENTURE #230 a restart no longer fails a live task: one its
	 * mailbox still carries stays queued, and one nothing carries is
	 * retried once.  Either way it is not finished, so neither room is
	 * over and the sweep, which runs after the tasks are reconciled,
	 * keeps both directories -- the clean one as well as the one with
	 * work in it.  A finished task's clean directory going is
	 * /session-dir/daemon/finished-task-releases; the sweep removing
	 * clean rooms is the orphans below.
	 */
	g_assert_false(clawt_task_is_finished(clawt_task_manager_get(
		clawt_daemon_get_tasks(fixture.daemon), task_room + strlen("task:"))));
	g_assert_true(g_file_test(task_dir, G_FILE_TEST_IS_DIR));
	g_assert_false(clawt_task_is_finished(clawt_task_manager_get(
		clawt_daemon_get_tasks(fixture.daemon),
		worked_room + strlen("task:"))));
	g_assert_true(g_file_test(worked_dir, G_FILE_TEST_IS_DIR));

	/* Orphans go, clean; a dirty orphan is kept. */
	g_assert_false(g_file_test(gone_task_dir, G_FILE_TEST_EXISTS));
	g_assert_false(g_file_test(gone_session_dir, G_FILE_TEST_EXISTS));
	g_assert_true(g_file_test(dirty_gone_dir, G_FILE_TEST_IS_DIR));

	/* A live task's directory is never swept. */
	live = clawt_task_manager_create(clawt_daemon_get_tasks(fixture.daemon),
		"user", "chief", "still working", NULL, &error);
	g_assert_no_error(error);
	live_room = clawt_room_manager_task_room_id(clawt_task_get_id(live));
	live_dir = room_dir(&fixture, live_room);
	clawt_daemon_session_dirs_sweep(fixture.daemon);
	pump_until_idle(&fixture, 30000);
	g_assert_true(g_file_test(live_dir, G_FILE_TEST_IS_DIR));
	g_assert_true(g_file_test(session_dir, G_FILE_TEST_IS_DIR));

	fixture_teardown(&fixture);
}

/* ── When the make fails or hangs ────────────────────────────────── */

/* Counts the daemon's g_message()s that contain @needle. */
typedef struct {
	const gchar *needle;
	guint        seen;
} LogNeedle;

static void
count_needle(const gchar *domain, GLogLevelFlags level, const gchar *message,
             gpointer user_data)
{
	LogNeedle *count = user_data;

	if (strstr(message, count->needle) != NULL)
		count->seen++;

	g_log_default_handler(domain, level, message, NULL);
}

/* Holds every "make" on its worker for delay_ms. */
typedef struct {
	gint delay_ms;
	gint makes;
} SlowMake;

static void
slow_make(const gchar *what, const gchar *path, gpointer user_data)
{
	SlowMake *slow = user_data;

	(void)path;
	if (g_strcmp0(what, "make") != 0)
		return;

	g_atomic_int_inc(&slow->makes);
	g_usleep((gulong)g_atomic_int_get(&slow->delay_ms) * 1000);
}

/* Ends chief's turn in @room as its libreclaw would: typing off, reply. */
static void
end_turn(Fixture *fixture, const gchar *room)
{
	GObject *links = G_OBJECT(clawt_daemon_get_link_server(fixture->daemon));

	g_signal_emit_by_name(links, "typing", "chief", room, FALSE);
	g_signal_emit_by_name(links, "message", "chief", room, "Done.", NULL);
}

/*
 * A make that fails never holds a delivery: the turn goes without
 * CLAWT_SESSION_DIR and the failure is said once.  The retry a minute
 * later (here a second) runs in the background: held on its worker for
 * four seconds, and the delivery that started it, and one while it runs,
 * still go at once.
 *
 * clawt-test: serial /session-dir/daemon/failed-make-goes-without
 * Its bound is on wall-clock time, which a loaded machine breaks,
 * so it runs alone after the parallel run (VENTURE #426).
 */
static void
test_a_failed_make_never_holds(void)
{
	Fixture fixture = { 0 };
	Agent agent = { 0 };
	LogNeedle failed = { "goes without a directory of its own", 0 };
	SlowMake slow = { 0, 0 };
	g_autofree gchar *room = NULL;
	g_autofree gchar *root = NULL;
	g_autoptr(JsonObject) first = NULL;
	g_autoptr(JsonObject) second = NULL;
	g_autoptr(JsonObject) third = NULL;
	guint handler;
	gint64 asked;
	gint64 took;

	if (!fake_present())
		return;

	fixture_setup(&fixture);
	clawt_daemon_session_dirs_set_timing(fixture.daemon, 0, 1);
	agent_connect(&fixture, &agent);
	room = new_session(&fixture);
	handler = g_log_set_handler("Clawtilla", G_LOG_LEVEL_MESSAGE,
		count_needle, &failed);

	/*
	 * A file where the root should be: every mkdir under it fails, the
	 * way a read-only workspace or a full disk would (the tests run as
	 * root, so a mode would not stop it).
	 */
	root = chief_root(&fixture);
	{
		g_autofree gchar *parent = g_path_get_dirname(root);

		g_assert_cmpint(g_mkdir_with_parents(parent, 0700), ==, 0);
	}
	g_assert_true(g_file_set_contents(root, "not a directory", -1, NULL));

	/* The first delivery: delivered, without the variable, said once. */
	say_to_chief(&fixture, room, "go");
	first = agent_expect_in(&fixture, &agent, room, 5000);
	g_assert_nonnull(first);
	g_assert_false(json_object_has_member(first, "session_dir"));
	pump_until_idle(&fixture, 5000);
	g_assert_cmpuint(failed.seen, ==, 1);

	/* Past the retry window; the retry's make is slow on its worker. */
	end_turn(&fixture, room);
	g_usleep(1100 * 1000);
	g_atomic_int_set(&slow.delay_ms, 4000);
	clawt_session_dir_set_io_hook(slow_make, &slow);

	asked = g_get_monotonic_time();
	say_to_chief(&fixture, room, "again");
	second = agent_expect_in(&fixture, &agent, room, 5000);
	took = g_get_monotonic_time() - asked;

	/* Delivered before the retry's make came back: it did not hold. */
	g_assert_nonnull(second);
	g_assert_false(json_object_has_member(second, "session_dir"));
	g_assert_cmpint(took, <, 1500 * 1000);

	/* Its worker may only be starting: nothing made the delivery wait. */
	while (g_atomic_int_get(&slow.makes) == 0 &&
	       g_get_monotonic_time() - asked < 3 * G_USEC_PER_SEC)
		g_usleep(1000);
	g_assert_cmpint(g_atomic_int_get(&slow.makes), ==, 1);

	/* A delivery while the retry is still on its worker: not held either. */
	end_turn(&fixture, room);
	asked = g_get_monotonic_time();
	say_to_chief(&fixture, room, "and again");
	third = agent_expect_in(&fixture, &agent, room, 5000);
	took = g_get_monotonic_time() - asked;
	g_assert_nonnull(third);
	g_assert_false(json_object_has_member(third, "session_dir"));
	g_assert_cmpint(took, <, 1000 * 1000);
	g_assert_cmpuint(clawt_daemon_session_dirs_busy(fixture.daemon), ==, 1);

	/* The retry failed too, quietly: still one message. */
	pump_until_idle(&fixture, 10000);
	clawt_session_dir_set_io_hook(NULL, NULL);
	g_assert_cmpuint(failed.seen, ==, 1);

	g_log_remove_handler("Clawtilla", handler);
	agent_close(&agent);
	fixture_teardown(&fixture);
}

/*
 * A make that hangs is waited for SESSION_DIR_WAIT_MS at most (here
 * 300 ms): the turn then goes without the directory, and the make
 * carries on.  Once it has finished, the room's next turn names it.
 *
 * clawt-test: serial /session-dir/daemon/wait-is-bounded
 * Its bound is on wall-clock time, which a loaded machine breaks,
 * so it runs alone after the parallel run (VENTURE #426).
 */
static void
test_a_slow_make_is_waited_for_a_bounded_time(void)
{
	Fixture fixture = { 0 };
	Agent agent = { 0 };
	LogNeedle bounded = { "did not get its directory within", 0 };
	SlowMake slow = { 3000, 0 };
	g_autofree gchar *room = NULL;
	g_autoptr(JsonObject) first = NULL;
	g_autoptr(JsonObject) second = NULL;
	const gchar *dir;
	guint handler;
	gint64 asked;
	gint64 took;

	if (!fake_present())
		return;

	fixture_setup(&fixture);
	clawt_daemon_session_dirs_set_timing(fixture.daemon, 300, 0);
	agent_connect(&fixture, &agent);
	room = new_session(&fixture);
	handler = g_log_set_handler("Clawtilla", G_LOG_LEVEL_MESSAGE,
		count_needle, &bounded);
	clawt_session_dir_set_io_hook(slow_make, &slow);

	asked = g_get_monotonic_time();
	say_to_chief(&fixture, room, "go");
	first = agent_expect_in(&fixture, &agent, room, 10000);
	took = g_get_monotonic_time() - asked;

	/* After the bound, before the make: without the variable. */
	g_assert_nonnull(first);
	g_assert_false(json_object_has_member(first, "session_dir"));
	g_assert_cmpint(took, >=, 300 * 1000);
	g_assert_cmpint(took, <, 2500 * 1000);
	g_assert_cmpuint(bounded.seen, ==, 1);
	g_assert_cmpuint(clawt_daemon_session_dirs_busy(fixture.daemon), ==, 1);

	/* The make finishes; the next turn in the room names the directory. */
	pump_until_idle(&fixture, 10000);
	clawt_session_dir_set_io_hook(NULL, NULL);
	end_turn(&fixture, room);
	say_to_chief(&fixture, room, "again");
	second = agent_expect_in(&fixture, &agent, room, 5000);
	g_assert_nonnull(second);
	dir = json_object_get_string_member_with_default(second, "session_dir",
		NULL);
	g_assert_nonnull(dir);
	g_assert_true(g_file_test(dir, G_FILE_TEST_IS_DIR));
	g_assert_cmpint(g_atomic_int_get(&slow.makes), ==, 1);
	g_assert_cmpuint(bounded.seen, ==, 1);

	g_log_remove_handler("Clawtilla", handler);
	agent_close(&agent);
	fixture_teardown(&fixture);
}

/*
 * A release of a directory the daemon had not seen this run -- a session
 * ended before anything was said in it since the start -- and a delivery
 * into that room while it is under way.  The delivery waits for its bound
 * and then goes; the record the release made had no daemon in it, and
 * settling the wait went through a NULL.
 */
static void
test_a_delivery_during_an_unseen_release(void)
{
	Fixture fixture = { 0 };
	Agent agent = { 0 };
	g_autofree gchar *room = NULL;
	g_autofree gchar *path = NULL;
	g_autofree gchar *real = NULL;
	g_autofree gchar *bin = NULL;
	g_autofree gchar *slow = NULL;
	g_autofree gchar *script = NULL;
	g_autofree gchar *old_path = NULL;
	g_autofree gchar *new_path = NULL;
	g_autoptr(JsonObject) first = NULL;

	if (!fake_present() || !git_present())
		return;

	fixture_setup(&fixture);
	clawt_daemon_session_dirs_set_timing(fixture.daemon, 200, 0);
	agent_connect(&fixture, &agent);
	room = new_session(&fixture);
	path = room_dir(&fixture, room);
	sh(path, GIT " init -q tree && cd tree && echo a > a && "
	         GIT " add a && " GIT " commit -qm a");

	/* A git that takes a second per call keeps the release under way. */
	real = g_find_program_in_path("git");
	bin = g_build_filename(fixture.dir, "slowbin", NULL);
	g_assert_cmpint(g_mkdir(bin, 0700), ==, 0);
	slow = g_build_filename(bin, "git", NULL);
	script = g_strdup_printf("#!/bin/sh\nsleep 1\nexec %s \"$@\"\n", real);
	g_assert_true(g_file_set_contents(slow, script, -1, NULL));
	g_assert_cmpint(g_chmod(slow, 0700), ==, 0);
	old_path = g_strdup(g_getenv("PATH"));
	new_path = g_strdup_printf("%s:%s", bin, old_path);
	g_setenv("PATH", new_path, TRUE);

	clawt_daemon_session_dir_release(fixture.daemon, "chief", room);
	g_assert_cmpuint(clawt_daemon_session_dirs_busy(fixture.daemon), ==, 1);

	say_to_chief(&fixture, room, "go");
	first = agent_expect_in(&fixture, &agent, room, 10000);
	g_assert_nonnull(first);

	pump_until_idle(&fixture, 30000);
	g_setenv("PATH", old_path, TRUE);

	/* An unpushed commit: kept, whatever was said meanwhile. */
	g_assert_true(g_file_test(path, G_FILE_TEST_IS_DIR));

	agent_close(&agent);
	fixture_teardown(&fixture);
}

/*
 * The operator's task.create is the first message in the direct room
 * and the first turn of a new task.  The room directory and the task
 * scope are both still being made, both are asked in one pass, and the
 * turn is handed over once, with both set.  The scope base is a plain
 * directory, so this does not need a writable cgroup.
 */
static void
test_scope_and_dir_deliver_once(void)
{
	Fixture fixture = { 0 };
	Agent agent = { 0 };
	g_autofree gchar *base = NULL;
	g_autofree gchar *task_id = NULL;
	g_autofree gchar *room = NULL;
	g_autoptr(JsonNode) created = NULL;
	g_autoptr(JsonObject) in = NULL;
	g_autoptr(JsonObject) again = NULL;
	JsonObject *task;
	const gchar *session_dir;
	const gchar *task_cgroup;
	gint64 until;

	if (!fake_present())
		return;

	fixture_setup(&fixture);
	agent_connect_features(&fixture, &agent,
		"\"session_key\",\"session_drop\",\"task_scope\"");

	until = g_get_monotonic_time() + 5 * G_USEC_PER_SEC;
	while (clawt_task_scopes_get_probing(fixture.daemon->task_scopes) &&
	       g_get_monotonic_time() < until)
		pump(&fixture, 1);
	g_assert_false(clawt_task_scopes_get_probing(
		fixture.daemon->task_scopes));

	base = g_build_filename(fixture.dir, "scopes", NULL);
	g_assert_cmpint(g_mkdir(base, 0700), ==, 0);
	clawt_task_scopes_set_plain_for_testing(fixture.daemon->task_scopes,
		base);

	created = request(&fixture, "task.create",
		"{\"prompt\":\"both at once\",\"agent\":\"chief\"}");
	g_assert_false(clawt_ipc_frame_is_error(created));
	task = json_object_get_object_member(
		clawt_ipc_frame_get_payload(created), "task");
	g_assert_nonnull(task);
	task_id = g_strdup(json_object_get_string_member(task, "id"));
	/* deliver_operator_task sends into the pair's direct room. */
	room = clawt_room_manager_direct_id("user", "chief");

	in = agent_expect_in(&fixture, &agent, room, 8000);
	g_assert_nonnull(in);

	session_dir = json_object_get_string_member_with_default(in,
		"session_dir", NULL);
	task_cgroup = json_object_get_string_member_with_default(in,
		"task_cgroup", NULL);
	g_assert_nonnull(session_dir);
	g_assert_nonnull(task_cgroup);
	g_assert_true(g_file_test(session_dir, G_FILE_TEST_IS_DIR));
	g_assert_true(g_file_test(task_cgroup, G_FILE_TEST_IS_DIR));
	g_assert_true(g_str_has_prefix(task_cgroup, base));
	g_assert_cmpstr(json_object_get_string_member_with_default(in,
		"task_id", NULL), ==, task_id);

	/*
	 * Both workers have answered.  A second copy of this turn would
	 * already be on the socket.
	 */
	pump_until_idle(&fixture, 5000);
	until = g_get_monotonic_time() + 5 * G_USEC_PER_SEC;
	while (clawt_task_scopes_get_pending_for_testing(
		       fixture.daemon->task_scopes) > 0 &&
	       g_get_monotonic_time() < until)
		pump(&fixture, 1);
	again = agent_expect_in(&fixture, &agent, room, 400);
	g_assert_null(again);

	agent_close(&agent);
	fixture_teardown(&fixture);
}

int
main(int argc, char **argv)
{
	clawt_test_init(&argc, &argv);

	/* This suite is about session directories: on, unlike the rest. */
	clawt_session_dir_set_off_for_tests(FALSE);

	g_test_add_func("/session-dir/name/safe-and-one-to-one",
		test_key_is_safe_and_one_to_one);
	g_test_add_func("/session-dir/root/inside-the-workspace",
		test_root_is_inside_the_workspace);
	g_test_add_func("/session-dir/check/plain-files",
		test_plain_files_are_not_work);
	g_test_add_func("/session-dir/check/uncommitted-and-unpushed",
		test_uncommitted_and_unpushed_are_work);
	g_test_add_func("/session-dir/check/no-remote",
		test_no_remote_keeps_any_commit);
	g_test_add_func("/session-dir/check/worktree-head",
		test_a_worktree_is_judged_by_its_head);
	g_test_add_func("/session-dir/check/borrows-from-elsewhere",
	                test_borrowing_from_anywhere_else_is_said);
	g_test_add_func("/session-dir/check/borrowed-submodule",
	                test_a_borrowed_submodule_is_judged);
	g_test_add_func("/session-dir/check/shared-clone",
	                test_a_shared_clone_is_judged_by_its_own_commits);
	g_test_add_func("/session-dir/disk/make-and-trash-stay-inside",
		test_make_and_trash_stay_inside);
	g_test_add_func("/session-dir/daemon/two-rooms-two-dirs",
		test_two_rooms_get_two_dirs);
	g_test_add_func("/session-dir/daemon/guidance-path",
		test_guidance_names_the_right_path);
	g_test_add_func("/session-dir/daemon/first-delivery-waits",
		test_first_delivery_waits_for_the_make);
	g_test_add_func("/session-dir/daemon/ending-cleans-up-or-keeps",
		test_ending_cleans_up_or_keeps);
	g_test_add_func("/session-dir/daemon/finished-task-releases",
		test_a_finished_task_releases_its_room);
	g_test_add_func("/session-dir/daemon/completed-task-releases-files",
		test_a_completed_task_releases_its_files);
	g_test_add_func("/session-dir/daemon/cancelled-task-releases-files",
		test_a_cancelled_task_releases_its_files);
	g_test_add_func("/session-dir/daemon/stalled-task-keeps-files",
		test_a_stalled_task_keeps_its_files);
	g_test_add_func("/session-dir/daemon/restart-keeps-stalled-files",
		test_a_restart_keeps_a_stalled_tasks_files);
	g_test_add_func("/session-dir/daemon/failed-task-keeps-files",
		test_a_failed_task_keeps_its_files);
	g_test_add_func("/session-dir/daemon/a-retry-finds-the-files",
		test_a_retry_finds_the_files);
	g_test_add_func("/session-dir/daemon/a-decided-stall-releases-files",
		test_a_decided_stall_releases_its_files);
	g_test_add_func("/session-dir/daemon/a-sweep-asks-the-store",
		test_a_sweep_asks_the_store);
	g_test_add_func("/session-dir/daemon/a-running-turn-keeps-files",
		test_a_running_turn_keeps_its_files);
	g_test_add_func("/session-dir/daemon/cleanup-off-the-main-context",
		test_cleanup_runs_off_the_main_context);
	g_test_add_func("/session-dir/daemon/startup-sweep",
		test_startup_sweep_keeps_live_rooms);
	g_test_add_func("/session-dir/daemon/failed-make-goes-without",
		test_a_failed_make_never_holds);
	g_test_add_func("/session-dir/daemon/wait-is-bounded",
		test_a_slow_make_is_waited_for_a_bounded_time);
	g_test_add_func("/session-dir/daemon/delivery-during-an-unseen-release",
		test_a_delivery_during_an_unseen_release);
	g_test_add_func("/session-dir/daemon/scope-and-dir-once",
		test_scope_and_dir_deliver_once);

	return g_test_run();
}
