/*
 * test-confine-mounts.c - Operator mounts must not expose daemon sockets
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * VENTURE #77. An operator mount of the runtime directory, of the
 * directory that holds the daemon socket, of the display directory, or
 * of any ancestor of those puts daemon.sock, every agent socket, or
 * every desktop's VNC password inside a confined box. The display
 * directory is the parent of clawt_config_display_dir(). The paths here
 * are a temp tree created by the test. Nothing touches the real runtime
 * directory or the real state directory.
 *
 * VENTURE #124. The same refusal covers the VM state directory
 * ($XDG_DATA_HOME/clawtilla/vms) and libvirt's session qemu directory
 * ($XDG_CONFIG_HOME/libvirt/qemu). HOME and those two XDG dirs are a
 * temp tree set in main() before GLib caches them. libvirt's runtime
 * directory ($XDG_RUNTIME_DIR/libvirt/qemu) is refused with them.
 *
 * The behavioral cases call only clawt_config_validate() and
 * clawt_agent_confine_build(), so they compile against the tree that
 * still grants every mount. Helper cases below those call
 * clawt_mount_exposes_sockets() and are the same refusal once it exists.
 */

#include <clawtilla.h>

#include <glib/gstdio.h>
#include <string.h>
#include <unistd.h>
#include <sys/socket.h>
#include <sys/un.h>

#include "clawt-test-util.h"

/*
 * Set in main() before g_test_init() and before anything asks GLib for
 * the user runtime directory. GLib caches that answer on first use, and
 * a setenv() afterwards does not move it.
 */
static gchar *xdg_stand_in = NULL;
static gchar *xdg_home = NULL;

typedef struct {
	gchar *base;
	gchar *runtime;
	gchar *socket_dir;
	gchar *agent_sockets;
	gchar *sibling;
	gchar *clients;
	gchar *state;
	gchar *workspace;
	gchar *link_to_runtime;
	gchar *dotdot;
	gchar *daemon_socket;
} Tree;

static void
tree_setup(Tree *tree)
{
	g_autofree gchar *made = g_dir_make_tmp("clawt-confine-mounts-XXXXXX",
	                                        NULL);

	tree->base = clawt_canonicalize_missing(made);
	tree->runtime = g_build_filename(tree->base, "run", NULL);
	tree->socket_dir = g_build_filename(tree->runtime, "clawtilla", NULL);
	tree->agent_sockets = g_build_filename(tree->socket_dir,
	                                       "agent-sockets", NULL);
	tree->sibling = g_build_filename(tree->runtime, "other", NULL);
	tree->clients = g_build_filename(tree->socket_dir, "clients", NULL);
	tree->state = g_build_filename(tree->base, "state", NULL);
	tree->workspace = g_build_filename(tree->base, "workspace", NULL);
	tree->link_to_runtime = g_build_filename(tree->base, "link-to-runtime",
	                                         NULL);
	tree->dotdot = g_build_filename(tree->socket_dir, "..", NULL);
	tree->daemon_socket = g_build_filename(tree->socket_dir, "daemon.sock",
	                                       NULL);

	g_assert_cmpint(g_mkdir_with_parents(tree->agent_sockets, 0700), ==, 0);
	g_assert_cmpint(g_mkdir_with_parents(tree->sibling, 0700), ==, 0);
	g_assert_cmpint(g_mkdir_with_parents(tree->clients, 0700), ==, 0);
	g_assert_cmpint(g_mkdir_with_parents(tree->state, 0700), ==, 0);
	g_assert_cmpint(g_mkdir_with_parents(tree->workspace, 0700), ==, 0);
	g_assert_cmpint(symlink(tree->runtime, tree->link_to_runtime), ==, 0);
}

static void
tree_teardown(Tree *tree)
{
	clawt_test_remove_tree(tree->base);

	g_clear_pointer(&tree->base, g_free);
	g_clear_pointer(&tree->runtime, g_free);
	g_clear_pointer(&tree->socket_dir, g_free);
	g_clear_pointer(&tree->agent_sockets, g_free);
	g_clear_pointer(&tree->sibling, g_free);
	g_clear_pointer(&tree->clients, g_free);
	g_clear_pointer(&tree->state, g_free);
	g_clear_pointer(&tree->workspace, g_free);
	g_clear_pointer(&tree->link_to_runtime, g_free);
	g_clear_pointer(&tree->dotdot, g_free);
	g_clear_pointer(&tree->daemon_socket, g_free);
}

/*
 * One agent whose own mount source is @source. daemon.socket and
 * daemon.state_dir are absolute paths in this tree, so a cached GLib
 * runtime directory cannot aim the check at the real one.
 */
static ClawtConfig *
load_own_mount(Tree *tree, const gchar *source)
{
	g_autoptr(GError) error = NULL;
	g_autofree gchar *yaml = g_strdup_printf(
		"daemon:\n"
		"  state_dir: \"%s\"\n"
		"  socket: \"%s\"\n"
		"agents:\n"
		"  - id: boxed\n"
		"    workspace: \"%s\"\n"
		"    computer:\n"
		"      mounts:\n"
		"        - source: \"%s\"\n"
		"          target: \"/mnt/shared\"\n",
		tree->state, tree->daemon_socket, tree->workspace, source);
	ClawtConfig *config = clawt_config_load_from_string(yaml, &error);

	g_assert_no_error(error);
	g_assert_nonnull(config);

	return config;
}

static gboolean
warnings_mention(ClawtConfig *config, const gchar *needle)
{
	GPtrArray *warnings = clawt_config_get_warnings(config);
	guint i;

	for (i = 0; warnings != NULL && i < warnings->len; i++) {
		if (strstr(g_ptr_array_index(warnings, i), needle) != NULL)
			return TRUE;
	}

	return FALSE;
}

/* The index of "flag path" in @argv, or -1. */
static gint
find_pair(GStrv argv, const gchar *flag, const gchar *path)
{
	guint i;

	for (i = 0; argv != NULL && argv[i] != NULL; i++) {
		if (g_strcmp0(argv[i], flag) == 0 && argv[i + 1] != NULL &&
		    g_strcmp0(argv[i + 1], path) == 0)
			return (gint)i;
	}

	return -1;
}

typedef enum {
	SOURCE_SOCKET_DIR,
	SOURCE_RUNTIME,
	SOURCE_ROOT,
	SOURCE_LINK,
	SOURCE_DOTDOT
} SourceKind;

static const gchar *
source_of(Tree *tree, SourceKind kind)
{
	switch (kind) {
	case SOURCE_SOCKET_DIR:
		return tree->socket_dir;
	case SOURCE_RUNTIME:
		return tree->runtime;
	case SOURCE_ROOT:
		return "/";
	case SOURCE_LINK:
		return tree->link_to_runtime;
	case SOURCE_DOTDOT:
		return tree->dotdot;
	}

	return NULL;
}

static void
assert_own_mount_refused(SourceKind kind)
{
	Tree tree = { 0 };
	g_autoptr(ClawtConfig) config = NULL;
	g_autoptr(GError) error = NULL;
	const gchar *key = "agents.boxed.computer.mounts[0]";
	ClawtAgentConfig *agent;

	tree_setup(&tree);
	config = load_own_mount(&tree, source_of(&tree, kind));

	g_assert_false(clawt_config_validate(config, &error));
	g_assert_error(error, CLAWT_ERROR, CLAWT_ERROR_CONFIG_INVALID);
	g_assert_nonnull(strstr(error->message, key));
	g_assert_true(warnings_mention(config, key));

	agent = clawt_config_get_agent(config, "boxed");
	g_assert_nonnull(agent);
	g_assert_true(clawt_agent_config_is_shadow(agent));
	g_assert_nonnull(strstr(clawt_agent_config_get_shadow_reason(agent),
	                        key));

	tree_teardown(&tree);
}

static void
test_validate_refuses_runtime_dir(void)
{
	assert_own_mount_refused(SOURCE_SOCKET_DIR);
}

static void
test_validate_refuses_runtime_parent(void)
{
	assert_own_mount_refused(SOURCE_RUNTIME);
}

static void
test_validate_refuses_root(void)
{
	assert_own_mount_refused(SOURCE_ROOT);
}

static void
test_validate_refuses_symlink_to_parent(void)
{
	assert_own_mount_refused(SOURCE_LINK);
}

static void
test_validate_refuses_dotdot(void)
{
	assert_own_mount_refused(SOURCE_DOTDOT);
}

static void
test_validate_accepts_sibling(void)
{
	Tree tree = { 0 };
	g_autoptr(ClawtConfig) config = NULL;
	g_autoptr(GError) error = NULL;
	g_autoptr(GPtrArray) mounts = NULL;
	g_autoptr(ClawtSandbox) sandbox = NULL;
	g_auto(GStrv) wrapped = NULL;
	const gchar *argv[] = { "true", NULL };
	ClawtAgentConfig *agent;

	tree_setup(&tree);
	config = load_own_mount(&tree, tree.sibling);

	g_assert_true(clawt_config_validate(config, &error));
	g_assert_no_error(error);
	g_assert_false(warnings_mention(config, "cannot be mounted"));

	agent = clawt_config_get_agent(config, "boxed");
	g_assert_false(clawt_agent_config_is_shadow(agent));

	mounts = clawt_agent_config_get_mounts(agent);
	sandbox = clawt_agent_confine_build(agent, tree.state, mounts, NULL,
	                                    NULL, &error);
	g_assert_no_error(error);
	g_assert_nonnull(sandbox);

	wrapped = clawt_sandbox_wrap_argv(sandbox, argv);
	g_assert_cmpint(find_pair(wrapped, "--ro-bind", tree.sibling), >=, 0);
	g_assert_cmpint(find_pair(wrapped, "--ro-bind", tree.socket_dir), <, 0);
	g_assert_cmpint(find_pair(wrapped, "--bind", tree.socket_dir), <, 0);
	g_assert_cmpint(find_pair(wrapped, "--ro-bind", tree.runtime), <, 0);
	g_assert_cmpint(find_pair(wrapped, "--bind", tree.daemon_socket), <, 0);

	tree_teardown(&tree);
}

