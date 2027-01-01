/*
 * test-sandbox.c - What a host command may touch
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * One test per escape route, because this is the boundary between "an agent
 * that can help with your source tree" and "an agent that can read your
 * keys".  The last few tests are equally important in the other direction:
 * they pin down what confinement does NOT do, so nobody relies on more than
 * is there.
 */

#include <clawtilla.h>

#include <glib/gstdio.h>
#include <string.h>
#include <unistd.h>

#include "clawt-test-util.h"

typedef struct {
    gchar *root;
    gchar *outside;
    gchar *secret_dir;
} Paths;

static void
paths_setup(Paths *paths)
{
    g_autofree gchar *base = g_dir_make_tmp("clawt-sbx-XXXXXX", NULL);

    paths->root = g_build_filename(base, "workspace", NULL);
    paths->outside = g_build_filename(base, "elsewhere", NULL);
    paths->secret_dir = g_build_filename(paths->root, "secrets", NULL);

    g_mkdir_with_parents(paths->root, 0700);
    g_mkdir_with_parents(paths->outside, 0700);
    g_mkdir_with_parents(paths->secret_dir, 0700);
}

static void
paths_teardown(Paths *paths)
{
    g_autofree gchar *base = g_path_get_dirname(paths->root);

    g_rmdir(paths->secret_dir);
    g_rmdir(paths->root);
    g_rmdir(paths->outside);
    g_rmdir(base);

    g_clear_pointer(&paths->root, g_free);
    g_clear_pointer(&paths->outside, g_free);
    g_clear_pointer(&paths->secret_dir, g_free);
}

static ClawtSandbox *
workspace_sandbox(Paths *paths)
{
    return clawt_sandbox_new(CLAWT_CONFINE_WORKSPACE, paths->root);
}

/* Inside the workspace is fine; outside is not. */
static void
test_workspace_confines_to_root(void)
{
    Paths paths = { 0 };
    g_autoptr(ClawtSandbox) sandbox = NULL;
    g_autofree gchar *inside = NULL;

    paths_setup(&paths);
    sandbox = workspace_sandbox(&paths);

    inside = g_build_filename(paths.root, "notes.txt", NULL);

    g_assert_true(clawt_sandbox_path_is_allowed(sandbox, inside));
    g_assert_false(clawt_sandbox_path_is_allowed(sandbox, paths.outside));
    g_assert_false(clawt_sandbox_path_is_allowed(sandbox, "/etc/shadow"));

    paths_teardown(&paths);
}

/* ".." collapses under resolution, so this is not a way out. */
static void
test_dotdot_traversal_is_refused(void)
{
    Paths paths = { 0 };
    g_autoptr(ClawtSandbox) sandbox = NULL;
    g_autofree gchar *escape = NULL;

    paths_setup(&paths);
    sandbox = workspace_sandbox(&paths);

    escape = g_build_filename(paths.root, "..", "elsewhere", "loot", NULL);
    g_assert_false(clawt_sandbox_path_is_allowed(sandbox, escape));

    paths_teardown(&paths);
}

/*
 * A trailing separator on a path that does not exist yet: dirname and
 * basename of "a/new/" are "a/new" and "new", so it came back
 * "a/new/new" -- which put `cp notes agent:/mnt/clawtilla/exchange/me/`
 * into a directory called me/me (VENTURE #876).
 */
static void
test_a_trailing_slash_is_the_same_path(void)
{
    g_autofree gchar *dir = g_dir_make_tmp("clawt-canon-XXXXXX", NULL);
    g_autofree gchar *real = clawt_canonicalize_missing(dir);
    g_autofree gchar *missing = g_build_filename(dir, "new", NULL);
    g_autofree gchar *slashed = g_strconcat(missing, "/", NULL);
    g_autofree gchar *expected = g_build_filename(real, "new", NULL);
    g_autofree gchar *got = clawt_canonicalize_missing(slashed);
    g_autofree gchar *doubled = g_strconcat(dir, "//", NULL);
    g_autofree gchar *existing = clawt_canonicalize_missing(doubled);

    g_assert_cmpstr(got, ==, expected);
    g_assert_cmpstr(existing, ==, real);
    clawt_test_remove_tree(dir);
}

/*
 * ".." after a component that does not exist yet (VENTURE #740).
 *
 * clawt_canonicalize_missing() resolved the deepest existing parent and
 * glued the rest back on as text, ".." and all, so
 * "<ws>/new/../../elsewhere/loot" came back starting with "<ws>/" and was
 * judged inside the workspace, while the kernel takes it to the sibling
 * directory.  A write to it escaped, and so did a glob.  Climbing out of
 * the missing part into a symlink that does exist must resolve the link.
 */
static void
test_dotdot_after_a_missing_component_is_refused(void)
{
    Paths paths = { 0 };
    g_autoptr(ClawtSandbox) sandbox = NULL;
    g_autofree gchar *escape = NULL;
    g_autofree gchar *deep = NULL;
    g_autofree gchar *staying = NULL;
    g_autofree gchar *resolved = NULL;
    g_autofree gchar *expected = NULL;
    g_autofree gchar *link_path = NULL;
    g_autofree gchar *through_link = NULL;
    g_autofree gchar *real_outside = NULL;

    paths_setup(&paths);
    sandbox = workspace_sandbox(&paths);

    escape = g_build_filename(paths.root, "new", "..", "..", "elsewhere",
                              "loot", NULL);
    g_assert_false(clawt_sandbox_path_is_allowed(sandbox, escape));

    deep = g_build_filename(paths.root, "a", "b", "..", "..", "..", "..",
                            "etc", "passwd", NULL);
    g_assert_false(clawt_sandbox_path_is_allowed(sandbox, deep));

    /* Collapsing inside the workspace is still inside it. */
    staying = g_build_filename(paths.root, "new", "..", "kept.txt", NULL);
    g_assert_true(clawt_sandbox_path_is_allowed(sandbox, staying));

    resolved = clawt_canonicalize_missing(escape);
    real_outside = clawt_canonicalize_missing(paths.outside);
    expected = g_build_filename(real_outside, "loot", NULL);
    g_assert_cmpstr(resolved, ==, expected);
    g_assert_null(strstr(resolved, ".."));

    link_path = g_build_filename(paths.root, "shortcut", NULL);

    if (symlink(paths.outside, link_path) != 0) {
        g_test_skip("symlinks are not available here");
        paths_teardown(&paths);
        return;
    }

    through_link = g_build_filename(paths.root, "new", "..", "shortcut",
                                    "loot", NULL);
    g_assert_false(clawt_sandbox_path_is_allowed(sandbox, through_link));

    g_unlink(link_path);
    paths_teardown(&paths);
}

/*
 * A path glued to a short option is a path (VENTURE #787).  The whole
 * word used to be checked, as a relative path starting "-C" -- inside
 * the workspace -- while tar went on to archive ~/secret.  A long run of
 * letters before the slash is the option's own value and stays allowed.
 */
