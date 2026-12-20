/*
 * clawt-cloud-init.c - A NoCloud seed, so a stock cloud image is reachable
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 */

#include "clawtilla.h"
#include "computer/clawt-cloud-init.h"
#include "computer/clawt-guest-desktop.h"

#include <errno.h>
#include <string.h>
#include <glib/gstdio.h>

/*
 * The label NoCloud looks for.  cloud-init finds the seed by filesystem
 * label and nothing else, so this is not a name we are free to choose.
 */
#define SEED_VOLUME_ID "cidata"

void
clawt_cloud_init_append_quoted(GString *out, const gchar *value)
{
    const guchar *p;

    g_return_if_fail(out != NULL);

    g_string_append_c(out, '"');

    for (p = (const guchar *)(value != NULL ? value : ""); *p != '\0';
         p++) {
        switch (*p) {
        case '\\':
        case '"':
            g_string_append_c(out, '\\');
            g_string_append_c(out, (gchar)*p);
            break;
        case '\n':
            g_string_append(out, "\\n");
            break;
        case '\r':
            g_string_append(out, "\\r");
            break;
        case '\t':
            g_string_append(out, "\\t");
            break;
        default:
            /*
             * Every other control character as an escape: a raw one is
             * not allowed in a YAML scalar, and a CR at the end of a
             * .pub file copied from Windows broke the whole seed.
             */
            if (*p < 0x20 || *p == 0x7f)
                g_string_append_printf(out, "\\x%02x", *p);
            else
                g_string_append_c(out, (gchar)*p);
            break;
        }
    }

    g_string_append_c(out, '"');
}

/* The one quoting, under its old local name. */
#define append_quoted(out, value) clawt_cloud_init_append_quoted((out), (value))

/* Shortest target first; see render_mounts(). */
static gint
compare_by_target_depth(gconstpointer a, gconstpointer b)
{
    ClawtMount *const *ma = a;
    ClawtMount *const *mb = b;
    gsize la = strlen(clawt_mount_get_target(*ma));
    gsize lb = strlen(clawt_mount_get_target(*mb));

    if (la != lb)
        return la < lb ? -1 : 1;

    return g_strcmp0(clawt_mount_get_target(*ma),
                     clawt_mount_get_target(*mb));
}

/*
 * fstab entries for the shares the domain carries.
 *
 * A <filesystem> device hands the guest a tag and nothing else.  Nothing
 * mounted it, so every share was a device the guest never used -- and an
 * agent that went looking found an empty directory, created it by hand
 * to explain the absence to itself, and reported the whole feature as
 * missing.  The host side was correct throughout.
 *
 * Sorted shortest target first, because the exchange nests: the whole
 * directory read-only with read-write mounts inside it.  A child mounted
 * before its parent disappears the moment the parent arrives on top of
 * it.  A parent target is always a prefix of its children, so it is
 * always shorter.
 *
 * nofail, because a share whose backing daemon did not start must not
 * stop the guest booting.  A VM that will not boot because a directory
 * is missing is far worse than one that boots without it.
 */