/*
 * A descendant of the socket directory is not an ancestor of it. Binding
 * clients/ does not show daemon.sock or agent-sockets/.
 */
static void
test_validate_accepts_descendant(void)
{
	Tree tree = { 0 };
	g_autoptr(ClawtConfig) config = NULL;
	g_autoptr(GError) error = NULL;

	tree_setup(&tree);
	config = load_own_mount(&tree, tree.clients);

	g_assert_true(clawt_config_validate(config, &error));
	g_assert_no_error(error);
	g_assert_false(clawt_agent_config_is_shadow(
		clawt_config_get_agent(config, "boxed")));

	tree_teardown(&tree);
}

/*
 * The box is refused, not started with the mount quietly left out.
 * On the unfixed tree the argv still carries --ro-bind of the parent.
 */
static void
test_box_refuses_parent_of_runtime(void)
{
	Tree tree = { 0 };
	g_autoptr(ClawtConfig) config = NULL;
	g_autoptr(GError) error = NULL;
	g_autoptr(GPtrArray) mounts = NULL;
	g_autoptr(ClawtSandbox) sandbox = NULL;
	g_auto(GStrv) wrapped = NULL;
	const gchar *argv[] = { "true", NULL };
	ClawtAgentConfig *agent;

	tree_setup(&tree);
	config = load_own_mount(&tree, tree.runtime);
	agent = clawt_config_get_agent(config, "boxed");
	mounts = clawt_agent_config_get_mounts(agent);

	sandbox = clawt_agent_confine_build(agent, tree.state, mounts, NULL,
	                                    NULL, &error);

	if (sandbox != NULL) {
		wrapped = clawt_sandbox_wrap_argv(sandbox, argv);
		g_assert_cmpint(find_pair(wrapped, "--ro-bind", tree.runtime),
		                <, 0);
	}

	g_assert_null(sandbox);
	g_assert_error(error, CLAWT_ERROR, CLAWT_ERROR_CONFINEMENT);
	g_assert_nonnull(strstr(error->message, tree.runtime));

	tree_teardown(&tree);
}

static void
test_validate_refuses_confine_path(void)
{
	Tree tree = { 0 };
	g_autoptr(ClawtConfig) config = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *yaml = NULL;
	const gchar *key = "agents.boxed.runtime.confine_paths[0]";

	tree_setup(&tree);
	yaml = g_strdup_printf(
		"daemon:\n"
		"  state_dir: \"%s\"\n"
		"  socket: \"%s\"\n"
		"agents:\n"
		"  - id: boxed\n"
		"    workspace: \"%s\"\n"
		"    runtime:\n"
		"      confine_paths:\n"
		"        - \"%s\"\n",
		tree.state, tree.daemon_socket, tree.workspace, tree.runtime);
	config = clawt_config_load_from_string(yaml, &error);
	g_assert_no_error(error);

	g_assert_false(clawt_config_validate(config, &error));
	g_assert_error(error, CLAWT_ERROR, CLAWT_ERROR_CONFIG_INVALID);
	g_assert_nonnull(strstr(error->message, key));
	g_assert_true(warnings_mention(config, key));
	g_assert_true(clawt_agent_config_is_shadow(
		clawt_config_get_agent(config, "boxed")));
	g_assert_nonnull(strstr(clawt_agent_config_get_shadow_reason(
		clawt_config_get_agent(config, "boxed")), key));

	tree_teardown(&tree);
}

static void
test_validate_refuses_default_mount_for_container(void)
{
	Tree tree = { 0 };
	g_autoptr(ClawtConfig) config = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *yaml = NULL;
	const gchar *key = "defaults.mounts[0]";
	ClawtAgentConfig *agent;

	tree_setup(&tree);
	yaml = g_strdup_printf(
		"daemon:\n"
		"  state_dir: \"%s\"\n"
		"  socket: \"%s\"\n"
		"defaults:\n"
		"  mounts:\n"
		"    - source: \"%s\"\n"
		"      target: \"/mnt/shared\"\n"
		"agents:\n"
		"  - id: boxed\n"
		"    workspace: \"%s\"\n"
		"    computer:\n"
		"      type: container\n",
		tree.state, tree.daemon_socket, tree.runtime, tree.workspace);
	config = clawt_config_load_from_string(yaml, &error);
	g_assert_no_error(error);

	g_assert_false(clawt_config_validate(config, &error));
	g_assert_error(error, CLAWT_ERROR, CLAWT_ERROR_CONFIG_INVALID);
	g_assert_nonnull(strstr(error->message, key));
	g_assert_true(warnings_mention(config, key));

	agent = clawt_config_get_agent(config, "boxed");
	g_assert_true(clawt_agent_config_is_shadow(agent));
	g_assert_nonnull(strstr(clawt_agent_config_get_shadow_reason(agent),
	                        key));

	tree_teardown(&tree);
}

/*
 * A host agent does not inherit defaults.mounts. The config is still
 * refused -- the entry would reach a container -- and this agent is not
 * shadowed for a mount it will not receive.
 */
static void
test_host_is_not_shadowed_for_a_default(void)
{
	Tree tree = { 0 };
	g_autoptr(ClawtConfig) config = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *yaml = NULL;

	tree_setup(&tree);
	yaml = g_strdup_printf(
		"daemon:\n"
		"  state_dir: \"%s\"\n"
		"  socket: \"%s\"\n"
		"defaults:\n"
		"  mounts:\n"
		"    - source: \"%s\"\n"
		"      target: \"/mnt/shared\"\n"
		"agents:\n"
		"  - id: boxed\n"
		"    workspace: \"%s\"\n",
		tree.state, tree.daemon_socket, tree.runtime, tree.workspace);
	config = clawt_config_load_from_string(yaml, &error);
	g_assert_no_error(error);

	g_assert_false(clawt_config_validate(config, &error));
	g_assert_false(clawt_agent_config_is_shadow(
		clawt_config_get_agent(config, "boxed")));

	tree_teardown(&tree);
}

/*
 * <state_dir>/displays is not an ancestor of the link socket (that
 * socket is the parent directory's agents.sock), so the socket guards
 * alone would allow it. The password file under it would too.
 */
static void
test_validate_refuses_display_root(void)
{
	Tree tree = { 0 };
	g_autoptr(ClawtConfig) config = NULL;
	g_autoptr(GError) error = NULL;
	g_autoptr(GPtrArray) mounts = NULL;
	g_autoptr(ClawtSandbox) sandbox = NULL;
	g_autofree gchar *displays = NULL;
	g_autofree gchar *from_helper = NULL;
	g_autofree gchar *helper_root = NULL;
	g_autofree gchar *password = NULL;
	const gchar *key = "agents.boxed.computer.mounts[0]";
	ClawtAgentConfig *agent;

	tree_setup(&tree);
	displays = g_build_filename(tree.state, "displays", NULL);
	config = load_own_mount(&tree, displays);

	from_helper = clawt_config_display_dir(config, "boxed");
	helper_root = g_path_get_dirname(from_helper);
	g_assert_cmpstr(helper_root, ==, displays);

	g_assert_false(clawt_config_validate(config, &error));
	g_assert_error(error, CLAWT_ERROR, CLAWT_ERROR_CONFIG_INVALID);
	g_assert_nonnull(strstr(error->message, key));
	g_assert_nonnull(strstr(error->message, "VNC password"));
	g_assert_true(warnings_mention(config, key));
	g_clear_error(&error);

	agent = clawt_config_get_agent(config, "boxed");
	g_assert_nonnull(agent);
	g_assert_true(clawt_agent_config_is_shadow(agent));
	g_assert_nonnull(strstr(clawt_agent_config_get_shadow_reason(agent),
	                        key));

	password = g_build_filename(displays, "boxed", "vncpasswd", NULL);
	g_assert_true(clawt_mount_exposes_sockets(password, config, &error));
	g_assert_error(error, CLAWT_ERROR, CLAWT_ERROR_MOUNT);
	g_assert_nonnull(strstr(error->message, "VNC password"));
	g_clear_error(&error);

	mounts = clawt_agent_config_get_mounts(agent);
	sandbox = clawt_agent_confine_build(agent, tree.state, mounts, NULL,
	                                    NULL, &error);
	g_assert_null(sandbox);
	g_assert_error(error, CLAWT_ERROR, CLAWT_ERROR_CONFINEMENT);
	g_assert_nonnull(strstr(error->message, displays));

	tree_teardown(&tree);
}

/*
 * An unset daemon.state_dir and a NULL fleet are one directory: the
 * helper's default, which is what the factory builds. The old factory
 * fallback under the user state directory is a different path.
 */