static void
test_a_path_glued_to_an_option_is_checked(void)
{
    Paths paths = { 0 };
    g_autoptr(ClawtSandbox) sandbox = NULL;
    g_autoptr(GError) error = NULL;
    g_autofree gchar *outside_opt = NULL;
    const gchar *home[] = { "tar", "-cf", "out.tar", "-C~/secret", ".",
                            NULL };
    const gchar *parent[] = { "tar", "-cf", "out.tar", "-C..", ".", NULL };
    const gchar *bundled[] = { "tar", "-xvf/etc/passwd", NULL };
    const gchar *include[] = { "gcc", "-Iinclude/foo", "-c", "x.c", NULL };
    const gchar *outside[] = { "cp", "x", NULL, NULL };

    paths_setup(&paths);
    sandbox = workspace_sandbox(&paths);

    g_assert_false(clawt_sandbox_check_argv(sandbox, home, &error));
    g_clear_error(&error);
    g_assert_false(clawt_sandbox_check_argv(sandbox, parent, &error));
    g_clear_error(&error);
    g_assert_false(clawt_sandbox_check_argv(sandbox, bundled, &error));
    g_clear_error(&error);

    outside_opt = g_strconcat("-t", paths.outside, NULL);
    outside[2] = outside_opt;
    g_assert_false(clawt_sandbox_check_argv(sandbox, outside, &error));
    g_clear_error(&error);

    g_assert_true(clawt_sandbox_check_argv(sandbox, include, &error));
    g_assert_no_error(error);

    paths_teardown(&paths);
}

/*
 * A relative path is the root's (VENTURE #751): a command runs there, so
 * that is where "notes.txt" is.  It used to be resolved against the
 * daemon's own directory -- the operator's home under systemd --user.
 */
static void
test_a_relative_path_is_the_roots(void)
{
    Paths paths = { 0 };
    g_autoptr(ClawtSandbox) sandbox = NULL;

    paths_setup(&paths);
    sandbox = workspace_sandbox(&paths);

    g_assert_true(clawt_sandbox_path_is_allowed(sandbox, "notes.txt"));
    g_assert_true(clawt_sandbox_path_is_allowed(sandbox, "secrets/x"));
    g_assert_false(clawt_sandbox_path_is_allowed(sandbox, "../elsewhere"));

    paths_teardown(&paths);
}

/*
 * Mounts go into a box general to specific, whatever order they were
 * declared in (VENTURE #788): bwrap applies binds in order, and
 * `[{proj/keys ro}, {proj rw}]` used to leave the keys writable.  And
 * one path added twice -- the host backend adds its mounts at every
 * start -- is one bind (VENTURE #829).
 */
static void
test_mounts_go_general_to_specific(void)
{
    Paths paths = { 0 };
    g_autoptr(ClawtSandbox) sandbox = NULL;
    g_auto(GStrv) wrapped = NULL;
    g_autofree gchar *keys = NULL;
    g_autofree gchar *real_outside = NULL;
    g_autofree gchar *real_keys = NULL;
    const gchar *argv[] = { "true", NULL };
    gint keys_at = -1;
    gint project_at = -1;
    guint project_binds = 0;
    gboolean writable = TRUE;
    guint i;

    paths_setup(&paths);
    keys = g_build_filename(paths.outside, "keys", NULL);
    g_mkdir_with_parents(keys, 0700);
    real_outside = clawt_canonicalize_missing(paths.outside);
    real_keys = clawt_canonicalize_missing(keys);

    sandbox = clawt_sandbox_new(CLAWT_CONFINE_BWRAP, paths.root);
    clawt_sandbox_add_mount_path(sandbox, keys, FALSE);
    clawt_sandbox_add_mount_path(sandbox, paths.outside, TRUE);
    clawt_sandbox_add_mount_path(sandbox, paths.outside, TRUE);

    wrapped = clawt_sandbox_wrap_argv(sandbox, argv);

    for (i = 0; wrapped[i] != NULL && wrapped[i + 1] != NULL; i++) {
        if (g_strcmp0(wrapped[i], "--ro-bind") == 0 &&
            g_strcmp0(wrapped[i + 1], real_keys) == 0)
            keys_at = (gint)i;

        if (g_strcmp0(wrapped[i], "--bind") == 0 &&
            g_strcmp0(wrapped[i + 1], real_outside) == 0) {
            project_at = (gint)i;
            project_binds++;
        }
    }

    g_assert_cmpint(project_at, >=, 0);
    g_assert_cmpint(keys_at, >, project_at);
    g_assert_cmpuint(project_binds, ==, 1);

    /* And the predicate agrees: the most specific grant decides. */
    g_assert_true(clawt_sandbox_path_grant(sandbox, keys, &writable));
    g_assert_false(writable);

    g_rmdir(keys);
    paths_teardown(&paths);
}

/*
 * Nor is a symlink.  This is the one that makes checking the literal string
 * insufficient: the path is inside the workspace and the file is not.
 */
static void
test_symlink_escape_is_refused(void)
{
    Paths paths = { 0 };
    g_autoptr(ClawtSandbox) sandbox = NULL;
    g_autofree gchar *link_path = NULL;
    g_autofree gchar *through_link = NULL;

    paths_setup(&paths);
    sandbox = workspace_sandbox(&paths);

    link_path = g_build_filename(paths.root, "shortcut", NULL);

    if (symlink(paths.outside, link_path) != 0) {
        g_test_skip("symlinks are not available here");
        paths_teardown(&paths);
        return;
    }

    through_link = g_build_filename(link_path, "loot", NULL);
    g_assert_false(clawt_sandbox_path_is_allowed(sandbox, through_link));

    g_unlink(link_path);
    paths_teardown(&paths);
}

/*
 * A prefix match is not containment.  "/home/zach/srcevil" begins with
 * "/home/zach/src" and is a different directory entirely.
 */
static void
test_prefix_is_not_containment(void)
{
    g_autoptr(ClawtSandbox) sandbox =
        clawt_sandbox_new(CLAWT_CONFINE_WORKSPACE, "/tmp/clawt-prefix-root");

    g_assert_true(clawt_sandbox_path_is_allowed(sandbox,
                                                "/tmp/clawt-prefix-root/x"));
    g_assert_false(clawt_sandbox_path_is_allowed(sandbox,
                                                 "/tmp/clawt-prefix-rootevil"));
}

/* Denials win over allows, so ~/.ssh stays out even when all of ~ is in. */
static void
test_deny_beats_allow(void)
{
    Paths paths = { 0 };
    g_autoptr(ClawtSandbox) sandbox = NULL;
    g_autofree gchar *inside_secret = NULL;

    paths_setup(&paths);

    sandbox = clawt_sandbox_new(CLAWT_CONFINE_ALLOWLIST, paths.root);
    clawt_sandbox_add_allow_path(sandbox, paths.root);
    clawt_sandbox_add_deny_path(sandbox, paths.secret_dir);

    inside_secret = g_build_filename(paths.secret_dir, "key", NULL);

    g_assert_false(clawt_sandbox_path_is_allowed(sandbox, inside_secret));
    g_assert_false(clawt_sandbox_path_is_allowed(sandbox, paths.secret_dir));

    paths_teardown(&paths);
}

/* An allowlist widens the workspace, and only to what was listed. */
static void
test_allowlist_widens_but_not_indefinitely(void)
{
    Paths paths = { 0 };
    g_autoptr(ClawtSandbox) sandbox = NULL;

    paths_setup(&paths);

    sandbox = clawt_sandbox_new(CLAWT_CONFINE_ALLOWLIST, paths.root);
    clawt_sandbox_add_allow_path(sandbox, paths.outside);

    g_assert_true(clawt_sandbox_path_is_allowed(sandbox, paths.outside));
    g_assert_true(clawt_sandbox_path_is_allowed(sandbox, paths.root));
    g_assert_false(clawt_sandbox_path_is_allowed(sandbox, "/etc/shadow"));

    paths_teardown(&paths);
}