static void
render_mounts(GString *out, GPtrArray *mounts)
{
    g_autoptr(GPtrArray) sorted = NULL;
    gboolean opened = FALSE;
    guint i;

    if (mounts == NULL || mounts->len == 0)
        return;

    /*
     * A plain array of borrowed pointers.  g_ptr_array_copy() carries the
     * source's element-free-func across, so a shallow copy of an array
     * that owns its mounts owns them a second time -- and freeing this
     * one took the caller's with it.
     */
    sorted = g_ptr_array_new();

    for (i = 0; i < mounts->len; i++)
        g_ptr_array_add(sorted, g_ptr_array_index(mounts, i));

    g_ptr_array_sort(sorted, compare_by_target_depth);

    for (i = 0; i < sorted->len; i++) {
        ClawtMount *mount = g_ptr_array_index(sorted, i);

        /*
         * Only virtiofs.  A bind mount belongs to a container and never
         * reaches a seed; emitting one here would put a device in fstab
         * that has nothing behind it.
         */
        if (clawt_mount_get_mount_type(mount) != CLAWT_MOUNT_VIRTIOFS)
            continue;

        g_autofree gchar *tag =
            clawt_mount_tag(clawt_mount_get_target(mount));

        /*
         * fstab separates its fields with whitespace and cloud-init has
         * not always escaped a target that holds some, so such a line
         * splits wrongly in the guest -- left out, and said, rather than
         * written (VENTURE #908 item 16).
         */
        if (strpbrk(clawt_mount_get_target(mount), " \t\n\r") != NULL) {
            g_warning("cloud-init: the share at '%s' is not mounted in the "
                      "guest: an fstab target cannot hold whitespace. "
                      "Give it a target without spaces.",
                      clawt_mount_get_target(mount));
            continue;
        }

        if (!opened) {
            g_string_append(out,
                "\n"
                "# The shares this VM carries. The first field is the\n"
                "# virtiofs tag, which is what the domain's <filesystem>\n"
                "# device names -- derived from the target rather than\n"
                "# being it, because qemu refuses a tag over 36 bytes.\n"
                "mounts:\n");
            opened = TRUE;
        }

        g_string_append(out, "  - [ ");
        append_quoted(out, tag);
        g_string_append(out, ", ");
        append_quoted(out, clawt_mount_get_target(mount));
        g_string_append(out, ", \"virtiofs\", ");
        append_quoted(out,
                      clawt_mount_get_mode(mount) == CLAWT_MOUNT_MODE_RO
                      ? "ro,nofail" : "defaults,nofail");
        g_string_append(out, ", \"0\", \"0\" ]\n");
    }
}

gchar *
clawt_cloud_init_build_user_data(const gchar       *user,
                                 const gchar       *authorized_key,
                                 const gchar       *hostname,
                                 ClawtGuestDesktop *desktop)
{
    return clawt_cloud_init_build_user_data_full(user, authorized_key,
                                                 hostname, desktop, NULL);
}

gchar *
clawt_cloud_init_build_user_data_full(const gchar       *user,
                                      const gchar       *authorized_key,
                                      const gchar       *hostname,
                                      ClawtGuestDesktop *desktop,
                                      GPtrArray         *mounts)
{
    return clawt_cloud_init_build_user_data_packages(user, authorized_key,
                                                     hostname, desktop,
                                                     mounts, NULL);
}

/*
 * The packages a guest with no desktop asks for.
 *
 * Its own block only when there is no desktop renderer to fold them
 * into: cloud-config has one top-level `packages:` key, and two would be
 * a duplicate YAML resolves by keeping the last -- so one of the lists
 * would reach nothing at all.
 *
 * A name the guest's package manager cannot find fails the *whole*
 * install, which on a desktop guest takes the desktop with it. Worth
 * saying wherever this list is offered.
 */
static void
render_packages(GString             *out,
                const gchar * const *packages,
                ClawtGuestFlavour    flavour)
{
    gsize i;

    if (packages == NULL || packages[0] == NULL)
        return;

    /*
     * A cloud image's package metadata is however old the image is, and
     * an install against a stale index fails on a package that has since
     * been rebuilt.  On Arch a refresh without an upgrade is a partial
     * upgrade, which the desktop's list already knew and this one did
     * not (VENTURE #908 item 8).
     */
    g_string_append(out, "package_update: true\n");

    if (clawt_guest_flavour_upgrades_before_install(flavour))
        g_string_append(out, "package_upgrade: true\n");
    g_string_append(out, "packages:\n");

    for (i = 0; packages[i] != NULL; i++) {
        g_string_append(out, "  - ");
        append_quoted(out, packages[i]);
        g_string_append_c(out, '\n');
    }
}