static void
test_display_default_agrees_with_no_fleet(void)
{
	Tree tree = { 0 };
	g_autoptr(ClawtConfig) bare = NULL;
	g_autoptr(ClawtConfig) moved = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *yaml = NULL;
	g_autofree gchar *from_helper = NULL;
	g_autofree gchar *from_null = NULL;
	g_autofree gchar *moved_dir = NULL;
	g_autofree gchar *old_factory = NULL;
	g_autofree gchar *password = NULL;
	g_autofree gchar *root = NULL;

	tree_setup(&tree);
	clawt_mount_use_config_sockets(NULL);

	yaml = g_strdup_printf(
		"daemon:\n"
		"  socket: \"%s\"\n"
		"agents:\n"
		"  - id: boxed\n"
		"    workspace: \"%s\"\n",
		tree.daemon_socket, tree.workspace);
	bare = clawt_config_load_from_string(yaml, &error);
	g_assert_no_error(error);

	from_helper = clawt_config_display_dir(bare, "boxed");
	from_null = clawt_config_display_dir(NULL, "boxed");
	g_assert_nonnull(from_helper);
	g_assert_cmpstr(from_helper, ==, from_null);

	moved = load_own_mount(&tree, tree.sibling);
	moved_dir = clawt_config_display_dir(moved, "boxed");
	g_assert_cmpstr(moved_dir, !=, from_null);

	old_factory = g_build_filename(g_get_user_state_dir(), "clawtilla",
	                               "displays", "boxed", NULL);
	g_assert_cmpstr(from_null, !=, old_factory);

	root = g_path_get_dirname(from_null);
	g_assert_true(clawt_mount_exposes_sockets(root, NULL, &error));
	g_assert_error(error, CLAWT_ERROR, CLAWT_ERROR_MOUNT);
	g_assert_nonnull(strstr(error->message, "VNC password"));
	g_clear_error(&error);

	password = g_build_filename(from_null, "vncpasswd", NULL);
	g_assert_true(clawt_mount_exposes_sockets(password, NULL, &error));
	g_assert_nonnull(strstr(error->message, "VNC password"));
	g_clear_error(&error);

	g_assert_false(clawt_mount_exposes_sockets(old_factory, NULL,
	                                           &error));
	g_assert_no_error(error);

	clawt_mount_use_config_sockets(NULL);
	tree_teardown(&tree);
}

static void
test_helper_paths(void)
{
	Tree tree = { 0 };
	g_autoptr(ClawtConfig) config = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *slashed = NULL;
	g_autofree gchar *missing_dotdot = NULL;
	g_autofree gchar *one_socket = NULL;

	tree_setup(&tree);
	config = load_own_mount(&tree, tree.sibling);

	g_assert_false(clawt_mount_exposes_sockets(NULL, config, &error));
	g_assert_no_error(error);
	g_assert_false(clawt_mount_exposes_sockets("", config, &error));
	g_assert_no_error(error);
	g_assert_false(clawt_mount_exposes_sockets(tree.sibling, config,
	                                           &error));
	g_assert_no_error(error);
	g_assert_false(clawt_mount_exposes_sockets(tree.clients, config,
	                                           &error));
	g_assert_no_error(error);

	g_assert_true(clawt_mount_exposes_sockets(tree.socket_dir, config,
	                                          &error));
	g_assert_error(error, CLAWT_ERROR, CLAWT_ERROR_MOUNT);
	g_clear_error(&error);

	slashed = g_strdup_printf("%s/", tree.socket_dir);
	g_assert_true(clawt_mount_exposes_sockets(slashed, config, &error));
	g_clear_error(&error);

	missing_dotdot = g_build_filename(tree.socket_dir, "no-such", "..",
	                                  NULL);
	g_assert_true(clawt_mount_exposes_sockets(missing_dotdot, config,
	                                          &error));
	g_clear_error(&error);

	one_socket = g_build_filename(tree.agent_sockets, "boxed.sock", NULL);
	g_assert_true(clawt_mount_exposes_sockets(one_socket, config, &error));
	g_clear_error(&error);

	g_assert_true(clawt_mount_exposes_sockets(tree.daemon_socket, config,
	                                          &error));
	g_clear_error(&error);

	clawt_mount_use_config_sockets(config);
	g_assert_true(clawt_mount_exposes_sockets(tree.runtime, NULL, &error));
	g_clear_error(&error);
	clawt_mount_use_config_sockets(NULL);
	g_assert_false(clawt_mount_exposes_sockets(tree.runtime, NULL, &error));
	g_assert_no_error(error);

	tree_teardown(&tree);
}

static void
test_helper_skips_volume_and_refuses_bind(void)
{
	Tree tree = { 0 };
	g_autoptr(ClawtConfig) config = NULL;
	g_autoptr(GError) error = NULL;
	g_autoptr(GPtrArray) mounts =
		g_ptr_array_new_with_free_func((GDestroyNotify)clawt_mount_free);
	ClawtMount *volume;
	ClawtMount *bad;

	tree_setup(&tree);
	config = load_own_mount(&tree, tree.sibling);

	volume = clawt_mount_new("myvol", "/mnt/vol");
	clawt_mount_set_mount_type(volume, CLAWT_MOUNT_VOLUME);
	g_ptr_array_add(mounts, volume);
	g_assert_true(clawt_mount_list_check_sockets(mounts, config, &error));
	g_assert_no_error(error);

	bad = clawt_mount_new(tree.runtime, "/mnt/run");
	g_ptr_array_add(mounts, bad);
	g_assert_false(clawt_mount_list_check_sockets(mounts, config, &error));
	g_assert_error(error, CLAWT_ERROR, CLAWT_ERROR_MOUNT);

	tree_teardown(&tree);
}

/*
 * agent-sockets replaced by a symlink to a sibling directory whose
 * basename is not agent-sockets. The directory and one socket file
 * under it are refused through both names. A sibling of the socket
 * directory is not.
 *
 * VENTURE #91. The child check used to recognise the guard by the
 * canonical path's suffix, so a link to alien-socks let the socket
 * file through.
 */
static void
test_symlinked_agent_sockets(void)
{
	Tree tree = { 0 };
	g_autoptr(ClawtConfig) config = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *alien = NULL;
	g_autofree gchar *sock_link = NULL;
	g_autofree gchar *sock_alien = NULL;

	tree_setup(&tree);

	alien = g_build_filename(tree.socket_dir, "alien-socks", NULL);
	g_assert_cmpint(g_mkdir(alien, 0700), ==, 0);
	g_assert_cmpint(g_rmdir(tree.agent_sockets), ==, 0);
	g_assert_cmpint(symlink("alien-socks", tree.agent_sockets), ==, 0);

	sock_link = g_build_filename(tree.agent_sockets, "x.sock", NULL);
	sock_alien = g_build_filename(alien, "x.sock", NULL);
	g_assert_true(g_file_set_contents(sock_alien, "sock", 4, NULL));

	config = load_own_mount(&tree, tree.sibling);

	g_assert_true(clawt_mount_exposes_sockets(sock_link, config, &error));
	g_assert_error(error, CLAWT_ERROR, CLAWT_ERROR_MOUNT);
	g_clear_error(&error);

	g_assert_true(clawt_mount_exposes_sockets(sock_alien, config, &error));
	g_assert_error(error, CLAWT_ERROR, CLAWT_ERROR_MOUNT);
	g_clear_error(&error);

	g_assert_true(clawt_mount_exposes_sockets(tree.agent_sockets, config,
	                                          &error));
	g_assert_error(error, CLAWT_ERROR, CLAWT_ERROR_MOUNT);
	g_clear_error(&error);

	g_assert_true(clawt_mount_exposes_sockets(alien, config, &error));
	g_assert_error(error, CLAWT_ERROR, CLAWT_ERROR_MOUNT);
	g_clear_error(&error);

	g_assert_false(clawt_mount_exposes_sockets(tree.sibling, config,
	                                           &error));
	g_assert_no_error(error);

	g_assert_false(clawt_mount_exposes_sockets(tree.clients, config,
	                                           &error));
	g_assert_no_error(error);

	tree_teardown(&tree);
}

/*
 * The daemon remembers its socket guards once, at start
 * (clawt_mount_use_config_sockets()), and clawt_mount_validate() then
 * asks with no config.  agent-sockets replaced afterwards by a link to a
 * directory outside the socket directory: the target, a file under it
 * and the target's parent are all refused, though the remembered guards
 * were canonicalised before the link existed. A sibling of the socket
 * directory that does not hold the target stays allowed.
 *
 * VENTURE #91, mongoose's check of the fix: the directory and its
 * parents were only caught through the remembered guards.
 */