/* A command naming a forbidden path is refused before it runs. */
static void
test_command_naming_a_forbidden_path_is_refused(void)
{
    Paths paths = { 0 };
    g_autoptr(ClawtSandbox) sandbox = NULL;
    g_autoptr(GError) error = NULL;
    const gchar *argv[] = { "cat", "/etc/shadow", NULL };

    paths_setup(&paths);
    sandbox = workspace_sandbox(&paths);

    g_assert_false(clawt_sandbox_check_argv(sandbox, argv, &error));
    g_assert_error(error, CLAWT_ERROR, CLAWT_ERROR_CONFINEMENT);
    g_assert_nonnull(strstr(error->message, "/etc/shadow"));

    paths_teardown(&paths);
}

/* A path inside an option, as in --file=/etc/shadow, is still a path. */
static void
test_path_inside_an_option_is_checked(void)
{
    Paths paths = { 0 };
    g_autoptr(ClawtSandbox) sandbox = NULL;
    g_autoptr(GError) error = NULL;
    const gchar *argv[] = { "tool", "--output=/etc/shadow", NULL };

    paths_setup(&paths);
    sandbox = workspace_sandbox(&paths);

    g_assert_false(clawt_sandbox_check_argv(sandbox, argv, &error));

    paths_teardown(&paths);
}

/* Escalation is refused by name, and by every name. */
static void
test_escalation_is_refused(void)
{
    static const gchar *commands[] = {
        "sudo", "pkexec", "doas", "run0", "machinectl", "su", NULL
    };
    Paths paths = { 0 };
    g_autoptr(ClawtSandbox) sandbox = NULL;
    gsize i;

    paths_setup(&paths);
    sandbox = workspace_sandbox(&paths);

    for (i = 0; commands[i] != NULL; i++) {
        g_autoptr(GError) error = NULL;
        const gchar *argv[] = { commands[i], "id", NULL };

        g_assert_false(clawt_sandbox_check_argv(sandbox, argv, &error));
        g_assert_error(error, CLAWT_ERROR, CLAWT_ERROR_PERMISSION_DENIED);
    }

    /* An absolute path to the same thing is the same thing. */
    {
        g_autoptr(GError) error = NULL;
        const gchar *argv[] = { "/usr/bin/sudo", "id", NULL };

        g_assert_false(clawt_sandbox_check_argv(sandbox, argv, &error));
    }

    paths_teardown(&paths);
}

/*
 * And through a shell, or the check would be theatre: refusing `sudo id`
 * while allowing `sh -c 'sudo id'` protects nothing.
 */
static void
test_escalation_through_a_shell_is_refused(void)
{
    Paths paths = { 0 };
    g_autoptr(ClawtSandbox) sandbox = NULL;
    g_autoptr(GError) error = NULL;
    const gchar *argv[] = { "sh", "-c", "sudo id", NULL };

    paths_setup(&paths);
    sandbox = workspace_sandbox(&paths);

    g_assert_false(clawt_sandbox_check_argv(sandbox, argv, &error));
    g_assert_error(error, CLAWT_ERROR, CLAWT_ERROR_PERMISSION_DENIED);

    paths_teardown(&paths);
}

/* A forbidden path inside a shell command is caught the same way. */
static void
test_forbidden_path_through_a_shell_is_refused(void)
{
    Paths paths = { 0 };
    g_autoptr(ClawtSandbox) sandbox = NULL;
    g_autoptr(GError) error = NULL;
    const gchar *argv[] = { "bash", "-c", "cat /etc/shadow", NULL };

    paths_setup(&paths);
    sandbox = workspace_sandbox(&paths);

    g_assert_false(clawt_sandbox_check_argv(sandbox, argv, &error));

    paths_teardown(&paths);
}

/* With allow_sudo on, it is permitted -- the setting has to mean something. */
static void
test_allow_sudo_permits_it(void)
{
    Paths paths = { 0 };
    g_autoptr(ClawtSandbox) sandbox = NULL;
    g_autoptr(GError) error = NULL;
    const gchar *argv[] = { "sudo", "id", NULL };

    paths_setup(&paths);
    sandbox = workspace_sandbox(&paths);
    clawt_sandbox_set_allow_sudo(sandbox, TRUE);

    g_assert_true(clawt_sandbox_check_argv(sandbox, argv, &error));
    g_assert_no_error(error);

    paths_teardown(&paths);
}

/* An ordinary command inside the workspace runs. */
static void
test_ordinary_command_is_permitted(void)
{
    Paths paths = { 0 };
    g_autoptr(ClawtSandbox) sandbox = NULL;
    g_autoptr(GError) error = NULL;
    g_autofree gchar *inside = NULL;
    const gchar *argv[3];

    paths_setup(&paths);
    sandbox = workspace_sandbox(&paths);

    inside = g_build_filename(paths.root, "notes.txt", NULL);
    argv[0] = "cat";
    argv[1] = inside;
    argv[2] = NULL;

    g_assert_true(clawt_sandbox_check_argv(sandbox, argv, &error));
    g_assert_no_error(error);

    paths_teardown(&paths);
}

/* Options that are not paths must not be mistaken for them. */
static void
test_plain_options_are_not_paths(void)
{
    Paths paths = { 0 };
    g_autoptr(ClawtSandbox) sandbox = NULL;
    g_autoptr(GError) error = NULL;
    const gchar *argv[] = { "ls", "-la", "--color=auto", NULL };

    paths_setup(&paths);
    sandbox = workspace_sandbox(&paths);

    g_assert_true(clawt_sandbox_check_argv(sandbox, argv, &error));

    paths_teardown(&paths);
}

/* confine: none really means none. */
static void
test_none_permits_everything(void)
{
    g_autoptr(ClawtSandbox) sandbox =
        clawt_sandbox_new(CLAWT_CONFINE_NONE, NULL);
    g_autoptr(GError) error = NULL;
    const gchar *argv[] = { "cat", "/etc/shadow", NULL };

    g_assert_true(clawt_sandbox_path_is_allowed(sandbox, "/etc/shadow"));
    g_assert_true(clawt_sandbox_check_argv(sandbox, argv, &error));

    /* But escalation is still governed by its own setting. */
    {
        const gchar *sudo_argv[] = { "sudo", "id", NULL };
        g_autoptr(GError) sudo_error = NULL;

        g_assert_false(clawt_sandbox_check_argv(sandbox, sudo_argv,
                                                &sudo_error));
    }
}

/*
 * bwrap missing is an error, never a quiet downgrade: an agent the user
 * believes is sandboxed and is not, is the worst outcome available.
 */
static void
test_bwrap_availability_is_checked(void)
{
    g_autoptr(ClawtSandbox) sandbox =
        clawt_sandbox_new(CLAWT_CONFINE_BWRAP, "/tmp");
    g_autoptr(GError) error = NULL;
    g_autofree gchar *bwrap = g_find_program_in_path("bwrap");

    if (bwrap != NULL) {
        g_assert_true(clawt_sandbox_is_available(sandbox, &error));
        g_assert_no_error(error);
    } else {
        g_assert_false(clawt_sandbox_is_available(sandbox, &error));
        g_assert_error(error, CLAWT_ERROR, CLAWT_ERROR_CONFINEMENT);
        g_assert_nonnull(strstr(error->message, "bubblewrap"));
    }

    /* The weaker modes are always available. */
    {
        g_autoptr(ClawtSandbox) workspace =
            clawt_sandbox_new(CLAWT_CONFINE_WORKSPACE, "/tmp");

        g_assert_true(clawt_sandbox_is_available(workspace, NULL));
    }
}