gchar *
clawt_cloud_init_build_user_data_packages(const gchar         *user,
                                          const gchar         *authorized_key,
                                          const gchar         *hostname,
                                          ClawtGuestDesktop   *desktop,
                                          GPtrArray           *mounts,
                                          const gchar * const *packages)
{
    return clawt_cloud_init_build_user_data_flavour(
        user, authorized_key, hostname, desktop, mounts, packages,
        CLAWT_GUEST_FLAVOUR_AUTO);
}

gchar *
clawt_cloud_init_build_user_data_flavour(const gchar         *user,
                                         const gchar         *authorized_key,
                                         const gchar         *hostname,
                                         ClawtGuestDesktop   *desktop,
                                         GPtrArray           *mounts,
                                         const gchar * const *packages,
                                         ClawtGuestFlavour    flavour)
{
    g_autoptr(GString) out = NULL;
    gboolean is_root;

    g_return_val_if_fail(user != NULL, NULL);

    out = g_string_new(NULL);
    is_root = g_strcmp0(user, "root") == 0;

    g_string_append(out,
        "#cloud-config\n"
        "# Generated by clawtilla, and rebuilt whenever the login, the key\n"
        "# or the hostname changes.  Edit computer.vm.* in clawtilla.yaml\n"
        "# rather than this file.\n");

    if (hostname != NULL) {
        g_string_append(out, "hostname: ");
        append_quoted(out, hostname);
        g_string_append(out, "\npreserve_hostname: false\n");
    }

    /*
     * No password is ever set on the account, so leaving password
     * authentication enabled could only ever admit somebody else.
     */
    g_string_append(out, "ssh_pwauth: false\n");

    /*
     * Left at its default, cloud-init prefixes root's authorized_keys with
     * a command that replaces the login with a message telling you not to
     * log in as root -- so the key appears installed and the login still
     * fails.
     */
    g_string_append_printf(out, "disable_root: %s\n",
                           is_root ? "false" : "true");

    /*
     * The key is named twice, and it has to be.
     *
     * cloud-init installs a key listed inside a `users:` entry while
     * *creating* that account, and it skips an account that already
     * exists -- which root always does.  So for the default login the
     * users list silently authorises nothing, and the guest boots with a
     * key it has never heard of.  The top-level list is handled by a
     * different module, which writes root's authorized_keys directly.
     *
     * Neither one covers both cases, so both are written.  A key
     * installed twice is the same key.
     */
    if (authorized_key != NULL) {
        g_string_append(out, "ssh_authorized_keys:\n  - ");
        append_quoted(out, authorized_key);
        g_string_append_c(out, '\n');
    }

    /*
     * Naming a user without "default" in the list means the image's own
     * default login -- fedora, debian, ubuntu, and so on -- is never
     * created, so the guest has exactly the one account clawtilla knows
     * about.
     */
    g_string_append(out, "users:\n  - name: ");
    append_quoted(out, user);
    g_string_append(out, "\n    lock_passwd: true\n");

    /*
     * No shell is named on purpose.  Asking for one the image does not
     * have leaves an account that exists and cannot log in, and cloud-init
     * already knows the distribution's default.
     */
    if (!is_root)
        g_string_append(out, "    sudo: \"ALL=(ALL) NOPASSWD:ALL\"\n");

    if (authorized_key != NULL) {
        g_string_append(out, "    ssh_authorized_keys:\n      - ");
        append_quoted(out, authorized_key);
        g_string_append_c(out, '\n');
    }

    /*
     * The session account goes in while the users: block is still open.
     * cloud-config is a mapping, so reopening users: further down would
     * not append to it -- YAML keeps the last value for a duplicate key
     * and silently discards everything under the first.
     */
    if (desktop != NULL)
        clawt_guest_desktop_render_account(desktop, out, authorized_key,
                                           user);

    /*
     * ...and everything that is not an account goes in after it, for the
     * same reason in reverse.
     */
    if (desktop != NULL)
        clawt_guest_desktop_render_setup(desktop, out, packages);
    else
        render_packages(out, packages, flavour);

    render_mounts(out, mounts);

    return g_string_free(g_steal_pointer(&out), FALSE);
}