static void
test_symlinked_agent_sockets_after_start(void)
{
	Tree tree = { 0 };
	g_autoptr(ClawtConfig) config = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *holder = NULL;
	g_autofree gchar *alien = NULL;
	g_autofree gchar *sock_alien = NULL;

	tree_setup(&tree);

	config = load_own_mount(&tree, tree.clients);
	clawt_mount_use_config_sockets(config);

	holder = g_build_filename(tree.base, "holder", NULL);
	alien = g_build_filename(holder, "alien-socks", NULL);
	g_assert_cmpint(g_mkdir_with_parents(alien, 0700), ==, 0);
	g_assert_cmpint(g_rmdir(tree.agent_sockets), ==, 0);
	g_assert_cmpint(symlink(alien, tree.agent_sockets), ==, 0);

	sock_alien = g_build_filename(alien, "x.sock", NULL);
	g_assert_true(g_file_set_contents(sock_alien, "sock", 4, NULL));

	g_assert_true(clawt_mount_exposes_sockets(alien, NULL, &error));
	g_assert_error(error, CLAWT_ERROR, CLAWT_ERROR_MOUNT);
	g_clear_error(&error);

	g_assert_true(clawt_mount_exposes_sockets(sock_alien, NULL, &error));
	g_assert_error(error, CLAWT_ERROR, CLAWT_ERROR_MOUNT);
	g_clear_error(&error);

	g_assert_true(clawt_mount_exposes_sockets(holder, NULL, &error));
	g_assert_error(error, CLAWT_ERROR, CLAWT_ERROR_MOUNT);
	g_clear_error(&error);

	g_assert_false(clawt_mount_exposes_sockets(tree.sibling, NULL,
	                                           &error));
	g_assert_no_error(error);

	clawt_mount_use_config_sockets(NULL);
	tree_teardown(&tree);
}

/*
 * The same for the display directory (VENTURE #116).  The daemon
 * remembers it with the socket guards at start; <state_dir>/displays
 * replaced afterwards by a link to a directory outside the socket
 * directory.  A config-less check of the target, of a password file
 * under it and of the target's parent is refused with the VNC-password
 * message, though the remembered guard was canonicalised before the
 * link existed.  A sibling of the socket directory stays allowed.
 *
 * Before the fix only the target's children were judged from the
 * display directory as it is now; the target itself and its parent
 * went through.
 */
static void
test_symlinked_display_root_after_start(void)
{
	Tree tree = { 0 };
	g_autoptr(ClawtConfig) config = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *displays = NULL;
	g_autofree gchar *holder = NULL;
	g_autofree gchar *alien = NULL;
	g_autofree gchar *desktop = NULL;
	g_autofree gchar *password = NULL;

	tree_setup(&tree);

	displays = g_build_filename(tree.state, "displays", NULL);
	g_assert_cmpint(g_mkdir_with_parents(displays, 0700), ==, 0);

	config = load_own_mount(&tree, tree.clients);
	clawt_mount_use_config_sockets(config);

	holder = g_build_filename(tree.base, "display-holder", NULL);
	alien = g_build_filename(holder, "alien-displays", NULL);
	g_assert_cmpint(g_mkdir_with_parents(alien, 0700), ==, 0);
	g_assert_cmpint(g_rmdir(displays), ==, 0);
	g_assert_cmpint(symlink(alien, displays), ==, 0);

	desktop = g_build_filename(alien, "boxed", NULL);
	password = g_build_filename(desktop, "vncpasswd", NULL);
	g_assert_cmpint(g_mkdir_with_parents(desktop, 0700), ==, 0);
	g_assert_true(g_file_set_contents(password, "secret", 6, NULL));

	g_assert_true(clawt_mount_exposes_sockets(alien, NULL, &error));
	g_assert_error(error, CLAWT_ERROR, CLAWT_ERROR_MOUNT);
	g_assert_nonnull(strstr(error->message, "VNC password"));
	g_clear_error(&error);

	g_assert_true(clawt_mount_exposes_sockets(password, NULL, &error));
	g_assert_error(error, CLAWT_ERROR, CLAWT_ERROR_MOUNT);
	g_assert_nonnull(strstr(error->message, "VNC password"));
	g_clear_error(&error);

	g_assert_true(clawt_mount_exposes_sockets(holder, NULL, &error));
	g_assert_error(error, CLAWT_ERROR, CLAWT_ERROR_MOUNT);
	g_assert_nonnull(strstr(error->message, "VNC password"));
	g_clear_error(&error);

	g_assert_false(clawt_mount_exposes_sockets(tree.sibling, NULL,
	                                           &error));
	g_assert_no_error(error);

	clawt_mount_use_config_sockets(NULL);
	tree_teardown(&tree);
}

/* ── VENTURE #90: servers the agent keeps in its own .mcp.json ─── */

/*
 * The workspace is the agent's own and writable, and the workspace
 * writer keeps every server not named clawtilla* as it finds it. So
 * whatever .mcp.json says is the agent's word, and the box builder binds
 * each server's command and every absolute argument. One that names the
 * socket directory, a socket, or a link to either must refuse the box.
 *
 * Every refused case below makes its target exist first. The unfixed
 * tree binds an existing path and skips a missing one, so a missing
 * target would pass there for the wrong reason.
 */

/* One agent with no mounts in @tree. */
static ClawtConfig *
load_plain(Tree *tree)
{
	g_autoptr(GError) error = NULL;
	g_autofree gchar *yaml = g_strdup_printf(
		"daemon:\n"
		"  state_dir: \"%s\"\n"
		"  socket: \"%s\"\n"
		"agents:\n"
		"  - id: boxed\n"
		"    workspace: \"%s\"\n",
		tree->state, tree->daemon_socket, tree->workspace);
	ClawtConfig *config = clawt_config_load_from_string(yaml, &error);

	g_assert_no_error(error);
	g_assert_nonnull(config);

	return config;
}

/*
 * The workspace's .mcp.json with the clawtilla server the writer makes
 * and one server of the agent's own, "mine", run as @command with @arg
 * as its only argument (none when %NULL).
 */
static void
write_mcp(Tree *tree, const gchar *command, const gchar *arg)
{
	g_autofree gchar *path = g_build_filename(tree->workspace, ".mcp.json",
	                                          NULL);
	g_autofree gchar *args = arg != NULL
		? g_strdup_printf("[\"%s\"]", arg) : g_strdup("[]");
	g_autofree gchar *text = g_strdup_printf(
		"{\"mcpServers\": {"
		"\"clawtilla\": {\"command\": \"/usr/bin/true\", \"args\": []},"
		"\"mine\": {\"command\": \"%s\", \"args\": %s}}}",
		command, args);

	g_assert_true(g_file_set_contents(path, text, -1, NULL));
}

/* A regular file standing in for a socket: the check is by path. */
static gchar *
stand_in(const gchar *dir, const gchar *name)
{
	gchar *path = g_build_filename(dir, name, NULL);

	g_assert_true(g_file_set_contents(path, "", 0, NULL));
	return path;
}

/*
 * Builds the box for "boxed" with the .mcp.json already written. It
 * must fail with CLAWT_ERROR_CONFINEMENT and name the server. On the
 * unfixed tree it is built, and the test log says where in the argv
 * @exposed (the canonical path a bind would name) is bound.
 */
static void
assert_mcp_box_refused(Tree *tree, const gchar *exposed)
{
	g_autoptr(ClawtConfig) config = load_plain(tree);
	g_autoptr(GError) error = NULL;
	g_autoptr(ClawtSandbox) sandbox = NULL;
	g_auto(GStrv) wrapped = NULL;
	const gchar *argv[] = { "true", NULL };

	sandbox = clawt_agent_confine_build(clawt_config_get_agent(config,
	                                                           "boxed"),
	                                    tree->state, NULL, NULL, NULL,
	                                    &error);

	if (sandbox != NULL) {
		wrapped = clawt_sandbox_wrap_argv(sandbox, argv);
		g_test_message("built; --ro-bind %s at %d", exposed,
		               find_pair(wrapped, "--ro-bind", exposed));
	}

	g_assert_null(sandbox);
	g_assert_error(error, CLAWT_ERROR, CLAWT_ERROR_CONFINEMENT);
	g_assert_nonnull(strstr(error->message, "'mine'"));
}

/* (a) An argument that is the socket directory. */
static void
test_mcp_arg_socket_dir(void)
{
	Tree tree = { 0 };

	tree_setup(&tree);
	write_mcp(&tree, "/usr/bin/true", tree.socket_dir);
	assert_mcp_box_refused(&tree, tree.socket_dir);
	tree_teardown(&tree);
}

/*
 * An argument that is an ancestor of the socket directory, the runtime
 * directory itself, the way #77 was a mount of it.
 */
static void
test_mcp_arg_runtime_dir(void)
{
	Tree tree = { 0 };

	tree_setup(&tree);
	write_mcp(&tree, "/usr/bin/true", tree.runtime);
	assert_mcp_box_refused(&tree, tree.runtime);
	tree_teardown(&tree);
}

/* (b) An argument that is a socket file: daemon.sock, an agent socket. */
static void
test_mcp_arg_socket_file(void)
{
	Tree tree = { 0 };
	g_autofree gchar *daemon_sock = NULL;

	tree_setup(&tree);
	daemon_sock = stand_in(tree.socket_dir, "daemon.sock");
	write_mcp(&tree, "/usr/bin/true", daemon_sock);
	assert_mcp_box_refused(&tree, daemon_sock);
	tree_teardown(&tree);
}

static void
test_mcp_arg_agent_socket(void)
{
	Tree tree = { 0 };
	g_autofree gchar *other = NULL;

	tree_setup(&tree);
	other = stand_in(tree.agent_sockets, "someone-else.sock");
	write_mcp(&tree, "/usr/bin/true", other);
	assert_mcp_box_refused(&tree, other);
	tree_teardown(&tree);
}

/* (c) The command itself is the socket directory, or a socket file. */
static void
test_mcp_command_socket_dir(void)
{
	Tree tree = { 0 };

	tree_setup(&tree);
	write_mcp(&tree, tree.socket_dir, NULL);
	assert_mcp_box_refused(&tree, tree.socket_dir);
	tree_teardown(&tree);
}