/* The bwrap command line starts from nothing and adds, which is the only
 * order that fails safe. */
static void
test_bwrap_wrapping(void)
{
    Paths paths = { 0 };
    g_autoptr(ClawtSandbox) sandbox = NULL;
    g_auto(GStrv) wrapped = NULL;
    const gchar *argv[] = { "ls", NULL };
    gboolean saw_die_with_parent = FALSE;
    gboolean saw_unshare_net = FALSE;
    gboolean saw_separator = FALSE;
    gboolean saw_filter = FALSE;
    gboolean saw_key_names = FALSE;
    guint i;

    paths_setup(&paths);

    sandbox = clawt_sandbox_new(CLAWT_CONFINE_BWRAP, paths.root);
    clawt_sandbox_set_allow_network(sandbox, FALSE);

    wrapped = clawt_sandbox_wrap_argv(sandbox, argv);
    g_assert_cmpstr(wrapped[0], ==, "bwrap");

    for (i = 0; wrapped[i] != NULL; i++) {
        if (g_strcmp0(wrapped[i], "--die-with-parent") == 0)
            saw_die_with_parent = TRUE;
        if (g_strcmp0(wrapped[i], "--unshare-net") == 0)
            saw_unshare_net = TRUE;
        if (g_strcmp0(wrapped[i], "--") == 0)
            saw_separator = TRUE;
        if (g_strcmp0(wrapped[i], "--seccomp") == 0 && !saw_separator)
            saw_filter = TRUE;
        if (g_strcmp0(wrapped[i], "/proc/keys") == 0 &&
            g_strcmp0(wrapped[i - 1], "/dev/null") == 0)
            saw_key_names = TRUE;
    }

    /* Your kernel keyrings: test-sandbox-probe asks a real box (#1068). */
    g_assert_true(saw_filter);
    g_assert_cmpint(saw_key_names, ==,
                    g_file_test("/proc/keys", G_FILE_TEST_EXISTS));

    /* Without this a sandbox outlives a crashed daemon with nothing left to
     * stop it. */
    g_assert_true(saw_die_with_parent);
    g_assert_true(saw_unshare_net);
    g_assert_true(saw_separator);

    /* The real command is still at the end. */
    g_assert_cmpstr(wrapped[g_strv_length(wrapped) - 1], ==, "ls");

    paths_teardown(&paths);
}

/*
 * A mount taken back out (0.51.4) is gone from the box and from the
 * argument check -- every entry for it -- while the others stay.  A
 * display's X socket moves per start; the old one must not linger.
 */
static void
test_remove_mount_path(void)
{
    g_autoptr(ClawtSandbox) sandbox =
        clawt_sandbox_new(CLAWT_CONFINE_BWRAP, "/tmp");
    g_auto(GStrv) wrapped = NULL;
    const gchar *argv[] = { "ls", NULL };
    g_autofree gchar *removed = NULL;
    g_autofree gchar *kept = NULL;
    guint i;
    gboolean saw_kept = FALSE;

    clawt_sandbox_add_mount_path(sandbox, "/opt/screen-a", TRUE);
    clawt_sandbox_add_mount_path(sandbox, "/opt/screen-b", FALSE);
    clawt_sandbox_add_mount_path(sandbox, "/opt/screen-a", TRUE);
    clawt_sandbox_remove_mount_path(sandbox, "/opt/screen-a");
    clawt_sandbox_remove_mount_path(sandbox, "/opt/never-added");
    clawt_sandbox_remove_mount_path(sandbox, NULL);

    g_assert_false(clawt_sandbox_path_is_allowed(sandbox, "/opt/screen-a"));
    g_assert_true(clawt_sandbox_path_is_allowed(sandbox, "/opt/screen-b"));

    /* stored canonical: /opt is /var/opt on an ostree host */
    removed = clawt_canonicalize_missing("/opt/screen-a");
    kept = clawt_canonicalize_missing("/opt/screen-b");
    wrapped = clawt_sandbox_wrap_argv(sandbox, argv);
    for (i = 0; wrapped[i] != NULL; i++) {
        g_assert_cmpstr(wrapped[i], !=, removed);
        if (g_strcmp0(wrapped[i], kept) == 0 && i > 0 &&
            g_strcmp0(wrapped[i - 1], "--ro-bind") == 0)
            saw_kept = TRUE;
    }
    /* the remaining mount kept its own mode, not its neighbour's */
    g_assert_true(saw_kept);
}

/* What covers @place in @argv: "tmpfs", "null", or %NULL for nothing. */
static const gchar *
covered_by(GStrv argv, const gchar *place)
{
    guint i;

    for (i = 0; argv[i] != NULL && argv[i + 1] != NULL; i++) {
        if (g_strcmp0(argv[i], "--tmpfs") == 0 &&
            g_strcmp0(argv[i + 1], place) == 0)
            return "tmpfs";
        if (g_strcmp0(argv[i], "--ro-bind") == 0 &&
            g_strcmp0(argv[i + 1], "/dev/null") == 0 &&
            g_strcmp0(argv[i + 2], place) == 0)
            return "null";
    }

    return NULL;
}

/*
 * A denial names the host's path, and it holds wherever a bind shows it:
 * under a directory the daemon binds for the CLI, at the bind's own
 * place, a directory and a file alike -- and not over what a deeper bind
 * of something else put there.
 */
static void
test_denials_follow_the_binds(void)
{
    Paths paths = { 0 };
    g_autoptr(ClawtSandbox) sandbox = NULL;
    g_auto(GStrv) wrapped = NULL;
    g_autoptr(GError) error = NULL;
    g_autofree gchar *base = NULL;
    g_autofree gchar *shared = NULL;
    g_autofree gchar *other = NULL;
    g_autofree gchar *keys = NULL;
    g_autofree gchar *note = NULL;
    g_autofree gchar *under = NULL;
    g_autofree gchar *second_name = NULL;
    const gchar *argv[] = { "true", NULL };

    paths_setup(&paths);
    base = clawt_canonicalize_missing(paths.outside);
    shared = g_build_filename(base, "skills", NULL);
    other = g_build_filename(base, "other", NULL);
    keys = g_build_filename(shared, "keys", NULL);
    under = g_build_filename(shared, "under", NULL);
    note = g_build_filename(shared, "note.txt", NULL);
    second_name = g_build_filename(base, "again.txt", NULL);
    g_assert_cmpint(g_mkdir_with_parents(keys, 0700), ==, 0);
    g_assert_cmpint(g_mkdir_with_parents(under, 0700), ==, 0);
    g_assert_cmpint(g_mkdir_with_parents(other, 0700), ==, 0);
    g_assert_true(g_file_set_contents(note, "x", -1, NULL));

    sandbox = clawt_sandbox_new(CLAWT_CONFINE_BWRAP, paths.root);
    clawt_sandbox_add_bind(sandbox, shared, "/box/skills", FALSE);
    clawt_sandbox_add_bind(sandbox, shared, shared, FALSE);
    clawt_sandbox_add_bind(sandbox, other, "/box/skills/under", FALSE);
    clawt_sandbox_add_deny_path(sandbox, keys);
    clawt_sandbox_add_deny_path(sandbox, note);
    clawt_sandbox_add_deny_path(sandbox, under);

    wrapped = clawt_sandbox_wrap_argv(sandbox, argv);
    g_assert_cmpstr(covered_by(wrapped, keys), ==, "tmpfs");
    g_assert_cmpstr(covered_by(wrapped, note), ==, "null");
    g_assert_cmpstr(covered_by(wrapped, "/box/skills/keys"), ==, "tmpfs");
    g_assert_cmpstr(covered_by(wrapped, "/box/skills/note.txt"), ==, "null");
    g_assert_cmpstr(covered_by(wrapped, under), ==, "tmpfs");
    g_assert_null(covered_by(wrapped, "/box/skills/under"));

    /* And the check for a second name is made there as well. */
    g_assert_true(clawt_sandbox_check_links(sandbox, &error));
    g_assert_no_error(error);
    g_assert_cmpint(link(note, second_name), ==, 0);
    g_assert_false(clawt_sandbox_check_links(sandbox, &error));
    g_assert_error(error, CLAWT_ERROR, CLAWT_ERROR_CONFINEMENT);

    clawt_test_remove_tree(base);
    paths_teardown(&paths);
}