gchar *
clawt_cloud_init_build_meta_data(const gchar *instance_id,
                                 const gchar *hostname)
{
    g_autoptr(GString) out = NULL;

    g_return_val_if_fail(instance_id != NULL, NULL);

    out = g_string_new(NULL);

    g_string_append(out, "instance-id: ");
    append_quoted(out, instance_id);
    g_string_append_c(out, '\n');

    if (hostname != NULL) {
        g_string_append(out, "local-hostname: ");
        append_quoted(out, hostname);
        g_string_append_c(out, '\n');
    }

    return g_string_free(g_steal_pointer(&out), FALSE);
}

const gchar *
clawt_cloud_init_find_tool(void)
{
    static const gchar *candidates[] = {
        "xorrisofs", "genisoimage", "mkisofs", NULL
    };
    gsize i;

    for (i = 0; candidates[i] != NULL; i++) {
        g_autofree gchar *found = g_find_program_in_path(candidates[i]);

        if (found != NULL)
            return candidates[i];
    }

    return NULL;
}

GStrv
clawt_cloud_init_build_iso_argv(const gchar *tool,
                                const gchar *iso_path,
                                const gchar *source_dir)
{
    GPtrArray *argv;

    g_return_val_if_fail(tool != NULL, NULL);
    g_return_val_if_fail(iso_path != NULL, NULL);
    g_return_val_if_fail(source_dir != NULL, NULL);

    argv = g_ptr_array_new_with_free_func(g_free);

    /*
     * Short options only.  xorrisofs, genisoimage and mkisofs agree on
     * these; they do not all agree on the long spellings.
     */
    g_ptr_array_add(argv, g_strdup(tool));
    g_ptr_array_add(argv, g_strdup("-o"));
    g_ptr_array_add(argv, g_strdup(iso_path));
    g_ptr_array_add(argv, g_strdup("-V"));
    g_ptr_array_add(argv, g_strdup(SEED_VOLUME_ID));
    g_ptr_array_add(argv, g_strdup("-J"));
    g_ptr_array_add(argv, g_strdup("-r"));
    g_ptr_array_add(argv, g_strdup(source_dir));
    g_ptr_array_add(argv, NULL);

    return (GStrv)g_ptr_array_free(argv, FALSE);
}

gchar *
clawt_cloud_init_write_seed(const gchar        *dir,
                            const gchar        *instance_id,
                            const gchar        *user,
                            const gchar        *authorized_key,
                            const gchar        *hostname,
                            ClawtGuestDesktop  *desktop,
                            GPtrArray          *mounts,
                            const gchar *const *packages,
                            GError            **error)
{
    return clawt_cloud_init_write_seed_flavour(dir, instance_id, user,
                                               authorized_key, hostname,
                                               desktop, mounts, packages,
                                               CLAWT_GUEST_FLAVOUR_AUTO,
                                               error);
}