static void
test_mcp_command_socket_file(void)
{
	Tree tree = { 0 };
	g_autofree gchar *daemon_sock = NULL;

	tree_setup(&tree);
	daemon_sock = stand_in(tree.socket_dir, "daemon.sock");
	write_mcp(&tree, daemon_sock, NULL);
	assert_mcp_box_refused(&tree, daemon_sock);
	tree_teardown(&tree);
}

/*
 * (d) A symlink the agent made in its own workspace, pointing at the
 * socket directory, given as the argument. The sandbox's predicate
 * resolves the link outside the workspace, so the unfixed tree binds
 * what it resolves to: the socket directory itself.
 */
static void
test_mcp_arg_symlink_in_workspace(void)
{
	Tree tree = { 0 };
	g_autofree gchar *link = NULL;

	tree_setup(&tree);
	link = g_build_filename(tree.workspace, "harmless", NULL);
	g_assert_cmpint(symlink(tree.socket_dir, link), ==, 0);
	write_mcp(&tree, "/usr/bin/true", link);
	assert_mcp_box_refused(&tree, tree.socket_dir);
	tree_teardown(&tree);
}

/*
 * The same, for the command: a link in the workspace named as the
 * program, pointing at an agent socket.
 */
static void
test_mcp_command_symlink_in_workspace(void)
{
	Tree tree = { 0 };
	g_autofree gchar *other = NULL;
	g_autofree gchar *link = NULL;

	tree_setup(&tree);
	other = stand_in(tree.agent_sockets, "someone-else.sock");
	link = g_build_filename(tree.workspace, "server", NULL);
	g_assert_cmpint(symlink(other, link), ==, 0);
	write_mcp(&tree, link, NULL);
	assert_mcp_box_refused(&tree, other);
	tree_teardown(&tree);
}

/*
 * What grant_program() reaches on its own: a script outside the
 * workspace whose #! names a file in agent-sockets/. The interpreter is
 * bound as a program, so it is asked too.
 */
static void
test_mcp_interpreter_is_a_socket(void)
{
	Tree tree = { 0 };
	g_autofree gchar *other = NULL;
	g_autofree gchar *script = NULL;
	g_autofree gchar *text = NULL;

	tree_setup(&tree);
	other = stand_in(tree.agent_sockets, "someone-else.sock");
	g_assert_cmpint(g_chmod(other, 0700), ==, 0);
	script = g_build_filename(tree.workspace, "server.sh", NULL);
	text = g_strdup_printf("#!%s\n", other);
	g_assert_true(g_file_set_contents(script, text, -1, NULL));
	g_assert_cmpint(g_chmod(script, 0700), ==, 0);
	write_mcp(&tree, script, NULL);
	assert_mcp_box_refused(&tree, other);
	tree_teardown(&tree);
}

/*
 * An agent socket that does not exist yet is refused all the same: it
 * would be bound the start after it appears. The unfixed tree passes
 * this case by skipping the missing path, so it guards the order of the
 * checks in grant() rather than proving the hole.
 */
static void
test_mcp_arg_missing_agent_socket(void)
{
	Tree tree = { 0 };
	g_autofree gchar *later = NULL;

	tree_setup(&tree);
	later = g_build_filename(tree.agent_sockets, "later.sock", NULL);
	write_mcp(&tree, "/usr/bin/true", later);
	assert_mcp_box_refused(&tree, later);
	tree_teardown(&tree);
}

/*
 * (e) A server of the agent's own that names nothing of the daemon's
 * still confines: its program and its file argument are bound, and the
 * runtime directory's sibling is no reason to refuse.
 */
static void
test_mcp_benign_server_confines(void)
{
	Tree tree = { 0 };
	g_autoptr(ClawtConfig) config = NULL;
	g_autoptr(GError) error = NULL;
	g_autoptr(ClawtSandbox) sandbox = NULL;
	g_auto(GStrv) wrapped = NULL;
	g_autofree gchar *program = NULL;
	g_autofree gchar *path = NULL;
	g_autofree gchar *text = NULL;
	g_autofree gchar *yaml = NULL;
	const gchar *argv[] = { "true", NULL };

	tree_setup(&tree);
	program = stand_in(tree.base, "my-server");
	g_assert_cmpint(g_chmod(program, 0700), ==, 0);

	path = g_build_filename(tree.workspace, ".mcp.json", NULL);
	text = g_strdup_printf(
		"{\"mcpServers\": {\"mine\": {\"command\": \"%s\", "
		"\"args\": [\"--dir\", \"%s\"]}}}",
		program, tree.sibling);
	g_assert_true(g_file_set_contents(path, text, -1, NULL));

	/* Outside the workspace, so the operator names them (VENTURE #972). */
	yaml = g_strdup_printf(
		"daemon:\n"
		"  state_dir: \"%s\"\n"
		"  socket: \"%s\"\n"
		"agents:\n"
		"  - id: boxed\n"
		"    workspace: \"%s\"\n"
		"    runtime:\n"
		"      confine_paths: [\"%s\", \"%s\"]\n",
		tree.state, tree.daemon_socket, tree.workspace, program,
		tree.sibling);
	config = clawt_config_load_from_string(yaml, &error);
	g_assert_no_error(error);
	sandbox = clawt_agent_confine_build(clawt_config_get_agent(config,
	                                                           "boxed"),
	                                    tree.state, NULL, NULL, NULL,
	                                    &error);
	g_assert_no_error(error);
	g_assert_nonnull(sandbox);

	wrapped = clawt_sandbox_wrap_argv(sandbox, argv);
	g_assert_cmpint(find_pair(wrapped, "--ro-bind", program), >=, 0);
	g_assert_cmpint(find_pair(wrapped, "--ro-bind", tree.sibling), >=, 0);
	g_assert_cmpint(find_pair(wrapped, "--ro-bind", tree.socket_dir), <, 0);
	g_assert_cmpint(find_pair(wrapped, "--ro-bind", tree.runtime), <, 0);

	tree_teardown(&tree);
}

/*
 * The daemon's own servers name the agent's own socket after --socket.
 * That exact path is in the sockets the daemon grants, so it is not a
 * refusal: the box is built and binds it writable. Another agent's
 * socket in the same .mcp.json is still refused. On the unfixed tree
 * the first half passes and the second does not.
 */
static void
test_mcp_own_socket_is_not_refused(void)
{
	Tree tree = { 0 };
	g_autoptr(ClawtConfig) config = NULL;
	g_autoptr(GError) error = NULL;
	g_autoptr(ClawtSandbox) sandbox = NULL;
	g_autoptr(ClawtSandbox) refused = NULL;
	g_auto(GStrv) wrapped = NULL;
	g_autofree gchar *own = NULL;
	g_autofree gchar *other = NULL;
	g_autofree gchar *path = NULL;
	g_autofree gchar *text = NULL;
	const gchar *sockets[2];
	const gchar *argv[] = { "true", NULL };

	tree_setup(&tree);
	own = stand_in(tree.agent_sockets, "boxed.sock");
	sockets[0] = own;
	sockets[1] = NULL;

	path = g_build_filename(tree.workspace, ".mcp.json", NULL);
	text = g_strdup_printf(
		"{\"mcpServers\": {\"clawtilla\": {\"command\": "
		"\"/usr/bin/true\", \"args\": [\"--agent\", \"boxed\", "
		"\"--socket\", \"%s\"]}}}",
		own);
	g_assert_true(g_file_set_contents(path, text, -1, NULL));

	config = load_plain(&tree);
	sandbox = clawt_agent_confine_build(clawt_config_get_agent(config,
	                                                           "boxed"),
	                                    tree.state, NULL, sockets, NULL,
	                                    &error);
	g_assert_no_error(error);
	g_assert_nonnull(sandbox);

	wrapped = clawt_sandbox_wrap_argv(sandbox, argv);
	g_assert_cmpint(find_pair(wrapped, "--bind", own), >=, 0);
	g_assert_cmpint(find_pair(wrapped, "--ro-bind", tree.agent_sockets),
	                <, 0);

	/* Another agent's socket beside it is not the agent's own. */
	other = stand_in(tree.agent_sockets, "someone-else.sock");
	g_free(text);
	text = g_strdup_printf(
		"{\"mcpServers\": {\"mine\": {\"command\": "
		"\"/usr/bin/true\", \"args\": [\"%s\", \"%s\"]}}}",
		own, other);
	g_assert_true(g_file_set_contents(path, text, -1, NULL));

	refused = clawt_agent_confine_build(clawt_config_get_agent(config,
	                                                           "boxed"),
	                                    tree.state, NULL, sockets, NULL,
	                                    &error);
	g_assert_null(refused);
	g_assert_error(error, CLAWT_ERROR, CLAWT_ERROR_CONFINEMENT);
	g_assert_nonnull(strstr(error->message, "argument 1"));

	tree_teardown(&tree);
}

/* ── VENTURE #92: account config_dir and connector token_file ──── */

/*
 * grant() already asks clawt_mount_exposes_sockets() of both paths
 * (VENTURE #90). These cases are the config side: validation has to
 * name the key, and the box has to come back CLAWT_ERROR_CONFINEMENT
 * rather than a bind of the socket. The tree is the temp one above.
 * Nothing here uses the live runtime directory.
 */