/*
 * A denied path that is not there is left alone.  bwrap makes the mount
 * point it is asked for: an empty file on the host where the workspace is
 * writable, and a box that never starts where it is not.
 */
static void
test_a_missing_denial_is_not_made(void)
{
    Paths paths = { 0 };
    g_autoptr(ClawtSandbox) sandbox = NULL;
    g_auto(GStrv) wrapped = NULL;
    g_autofree gchar *root = NULL;
    g_autofree gchar *missing = NULL;
    const gchar *argv[] = { "true", NULL };

    paths_setup(&paths);
    root = clawt_canonicalize_missing(paths.root);
    missing = g_build_filename(root, "secret.env", NULL);
    sandbox = clawt_sandbox_new(CLAWT_CONFINE_BWRAP, paths.root);
    clawt_sandbox_add_deny_path(sandbox, missing);
    clawt_sandbox_add_deny_path(sandbox, "/etc/no-such-clawtilla-secret");

    wrapped = clawt_sandbox_wrap_argv(sandbox, argv);
    g_assert_null(covered_by(wrapped, missing));
    g_assert_null(covered_by(wrapped, "/etc/no-such-clawtilla-secret"));

    /* Denied all the same, and covered once it is there. */
    g_assert_false(clawt_sandbox_path_is_allowed(sandbox, missing));
    g_assert_true(g_file_set_contents(missing, "x", -1, NULL));
    g_clear_pointer(&wrapped, g_strfreev);
    wrapped = clawt_sandbox_wrap_argv(sandbox, argv);
    g_assert_cmpstr(covered_by(wrapped, missing), ==, "null");

    g_unlink(missing);
    paths_teardown(&paths);
}

/* Weaker modes must not wrap anything. */
static void
test_non_bwrap_modes_do_not_wrap(void)
{
    g_autoptr(ClawtSandbox) sandbox =
        clawt_sandbox_new(CLAWT_CONFINE_WORKSPACE, "/tmp");
    g_auto(GStrv) wrapped = NULL;
    const gchar *argv[] = { "ls", "-la", NULL };

    wrapped = clawt_sandbox_wrap_argv(sandbox, argv);

    g_assert_cmpstr(wrapped[0], ==, "ls");
    g_assert_cmpstr(wrapped[1], ==, "-la");
    g_assert_null(wrapped[2]);
}

/*
 * The description tells the agent what it can reach, so it does not spend
 * turns discovering the limits by trial or report a policy refusal as a
 * broken tool.
 */
static void
test_description_states_the_limits(void)
{
    Paths paths = { 0 };
    g_autoptr(ClawtSandbox) sandbox = NULL;
    g_autofree gchar *description = NULL;

    paths_setup(&paths);

    sandbox = clawt_sandbox_new(CLAWT_CONFINE_ALLOWLIST, paths.root);
    clawt_sandbox_add_deny_path(sandbox, paths.secret_dir);

    description = clawt_sandbox_describe(sandbox);

    g_assert_nonnull(strstr(description, paths.root));
    g_assert_nonnull(strstr(description, "off-limits"));
    g_assert_nonnull(strstr(description, "sudo"));

    paths_teardown(&paths);
}

/*
 * The honest limitation, pinned down so nobody relies on more than is
 * there: argument inspection cannot see a path a program opens itself.
 * Only bwrap constrains that, because only bwrap involves the kernel.
 */
static void
test_argument_checking_cannot_see_runtime_opens(void)
{
    Paths paths = { 0 };
    g_autoptr(ClawtSandbox) sandbox = NULL;
    g_autoptr(GError) error = NULL;
    /*
     * The path is built at runtime, so no argument contains it.  A literal
     * "/etc/hostname" in the source WOULD be caught -- the scan is
     * deliberately blunt and treats anything containing a slash as a path --
     * but that is a coincidence of spelling, not a boundary, and an agent
     * that wanted around it would only have to write it this way.
     */
    const gchar *argv[] = {
        "python3", "-c",
        "print(open(chr(47)+'etc'+chr(47)+'hostname').read())", NULL
    };

    paths_setup(&paths);
    sandbox = workspace_sandbox(&paths);

    /*
     * Permitted, and correctly so: there is no path argument to inspect.
     * Only bwrap constrains what a running program opens, because only
     * bwrap involves the kernel.  Stated here, in docs/security.org and in
     * the confine option's own documentation, because a mode people believe
     * is stronger than it is, is worse than none.
     */
    g_assert_true(clawt_sandbox_check_argv(sandbox, argv, &error));

    paths_teardown(&paths);
}

/*
 * A denial has to reach the kernel under bwrap, not just the argument
 * scan that this mode skips.
 *
 * clawt_sandbox_check_argv() returns early for bwrap -- rightly, since
 * scanning arguments is a guess and a namespace is a wall -- and the
 * wall was built with no denials in it: allow_paths was bound
 * read-write and deny_paths produced no operation at all.  So
 * `allow_paths: [~]` with `deny_paths: [~/.ssh]` left the key present
 * and writable, while clawt_sandbox_describe() told the agent it was
 * off-limits and the schema told the operator the same.  The identical
 * config under `allowlist` refused it, which is what kept this
 * invisible.
 */
static void
test_bwrap_denies_reach_the_sandbox(void)
{
    Paths paths = { 0 };
    g_autoptr(ClawtSandbox) sandbox = NULL;
    g_auto(GStrv) wrapped = NULL;
    const gchar *argv[] = { "cat", NULL };
    gboolean covered = FALSE;
    gint allow_at = -1;
    gint deny_at = -1;
    guint i;

    paths_setup(&paths);

    sandbox = clawt_sandbox_new(CLAWT_CONFINE_BWRAP, paths.root);
    clawt_sandbox_add_allow_path(sandbox, paths.outside);
    clawt_sandbox_add_deny_path(sandbox, paths.secret_dir);

    wrapped = clawt_sandbox_wrap_argv(sandbox, argv);

    for (i = 0; wrapped[i] != NULL; i++) {
        if (g_strcmp0(wrapped[i], "--bind") == 0 &&
            g_strcmp0(wrapped[i + 1], paths.outside) == 0)
            allow_at = (gint)i;

        /*
         * The secrets directory is inside root, which is bound, so it
         * needs an operation of its own to be absent.  A directory is
         * covered with an empty tmpfs.
         */
        if (g_strcmp0(wrapped[i], "--tmpfs") == 0 &&
            g_strcmp0(wrapped[i + 1], paths.secret_dir) == 0) {
            covered = TRUE;
            deny_at = (gint)i;
        }
    }

    g_assert_true(covered);

    /*
     * And after the binds, because bwrap applies its operations in
     * order: a deny emitted first would be undone by the bind that
     * brought the path in.
     */
    g_assert_cmpint(allow_at, >=, 0);
    g_assert_cmpint(deny_at, >, allow_at);

    paths_teardown(&paths);
}