gchar *
clawt_cloud_init_write_seed_flavour(const gchar        *dir,
                                    const gchar        *instance_id,
                                    const gchar        *user,
                                    const gchar        *authorized_key,
                                    const gchar        *hostname,
                                    ClawtGuestDesktop  *desktop,
                                    GPtrArray          *mounts,
                                    const gchar *const *packages,
                                    ClawtGuestFlavour   flavour,
                                    GError            **error)
{
    g_autofree gchar *seed_dir = NULL;
    g_autofree gchar *user_data = NULL;
    g_autofree gchar *meta_data = NULL;
    g_autofree gchar *user_data_path = NULL;
    g_autofree gchar *meta_data_path = NULL;
    g_autofree gchar *iso_path = NULL;
    g_autofree gchar *existing = NULL;
    g_autofree gchar *partial_path = NULL;
    g_autofree gchar *stamp_path = NULL;
    g_autofree gchar *stamp = NULL;
    g_autofree gchar *errors = NULL;
    g_auto(GStrv) argv = NULL;
    g_autoptr(GSubprocess) process = NULL;
    const gchar *tool;

    g_return_val_if_fail(dir != NULL, NULL);
    g_return_val_if_fail(instance_id != NULL, NULL);
    g_return_val_if_fail(user != NULL, NULL);

    seed_dir = g_build_filename(dir, "cloud-init", NULL);

    if (!clawt_ensure_dir(seed_dir, 0700, error))
        return NULL;

    user_data = clawt_cloud_init_build_user_data_flavour(
        user, authorized_key, hostname, desktop, mounts, packages, flavour);
    meta_data = clawt_cloud_init_build_meta_data(instance_id, hostname);

    user_data_path = g_build_filename(seed_dir, "user-data", NULL);
    meta_data_path = g_build_filename(seed_dir, "meta-data", NULL);
    iso_path = g_build_filename(dir, "seed.iso", NULL);
    partial_path = g_build_filename(dir, "seed.iso.part", NULL);
    stamp_path = g_build_filename(dir, "seed.iso.built", NULL);
    stamp = g_strconcat(meta_data, "\n", user_data, NULL);

    /*
     * Rebuilding an identical seed on every start would be wasted work,
     * and would keep handing the guest a new image to notice.  The
     * question is what the ISO was *built from*, so it is answered by a
     * stamp written after the ISO is in place -- never by user-data,
     * which is written before the ISO writer runs: a writer that failed
     * left the new user-data beside the old seed.iso, and the next start
     * took that as current and booted the old seed (VENTURE #880).
     */
    if (g_file_get_contents(stamp_path, &existing, NULL, NULL) &&
        g_strcmp0(existing, stamp) == 0 &&
        g_file_test(iso_path, G_FILE_TEST_EXISTS))
        return g_steal_pointer(&iso_path);

    /* Gone first, so nothing that fails below can leave it claiming. */
    if (g_unlink(stamp_path) != 0 && errno != ENOENT) {
        g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_COMPUTER_PROVISION,
                    "could not remove %s: %s", stamp_path,
                    g_strerror(errno));
        return NULL;
    }

    if (!clawt_write_file_atomic(user_data_path, user_data, -1, 0600, FALSE,
                                 error))
        return NULL;

    if (!clawt_write_file_atomic(meta_data_path, meta_data, -1, 0600, FALSE,
                                 error))
        return NULL;

    tool = clawt_cloud_init_find_tool();

    if (tool == NULL) {
        g_set_error_literal(error, CLAWT_ERROR,
                            CLAWT_ERROR_COMPUTER_PROVISION,
                            "no ISO writer is installed, so this VM cannot "
                            "be handed its cloud-init seed: install xorriso "
                            "(Fedora: xorriso), or set "
                            "computer.vm.cloud_init to false and put a "
                            "login and key into the image yourself");
        return NULL;
    }

    /*
     * Built under a temporary name and renamed: a writer that dies
     * halfway must not leave a truncated seed.iso a VM then boots.
     */
    g_unlink(partial_path);
    argv = clawt_cloud_init_build_iso_argv(tool, partial_path, seed_dir);

    process = g_subprocess_newv((const gchar * const *)argv,
                                G_SUBPROCESS_FLAGS_STDOUT_SILENCE |
                                G_SUBPROCESS_FLAGS_STDERR_PIPE,
                                error);

    if (process == NULL) {
        g_prefix_error(error, "building the cloud-init seed: ");
        return NULL;
    }

    /* Read, so a chatty writer cannot fill the pipe and wait for ever. */
    if (!g_subprocess_communicate_utf8(process, NULL, NULL, NULL,
                                       &errors, error)) {
        g_unlink(partial_path);
        g_prefix_error(error, "%s could not build %s: ", tool, iso_path);
        return NULL;
    }

    if (!g_subprocess_get_successful(process)) {
        g_unlink(partial_path);
        g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_COMPUTER_PROVISION,
                    "%s could not build %s (exit %d)%s%s", tool, iso_path,
                    g_subprocess_get_if_exited(process)
                        ? g_subprocess_get_exit_status(process) : -1,
                    (errors != NULL && *g_strstrip(errors) != '\0')
                        ? ": " : "",
                    errors != NULL ? errors : "");
        return NULL;
    }

    if (g_rename(partial_path, iso_path) != 0) {
        g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_COMPUTER_PROVISION,
                    "could not move %s into place: %s", iso_path,
                    g_strerror(errno));
        g_unlink(partial_path);
        return NULL;
    }

    if (!clawt_write_file_atomic(stamp_path, stamp, -1, 0600, FALSE, error))
        return NULL;

    return g_steal_pointer(&iso_path);
}