/* A pathname socket. The fd is closed; the inode stays. */
static void
bind_unix_socket(const gchar *path)
{
	struct sockaddr_un address;
	gint fd;
	gsize length;

	length = strlen(path);
	g_assert_cmpuint(length, <, sizeof(address.sun_path));

	fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
	g_assert_cmpint(fd, >=, 0);
	memset(&address, 0, sizeof(address));
	address.sun_family = AF_UNIX;
	memcpy(address.sun_path, path, length);
	g_assert_cmpint(bind(fd, (struct sockaddr *)&address,
	                     (socklen_t)(G_STRUCT_OFFSET(struct sockaddr_un,
	                                                 sun_path) + length)),
	                ==, 0);
	g_assert_cmpint(g_chmod(path, 0600), ==, 0);
	g_assert_cmpint(close(fd), ==, 0);
}

static ClawtConfig *
load_account(Tree *tree, const gchar *config_dir)
{
	g_autoptr(GError) error = NULL;
	g_autofree gchar *yaml = g_strdup_printf(
		"daemon:\n"
		"  state_dir: \"%s\"\n"
		"  socket: \"%s\"\n"
		"accounts:\n"
		"  - id: work\n"
		"    provider: claude-code\n"
		"    config_dir: \"%s\"\n"
		"agents:\n"
		"  - id: boxed\n"
		"    workspace: \"%s\"\n"
		"    model:\n"
		"      provider: claude-code\n"
		"      account: work\n",
		tree->state, tree->daemon_socket, config_dir, tree->workspace);
	ClawtConfig *config = clawt_config_load_from_string(yaml, &error);

	g_assert_no_error(error);
	g_assert_nonnull(config);

	return config;
}

static ClawtConfig *
load_token(Tree *tree, const gchar *token_file)
{
	g_autoptr(GError) error = NULL;
	g_autofree gchar *secrets = g_build_filename(tree->base, "secrets",
	                                             NULL);
	g_autofree gchar *yaml = NULL;
	ClawtConfig *config;

	g_assert_cmpint(g_mkdir_with_parents(secrets, 0700), ==, 0);
	yaml = g_strdup_printf(
		"daemon:\n"
		"  state_dir: \"%s\"\n"
		"  socket: \"%s\"\n"
		"secrets:\n"
		"  dir: \"%s\"\n"
		"integrations:\n"
		"  - name: work\n"
		"    type: connector\n"
		"    provider: bearer\n"
		"    url: \"http://127.0.0.1:9/mcp\"\n"
		"    token_file: \"%s\"\n"
		"    scope: selected\n"
		"    agents: [boxed]\n"
		"agents:\n"
		"  - id: boxed\n"
		"    workspace: \"%s\"\n",
		tree->state, tree->daemon_socket, secrets, token_file,
		tree->workspace);
	config = clawt_config_load_from_string(yaml, &error);
	g_assert_no_error(error);
	g_assert_nonnull(config);

	return config;
}

/*
 * accounts.work.config_dir is the socket directory. Validation names
 * the key, and the box is not built.
 */
static void
test_account_config_dir_is_socket_dir(void)
{
	Tree tree = { 0 };
	g_autoptr(ClawtConfig) config = NULL;
	g_autoptr(GError) error = NULL;
	g_autoptr(ClawtSandbox) sandbox = NULL;
	const gchar *key = "accounts.work.config_dir";
	ClawtAgentConfig *agent;

	tree_setup(&tree);
	config = load_account(&tree, tree.socket_dir);
	agent = clawt_config_get_agent(config, "boxed");

	g_assert_false(clawt_config_validate(config, &error));
	g_assert_error(error, CLAWT_ERROR, CLAWT_ERROR_CONFIG_INVALID);
	g_assert_nonnull(strstr(error->message, key));
	g_assert_true(warnings_mention(config, key));
	g_assert_true(clawt_agent_config_is_shadow(agent));
	g_assert_nonnull(strstr(clawt_agent_config_get_shadow_reason(agent),
	                        key));
	g_clear_error(&error);

	sandbox = clawt_agent_confine_build(agent, tree.state, NULL, NULL,
	                                    NULL, &error);
	g_assert_null(sandbox);
	g_assert_error(error, CLAWT_ERROR, CLAWT_ERROR_CONFINEMENT);

	tree_teardown(&tree);
}

/*
 * integrations.work.token_file is a real AF_UNIX socket at the daemon
 * socket's path. Same two refusals.
 */
static void
test_connector_token_file_is_socket(void)
{
	Tree tree = { 0 };
	g_autoptr(ClawtConfig) config = NULL;
	g_autoptr(GError) error = NULL;
	g_autoptr(ClawtSandbox) sandbox = NULL;
	const gchar *key = "integrations.work.token_file";
	ClawtAgentConfig *agent;

	tree_setup(&tree);
	bind_unix_socket(tree.daemon_socket);
	config = load_token(&tree, tree.daemon_socket);
	agent = clawt_config_get_agent(config, "boxed");

	g_assert_false(clawt_config_validate(config, &error));
	g_assert_error(error, CLAWT_ERROR, CLAWT_ERROR_CONFIG_INVALID);
	g_assert_nonnull(strstr(error->message, key));
	g_assert_true(warnings_mention(config, key));
	g_assert_true(clawt_agent_config_is_shadow(agent));
	g_assert_nonnull(strstr(clawt_agent_config_get_shadow_reason(agent),
	                        key));
	g_clear_error(&error);

	sandbox = clawt_agent_confine_build(agent, tree.state, NULL, NULL,
	                                    NULL, &error);
	g_assert_null(sandbox);
	g_assert_error(error, CLAWT_ERROR, CLAWT_ERROR_CONFINEMENT);

	tree_teardown(&tree);
}

/*
 * A login directory that is not the runtime tree: the box is built, with
 * the agent's own copy at its path and never the live one (VENTURE #973).
 */
static void
test_account_config_dir_normal(void)
{
	Tree tree = { 0 };
	g_autoptr(ClawtConfig) config = NULL;
	g_autoptr(GError) error = NULL;
	g_autoptr(ClawtSandbox) sandbox = NULL;
	g_auto(GStrv) wrapped = NULL;
	g_autofree gchar *login = NULL;
	g_autofree gchar *mine = NULL;
	const gchar *argv[] = { "true", NULL };
	ClawtAgentConfig *agent;

	tree_setup(&tree);
	login = g_build_filename(tree.base, "login", NULL);
	g_assert_cmpint(g_mkdir_with_parents(login, 0700), ==, 0);
	config = load_account(&tree, login);
	agent = clawt_config_get_agent(config, "boxed");

	g_assert_true(clawt_config_validate(config, &error));
	g_assert_no_error(error);
	g_assert_false(clawt_agent_config_is_shadow(agent));
	g_assert_false(warnings_mention(config, "accounts.work.config_dir"));

	{
		g_autoptr(ClawtLoginPlan) plan = clawt_login_plan_new(agent);

		g_assert_true(clawt_login_plan_prepare(plan, &error));
		g_assert_no_error(error);
		mine = clawt_login_private_path(config, "boxed", 0, login);
	}

	sandbox = clawt_agent_confine_build(agent, tree.state, NULL, NULL,
	                                    NULL, &error);
	g_assert_no_error(error);
	g_assert_nonnull(sandbox);
	wrapped = clawt_sandbox_wrap_argv(sandbox, argv);
	g_assert_cmpint(find_pair(wrapped, "--bind", login), <, 0);
	g_assert_cmpint(find_pair(wrapped, "--bind", mine), >=, 0);
	g_assert_cmpstr(wrapped[find_pair(wrapped, "--bind", mine) + 2], ==,
	                login);
	g_assert_cmpint(find_pair(wrapped, "--bind", tree.socket_dir), <, 0);
	g_assert_cmpint(find_pair(wrapped, "--ro-bind", tree.socket_dir), <, 0);

	tree_teardown(&tree);
}

/* A regular token file outside the socket tree is granted read-only. */
static void
test_connector_token_file_normal(void)
{
	Tree tree = { 0 };
	g_autoptr(ClawtConfig) config = NULL;
	g_autoptr(GError) error = NULL;
	g_autoptr(ClawtSandbox) sandbox = NULL;
	g_auto(GStrv) wrapped = NULL;
	g_autofree gchar *token = NULL;
	const gchar *argv[] = { "true", NULL };
	ClawtAgentConfig *agent;

	tree_setup(&tree);
	token = g_build_filename(tree.base, "cred.json", NULL);
	g_assert_true(g_file_set_contents(token, "t", -1, NULL));
	g_assert_cmpint(g_chmod(token, 0600), ==, 0);
	config = load_token(&tree, token);
	agent = clawt_config_get_agent(config, "boxed");

	g_assert_true(clawt_config_validate(config, &error));
	g_assert_no_error(error);
	g_assert_false(clawt_agent_config_is_shadow(agent));
	g_assert_false(warnings_mention(config,
	                                "integrations.work.token_file"));

	sandbox = clawt_agent_confine_build(agent, tree.state, NULL, NULL,
	                                    NULL, &error);
	g_assert_no_error(error);
	g_assert_nonnull(sandbox);
	wrapped = clawt_sandbox_wrap_argv(sandbox, argv);
	g_assert_cmpint(find_pair(wrapped, "--ro-bind", token), >=, 0);
	g_assert_cmpint(find_pair(wrapped, "--ro-bind", tree.daemon_socket),
	                <, 0);
	g_assert_cmpint(find_pair(wrapped, "--bind", tree.socket_dir), <, 0);

	tree_teardown(&tree);
}