/*
 * A denial naming something no bind brings in needs no operation.
 *
 * bwrap starts from nothing, so the path is already absent -- and
 * emitting a tmpfs for it would *create* the mount point, which is the
 * opposite of what was asked for.
 */
static void
test_bwrap_ignores_a_deny_it_never_bound(void)
{
    Paths paths = { 0 };
    g_autoptr(ClawtSandbox) sandbox = NULL;
    g_auto(GStrv) wrapped = NULL;
    const gchar *argv[] = { "cat", NULL };
    guint i;

    paths_setup(&paths);

    sandbox = clawt_sandbox_new(CLAWT_CONFINE_BWRAP, paths.root);
    clawt_sandbox_add_deny_path(sandbox, paths.outside);

    wrapped = clawt_sandbox_wrap_argv(sandbox, argv);

    for (i = 0; wrapped[i] != NULL; i++)
        g_assert_cmpstr(wrapped[i], !=, paths.outside);

    paths_teardown(&paths);
}

/*
 * The description says which tool the confinement applies to.
 *
 * It used to open "You are running on the host inside a bubblewrap
 * sandbox", which is not true of the process reading it: an agent's own
 * bash, read and write are its CLI's and that CLI is spawned unwrapped.
 * An agent told it is in a sandbox believes a refusal it will never
 * get, and an operator reading the same words believes deny_paths is
 * protecting a key from a tool that never consults it.
 */
static void
test_description_names_the_tool_it_applies_to(void)
{
    Paths paths = { 0 };
    g_autoptr(ClawtSandbox) sandbox = NULL;
    g_autofree gchar *description = NULL;

    paths_setup(&paths);

    sandbox = clawt_sandbox_new(CLAWT_CONFINE_BWRAP, paths.root);
    description = clawt_sandbox_describe(sandbox);

    g_assert_nonnull(strstr(description, "clawtilla_computer_exec"));
    g_assert_nonnull(strstr(description, "outside"));

    /* And does not claim the agent itself is in it. */
    g_assert_null(strstr(description, "You are running on the host inside"));

    paths_teardown(&paths);
}

/* ── Hard links ──────────────────────────────────────────────────── */

/* The index of the first "flag path" pair in @argv, or -1. */
static gint
find_pair(GStrv argv, const gchar *flag, const gchar *path)
{
    guint i;

    for (i = 0; argv[i] != NULL; i++) {
        if (g_strcmp0(argv[i], flag) == 0 && argv[i + 1] != NULL &&
            g_strcmp0(argv[i + 1], path) == 0)
            return (gint)i;
    }

    return -1;
}

/* A file with a second name, the way an agent would make one. */
static gchar *
linked_file(const gchar *dir, const gchar *name, const gchar *other_dir)
{
    g_autofree gchar *path = g_build_filename(dir, name, NULL);
    g_autofree gchar *other = g_build_filename(other_dir, "second-name",
                                               NULL);

    g_assert_true(g_file_set_contents(path, "secret", -1, NULL));
    g_assert_cmpint(link(path, other), ==, 0);

    return clawt_canonicalize_missing(path);
}

/*
 * A read-only bind of a file with another name under a writable bind is
 * writable through that name, so the box would say "read-only" about a
 * file the agent can change.  Refused, naming the file.
 */
static void
test_hardlinked_ro_bind_is_refused(void)
{
    Paths paths = { 0 };
    g_autoptr(ClawtSandbox) sandbox = NULL;
    g_autoptr(GError) error = NULL;
    g_autofree gchar *file = NULL;
    g_autofree gchar *base = NULL;

    paths_setup(&paths);
    base = g_path_get_dirname(paths.root);

    /* The second name is in the workspace, which is bound writable. */
    file = linked_file(paths.outside, "settings.json", paths.root);

    sandbox = clawt_sandbox_new(CLAWT_CONFINE_BWRAP, paths.root);
    clawt_sandbox_add_mount_path(sandbox, file, FALSE);

    g_assert_false(clawt_sandbox_check_links(sandbox, &error));
    g_assert_error(error, CLAWT_ERROR, CLAWT_ERROR_CONFINEMENT);
    g_assert_nonnull(strstr(error->message, file));
    g_assert_nonnull(strstr(error->message, "2 hard links"));

    /* The same file bound writable promises nothing to break. */
    {
        g_autoptr(ClawtSandbox) writable =
            clawt_sandbox_new(CLAWT_CONFINE_BWRAP, paths.root);

        clawt_sandbox_add_mount_path(writable, file, TRUE);
        g_assert_true(clawt_sandbox_check_links(writable, NULL));
    }

    /* And with one name it is fine. */
    {
        g_autoptr(ClawtSandbox) single =
            clawt_sandbox_new(CLAWT_CONFINE_BWRAP, paths.root);
        g_autofree gchar *other = g_build_filename(paths.root,
                                                   "second-name", NULL);

        g_assert_cmpint(g_unlink(other), ==, 0);
        clawt_sandbox_add_mount_path(single, file, FALSE);
        g_assert_true(clawt_sandbox_check_links(single, NULL));
    }

    clawt_test_remove_tree(base);
    paths_teardown(&paths);
}

/*
 * A denied file is covered with /dev/null at its own path; its other
 * name is not covered at all.
 */
static void
test_hardlinked_deny_is_refused(void)
{
    Paths paths = { 0 };
    g_autoptr(ClawtSandbox) sandbox = NULL;
    g_autoptr(GError) error = NULL;
    g_autofree gchar *file = NULL;
    g_autofree gchar *base = NULL;

    paths_setup(&paths);
    base = g_path_get_dirname(paths.root);

    file = linked_file(paths.root, "id_ed25519", paths.outside);

    sandbox = clawt_sandbox_new(CLAWT_CONFINE_BWRAP, paths.root);
    clawt_sandbox_add_deny_path(sandbox, file);

    g_assert_false(clawt_sandbox_check_links(sandbox, &error));
    g_assert_error(error, CLAWT_ERROR, CLAWT_ERROR_CONFINEMENT);
    g_assert_nonnull(strstr(error->message, "/dev/null"));

    /*
     * The argument-scanning modes bind nothing, so there is nothing for
     * a second name to get around: the check has no opinion there.
     */
    {
        g_autoptr(ClawtSandbox) allowlist =
            clawt_sandbox_new(CLAWT_CONFINE_ALLOWLIST, paths.root);

        clawt_sandbox_add_deny_path(allowlist, file);
        g_assert_true(clawt_sandbox_check_links(allowlist, NULL));
    }

    clawt_test_remove_tree(base);
    paths_teardown(&paths);
}

/*
 * The walk of a denied directory is bounded, and the bound refuses: a
 * directory at the limit is walked and passes, one entry more and the
 * box is refused, naming the directory -- never checked halfway and let
 * through.
 */