gchar *
clawt_cloud_init_public_key(const gchar  *private_key_path,
                            GError      **error)
{
    g_autofree gchar *pub_path = NULL;
    g_autofree gchar *contents = NULL;
    g_autofree gchar *stdout_text = NULL;
    g_autofree gchar *stderr_text = NULL;
    g_autoptr(GSubprocess) process = NULL;

    g_return_val_if_fail(private_key_path != NULL, NULL);

    pub_path = g_strconcat(private_key_path, ".pub", NULL);

    if (g_file_get_contents(pub_path, &contents, NULL, NULL))
        return g_strstrip(g_steal_pointer(&contents));

    /*
     * A key generated elsewhere may have arrived without its .pub, which
     * is not a reason to refuse: the public half is derivable.
     */
    process = g_subprocess_new(G_SUBPROCESS_FLAGS_STDOUT_PIPE |
                               G_SUBPROCESS_FLAGS_STDERR_PIPE,
                               error,
                               "ssh-keygen", "-y", "-f", private_key_path,
                               NULL);

    if (process == NULL)
        return NULL;

    if (!g_subprocess_communicate_utf8(process, NULL, NULL, &stdout_text,
                                       &stderr_text, error))
        return NULL;

    if (g_subprocess_get_exit_status(process) != 0) {
        g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_COMPUTER_PROVISION,
                    "could not read a public key from %s: %s -- note that "
                    "an encrypted key cannot be used here, because nothing "
                    "is present to type its passphrase",
                    private_key_path,
                    stderr_text != NULL ? g_strstrip(stderr_text)
                                        : "ssh-keygen failed");
        return NULL;
    }

    return g_strstrip(g_steal_pointer(&stdout_text));
}

gboolean
clawt_cloud_init_ensure_key(const gchar  *dir,
                            const gchar  *comment,
                            gchar       **key_path,
                            gchar       **public_key,
                            GError      **error)
{
    g_autofree gchar *path = NULL;
    g_autofree gchar *public = NULL;

    g_return_val_if_fail(dir != NULL, FALSE);
    g_return_val_if_fail(key_path != NULL, FALSE);
    g_return_val_if_fail(public_key != NULL, FALSE);

    if (!clawt_ensure_dir(dir, 0700, error))
        return FALSE;

    path = g_build_filename(dir, "id_ed25519", NULL);

    if (!g_file_test(path, G_FILE_TEST_EXISTS)) {
        g_autoptr(GSubprocess) process = NULL;

        process = g_subprocess_new(G_SUBPROCESS_FLAGS_STDOUT_SILENCE |
                                   G_SUBPROCESS_FLAGS_STDERR_PIPE,
                                   error,
                                   "ssh-keygen", "-t", "ed25519",
                                   "-N", "",
                                   "-C", comment != NULL ? comment
                                                         : "clawtilla",
                                   "-f", path, NULL);

        if (process == NULL) {
            g_prefix_error(error, "generating the VM's SSH key: ");
            return FALSE;
        }

        if (!g_subprocess_wait_check(process, NULL, error)) {
            g_prefix_error(error, "ssh-keygen could not create %s: ", path);
            return FALSE;
        }
    }

    public = clawt_cloud_init_public_key(path, error);

    if (public == NULL)
        return FALSE;

    *key_path = g_steal_pointer(&path);
    *public_key = g_steal_pointer(&public);

    return TRUE;
}