/*
 * The shared instance's token_file shadowed the agent at load.
 * clawt_agent_config_revalidate() is what `agent set` runs, and it
 * has to keep that shadow and the same key (VENTURE #92).
 */
static void
test_revalidate_keeps_shared_token_shadow(void)
{
	Tree tree = { 0 };
	g_autoptr(ClawtConfig) config = NULL;
	const gchar *key = "integrations.work.token_file";
	ClawtAgentConfig *agent;

	tree_setup(&tree);
	bind_unix_socket(tree.daemon_socket);
	config = load_token(&tree, tree.daemon_socket);
	agent = clawt_config_get_agent(config, "boxed");

	g_assert_true(clawt_agent_config_is_shadow(agent));
	g_assert_nonnull(strstr(clawt_agent_config_get_shadow_reason(agent),
	                        key));
	g_assert_false(clawt_agent_config_revalidate(agent));
	g_assert_true(clawt_agent_config_is_shadow(agent));
	g_assert_nonnull(strstr(clawt_agent_config_get_shadow_reason(agent),
	                        key));

	tree_teardown(&tree);
}

/*
 * `agent set <id> integrations.connector.token_file <socket>` writes
 * the inline block and revalidates. The agent has to come back a
 * shadow naming that key.
 */
static void
test_revalidate_shadows_inline_token_file(void)
{
	Tree tree = { 0 };
	g_autoptr(ClawtConfig) config = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *yaml = NULL;
	const gchar *key = "agents.boxed.integrations.connector.token_file";
	ClawtAgentConfig *agent;

	tree_setup(&tree);
	bind_unix_socket(tree.daemon_socket);
	yaml = g_strdup_printf(
		"daemon:\n"
		"  state_dir: \"%s\"\n"
		"  socket: \"%s\"\n"
		"agents:\n"
		"  - id: boxed\n"
		"    workspace: \"%s\"\n"
		"    integrations:\n"
		"      connector:\n"
		"        enabled: true\n",
		tree.state, tree.daemon_socket, tree.workspace);
	config = clawt_config_load_from_string(yaml, &error);
	g_assert_no_error(error);
	g_assert_nonnull(config);
	agent = clawt_config_get_agent(config, "boxed");
	g_assert_false(clawt_agent_config_is_shadow(agent));
	g_assert_true(clawt_agent_config_set_string(
		agent, "integrations.connector.token_file", tree.daemon_socket));
	g_assert_false(clawt_agent_config_revalidate(agent));
	g_assert_true(clawt_agent_config_is_shadow(agent));
	g_assert_nonnull(strstr(clawt_agent_config_get_shadow_reason(agent),
	                        key));

	tree_teardown(&tree);
}

/* A regular token file stays a running agent across revalidate. */
static void
test_revalidate_keeps_normal_token_file(void)
{
	Tree tree = { 0 };
	g_autoptr(ClawtConfig) config = NULL;
	g_autofree gchar *token = NULL;
	ClawtAgentConfig *agent;

	tree_setup(&tree);
	token = g_build_filename(tree.base, "cred.json", NULL);
	g_assert_true(g_file_set_contents(token, "t", -1, NULL));
	g_assert_cmpint(g_chmod(token, 0600), ==, 0);
	config = load_token(&tree, token);
	agent = clawt_config_get_agent(config, "boxed");

	g_assert_false(clawt_agent_config_is_shadow(agent));
	g_assert_true(clawt_agent_config_revalidate(agent));
	g_assert_false(clawt_agent_config_is_shadow(agent));

	tree_teardown(&tree);
}

/*
 * VENTURE #124. A VM's console password is a file under
 * $XDG_DATA_HOME/clawtilla/vms/<id>/, and libvirt's session domain XML,
 * which carries passwd=, is under $XDG_CONFIG_HOME/libvirt/qemu.
 * Mounting either directory, a parent, or a path inside it puts another
 * guest's password in the box. A sibling of vms/ does not. The check
 * does not need a fleet config: the files live in the user directories
 * whether or not one was handed in.
 *
 * Fails on 50c450b6. That tree refuses the display directory and the
 * sockets, and neither of these.
 */
static void
test_vm_vnc_password_dirs(void)
{
	Tree tree = { 0 };
	g_autoptr(ClawtConfig) config = NULL;
	g_autoptr(GError) error = NULL;
	g_autoptr(ClawtMount) mount = NULL;
	g_autofree gchar *share = NULL;
	g_autofree gchar *vms = NULL;
	g_autofree gchar *id_dir = NULL;
	g_autofree gchar *password = NULL;
	g_autofree gchar *sibling = NULL;
	g_autofree gchar *qemu = NULL;
	g_autofree gchar *link = NULL;
	const gchar *data;
	const gchar *config_dir;

	g_assert_nonnull(xdg_home);
	g_assert_true(g_str_has_prefix(g_get_home_dir(), xdg_home));

	data = g_get_user_data_dir();
	config_dir = g_get_user_config_dir();
	g_assert_true(g_str_has_prefix(data, xdg_home));
	g_assert_true(g_str_has_prefix(config_dir, xdg_home));

	share = g_build_filename(data, "clawtilla", NULL);
	vms = g_build_filename(share, "vms", NULL);
	id_dir = g_build_filename(vms, "boxed", NULL);
	password = g_build_filename(id_dir, "vnc-password", NULL);
	sibling = g_build_filename(share, "not-vms", NULL);
	qemu = g_build_filename(config_dir, "libvirt", "qemu", NULL);
	link = g_build_filename(xdg_home, "link-to-vms", NULL);

	g_assert_cmpint(g_mkdir_with_parents(id_dir, 0700), ==, 0);
	g_assert_cmpint(g_mkdir_with_parents(qemu, 0700), ==, 0);
	g_assert_cmpint(g_mkdir_with_parents(sibling, 0700), ==, 0);
	g_assert_true(g_file_set_contents(password, "secret", -1, NULL));
	g_assert_cmpint(symlink(vms, link), ==, 0);

	g_assert_true(clawt_mount_exposes_sockets(id_dir, NULL, &error));
	g_assert_error(error, CLAWT_ERROR, CLAWT_ERROR_MOUNT);
	g_assert_nonnull(strstr(error->message, "VNC password"));
	g_clear_error(&error);

	g_assert_true(clawt_mount_exposes_sockets(vms, NULL, &error));
	g_assert_nonnull(strstr(error->message, "VNC password"));
	g_clear_error(&error);

	g_assert_true(clawt_mount_exposes_sockets(password, NULL, &error));
	g_assert_nonnull(strstr(error->message, "VNC password"));
	g_clear_error(&error);

	/* ~/.local/share/clawtilla, the parent of vms/. */
	g_assert_true(clawt_mount_exposes_sockets(share, NULL, &error));
	g_assert_nonnull(strstr(error->message, "VNC password"));
	g_clear_error(&error);

	g_assert_true(clawt_mount_exposes_sockets(qemu, NULL, &error));
	g_assert_nonnull(strstr(error->message, "VNC password"));
	g_clear_error(&error);

	/* ~/.config, the ancestor of libvirt/qemu. */
	g_assert_true(clawt_mount_exposes_sockets(config_dir, NULL, &error));
	g_assert_nonnull(strstr(error->message, "VNC password"));
	g_clear_error(&error);

	g_assert_true(clawt_mount_exposes_sockets(link, NULL, &error));
	g_assert_nonnull(strstr(error->message, "VNC password"));
	g_clear_error(&error);

	g_assert_false(clawt_mount_exposes_sockets(sibling, NULL, &error));
	g_assert_no_error(error);

	/*
	 * clawt_mount_validate() asks with no ClawtConfig. It does that
	 * once the daemon has published its socket directories. The VM
	 * directories are not those remembered paths.
	 */
	tree_setup(&tree);
	config = load_own_mount(&tree, sibling);
	clawt_mount_use_config_sockets(config);

	g_assert_true(clawt_mount_exposes_sockets(id_dir, config, &error));
	g_assert_nonnull(strstr(error->message, "VNC password"));
	g_clear_error(&error);

	g_assert_false(clawt_mount_exposes_sockets(sibling, config, &error));
	g_assert_no_error(error);

	mount = clawt_mount_new(vms, "/mnt/vms");
	g_assert_false(clawt_mount_validate(mount, &error));
	g_assert_error(error, CLAWT_ERROR, CLAWT_ERROR_MOUNT);
	g_assert_nonnull(strstr(error->message, "VNC password"));
	g_clear_error(&error);

	clawt_mount_use_config_sockets(NULL);
	g_assert_true(clawt_mount_exposes_sockets(qemu, NULL, &error));
	g_assert_nonnull(strstr(error->message, "VNC password"));
	g_clear_error(&error);

	tree_teardown(&tree);
}

/*
 * VENTURE #124 follow-up. libvirt's session daemon writes each running
 * domain's status XML, passwd= included, under
 * $XDG_RUNTIME_DIR/libvirt/qemu/run. The qemu directory, a path inside
 * it, its parent libvirt/ and a symlink to that parent are refused. A
 * sibling of libvirt/ is not. The path is read on every call, so a
 * runtime directory named after the first check is refused too.
 *
 * Fails on 9c835487, which accepts all of these.
 */