static void
test_a_denied_directory_past_the_walk_limit_is_refused(void)
{
    Paths paths = { 0 };
    g_autoptr(GError) error = NULL;
    g_autofree gchar *base = NULL;
    g_autofree gchar *extra = NULL;
    guint i;

    paths_setup(&paths);
    base = g_path_get_dirname(paths.root);

    for (i = 0; i < CLAWT_SANDBOX_LINK_WALK_LIMIT; i++) {
        g_autofree gchar *name = g_strdup_printf("%s/f%05u",
                                                 paths.secret_dir, i);

        g_assert_true(g_file_set_contents(name, "", 0, NULL));
    }

    {
        g_autoptr(ClawtSandbox) at_limit =
            clawt_sandbox_new(CLAWT_CONFINE_BWRAP, paths.root);

        clawt_sandbox_add_deny_path(at_limit, paths.secret_dir);
        g_assert_true(clawt_sandbox_check_links(at_limit, &error));
        g_assert_no_error(error);
    }

    extra = g_build_filename(paths.secret_dir, "one-more", NULL);
    g_assert_true(g_file_set_contents(extra, "", 0, NULL));

    {
        g_autoptr(ClawtSandbox) over =
            clawt_sandbox_new(CLAWT_CONFINE_BWRAP, paths.root);
        g_autofree gchar *limit = g_strdup_printf(
            "more than %d entries", CLAWT_SANDBOX_LINK_WALK_LIMIT);

        clawt_sandbox_add_deny_path(over, paths.secret_dir);
        g_assert_false(clawt_sandbox_check_links(over, &error));
        g_assert_error(error, CLAWT_ERROR, CLAWT_ERROR_CONFINEMENT);
        g_assert_nonnull(strstr(error->message, paths.secret_dir));
        g_assert_nonnull(strstr(error->message, limit));
    }

    clawt_test_remove_tree(base);
    paths_teardown(&paths);
}

/*
 * A denied directory is covered with a tmpfs, which hides names and not
 * inodes: a key inside it with a second name elsewhere is still there.
 * The directory is walked for exactly that.
 */
static void
test_hardlink_inside_denied_directory_is_refused(void)
{
    Paths paths = { 0 };
    g_autoptr(ClawtSandbox) sandbox = NULL;
    g_autoptr(GError) error = NULL;
    g_autofree gchar *file = NULL;
    g_autofree gchar *nested = NULL;
    g_autofree gchar *base = NULL;

    paths_setup(&paths);
    base = g_path_get_dirname(paths.root);

    nested = g_build_filename(paths.secret_dir, "deeper", NULL);
    g_assert_cmpint(g_mkdir_with_parents(nested, 0700), ==, 0);
    file = linked_file(nested, "token", paths.outside);

    sandbox = clawt_sandbox_new(CLAWT_CONFINE_BWRAP, paths.root);
    clawt_sandbox_add_deny_path(sandbox, paths.secret_dir);

    g_assert_false(clawt_sandbox_check_links(sandbox, &error));
    g_assert_error(error, CLAWT_ERROR, CLAWT_ERROR_CONFINEMENT);
    g_assert_nonnull(strstr(error->message, file));

    clawt_test_remove_tree(base);
    paths_teardown(&paths);
}

/* ── The environment a box owns ──────────────────────────────────── */

static const gchar *
env_value(GStrv env, const gchar *name)
{
    gsize length = strlen(name);
    guint i;

    for (i = 0; env[i] != NULL; i++) {
        if (strncmp(env[i], name, length) == 0 && env[i][length] == '=')
            return env[i] + length + 1;
    }

    return NULL;
}

static guint
env_count(GStrv env, const gchar *name)
{
    gsize length = strlen(name);
    guint count = 0;
    guint i;

    for (i = 0; env[i] != NULL; i++) {
        if (strncmp(env[i], name, length) == 0 && env[i][length] == '=')
            count++;
    }

    return count;
}

/*
 * TMPDIR, HOME and XDG_* belong to the box.  An agent's env: naming a
 * host directory the box binds writable used to put that directory back
 * where the box's private /tmp should be.
 */
static void
test_bwrap_owns_tmpdir_home_and_xdg(void)
{
    g_autoptr(ClawtSandbox) sandbox =
        clawt_sandbox_new(CLAWT_CONFINE_BWRAP, "/tmp");
    g_auto(GStrv) env = NULL;
    const gchar *input[] = {
        "TMPDIR=/srv/exchange", "HOME=/srv/exchange",
        "XDG_CONFIG_HOME=/srv/exchange/config",
        "XDG_RUNTIME_DIR=/srv/exchange/run", "XDG_SESSION_TYPE=x11",
        "PATH=/usr/bin", "KEEP_ME=yes", NULL
    };

    env = clawt_sandbox_wrap_environment(sandbox, input);

    g_assert_cmpstr(env_value(env, "TMPDIR"), ==, "/tmp");
    g_assert_cmpstr(env_value(env, "HOME"), ==, g_get_home_dir());
    g_assert_cmpstr(env_value(env, "XDG_CONFIG_HOME"), ==,
                    g_get_user_config_dir());
    g_assert_cmpstr(env_value(env, "XDG_RUNTIME_DIR"), ==,
                    g_get_user_runtime_dir());

    /* Once each: getenv() takes the first, so a duplicate is a lie. */
    g_assert_cmpuint(env_count(env, "TMPDIR"), ==, 1);
    g_assert_cmpuint(env_count(env, "HOME"), ==, 1);
    g_assert_cmpuint(env_count(env, "XDG_CONFIG_HOME"), ==, 1);

    /* Every XDG_* is the box's, including ones it does not set. */
    g_assert_null(env_value(env, "XDG_SESSION_TYPE"));

    /* Nothing the agent wrote about them survives anywhere. */
    {
        guint i;

        for (i = 0; env[i] != NULL; i++)
            g_assert_null(strstr(env[i], "/srv/exchange"));
    }

    /* Everything else passes through. */
    g_assert_cmpstr(env_value(env, "PATH"), ==, "/usr/bin");
    g_assert_cmpstr(env_value(env, "KEEP_ME"), ==, "yes");

    g_assert_true(clawt_sandbox_environment_is_owned("XDG_DATA_DIRS"));
    g_assert_false(clawt_sandbox_environment_is_owned("PATH"));
}

/* No sandbox, no opinion: the other modes pass the environment through. */
static void
test_other_modes_leave_the_environment(void)
{
    g_autoptr(ClawtSandbox) sandbox =
        clawt_sandbox_new(CLAWT_CONFINE_WORKSPACE, "/tmp");
    g_auto(GStrv) env = NULL;
    const gchar *input[] = { "TMPDIR=/var/tmp/mine", "HOME=/h", NULL };

    env = clawt_sandbox_wrap_environment(sandbox, input);

    g_assert_cmpstr(env_value(env, "TMPDIR"), ==, "/var/tmp/mine");
    g_assert_cmpstr(env_value(env, "HOME"), ==, "/h");
    g_assert_null(env[2]);
}

/*
 * A private home is a tmpfs, and it has to come before every bind --
 * bwrap applies operations in order, so a tmpfs after the workspace bind
 * would cover the workspace when the workspace is under $HOME.
 */