static void
test_libvirt_runtime_dir(void)
{
	g_autoptr(GError) error = NULL;
	g_autofree gchar *libvirt = NULL;
	g_autofree gchar *qemu = NULL;
	g_autofree gchar *run = NULL;
	g_autofree gchar *status = NULL;
	g_autofree gchar *sibling = NULL;
	g_autofree gchar *link = NULL;
	g_autofree gchar *later = NULL;
	g_autofree gchar *later_qemu = NULL;

	g_assert_nonnull(xdg_stand_in);
	g_assert_cmpstr(g_get_user_runtime_dir(), ==, xdg_stand_in);

	libvirt = g_build_filename(xdg_stand_in, "libvirt", NULL);
	qemu = g_build_filename(libvirt, "qemu", NULL);
	run = g_build_filename(qemu, "run", NULL);
	status = g_build_filename(run, "boxed.xml", NULL);
	sibling = g_build_filename(xdg_stand_in, "not-libvirt", NULL);
	link = g_build_filename(xdg_home, "link-to-libvirt", NULL);

	g_assert_cmpint(g_mkdir_with_parents(run, 0700), ==, 0);
	g_assert_cmpint(g_mkdir_with_parents(sibling, 0700), ==, 0);
	g_assert_true(g_file_set_contents(status, "secret", -1, NULL));
	g_assert_cmpint(symlink(libvirt, link), ==, 0);

	g_assert_true(clawt_mount_exposes_sockets(run, NULL, &error));
	g_assert_error(error, CLAWT_ERROR, CLAWT_ERROR_MOUNT);
	g_assert_nonnull(strstr(error->message, "VNC password"));
	g_clear_error(&error);

	g_assert_true(clawt_mount_exposes_sockets(status, NULL, &error));
	g_assert_nonnull(strstr(error->message, "VNC password"));
	g_clear_error(&error);

	g_assert_true(clawt_mount_exposes_sockets(qemu, NULL, &error));
	g_assert_nonnull(strstr(error->message, "VNC password"));
	g_clear_error(&error);

	g_assert_true(clawt_mount_exposes_sockets(libvirt, NULL, &error));
	g_assert_nonnull(strstr(error->message, "VNC password"));
	g_clear_error(&error);

	g_assert_true(clawt_mount_exposes_sockets(link, NULL, &error));
	g_assert_nonnull(strstr(error->message, "VNC password"));
	g_clear_error(&error);

	g_assert_false(clawt_mount_exposes_sockets(sibling, NULL, &error));
	g_assert_no_error(error);

	later = g_build_filename(xdg_home, "later-run", NULL);
	later_qemu = g_build_filename(later, "libvirt", "qemu", NULL);
	g_assert_cmpint(g_mkdir_with_parents(later_qemu, 0700), ==, 0);
	g_setenv("XDG_RUNTIME_DIR", later, TRUE);

	g_assert_true(clawt_mount_exposes_sockets(later_qemu, NULL, &error));
	g_assert_nonnull(strstr(error->message, "VNC password"));
	g_clear_error(&error);

	g_setenv("XDG_RUNTIME_DIR", xdg_stand_in, TRUE);
}

int
main(int argc, char *argv[])
{
	gchar *made = g_dir_make_tmp("clawt-xdg-XXXXXX", NULL);
	g_autofree gchar *data_home = NULL;
	g_autofree gchar *config_home = NULL;
	gint rc;

	/*
	 * The stand-in has to exist before g_test_init(), which is the
	 * first thing that can ask GLib for the runtime directory. It is
	 * removed after the run: make test fails the suite that leaves a
	 * directory under its TMPDIR.
	 *
	 * HOME and the XDG base dirs too. GLib caches g_get_user_data_dir()
	 * and g_get_user_config_dir() on first use, and the VM password
	 * guards read those. A setenv() afterwards would not move them,
	 * and the real home must not be the tree under test.
	 */
	xdg_stand_in = g_build_filename(made, "run", NULL);
	xdg_home = g_build_filename(made, "home", NULL);
	data_home = g_build_filename(xdg_home, ".local", "share", NULL);
	config_home = g_build_filename(xdg_home, ".config", NULL);
	g_assert_cmpint(g_mkdir_with_parents(xdg_stand_in, 0700), ==, 0);
	g_assert_cmpint(g_mkdir_with_parents(data_home, 0700), ==, 0);
	g_assert_cmpint(g_mkdir_with_parents(config_home, 0700), ==, 0);
	g_setenv("HOME", xdg_home, TRUE);
	g_setenv("XDG_DATA_HOME", data_home, TRUE);
	g_setenv("XDG_CONFIG_HOME", config_home, TRUE);
	g_setenv("XDG_RUNTIME_DIR", xdg_stand_in, TRUE);

	g_test_init(&argc, &argv, NULL);

	g_test_add_func("/confine-mounts/validate-runtime-dir",
	                test_validate_refuses_runtime_dir);
	g_test_add_func("/confine-mounts/validate-runtime-parent",
	                test_validate_refuses_runtime_parent);
	g_test_add_func("/confine-mounts/validate-root",
	                test_validate_refuses_root);
	g_test_add_func("/confine-mounts/validate-symlink-to-parent",
	                test_validate_refuses_symlink_to_parent);
	g_test_add_func("/confine-mounts/validate-dotdot",
	                test_validate_refuses_dotdot);
	g_test_add_func("/confine-mounts/validate-sibling",
	                test_validate_accepts_sibling);
	g_test_add_func("/confine-mounts/validate-descendant",
	                test_validate_accepts_descendant);
	g_test_add_func("/confine-mounts/box-refuses-parent",
	                test_box_refuses_parent_of_runtime);
	g_test_add_func("/confine-mounts/validate-confine-path",
	                test_validate_refuses_confine_path);
	g_test_add_func("/confine-mounts/validate-default-mount",
	                test_validate_refuses_default_mount_for_container);
	g_test_add_func("/confine-mounts/host-not-shadowed-for-default",
	                test_host_is_not_shadowed_for_a_default);
	g_test_add_func("/confine-mounts/validate-display-root",
	                test_validate_refuses_display_root);
	g_test_add_func("/confine-mounts/display-default-agrees",
	                test_display_default_agrees_with_no_fleet);
	g_test_add_func("/confine-mounts/vm-vnc-passwords",
	                test_vm_vnc_password_dirs);
	g_test_add_func("/confine-mounts/libvirt-runtime-dir",
	                test_libvirt_runtime_dir);
	g_test_add_func("/confine-mounts/helper-paths", test_helper_paths);
	g_test_add_func("/confine-mounts/helper-list",
	                test_helper_skips_volume_and_refuses_bind);
	g_test_add_func("/confine-mounts/symlinked-agent-sockets",
	                test_symlinked_agent_sockets);
	g_test_add_func("/confine-mounts/symlinked-display-root-after-start",
	                test_symlinked_display_root_after_start);
	g_test_add_func("/confine-mounts/symlinked-agent-sockets-after-start",
	                test_symlinked_agent_sockets_after_start);

	g_test_add_func("/confine-mounts/mcp-arg-socket-dir",
	                test_mcp_arg_socket_dir);
	g_test_add_func("/confine-mounts/mcp-arg-runtime-dir",
	                test_mcp_arg_runtime_dir);
	g_test_add_func("/confine-mounts/mcp-arg-socket-file",
	                test_mcp_arg_socket_file);
	g_test_add_func("/confine-mounts/mcp-arg-agent-socket",
	                test_mcp_arg_agent_socket);
	g_test_add_func("/confine-mounts/mcp-command-socket-dir",
	                test_mcp_command_socket_dir);
	g_test_add_func("/confine-mounts/mcp-command-socket-file",
	                test_mcp_command_socket_file);
	g_test_add_func("/confine-mounts/mcp-arg-symlink-in-workspace",
	                test_mcp_arg_symlink_in_workspace);
	g_test_add_func("/confine-mounts/mcp-command-symlink-in-workspace",
	                test_mcp_command_symlink_in_workspace);
	g_test_add_func("/confine-mounts/mcp-interpreter-is-a-socket",
	                test_mcp_interpreter_is_a_socket);
	g_test_add_func("/confine-mounts/mcp-arg-missing-agent-socket",
	                test_mcp_arg_missing_agent_socket);
	g_test_add_func("/confine-mounts/mcp-benign-server-confines",
	                test_mcp_benign_server_confines);
	g_test_add_func("/confine-mounts/mcp-own-socket-is-not-refused",
	                test_mcp_own_socket_is_not_refused);

	g_test_add_func("/confine-mounts/account-config-dir-socket-dir",
	                test_account_config_dir_is_socket_dir);
	g_test_add_func("/confine-mounts/connector-token-file-socket",
	                test_connector_token_file_is_socket);
	g_test_add_func("/confine-mounts/account-config-dir-normal",
	                test_account_config_dir_normal);
	g_test_add_func("/confine-mounts/connector-token-file-normal",
	                test_connector_token_file_normal);
	g_test_add_func("/confine-mounts/revalidate-keeps-token-shadow",
	                test_revalidate_keeps_shared_token_shadow);
	g_test_add_func("/confine-mounts/revalidate-inline-token-file",
	                test_revalidate_shadows_inline_token_file);
	g_test_add_func("/confine-mounts/revalidate-normal-token-file",
	                test_revalidate_keeps_normal_token_file);

	rc = g_test_run();
	g_free(xdg_stand_in);
	xdg_stand_in = NULL;
	g_free(xdg_home);
	xdg_home = NULL;
	clawt_test_remove_tree(made);
	g_free(made);

	return rc;
}