static void
test_private_home_comes_before_the_binds(void)
{
    Paths paths = { 0 };
    g_autoptr(ClawtSandbox) sandbox = NULL;
    g_auto(GStrv) wrapped = NULL;
    g_autofree gchar *home = NULL;
    g_autofree gchar *root = NULL;
    const gchar *argv[] = { "true", NULL };
    gint home_at;
    gint root_at;
    gint runtime_at;

    paths_setup(&paths);
    root = clawt_canonicalize_missing(paths.root);
    home = g_path_get_dirname(root);

    sandbox = clawt_sandbox_new(CLAWT_CONFINE_BWRAP, paths.root);
    clawt_sandbox_set_private_home(sandbox, home);

    wrapped = clawt_sandbox_wrap_argv(sandbox, argv);

    home_at = find_pair(wrapped, "--tmpfs", home);
    root_at = find_pair(wrapped, "--bind", root);
    runtime_at = find_pair(wrapped, "--dir", g_get_user_runtime_dir());

    g_assert_cmpint(home_at, >=, 0);
    g_assert_cmpint(root_at, >, home_at);
    g_assert_cmpint(runtime_at, >, home_at);

    /* And a box without one has no home at all, as it always had. */
    {
        g_autoptr(ClawtSandbox) plain =
            clawt_sandbox_new(CLAWT_CONFINE_BWRAP, paths.root);
        g_auto(GStrv) bare = clawt_sandbox_wrap_argv(plain, argv);

        g_assert_cmpint(find_pair(bare, "--tmpfs", home), ==, -1);
    }

    paths_teardown(&paths);
}

/*
 * The description stops saying the agent's own tools reach the host once
 * they are in a box of their own.
 */
static void
test_description_knows_the_agent_is_confined(void)
{
    g_autoptr(ClawtSandbox) sandbox =
        clawt_sandbox_new(CLAWT_CONFINE_BWRAP, "/tmp");
    g_autofree gchar *before = clawt_sandbox_describe(sandbox);
    g_autofree gchar *after = NULL;

    clawt_sandbox_set_agent_confined(sandbox, TRUE);
    after = clawt_sandbox_describe(sandbox);

    g_assert_nonnull(strstr(before, "run on the host outside it"));
    g_assert_null(strstr(after, "run on the host outside it"));
    g_assert_nonnull(strstr(after, "confined separately"));
}

/*
 * Every confine mode says the agent's own tools are boxed when they are,
 * and "no restrictions" is then said of the computer's tool only.
 */
static void
test_description_confined_agent_in_every_mode(void)
{
    static const ClawtConfineMode modes[] = {
        CLAWT_CONFINE_NONE, CLAWT_CONFINE_WORKSPACE,
        CLAWT_CONFINE_ALLOWLIST, CLAWT_CONFINE_BWRAP
    };
    guint i;

    for (i = 0; i < G_N_ELEMENTS(modes); i++) {
        g_autoptr(ClawtSandbox) sandbox =
            clawt_sandbox_new(modes[i], "/tmp");
        g_autofree gchar *open_text = clawt_sandbox_describe(sandbox);
        g_autofree gchar *boxed = NULL;

        clawt_sandbox_set_agent_confined(sandbox, TRUE);
        boxed = clawt_sandbox_describe(sandbox);

        g_assert_nonnull(strstr(boxed, "confined separately"));
        g_assert_null(strstr(boxed, "run on the host outside it"));
        g_assert_null(strstr(boxed, "You are running on the host"));

        /* The control: an unboxed agent reads what it always did. */
        g_assert_null(strstr(open_text, "confined separately"));
        if (modes[i] == CLAWT_CONFINE_NONE) {
            g_assert_true(g_str_has_prefix(open_text,
                "You are running on the host with no restrictions."));
            g_assert_nonnull(strstr(boxed,
                "clawtilla_computer_exec have no restrictions."));
        }
    }
}

int
main(int argc, char *argv[])
{
    g_test_init(&argc, &argv, NULL);

    g_test_add_func("/sandbox/workspace-confines", test_workspace_confines_to_root);
    g_test_add_func("/sandbox/dotdot", test_dotdot_traversal_is_refused);
    g_test_add_func("/sandbox/trailing-slash", test_a_trailing_slash_is_the_same_path);
    g_test_add_func("/sandbox/glued-option-path",
                    test_a_path_glued_to_an_option_is_checked);
    g_test_add_func("/sandbox/relative-is-the-roots",
                    test_a_relative_path_is_the_roots);
    g_test_add_func("/sandbox/mounts-general-to-specific",
                    test_mounts_go_general_to_specific);
    g_test_add_func("/sandbox/dotdot-after-missing",
                    test_dotdot_after_a_missing_component_is_refused);
    g_test_add_func("/sandbox/symlink", test_symlink_escape_is_refused);
    g_test_add_func("/sandbox/prefix-not-containment",
                    test_prefix_is_not_containment);
    g_test_add_func("/sandbox/deny-beats-allow", test_deny_beats_allow);
    g_test_add_func("/sandbox/allowlist", test_allowlist_widens_but_not_indefinitely);
    g_test_add_func("/sandbox/forbidden-path-argv",
                    test_command_naming_a_forbidden_path_is_refused);
    g_test_add_func("/sandbox/path-in-option", test_path_inside_an_option_is_checked);
    g_test_add_func("/sandbox/escalation", test_escalation_is_refused);
    g_test_add_func("/sandbox/escalation-via-shell",
                    test_escalation_through_a_shell_is_refused);
    g_test_add_func("/sandbox/path-via-shell",
                    test_forbidden_path_through_a_shell_is_refused);
    g_test_add_func("/sandbox/allow-sudo", test_allow_sudo_permits_it);
    g_test_add_func("/sandbox/ordinary-command", test_ordinary_command_is_permitted);
    g_test_add_func("/sandbox/plain-options", test_plain_options_are_not_paths);
    g_test_add_func("/sandbox/none", test_none_permits_everything);
    g_test_add_func("/sandbox/bwrap-availability", test_bwrap_availability_is_checked);
    g_test_add_func("/sandbox/bwrap-wrapping", test_bwrap_wrapping);
    g_test_add_func("/sandbox/remove-mount-path", test_remove_mount_path);
    g_test_add_func("/sandbox/denials-follow-the-binds",
                    test_denials_follow_the_binds);
    g_test_add_func("/sandbox/missing-denial-is-not-made",
                    test_a_missing_denial_is_not_made);
    g_test_add_func("/sandbox/no-wrap-otherwise", test_non_bwrap_modes_do_not_wrap);
    g_test_add_func("/sandbox/bwrap-denies", test_bwrap_denies_reach_the_sandbox);
    g_test_add_func("/sandbox/bwrap-deny-unbound",
                    test_bwrap_ignores_a_deny_it_never_bound);
    g_test_add_func("/sandbox/description-scope",
                    test_description_names_the_tool_it_applies_to);
    g_test_add_func("/sandbox/description", test_description_states_the_limits);
    g_test_add_func("/sandbox/runtime-opens-not-seen",
                    test_argument_checking_cannot_see_runtime_opens);
    g_test_add_func("/sandbox/hardlink-ro-bind",
                    test_hardlinked_ro_bind_is_refused);
    g_test_add_func("/sandbox/hardlink-deny",
                    test_hardlinked_deny_is_refused);
    g_test_add_func("/sandbox/hardlink-deny-dir",
                    test_hardlink_inside_denied_directory_is_refused);
    g_test_add_func("/sandbox/hardlink-walk-limit",
                    test_a_denied_directory_past_the_walk_limit_is_refused);
    g_test_add_func("/sandbox/env-owned", test_bwrap_owns_tmpdir_home_and_xdg);
    g_test_add_func("/sandbox/env-other-modes",
                    test_other_modes_leave_the_environment);
    g_test_add_func("/sandbox/private-home-order",
                    test_private_home_comes_before_the_binds);
    g_test_add_func("/sandbox/description-agent-confined-every-mode",
                    test_description_confined_agent_in_every_mode);
    g_test_add_func("/sandbox/description-agent-confined",
                    test_description_knows_the_agent_is_confined);

    return g_test_run();
}
