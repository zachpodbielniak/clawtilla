/*
 * test-guest-desktop.c - A GNOME session inside the agent's own VM
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * Everything here is a pure function, and that is the point.  The other
 * way to find out that this rendering is wrong is to boot a VM, wait for
 * a distribution to install a desktop over the network, and look at a
 * black screen with nothing to say why.
 */

#include <clawtilla.h>

#include <string.h>

#include "clawt-test-util.h"

static ClawtGuestDesktop *
build(const gchar *session_user)
{
    static const gchar *const packages[] = {
        "gdm", "gnome-shell", NULL
    };
    ClawtGuestDesktop *desktop = clawt_guest_desktop_new(session_user);

    clawt_guest_desktop_set_packages(desktop, packages);
    clawt_guest_desktop_set_mcp_repo(desktop, "https://example.invalid/x.git");

    return desktop;
}

/*
 * GDM refuses to log root in, and the default ssh_user is root -- so a VM
 * left entirely alone needs a second account or it has no session at all.
 */
static void
test_root_gets_a_separate_session_account(void)
{
    g_autofree gchar *user = clawt_guest_desktop_resolve_user(NULL, "root");

    g_assert_cmpstr(user, ==, "clawt");
}

/*
 * A login that GDM will accept is used as it stands, so there is one
 * account rather than two for no reason.
 */
static void
test_a_non_root_login_is_used_as_it_is(void)
{
    g_autofree gchar *user = clawt_guest_desktop_resolve_user(NULL, "fedora");

    g_assert_cmpstr(user, ==, "fedora");
}

static void
test_a_named_session_user_wins(void)
{
    g_autofree gchar *user =
        clawt_guest_desktop_resolve_user("kiosk", "root");

    g_assert_cmpstr(user, ==, "kiosk");
}

/*
 * Nothing configured at all still has to name somebody.  Returning NULL
 * here would render a cloud-config with an empty AutomaticLogin, which
 * GDM accepts and then logs nobody in.
 */
static void
test_no_login_at_all_still_names_an_account(void)
{
    g_autofree gchar *user = clawt_guest_desktop_resolve_user(NULL, NULL);

    g_assert_cmpstr(user, ==, "clawt");
}

/*
 * cloud-config is a mapping, and a duplicate key is not an error in YAML:
 * the last one wins and everything under the first is discarded without a
 * word. Both halves of the desktop -- the account and everything else --
 * are appended around an existing document, so this is the mistake that
 * is easiest to make and hardest to see.
 */
static void
test_the_document_names_no_key_twice(void)
{
    g_autoptr(ClawtGuestDesktop) desktop = build("clawt");
    g_autofree gchar *data =
        clawt_cloud_init_build_user_data("root", "ssh-ed25519 AAAA x",
                                         "clawt-vm", desktop);
    g_auto(GStrv) lines = g_strsplit(data, "\n", -1);
    g_autoptr(GHashTable) seen =
        g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
    gsize i;

    for (i = 0; lines[i] != NULL; i++) {
        const gchar *line = lines[i];
        const gchar *colon;

        /* Only top-level keys: anything indented belongs to one. */
        if (line[0] == '\0' || g_ascii_isspace(line[0]) || line[0] == '#')
            continue;

        colon = strchr(line, ':');

        if (colon == NULL)
            continue;

        {
            g_autofree gchar *key = g_strndup(line, (gsize)(colon - line));

            g_assert_false(g_hash_table_contains(seen, key));
            g_hash_table_add(seen, g_steal_pointer(&key));
        }
    }

    /* And the keys that matter are all there exactly once. */
    g_assert_true(g_hash_table_contains(seen, "users"));
    g_assert_true(g_hash_table_contains(seen, "packages"));
    g_assert_true(g_hash_table_contains(seen, "write_files"));
    g_assert_true(g_hash_table_contains(seen, "runcmd"));
}

/*
 * The session account is created, authorised with the same key, and the
 * root login it runs commands as is left alone.
 */
static void
test_both_accounts_are_created(void)
{
    g_autoptr(ClawtGuestDesktop) desktop = build("clawt");
    g_autofree gchar *data =
        clawt_cloud_init_build_user_data("root", "ssh-ed25519 AAAA x",
                                         "clawt-vm", desktop);

    g_assert_nonnull(strstr(data, "- name: \"root\""));
    g_assert_nonnull(strstr(data, "- name: \"clawt\""));

    /*
     * The key reaches the session account too, and has to: the MCP server
     * runs as whoever is logged in at the screen, so it is reached by an
     * SSH connection as that account rather than as root.
     */
    g_assert_cmpint(clawt_test_count_substrings(data, "ssh-ed25519 AAAA x"),
                    ==, 3);
}

/*
 * ...and one account when they are the same login.  cloud-init names a
 * duplicate as an error and then creates neither, which would leave a VM
 * nothing can log into.
 */
static void
test_one_account_when_the_logins_match(void)
{
    g_autoptr(ClawtGuestDesktop) desktop = build("fedora");
    g_autofree gchar *data =
        clawt_cloud_init_build_user_data("fedora", "ssh-ed25519 AAAA x",
                                         "clawt-vm", desktop);

    g_assert_cmpint(clawt_test_count_substrings(data, "- name: \"fedora\""),
                    ==, 1);
}

/*
 * There is nobody at the console to type a password, and until a session
 * exists there is nothing to drive: the extension runs inside GNOME Shell.
 */
static void
test_autologin_names_the_session_account(void)
{
    g_autoptr(ClawtGuestDesktop) desktop = build("clawt");
    g_autofree gchar *data =
        clawt_cloud_init_build_user_data("root", NULL, "clawt-vm", desktop);

    g_assert_nonnull(strstr(data, "AutomaticLoginEnable=true"));
    g_assert_nonnull(strstr(data, "AutomaticLogin=clawt"));

    /*
     * One file: the one this family's GDM reads.  An unplaced image
     * falls back to Fedora, which is /etc/gdm/custom.conf.
     *
     * This used to assert that *both* Fedora's and Debian's were
     * written, which encoded the shotgun as the intention -- and a test
     * that says "we write both" cannot notice that there is a third.
     * Ubuntu's is /etc/gdm3/custom.conf, and it was never written at
     * all. See /guest-desktop/autologin/one-file-per-family.
     */
    g_assert_nonnull(strstr(data, "/etc/gdm/custom.conf"));
    g_assert_null(strstr(data, "/etc/gdm3/"));

    /* A cloud image boots to multi-user.target and would never start it. */
    g_assert_nonnull(strstr(data, "set-default, graphical.target"));
}

static void
test_autologin_can_be_turned_off(void)
{
    g_autoptr(ClawtGuestDesktop) desktop = build("clawt");
    g_autofree gchar *data = NULL;

    clawt_guest_desktop_set_autologin(desktop, FALSE);
    data = clawt_cloud_init_build_user_data("root", NULL, "clawt-vm",
                                            desktop);

    g_assert_null(strstr(data, "AutomaticLoginEnable"));

    /*
     * The *starting* of it, not the name. The installer names the unit
     * too, to check a desktop arrived at all, and that check is wanted
     * whether or not anybody is logged in automatically -- so a bare
     * substring match here failed the moment it was added.
     */
    g_assert_null(strstr(data, "systemctl enable --now gdm"));
}

/*
 * The three things that would each, on their own, leave the agent looking
 * at a desktop it cannot touch: an extension that is not enabled, a
 * consent dialog nobody is there to dismiss, and a lock screen nobody can
 * answer.
 */
static void
test_automation_needs_nobody_present(void)
{
    g_autoptr(ClawtGuestDesktop) desktop = build("clawt");
    g_autofree gchar *data =
        clawt_cloud_init_build_user_data("root", NULL, "clawt-vm", desktop);

    g_assert_nonnull(strstr(data,
        "enabled-extensions=['desktop-automation@gnomemcp.github.io']"));
    g_assert_nonnull(strstr(data, "consent-acknowledged=true"));
    g_assert_nonnull(strstr(data, "lock-enabled=false"));

    /*
     * The extension still starts with automation switched off in memory,
     * and the only other way to switch it on is a click on the top bar.
     */
    g_assert_nonnull(strstr(data,
        "io.github.gnomemcp.DesktopAutomation.SetEnabled"));
    g_assert_nonnull(strstr(data, "/etc/xdg/autostart/"));

    /*
     * And it must NOT set X-GNOME-Autostart-Phase.  gnome-session stopped
     * managing session services, so an entry that sets it is skipped --
     * the script never ran, and every tool answered "Automation disabled
     * by user. Enable from top bar indicator." on a machine with no top
     * bar to click.
     */
    g_assert_null(strstr(data, "X-GNOME-Autostart-Phase"));
}

/*
 * The prerequisites for building the MCP server are added by the renderer
 * rather than listed in the config, so trimming the package list cannot
 * silently disable automation.
 */
static void
test_the_mcp_prerequisites_are_not_the_operators_problem(void)
{
    g_autoptr(ClawtGuestDesktop) desktop = build("clawt");
    g_autofree gchar *data =
        clawt_cloud_init_build_user_data("root", NULL, "clawt-vm", desktop);

    g_assert_nonnull(strstr(data, "- \"git\""));
    g_assert_nonnull(strstr(data, "- \"python3-gobject\""));
    g_assert_nonnull(strstr(data, "https://example.invalid/x.git"));

    /*
     * A virtualenv, because Fedora refuses a pip install into an
     * externally-managed /usr; --system-site-packages, because PyGObject
     * comes from the distribution and building it here would want a
     * compiler and a set of -devel packages for a library already
     * installed.
     */
    g_assert_nonnull(strstr(data, "python3 -m venv --system-site-packages"));

    /*
     * And no version constraints of clawtilla's own.  Those belong in the
     * pyproject of the thing being cloned, where they can be raised in
     * step with the code that needs raising; a copy held here would go
     * stale silently and in the wrong direction.
     */
    g_assert_null(strstr(data, "\"mcp<"));
    g_assert_null(strstr(data, "\"mcp>"));
}

static void
test_a_desktop_without_mcp_installs_no_automation(void)
{
    g_autoptr(ClawtGuestDesktop) desktop = build("clawt");
    g_autofree gchar *data = NULL;

    clawt_guest_desktop_set_install_mcp(desktop, FALSE);
    data = clawt_cloud_init_build_user_data("root", NULL, "clawt-vm",
                                            desktop);

    g_assert_null(strstr(data, "consent-acknowledged"));
    g_assert_null(strstr(data, "example.invalid"));

    /* ...but the desktop itself is still installed and logged in. */
    g_assert_nonnull(strstr(data, "AutomaticLogin=clawt"));

    /* The lock screen is still nobody's to answer. */
    g_assert_nonnull(strstr(data, "lock-enabled=false"));
}

/*
 * A headless VM is unchanged.  This is the configuration every existing
 * agent has, so it is the one that must not have moved.
 */
static void
test_no_desktop_renders_nothing_extra(void)
{
    g_autofree gchar *data =
        clawt_cloud_init_build_user_data("root", "ssh-ed25519 AAAA x",
                                         "clawt-vm", NULL);

    g_assert_null(strstr(data, "packages:"));
    g_assert_null(strstr(data, "write_files:"));
    g_assert_null(strstr(data, "runcmd:"));
}


/* ── Which distribution is in there ──────────────────────────────── */

static gchar *render_for(ClawtGuestFlavour flavour);

/*
 * The catalog is authoritative, and every image in it must place itself.
 * An entry that resolves to AUTO would install Fedora names into
 * whatever it actually is, and the only symptom is a failed package
 * install inside a guest's log.
 */
static void
test_every_catalog_image_knows_its_family(void)
{
    gsize n = 0;
    const ClawtVmImageSource *catalog = clawt_vm_image_catalog(&n);
    gsize i;

    g_assert_cmpuint(n, >, 0);

    for (i = 0; i < n; i++) {
        g_assert_cmpint(catalog[i].flavour, !=, CLAWT_GUEST_FLAVOUR_AUTO);
        g_assert_cmpint(clawt_vm_image_flavour(catalog[i].id), ==,
                        catalog[i].flavour);
    }
}

/*
 * An image somebody fetched keeps the distribution in its filename, and
 * that is the only clue there is short of booting it.
 */
static void
test_a_downloaded_image_is_placed_by_its_name(void)
{
    g_assert_cmpint(clawt_vm_image_flavour(
                        "/var/lib/img/Fedora-Cloud-Base-Generic-44-1.5"
                        ".x86_64.qcow2"),
                    ==, CLAWT_GUEST_FLAVOUR_FEDORA);

    g_assert_cmpint(clawt_vm_image_flavour(
                        "/var/lib/img/debian-13-generic-amd64.qcow2"),
                    ==, CLAWT_GUEST_FLAVOUR_DEBIAN);

    g_assert_cmpint(clawt_vm_image_flavour(
                        "/var/lib/img/CentOS-Stream-GenericCloud-10.qcow2"),
                    ==, CLAWT_GUEST_FLAVOUR_ENTERPRISE);

    /*
     * A directory is not a clue: it names an account or a project.  This
     * line used to assert UBUNTU, which is the same rule that placed
     * /home/ubuntu/.../Arch-Linux-...qcow2 as Ubuntu (VENTURE #879).
     */
    g_assert_cmpint(clawt_vm_image_flavour("~/images/ubuntu/disk.qcow2"),
                    ==, CLAWT_GUEST_FLAVOUR_AUTO);
}

/*
 * The account the image store lives under named the distribution: the
 * first marker anywhere in the path won, so an Arch image under
 * /home/ubuntu was given apt's package names and a Debian image under
 * /home/fedora dnf's -- the whole install failed in the guest and nothing
 * on the host said why (VENTURE #879).  The file decides, and a fetched
 * image's recorded URL decides before its name does.
 */
static void
test_the_home_directory_is_not_the_distribution(void)
{
    g_autofree gchar *dir = g_dir_make_tmp("clawt-flavour-XXXXXX", NULL);
    g_autofree gchar *fedora = g_build_filename(dir, "fedora", NULL);
    g_autofree gchar *image = g_build_filename(fedora, "disk.qcow2", NULL);
    g_autofree gchar *source = g_strconcat(image, ".source", NULL);

    g_assert_cmpint(clawt_vm_image_flavour(
                        "/home/ubuntu/.clawtilla/images/vm/"
                        "Arch-Linux-x86_64-cloudimg.qcow2"),
                    ==, CLAWT_GUEST_FLAVOUR_ARCH);
    g_assert_cmpint(clawt_vm_image_flavour(
                        "/home/fedora/.clawtilla/images/vm/"
                        "debian-13-generic-amd64.qcow2"),
                    ==, CLAWT_GUEST_FLAVOUR_DEBIAN);
    g_assert_cmpint(clawt_vm_image_flavour(
                        "/home/fedora/.clawtilla/images/vm/"
                        "noble-server-cloudimg-amd64.img"),
                    ==, CLAWT_GUEST_FLAVOUR_UBUNTU);
    g_assert_cmpint(clawt_vm_image_flavour("/home/debian/vms/disk.qcow2"),
                    ==, CLAWT_GUEST_FLAVOUR_AUTO);

    /* A renamed fetch is still placed by where the store fetched it. */
    g_assert_cmpint(g_mkdir_with_parents(fedora, 0700), ==, 0);
    g_assert_true(g_file_set_contents(image, "", 0, NULL));
    g_assert_true(g_file_set_contents(
        source, "https://cloud.debian.org/images/cloud/trixie/latest/"
                "debian-13-generic-amd64.qcow2\n", -1, NULL));
    g_assert_cmpint(clawt_vm_image_flavour(image), ==,
                    CLAWT_GUEST_FLAVOUR_DEBIAN);

    clawt_test_remove_tree(dir);
}

/*
 * Ubuntu's own cloud images never say "ubuntu" -- the file is
 * `noble-server-cloudimg-amd64.img`, named after the release adjective.
 * Matching only on the distribution name would place every Ubuntu image
 * as unknown.
 */
static void
test_an_ubuntu_image_does_not_say_ubuntu(void)
{
    g_assert_cmpint(clawt_vm_image_flavour(
                        "noble-server-cloudimg-amd64.img"),
                    ==, CLAWT_GUEST_FLAVOUR_UBUNTU);
}

/*
 * The one entry in the whole table where Debian and Ubuntu disagree, and
 * it fails on both if a single family has to pick.  Debian stable has no
 * `firefox` package -- only `firefox-esr` -- and Ubuntu has no
 * `firefox-esr`; cloud-init treats a package it cannot find as a failure
 * of the whole install, so the wrong name costs the desktop rather than
 * the browser.
 */
static void
test_debian_and_ubuntu_want_different_firefoxes(void)
{
    g_autofree gchar *debian = render_for(CLAWT_GUEST_FLAVOUR_DEBIAN);
    g_autofree gchar *ubuntu = render_for(CLAWT_GUEST_FLAVOUR_UBUNTU);

    g_assert_nonnull(strstr(debian, "- \"firefox-esr\""));
    g_assert_null(strstr(debian, "- \"firefox\""));

    g_assert_nonnull(strstr(ubuntu, "- \"firefox\""));
    g_assert_null(strstr(ubuntu, "firefox-esr"));

    /* Everything else about them is the same. */
    g_assert_nonnull(strstr(ubuntu, "gdm3.service"));
    g_assert_nonnull(strstr(ubuntu, "- \"python3-gi\""));
    g_assert_nonnull(strstr(ubuntu, "- \"python3-venv\""));
}

/*
 * Arch is the only rolling distribution here, and the only one where
 * refreshing the index without upgrading is actively dangerous: that is
 * the partial upgrade pacman warns about, where a package installs
 * against libraries the image still has old versions of.  It breaks
 * inside the guest, after the desktop appears to have installed.
 */
static void
test_arch_upgrades_before_it_installs(void)
{
    g_autofree gchar *arch = render_for(CLAWT_GUEST_FLAVOUR_ARCH);
    g_autofree gchar *fedora = render_for(CLAWT_GUEST_FLAVOUR_FEDORA);

    g_assert_nonnull(strstr(arch, "package_upgrade: true"));

    /* Arch's names drop the 3 that everyone else puts in. */
    g_assert_nonnull(strstr(arch, "- \"python-gobject\""));
    g_assert_nonnull(strstr(arch, "- \"python-pip\""));
    g_assert_null(strstr(arch, "python3-"));

    /*
     * glib-compile-schemas is in glib2-devel since Arch split the
     * development tools out; a cloud image has the library and not the
     * compiler, so the extension's schema would never build.
     */
    g_assert_nonnull(strstr(arch, "- \"glib2-devel\""));

    g_assert_nonnull(strstr(arch, "[sh, -c, \"systemctl enable --now gdm.service ||"));

    /*
     * And a point release does not pay for an upgrade it does not need:
     * this is per family rather than always on.
     */
    g_assert_null(strstr(fedora, "package_upgrade"));
}

/*
 * "arch" is a substring of words that turn up in ordinary paths, and
 * matching on it would place `~/archived-vms/debian.qcow2` as Arch and
 * install pacman's names into a Debian.
 */
static void
test_an_ordinary_path_is_not_arch(void)
{
    g_assert_cmpint(clawt_vm_image_flavour(
                        "/home/me/research/disk.qcow2"),
                    ==, CLAWT_GUEST_FLAVOUR_AUTO);

    g_assert_cmpint(clawt_vm_image_flavour(
                        "~/archived-vms/debian-13-generic-amd64.qcow2"),
                    ==, CLAWT_GUEST_FLAVOUR_DEBIAN);

    /* The real thing still resolves, by either spelling. */
    g_assert_cmpint(clawt_vm_image_flavour(
                        "Arch-Linux-x86_64-cloudimg.qcow2"),
                    ==, CLAWT_GUEST_FLAVOUR_ARCH);
    g_assert_cmpint(clawt_vm_image_flavour("~/vms/archlinux.qcow2"),
                    ==, CLAWT_GUEST_FLAVOUR_ARCH);
}

/*
 * A desktop with no browser on it gives an agent a wallpaper to look at.
 */
static void
test_every_family_gets_a_browser(void)
{
    ClawtGuestFlavour families[] = {
        CLAWT_GUEST_FLAVOUR_FEDORA, CLAWT_GUEST_FLAVOUR_ENTERPRISE,
        CLAWT_GUEST_FLAVOUR_DEBIAN, CLAWT_GUEST_FLAVOUR_UBUNTU,
        CLAWT_GUEST_FLAVOUR_ARCH
    };
    gsize i;

    for (i = 0; i < G_N_ELEMENTS(families); i++) {
        g_autofree gchar *data = render_for(families[i]);

        g_assert_nonnull(strstr(data, "firefox"));
    }
}

static void
test_a_configured_flavour_beats_the_image(void)
{
    /* The case the key exists for: an image with an unhelpful name. */
    g_assert_cmpint(clawt_guest_desktop_resolve_flavour("debian",
                                                        "disk.qcow2"),
                    ==, CLAWT_GUEST_FLAVOUR_DEBIAN);

    /* And it wins even when the image says otherwise -- a rebuild. */
    g_assert_cmpint(clawt_guest_desktop_resolve_flavour(
                        "enterprise", "fedora-44"),
                    ==, CLAWT_GUEST_FLAVOUR_ENTERPRISE);

    /* "auto" is not an answer; it means keep looking. */
    g_assert_cmpint(clawt_guest_desktop_resolve_flavour("auto", "debian-13"),
                    ==, CLAWT_GUEST_FLAVOUR_DEBIAN);
}

/*
 * Reported rather than guessed.  The caller warns and names the key; a
 * silent fallback here would install the wrong package names and the
 * failure would surface inside a guest nobody is looking at.
 */
static void
test_an_unplaceable_image_says_so(void)
{
    g_assert_cmpint(clawt_guest_desktop_resolve_flavour(NULL, "disk.qcow2"),
                    ==, CLAWT_GUEST_FLAVOUR_AUTO);
    g_assert_cmpint(clawt_guest_desktop_resolve_flavour(NULL, NULL),
                    ==, CLAWT_GUEST_FLAVOUR_AUTO);
}

/* ── What each family actually gets ──────────────────────────────── */

static gchar *
render_for(ClawtGuestFlavour flavour)
{
    g_autoptr(ClawtGuestDesktop) desktop = clawt_guest_desktop_new("clawt");

    clawt_guest_desktop_set_mcp_repo(desktop, "https://example.invalid/x.git");
    clawt_guest_desktop_set_flavour(desktop, flavour);
    clawt_guest_desktop_set_autologin(desktop, TRUE);

    return clawt_cloud_init_build_user_data("root", NULL, "clawt-vm",
                                            desktop);
}

/*
 * The one that was wrong for the whole life of the feature.
 *
 * Debian's package is gdm3 and so is its unit, PyGObject is python3-gi,
 * and a Debian cloud image has neither `python3 -m venv` nor
 * `glib-compile-schemas` nor the `dconf` binary until something asks.
 * Each of those on its own leaves a guest that installed a desktop and
 * has no session, or a session with no automation.
 */
static void
test_a_debian_guest_gets_debian_names(void)
{
    g_autofree gchar *data = render_for(CLAWT_GUEST_FLAVOUR_DEBIAN);

    g_assert_nonnull(strstr(data, "- \"gdm3\""));
    g_assert_nonnull(strstr(data, "gdm3.service"));

    g_assert_nonnull(strstr(data, "- \"python3-gi\""));
    g_assert_nonnull(strstr(data, "- \"python3-venv\""));
    g_assert_nonnull(strstr(data, "- \"libglib2.0-bin\""));
    g_assert_nonnull(strstr(data, "- \"dconf-cli\""));

    /* And none of Fedora's spellings for the same things. */
    g_assert_null(strstr(data, "- \"gdm\""));
    g_assert_null(strstr(data, "- \"python3-gobject\""));
    /*
     * gdm3's own name first; gdm.service only if that is refused, as an
     * alias name is (VENTURE #908 item 10).
     */
    g_assert_nonnull(strstr(data, "[sh, -c, \"systemctl enable --now "
                                  "gdm3.service || systemctl enable --now "
                                  "gdm.service\"]"));
}

static void
test_a_fedora_guest_gets_fedora_names(void)
{
    g_autofree gchar *data = render_for(CLAWT_GUEST_FLAVOUR_FEDORA);

    g_assert_nonnull(strstr(data, "- \"gdm\""));
    g_assert_nonnull(strstr(data, "- \"python3-gobject\""));
    g_assert_nonnull(strstr(data,
                            "[sh, -c, \"systemctl enable --now gdm.service ||"));

    g_assert_null(strstr(data, "- \"gdm3\""));
    g_assert_null(strstr(data, "- \"python3-gi\""));
}

/*
 * cloud-init treats a package it cannot find as a failure of the whole
 * install, so asking Enterprise Linux for a Fedora-only package takes
 * the desktop down with it rather than merely missing an editor.
 */
static void
test_enterprise_asks_for_nothing_fedora_only(void)
{
    g_autofree gchar *data = render_for(CLAWT_GUEST_FLAVOUR_ENTERPRISE);

    g_assert_nonnull(strstr(data, "- \"gdm\""));
    g_assert_nonnull(strstr(data, "- \"gnome-shell\""));
    g_assert_nonnull(strstr(data,
                            "[sh, -c, \"systemctl enable --now gdm.service ||"));

    g_assert_null(strstr(data, "gnome-console"));
    g_assert_null(strstr(data, "gnome-text-editor"));
    g_assert_null(strstr(data, "gnome-tweaks"));
    g_assert_null(strstr(data, "gnome-shell-extension-common"));
}

/*
 * A list somebody wrote replaces the family's rather than merging with
 * it -- merging would quietly reinstate a package they removed on
 * purpose, and there would be no way to say "not that one".
 *
 * It does not reach the packages the MCP server needs, which are not the
 * desktop: trimming this list must not switch automation off by
 * accident.
 */
static void
test_an_explicit_list_replaces_the_familys(void)
{
    g_autoptr(ClawtGuestDesktop) desktop = clawt_guest_desktop_new("clawt");
    static const gchar *const only[] = { "gdm3", "gnome-shell", NULL };
    g_autofree gchar *data = NULL;

    clawt_guest_desktop_set_flavour(desktop, CLAWT_GUEST_FLAVOUR_DEBIAN);
    clawt_guest_desktop_set_mcp_repo(desktop, "https://example.invalid/x.git");
    clawt_guest_desktop_set_packages(desktop, only);

    data = clawt_cloud_init_build_user_data("root", NULL, "clawt-vm",
                                            desktop);

    g_assert_nonnull(strstr(data, "- \"gdm3\""));
    g_assert_null(strstr(data, "nautilus"));

    /* Still Debian's, because these are not the desktop. */
    g_assert_nonnull(strstr(data, "- \"python3-gi\""));
    g_assert_nonnull(strstr(data, "- \"python3-venv\""));
}


/* ── Installing the extension GNOME Shell has to find ────────────── */

/*
 * The bug that let this feature work on exactly one distribution.
 *
 * The seed linked the extension into /usr/share/gnome-shell/extensions
 * with `ln -sfn`, which will not create a parent -- and only Fedora's
 * gnome-shell package ships that directory.  On Debian and Arch the
 * link failed with ENOENT, cloud-init ran the rest of the list
 * regardless, and dconf went on to enable an extension that was not on
 * disk.  What an agent saw, much later, was every desktop tool
 * answering "DBus object has no attribute".
 */
static void
test_the_extension_directory_is_made_before_it_is_used(void)
{
    g_autofree gchar *data = render_for(CLAWT_GUEST_FLAVOUR_DEBIAN);
    const gchar *made;
    const gchar *linked;

    made = strstr(data, "mkdir -p \"$sysext\"");
    linked = strstr(data, "ln -sfn \"$checkout/extension/$uuid\"");

    g_assert_nonnull(made);
    g_assert_nonnull(linked);

    /* The order is the whole of it: a link cannot make its own parent. */
    g_assert_true(made < linked);
}

/*
 * And the link is tested through rather than at.  A dangling symlink
 * enumerates as a symlink and not as a directory, which GNOME Shell
 * skips without saying anything -- the same silence the missing
 * directory produced, arrived at a different way.
 */
static void
test_the_extension_link_is_verified_through(void)
{
    g_autofree gchar *data = render_for(CLAWT_GUEST_FLAVOUR_ARCH);

    g_assert_nonnull(strstr(data, "$sysext/$uuid/metadata.json"));
}

/*
 * One script, because cloud-init's runcmd does not stop at a failure.
 *
 * It runs without `set -e`, so a command that fails is one line in a log
 * inside the guest and every later command runs anyway.  That is how a
 * guest ended up holding a virtualenv, an MCP server, a dconf key
 * enabling an extension -- and no extension.
 */
static void
test_the_install_is_one_script_that_checks_itself(void)
{
    g_autofree gchar *data = render_for(CLAWT_GUEST_FLAVOUR_DEBIAN);
    const gchar *runcmd = strstr(data, "runcmd:");

    g_assert_nonnull(runcmd);
    g_assert_nonnull(strstr(runcmd, CLAWT_GUEST_DESKTOP_INSTALL_SCRIPT));

    /* The steps are no longer loose commands a failure runs straight past. */
    g_assert_null(strstr(runcmd, "git clone"));
    g_assert_null(strstr(runcmd, "ln -sfn"));
    g_assert_null(strstr(runcmd, "glib-compile-schemas"));

    /* And each one says which step it was. */
    g_assert_nonnull(strstr(data, "could not create $sysext"));
    g_assert_nonnull(strstr(data, "could not link the extension"));
}

/*
 * ...and writes the answer down, because the question gets asked from
 * outside the guest, by somebody who cannot see cloud-init's log.
 */
static void
test_the_install_records_its_result(void)
{
    g_autofree gchar *data = render_for(CLAWT_GUEST_FLAVOUR_FEDORA);

    g_assert_nonnull(strstr(data, CLAWT_GUEST_DESKTOP_STATUS_FILE));
    g_assert_nonnull(strstr(data, "printf 'ok\\n' > \"$status\""));
    g_assert_nonnull(strstr(data, "printf 'failed: %s\\n'"));
}

/*
 * The installer is the same on every family bar the display manager's
 * unit name, and has to be.  Everything else that differs between
 * distributions is a package name, and those are chosen before this
 * runs.  A step that varied per family here would be a step exercised
 * on one distribution and not the others -- which is precisely how the
 * missing extensions directory survived: it only ever ran where it
 * happened not to matter.
 */
/*
 * The display manager's unit name is the one thing in the installer that
 * is allowed to differ, because it genuinely does -- Debian's is gdm3 --
 * and it comes from the flavour table rather than from anything this
 * script decides. Folded out so the comparison below still means what it
 * did: no *other* step varies per family.
 */
static gchar *
normalise_unit(const gchar *script)
{
    g_auto(GStrv) parts = g_strsplit(script, "gdm3.service", -1);

    return g_strjoinv("gdm.service", parts);
}

static gchar *
install_script_of(ClawtGuestFlavour flavour)
{
    g_autofree gchar *data = render_for(flavour);
    const gchar *start = strstr(data, "# Installs the half of the desktop");
    const gchar *end;

    g_assert_nonnull(start);
    end = strstr(start, "printf 'ok\\n' > \"$status\"");
    g_assert_nonnull(end);

    return g_strndup(start, (gsize)(end - start));
}

static void
test_every_family_installs_the_same_way(void)
{
    static const ClawtGuestFlavour families[] = {
        CLAWT_GUEST_FLAVOUR_FEDORA,
        CLAWT_GUEST_FLAVOUR_ENTERPRISE,
        CLAWT_GUEST_FLAVOUR_DEBIAN,
        CLAWT_GUEST_FLAVOUR_UBUNTU,
        CLAWT_GUEST_FLAVOUR_ARCH
    };
    g_autofree gchar *raw = install_script_of(families[0]);
    g_autofree gchar *first = normalise_unit(raw);
    gsize i;

    for (i = 1; i < G_N_ELEMENTS(families); i++) {
        g_autofree gchar *other_raw = install_script_of(families[i]);
        g_autofree gchar *other = normalise_unit(other_raw);

        g_assert_cmpstr(first, ==, other);
    }
}


/* ── Starting something in the session, rather than beside it ────── */

/*
 * The workaround an agent reaches for on its own is `DISPLAY=:0 <app>`,
 * and the trouble with it is that it works: a window appears, the
 * process runs, and the application has been put on Xwayland rather
 * than in the Wayland session the desktop was built for -- a different
 * compositing and input path, with nothing an agent can query to say
 * which of the two it got.
 */
static void
test_the_guest_can_start_an_app_in_its_session(void)
{
    g_autofree gchar *data = render_for(CLAWT_GUEST_FLAVOUR_DEBIAN);

    g_assert_nonnull(strstr(data, CLAWT_GUEST_DESKTOP_RUN_SCRIPT));

    /*
     * The environment comes from the session's own service manager,
     * which gnome-session has already told about the session.
     */
    g_assert_nonnull(strstr(data, "systemd-run --user --collect"));

    /*
     * And it never sets a display itself -- neither the X one an agent
     * would have guessed nor the Wayland one. Both come from the
     * session, which is the entire difference between this and the
     * workaround. It exports only what is needed to *reach* that
     * session.
     */
    g_assert_null(strstr(data, "export DISPLAY="));
    g_assert_null(strstr(data, "export WAYLAND_DISPLAY="));
    g_assert_nonnull(strstr(data, "export XDG_RUNTIME_DIR="));
    g_assert_nonnull(strstr(data, "export DBUS_SESSION_BUS_ADDRESS="));
}

/*
 * A guest that has not finished booting has no session to open a window
 * in, and every application says so in its own words -- about a display,
 * which points at the application.  The launcher answers first.
 */
static void
test_the_launcher_says_when_there_is_no_session(void)
{
    g_autofree gchar *data = render_for(CLAWT_GUEST_FLAVOUR_ARCH);

    g_assert_nonnull(strstr(data, "^WAYLAND_DISPLAY="));
    g_assert_nonnull(strstr(data, "has no graphical session yet"));

    /*
     * Not piped into grep -q under pipefail: grep's early exit could
     * SIGPIPE systemctl and read as no session (VENTURE #908 item 14).
     */
    g_assert_null(strstr(data, "| grep -q"));

    /*
     * runuser is root's; a non-root caller who is not the session's
     * account goes through sudo (VENTURE #908 item 12).
     */
    g_assert_nonnull(strstr(data, "exec sudo -n -u \"$user\""));
}

/*
 * It is rendered even for a desktop with no automation installed.
 * Starting an application is not part of driving one, and a person
 * looking at the VM's own console still wants a browser in it.
 */
static void
test_the_launcher_does_not_depend_on_the_mcp_install(void)
{
    g_autoptr(ClawtGuestDesktop) desktop = clawt_guest_desktop_new("clawt");
    g_autofree gchar *data = NULL;

    clawt_guest_desktop_set_install_mcp(desktop, FALSE);
    data = clawt_cloud_init_build_user_data("root", NULL, "clawt-vm",
                                            desktop);

    g_assert_nonnull(strstr(data, CLAWT_GUEST_DESKTOP_RUN_SCRIPT));
    g_assert_null(strstr(data, CLAWT_GUEST_DESKTOP_INSTALL_SCRIPT));
}


/*
 * The seed does not link the frame directory into the workspace share.
 *
 * It used to, and this test used to assert that it did -- which is how a
 * defect gets written down as the intention.  The account the graphical
 * session runs as is not the account that owns the share, in either
 * direction: an unprivileged libvirt session maps the guest's *root* to
 * the host user and every other guest id into that user's subuid range,
 * and GDM will not log root in.  So the session could not enter the
 * workspace directory to write a frame, and the one frame that ever did
 * land was 0600 under a subuid the host cannot read.  Every grab came
 * back as `Permission denied` on a temporary file, which reads as the
 * compositor being broken.
 *
 * Asserted on the absence rather than deleted, because the rule looks
 * obviously right: the frames really are in the guest and the agent
 * really does read on the host.  It is the ownership that makes it
 * impossible, and that is not visible from the rendering.
 */
static void
test_the_seed_does_not_link_frames_into_the_share(void)
{
    g_autofree gchar *data = render_for(CLAWT_GUEST_FLAVOUR_FEDORA);

    g_assert_null(strstr(data, CLAWT_GUEST_DESKTOP_TMPFILES_CONF));
    g_assert_null(strstr(data, "L+ " CLAWT_GUEST_SCREENSHOT_DIR));
    g_assert_null(strstr(data,
        "d " CLAWT_WORKSPACE_MOUNT_POINT "/screenshots"));
}

/*
 * And a guest already built has the rule taken back.
 *
 * cloud-init reads its seed once, so dropping the rule reaches new
 * guests only.  Every guest already made recreates the link at each
 * boot -- tmpfiles is what put it there, precisely so that it would
 * survive a reboot -- and would go on refusing every frame for ever.
 *
 * All three steps are asserted: the rule, so the next boot is clean; the
 * link, so this boot is; and the directory, so the compositor has
 * somewhere of its own to publish into.
 */
static void
test_a_guest_already_built_has_the_link_taken_back(void)
{
    g_autofree gchar *script = clawt_guest_desktop_frame_dir_script("clawt");

    g_assert_nonnull(script);
    g_assert_nonnull(strstr(script,
        "rm -f " CLAWT_GUEST_DESKTOP_TMPFILES_CONF));
    g_assert_nonnull(strstr(script,
        "[ -L " CLAWT_GUEST_SCREENSHOT_DIR " ] && rm -f "
        CLAWT_GUEST_SCREENSHOT_DIR));
    g_assert_nonnull(strstr(script,
        "install -d -o 'clawt' -m 0700 " CLAWT_GUEST_SCREENSHOT_DIR));
}

/*
 * The seed carries the updater, and the installer switches it on.
 *
 * The checkout is cloned at first boot and cloud-init acts at first
 * boot only, so without this every guest ran whatever the repository
 * held the day its overlay was built, for ever.  The mouse-input fix
 * that found the gap was pushed upstream days before the incident and
 * had reached nobody.
 */
static void
test_the_seed_carries_the_update_unit(void)
{
    g_autofree gchar *data = render_for(CLAWT_GUEST_FLAVOUR_FEDORA);

    g_assert_nonnull(strstr(data, CLAWT_GUEST_DESKTOP_UPDATE_SCRIPT));
    g_assert_nonnull(strstr(data, CLAWT_GUEST_DESKTOP_UPDATE_UNIT));
    g_assert_nonnull(strstr(data, "Before=display-manager.service"));
    g_assert_nonnull(strstr(data,
        "systemctl enable clawtilla-desktop-update.service"));
}

/*
 * The update never fails the boot.
 *
 * It runs before the display manager, so a forge that is down must cost
 * seconds and a status line -- not a login screen.  Every early return
 * goes through note(), which records why and exits 0; the fetch is
 * bounded; and a deliberately held checkout is reported, never moved.
 */
static void
test_the_update_never_fails_the_boot(void)
{
    g_autofree gchar *script = clawt_guest_desktop_update_script();

    g_assert_nonnull(strstr(script, "note () {"));
    g_assert_nonnull(strstr(script, "    exit 0"));
    g_assert_nonnull(strstr(script, "timeout 30 git"));
    g_assert_nonnull(strstr(script, "fetch --depth 1 origin"));
    g_assert_nonnull(strstr(script, ".clawtilla-hold"));
    g_assert_nonnull(strstr(script,
        CLAWT_GUEST_DESKTOP_UPDATE_STATUS_FILE));

    /*
     * Its own status file, never the installer's.  "The desktop
     * installed" and "the desktop is current" are different claims, and
     * a reader diagnosing one must not be shown the other.
     */
    g_assert_null(strstr(script, CLAWT_GUEST_DESKTOP_STATUS_FILE));
}

/*
 * The unit is the same file on every family.
 *
 * display-manager.service is the alias every display manager provides;
 * naming gdm's own unit here would be writing a distribution's spelling
 * into the seed, which is the cloud-init mistake this tree has already
 * paid for three times.
 */
static void
test_the_update_unit_is_family_free(void)
{
    g_autofree gchar *unit = clawt_guest_desktop_update_unit();

    g_assert_nonnull(strstr(unit, "Before=display-manager.service"));
    g_assert_nonnull(strstr(unit,
        "ConditionPathExists=/opt/gnome-desktop-mcp/.git"));
    g_assert_nonnull(strstr(unit,
        "ExecStart=" CLAWT_GUEST_DESKTOP_UPDATE_SCRIPT));
    g_assert_null(strstr(unit, "gdm.service"));
    g_assert_null(strstr(unit, "gdm3"));
}

/*
 * A guest built before the unit existed is handed it over SSH, and the
 * pushed copy is byte-identical to the seeded one -- built from the
 * same two functions, so the two routes cannot drift.
 */
static void
test_an_old_guest_is_handed_the_updater(void)
{
    g_autofree gchar *maintain = clawt_guest_desktop_maintain_script();
    g_autofree gchar *script = clawt_guest_desktop_update_script();
    g_autofree gchar *unit = clawt_guest_desktop_update_unit();

    g_assert_nonnull(strstr(maintain, script));
    g_assert_nonnull(strstr(maintain, unit));
    g_assert_nonnull(strstr(maintain, "systemctl daemon-reload"));
    g_assert_nonnull(strstr(maintain,
        "systemctl enable clawtilla-desktop-update.service"));
    g_assert_nonnull(strstr(maintain,
        "systemctl start --no-block clawtilla-desktop-update.service"));
}

/*
 * The pushed scripts are bash (`#!/bin/bash`, `set -o pipefail`), and
 * were run as `sh -c` -- dash on Debian and Ubuntu, which before 0.5.13
 * refuses pipefail, so two of five families never got the update unit
 * (VENTURE #881).  And they write /etc and /usr/local, which a non-root
 * computer.vm.ssh_user cannot without sudo (VENTURE #908 item 11).
 */
static void
test_pushed_scripts_run_under_bash(void)
{
    g_autofree gchar *maintain = clawt_guest_desktop_maintain_script();
    g_auto(GStrv) as_root = clawt_vm_root_script_argv("root", maintain);
    g_auto(GStrv) as_default = clawt_vm_root_script_argv(NULL, maintain);
    g_auto(GStrv) as_user = clawt_vm_root_script_argv("clawt", maintain);

    g_assert_cmpuint(g_strv_length(as_root), ==, 3);
    g_assert_cmpstr(as_root[0], ==, "bash");
    g_assert_cmpstr(as_root[1], ==, "-c");
    g_assert_cmpstr(as_root[2], ==, maintain);
    g_assert_cmpstr(as_default[0], ==, "bash");

    g_assert_cmpuint(g_strv_length(as_user), ==, 5);
    g_assert_cmpstr(as_user[0], ==, "sudo");
    g_assert_cmpstr(as_user[1], ==, "-n");
    g_assert_cmpstr(as_user[2], ==, "bash");
}

/*
 * Both generated scripts actually parse.
 *
 * They are built as C string literals, where a lost backslash or an
 * unbalanced quote is invisible until a guest runs the result -- at
 * first boot, before the display manager, in a log nobody reads.
 */
static void
test_the_update_scripts_parse(void)
{
    g_autofree gchar *script = clawt_guest_desktop_update_script();
    g_autofree gchar *maintain = clawt_guest_desktop_maintain_script();
    g_autofree gchar *dir = NULL;
    g_autoptr(GError) error = NULL;
    const gchar *bodies[2];
    guint i;

    bodies[0] = script;
    bodies[1] = maintain;

    dir = g_dir_make_tmp("clawt-update-XXXXXX", &error);
    g_assert_no_error(error);

    for (i = 0; i < G_N_ELEMENTS(bodies); i++) {
        g_autofree gchar *path = g_strdup_printf("%s/s%u.sh", dir, i);
        const gchar *argv[] = { "bash", "-n", NULL, NULL };
        gint status = -1;

        g_assert_true(g_file_set_contents(path, bodies[i], -1, &error));
        g_assert_no_error(error);

        argv[2] = path;
        g_assert_true(g_spawn_sync(NULL, (gchar **)argv, NULL,
                                   G_SPAWN_SEARCH_PATH |
                                   G_SPAWN_STDERR_TO_DEV_NULL, NULL, NULL,
                                   NULL, NULL, &status, &error));
        g_assert_no_error(error);
        g_assert_true(g_spawn_check_wait_status(status, &error));
        g_assert_no_error(error);
    }

    clawt_test_remove_tree(dir);
}

/*
 * The link goes; whatever is standing there does not.
 *
 * A guest that never had the rule has a real directory at that path with
 * the frame somebody is watching inside it.  `rm -rf` would take the
 * picture away to fix a link that was never there.
 */
static void
test_taking_the_link_back_does_not_delete_a_directory(void)
{
    const gchar *removal;
    g_autofree gchar *script = clawt_guest_desktop_frame_dir_script("clawt");

    g_assert_null(strstr(script, "rm -rf"));

    /*
     * Every removal of that path is behind the symlink test.  Asserted
     * by walking them rather than by matching the one that is there: a
     * second, unguarded `rm` added later is exactly the mistake, and a
     * test that finds the guarded one first would not see it.
     */
    for (removal = strstr(script, "rm -f " CLAWT_GUEST_SCREENSHOT_DIR);
         removal != NULL;
         removal = strstr(removal + 1, "rm -f " CLAWT_GUEST_SCREENSHOT_DIR)) {
        g_assert_true(removal - script >=
                      (gssize)strlen("[ -L " CLAWT_GUEST_SCREENSHOT_DIR
                                     " ] && "));
        g_assert_cmpint(strncmp(removal - strlen("[ -L "
                                                 CLAWT_GUEST_SCREENSHOT_DIR
                                                 " ] && "),
                                "[ -L " CLAWT_GUEST_SCREENSHOT_DIR " ] && ",
                                strlen("[ -L " CLAWT_GUEST_SCREENSHOT_DIR
                                       " ] && ")), ==, 0);
    }
}

/* An account name is data, and it reaches a shell. */
static void
test_the_session_account_is_quoted_into_the_script(void)
{
    g_autofree gchar *script =
        clawt_guest_desktop_frame_dir_script("clawt; rm -rf /");

    g_assert_nonnull(strstr(script, "'clawt; rm -rf /'"));
    g_assert_null(strstr(script, " clawt; rm -rf /"));
    g_assert_null(clawt_guest_desktop_frame_dir_script(NULL));
    g_assert_null(clawt_guest_desktop_frame_dir_script(""));
}


/*
 * OCR is what turns a screenshot into somewhere to click.
 *
 * An agent given a screen and a pointer estimates positions from an
 * assumed layout, misses controls by a few dozen pixels, and concludes
 * the pointer tools are unreliable. One worked the OCR route out by
 * trial and error over a session and reported it as a discovery, which
 * is the signal that it belonged in the guest and in the agent's own
 * description rather than in a person's head.
 *
 * The language data is a separate package on every distribution and
 * tesseract does nothing useful without it, so both names are pinned.
 */
static void
test_every_family_that_can_read_the_screen_does(void)
{
    struct { ClawtGuestFlavour flavour; const gchar *binary;
             const gchar *data; } expected[] = {
        { CLAWT_GUEST_FLAVOUR_FEDORA, "tesseract",
          "tesseract-langpack-eng" },
        { CLAWT_GUEST_FLAVOUR_DEBIAN, "tesseract-ocr",
          "tesseract-ocr-eng" },
        { CLAWT_GUEST_FLAVOUR_UBUNTU, "tesseract-ocr",
          "tesseract-ocr-eng" },
        { CLAWT_GUEST_FLAVOUR_ARCH, "tesseract", "tesseract-data-eng" }
    };
    gsize i;

    for (i = 0; i < G_N_ELEMENTS(expected); i++) {
        g_autofree gchar *data = render_for(expected[i].flavour);
        g_autofree gchar *binary =
            g_strdup_printf("- \"%s\"", expected[i].binary);
        g_autofree gchar *langdata =
            g_strdup_printf("- \"%s\"", expected[i].data);

        g_assert_nonnull(strstr(data, binary));
        g_assert_nonnull(strstr(data, langdata));
    }
}

/*
 * ...and Enterprise Linux does not, on purpose.
 *
 * tesseract is in EPEL there, which a cloud image does not have enabled,
 * and cloud-init treats a package it cannot find as a failure of the
 * whole install -- so naming it would take the desktop down with it. An
 * EL guest can drive a desktop; it just cannot read one.
 */
static void
test_enterprise_does_not_ask_for_a_package_from_epel(void)
{
    g_autofree gchar *data = render_for(CLAWT_GUEST_FLAVOUR_ENTERPRISE);

    g_assert_null(strstr(data, "tesseract"));

    /* And still installs everything else the automation needs. */
    g_assert_nonnull(strstr(data, "- \"python3-gobject\""));
}


/*
 * The autologin file, in the one place this family's GDM reads it.
 *
 * Three spellings across five families and no two agree by accident:
 * Fedora, Enterprise Linux and Arch ship /etc/gdm/custom.conf, Debian
 * renamed it to /etc/gdm3/daemon.conf, and Ubuntu kept the upstream name
 * under Debian's directory. The seed used to write two of them and let
 * the unread one lie there, which reads as thorough and is exactly why
 * the third was never missed: an Ubuntu guest installed a desktop
 * perfectly and stopped at a login prompt for an account whose password
 * is deliberately locked, which nobody can get past.
 *
 * Each path was checked against that distribution's own package file
 * list rather than recalled.
 */
static void
test_each_family_configures_the_gdm_it_has(void)
{
    struct { ClawtGuestFlavour flavour; const gchar *path; } expected[] = {
        { CLAWT_GUEST_FLAVOUR_FEDORA,     "/etc/gdm/custom.conf" },
        { CLAWT_GUEST_FLAVOUR_ENTERPRISE, "/etc/gdm/custom.conf" },
        { CLAWT_GUEST_FLAVOUR_DEBIAN,     "/etc/gdm3/daemon.conf" },
        { CLAWT_GUEST_FLAVOUR_UBUNTU,     "/etc/gdm3/custom.conf" },
        { CLAWT_GUEST_FLAVOUR_ARCH,       "/etc/gdm/custom.conf" }
    };
    static const gchar *const all[] = {
        "/etc/gdm/custom.conf", "/etc/gdm3/daemon.conf",
        "/etc/gdm3/custom.conf"
    };
    gsize i;
    gsize j;

    for (i = 0; i < G_N_ELEMENTS(expected); i++) {
        g_autofree gchar *data = render_for(expected[i].flavour);
        g_autofree gchar *wanted =
            g_strdup_printf("- path: \"%s\"", expected[i].path);

        g_assert_nonnull(strstr(data, wanted));
        g_assert_nonnull(strstr(data, "AutomaticLoginEnable=true"));

        /*
         * And *only* that one. Writing the others costs nothing at
         * runtime and cost this feature a distribution, because a seed
         * naming several paths looks like a seed naming every path.
         */
        for (j = 0; j < G_N_ELEMENTS(all); j++) {
            g_autofree gchar *other =
                g_strdup_printf("- path: \"%s\"", all[j]);

            if (g_strcmp0(all[j], expected[i].path) == 0)
                continue;

            g_assert_null(strstr(data, other));
        }
    }
}


/*
 * Enterprise Linux is not Fedora with a shorter list.
 *
 * RHEL 10 replaced GNOME Terminal, so `gnome-terminal` is simply not in
 * the repositories -- and cloud-init treats a package it cannot find as
 * a failure of the *whole* package install. A CentOS Stream 10 guest
 * therefore booted to a text login prompt with no GNOME on it at all, on
 * account of a terminal emulator nobody was going to open.
 *
 * Every name in that list was checked against the real CentOS Stream 10
 * BaseOS and AppStream metadata rather than assumed from Fedora's.
 */
static void
test_enterprise_asks_for_names_it_has(void)
{
    g_autofree gchar *data = render_for(CLAWT_GUEST_FLAVOUR_ENTERPRISE);

    g_assert_nonnull(strstr(data, "- \"ptyxis\""));
    g_assert_null(strstr(data, "gnome-terminal"));

    /* The ones Fedora has and EL does not, still absent. */
    g_assert_null(strstr(data, "gnome-console"));
    g_assert_null(strstr(data, "gnome-text-editor"));
    g_assert_null(strstr(data, "gnome-tweaks"));
}

/*
 * ...and every other family keeps the terminal it actually ships, so
 * fixing one did not quietly change the rest.
 */
static void
test_each_family_keeps_its_own_terminal(void)
{
    struct { ClawtGuestFlavour flavour; const gchar *terminal; } want[] = {
        { CLAWT_GUEST_FLAVOUR_FEDORA,     "gnome-console" },
        { CLAWT_GUEST_FLAVOUR_ENTERPRISE, "ptyxis" },
        { CLAWT_GUEST_FLAVOUR_DEBIAN,     "gnome-terminal" },
        { CLAWT_GUEST_FLAVOUR_UBUNTU,     "gnome-terminal" },
        { CLAWT_GUEST_FLAVOUR_ARCH,       "gnome-terminal" }
    };
    gsize i;

    for (i = 0; i < G_N_ELEMENTS(want); i++) {
        g_autofree gchar *data = render_for(want[i].flavour);
        g_autofree gchar *entry =
            g_strdup_printf("- \"%s\"", want[i].terminal);

        g_assert_nonnull(strstr(data, entry));
    }
}

/*
 * The installer reports on the desktop, not only on its own half.
 *
 * Its own half installed perfectly on that guest -- the clone, the
 * venv, the extension -- so it wrote `ok` while the machine sat at a
 * text login prompt with no GNOME. Saying ok about the wrong thing is
 * worse than saying nothing, because it sends whoever reads it
 * somewhere else entirely.
 */
static void
test_the_installer_checks_the_desktop_arrived(void)
{
    struct { ClawtGuestFlavour flavour; const gchar *unit; } want[] = {
        { CLAWT_GUEST_FLAVOUR_FEDORA, "gdm.service" },
        { CLAWT_GUEST_FLAVOUR_DEBIAN, "gdm3.service" }
    };
    gsize i;

    for (i = 0; i < G_N_ELEMENTS(want); i++) {
        g_autofree gchar *data = render_for(want[i].flavour);
        g_autofree gchar *check =
            g_strdup_printf("systemctl cat %s", want[i].unit);

        /* The display manager, by this family's own unit name. */
        g_assert_nonnull(strstr(data, check));

        /* And that a desktop is there at all. */
        g_assert_nonnull(strstr(data, "command -v gnome-shell"));

        /*
         * The reason, so the status file is an answer rather than a
         * prompt to go and investigate the wrong layer.
         */
        g_assert_nonnull(strstr(data, "fails all of them"));
    }
}


/*
 * The default login is root, and the reason is the shares.
 *
 * An unprivileged libvirt session runs virtiofsd in a user namespace
 * where guest uid 0 is the host user who started the daemon and every
 * other guest id lands in that user's subuid range. Measured by booting
 * a Fedora guest: as `clawt` (guest uid 1000) the share reads
 * `root:root 0755` and `touch` is refused, the agent's own workspace
 * arrives `0700 root` and is not even readable, and `sudo touch`
 * succeeds and lands on the host owned by the host user. As root
 * everything is writable and host ownership is right.
 *
 * Naming an <idmap> on the share is not the way out. virtiofsd's sandbox
 * cannot set one up for a session daemon -- `newuidmap: write to uid_map
 * failed: Invalid argument`, for a mapping of one id and for a whole
 * subuid range alike -- and the domain then fails to start rather than
 * starting without it.
 */
static void
test_the_default_login_is_root(void)
{
    const ClawtSchemaEntry *entries;
    gsize n;
    gsize i;
    gboolean found = FALSE;

    entries = clawt_config_schema_get(&n);

    for (i = 0; i < n; i++) {
        if (g_strcmp0(entries[i].key, "agents.computer.vm.ssh_user") != 0)
            continue;

        g_assert_cmpstr(entries[i].default_value, ==, "root");
        found = TRUE;
    }

    g_assert_true(found);
}

/*
 * And a root login still gets a desktop, because GDM will not log root
 * in: the seed makes a second account for the screen.
 *
 * That is the cost of the default and it is stated rather than hidden.
 * A desktop account is an ordinary guest user, so it cannot write to a
 * share either -- anything the session produces for the operator has to
 * travel by a path root writes.
 */
static void
test_a_root_login_still_gets_a_desktop_account(void)
{
    g_autoptr(ClawtGuestDesktop) desktop = NULL;
    g_autofree gchar *session = NULL;
    g_autofree gchar *data = NULL;

    session = clawt_guest_desktop_resolve_user(NULL, "root");

    /* Not root, because GDM refuses it. */
    g_assert_cmpstr(session, !=, "root");
    g_assert_nonnull(session);

    desktop = clawt_guest_desktop_new(session);
    clawt_guest_desktop_set_flavour(desktop, CLAWT_GUEST_FLAVOUR_FEDORA);

    data = clawt_cloud_init_build_user_data("root", "ssh-ed25519 AAAA k",
                                            "clawt-vm", desktop);

    /*
     * The key reaches root as well as the session account. cloud-init
     * installs a `users:` key only while *creating* an account, and root
     * always exists -- so the top-level ssh_authorized_keys is what
     * reaches it, and both are emitted on purpose.
     */
    g_assert_nonnull(strstr(data, "ssh_authorized_keys"));
    g_assert_nonnull(strstr(data, session));

    /* Root is not shut out when it is the account commands arrive as. */
    g_assert_null(strstr(data, "disable_root: true"));
}

/* ── One login, not two ──────────────────────────────────────────── */

/*
 * A non-root ssh_user gives one account for both the session and the
 * commands, which is what makes a desktop VM pleasant to work in: the
 * display, the session bus and that home directory all belong to
 * whoever the commands arrive as.
 *
 * It is not the default any more, and the reason is measured rather than
 * argued: an unprivileged libvirt session maps the *guest's* root to the
 * host user, so a share -- including the agent's own workspace -- is
 * root-owned inside the guest and unwritable by anybody else. See
 * test_only_root_can_write_to_a_share() below.
 */
static void
test_the_session_and_the_commands_share_an_account(void)
{
    g_autoptr(ClawtGuestDesktop) desktop = NULL;
    g_autofree gchar *session = NULL;
    g_autofree gchar *data = NULL;
    const gchar *first;

    session = clawt_guest_desktop_resolve_user(NULL, "clawt");
    g_assert_cmpstr(session, ==, "clawt");

    desktop = clawt_guest_desktop_new(session);
    clawt_guest_desktop_set_flavour(desktop, CLAWT_GUEST_FLAVOUR_FEDORA);

    data = clawt_cloud_init_build_user_data("clawt", "ssh-ed25519 AAAA k",
                                            "clawt-vm", desktop);

    /* Exactly one account is created... */
    first = strstr(data, "  - name: \"clawt\"");
    g_assert_nonnull(first);
    g_assert_null(strstr(first + 1, "  - name:"));

    /* ...it can become root without a password... */
    g_assert_nonnull(strstr(data, "sudo: \"ALL=(ALL) NOPASSWD:ALL\""));

    /* ...and the key reaches it. */
    g_assert_nonnull(strstr(data, "ssh_authorized_keys"));

    /* Root is shut out, since nothing needs to arrive as root now. */
    g_assert_nonnull(strstr(data, "disable_root: true"));
}

/*
 * Naming root explicitly still works, and still needs the second
 * account: GDM's refusal is not ours to overrule.
 */
static void
test_naming_root_still_gets_a_session_account(void)
{
    g_autoptr(ClawtGuestDesktop) desktop = NULL;
    g_autofree gchar *session = NULL;
    g_autofree gchar *data = NULL;

    session = clawt_guest_desktop_resolve_user(NULL, "root");
    g_assert_cmpstr(session, ==, "clawt");

    desktop = clawt_guest_desktop_new(session);
    clawt_guest_desktop_set_flavour(desktop, CLAWT_GUEST_FLAVOUR_FEDORA);

    data = clawt_cloud_init_build_user_data("root", "ssh-ed25519 AAAA k",
                                            "clawt-vm", desktop);

    g_assert_nonnull(strstr(data, "  - name: \"root\""));
    g_assert_nonnull(strstr(data, "  - name: \"clawt\""));
    g_assert_nonnull(strstr(data, "disable_root: false"));
}

int
main(int argc, char *argv[])
{
    g_test_init(&argc, &argv, NULL);

    g_test_add_func("/guest-desktop/user/root-gets-its-own",
                    test_root_gets_a_separate_session_account);
    g_test_add_func("/guest-desktop/user/non-root-kept",
                    test_a_non_root_login_is_used_as_it_is);
    g_test_add_func("/guest-desktop/user/named-wins",
                    test_a_named_session_user_wins);
    g_test_add_func("/guest-desktop/user/always-names-somebody",
                    test_no_login_at_all_still_names_an_account);
    g_test_add_func("/guest-desktop/cloud-config/no-duplicate-keys",
                    test_the_document_names_no_key_twice);
    g_test_add_func("/guest-desktop/cloud-config/both-accounts",
                    test_both_accounts_are_created);
    g_test_add_func("/guest-desktop/cloud-config/one-account-when-same",
                    test_one_account_when_the_logins_match);
    g_test_add_func("/guest-desktop/cloud-config/autologin",
                    test_autologin_names_the_session_account);
    g_test_add_func("/guest-desktop/cloud-config/autologin-off",
                    test_autologin_can_be_turned_off);
    g_test_add_func("/guest-desktop/cloud-config/unattended-automation",
                    test_automation_needs_nobody_present);
    g_test_add_func("/guest-desktop/cloud-config/mcp-prerequisites",
                    test_the_mcp_prerequisites_are_not_the_operators_problem);
    g_test_add_func("/guest-desktop/cloud-config/mcp-off",
                    test_a_desktop_without_mcp_installs_no_automation);
    g_test_add_func("/guest-desktop/cloud-config/headless-unchanged",
                    test_no_desktop_renders_nothing_extra);

    g_test_add_func("/guest-desktop/pushed-scripts-run-under-bash",
                    test_pushed_scripts_run_under_bash);
    g_test_add_func("/guest-desktop/flavour/catalog-places-itself",
                    test_every_catalog_image_knows_its_family);
    g_test_add_func("/guest-desktop/flavour/from-a-filename",
                    test_a_downloaded_image_is_placed_by_its_name);
    g_test_add_func("/guest-desktop/flavour/not-from-the-home-directory",
                    test_the_home_directory_is_not_the_distribution);
    g_test_add_func("/guest-desktop/flavour/ubuntu-never-says-ubuntu",
                    test_an_ubuntu_image_does_not_say_ubuntu);
    g_test_add_func("/guest-desktop/flavour/configured-wins",
                    test_a_configured_flavour_beats_the_image);
    g_test_add_func("/guest-desktop/flavour/unplaceable-says-so",
                    test_an_unplaceable_image_says_so);

    g_test_add_func("/guest-desktop/cloud-config/debian-names",
                    test_a_debian_guest_gets_debian_names);
    g_test_add_func("/guest-desktop/cloud-config/fedora-names",
                    test_a_fedora_guest_gets_fedora_names);
    g_test_add_func("/guest-desktop/cloud-config/enterprise-names",
                    test_enterprise_asks_for_nothing_fedora_only);
    g_test_add_func("/guest-desktop/cloud-config/explicit-list-replaces",
                    test_an_explicit_list_replaces_the_familys);
    g_test_add_func("/guest-desktop/cloud-config/firefox-differs",
                    test_debian_and_ubuntu_want_different_firefoxes);
    g_test_add_func("/guest-desktop/cloud-config/every-family-browses",
                    test_every_family_gets_a_browser);
    g_test_add_func("/guest-desktop/cloud-config/arch-upgrades-first",
                    test_arch_upgrades_before_it_installs);
    g_test_add_func("/guest-desktop/install/directory-made-before-used",
                    test_the_extension_directory_is_made_before_it_is_used);
    g_test_add_func("/guest-desktop/install/link-verified-through",
                    test_the_extension_link_is_verified_through);
    g_test_add_func("/guest-desktop/install/one-script-that-checks-itself",
                    test_the_install_is_one_script_that_checks_itself);
    g_test_add_func("/guest-desktop/install/records-its-result",
                    test_the_install_records_its_result);
    g_test_add_func("/guest-desktop/install/same-on-every-family",
                    test_every_family_installs_the_same_way);

    g_test_add_func("/guest-desktop/default-login-is-root",
                    test_the_default_login_is_root);
    g_test_add_func("/guest-desktop/root-still-gets-a-desktop-account",
                    test_a_root_login_still_gets_a_desktop_account);
    g_test_add_func("/guest-desktop/login/one-account-by-default",
                    test_the_session_and_the_commands_share_an_account);
    g_test_add_func("/guest-desktop/login/root-still-gets-a-session",
                    test_naming_root_still_gets_a_session_account);
    g_test_add_func("/guest-desktop/enterprise/names-it-has",
                    test_enterprise_asks_for_names_it_has);
    g_test_add_func("/guest-desktop/terminal/one-per-family",
                    test_each_family_keeps_its_own_terminal);
    g_test_add_func("/guest-desktop/install/checks-the-desktop-arrived",
                    test_the_installer_checks_the_desktop_arrived);
    g_test_add_func("/guest-desktop/autologin/one-file-per-family",
                    test_each_family_configures_the_gdm_it_has);
    g_test_add_func("/guest-desktop/ocr/every-family-that-can-reads",
                    test_every_family_that_can_read_the_screen_does);
    g_test_add_func("/guest-desktop/ocr/enterprise-avoids-epel",
                    test_enterprise_does_not_ask_for_a_package_from_epel);
    g_test_add_func("/guest-desktop/frames/seed-does-not-link-the-share",
                    test_the_seed_does_not_link_frames_into_the_share);
    g_test_add_func("/guest-desktop/frames/old-guest-gets-the-link-back",
                    test_a_guest_already_built_has_the_link_taken_back);
    g_test_add_func("/guest-desktop/frames/a-directory-is-left-alone",
                    test_taking_the_link_back_does_not_delete_a_directory);
    g_test_add_func("/guest-desktop/update/seed-carries-the-unit",
                    test_the_seed_carries_the_update_unit);
    g_test_add_func("/guest-desktop/update/never-fails-the-boot",
                    test_the_update_never_fails_the_boot);
    g_test_add_func("/guest-desktop/update/unit-is-family-free",
                    test_the_update_unit_is_family_free);
    g_test_add_func("/guest-desktop/update/old-guest-is-handed-it",
                    test_an_old_guest_is_handed_the_updater);
    g_test_add_func("/guest-desktop/update/scripts-parse",
                    test_the_update_scripts_parse);
    g_test_add_func("/guest-desktop/frames/the-account-is-quoted",
                    test_the_session_account_is_quoted_into_the_script);
    g_test_add_func("/guest-desktop/run/starts-in-the-session",
                    test_the_guest_can_start_an_app_in_its_session);
    g_test_add_func("/guest-desktop/run/says-when-there-is-no-session",
                    test_the_launcher_says_when_there_is_no_session);
    g_test_add_func("/guest-desktop/run/independent-of-the-mcp-install",
                    test_the_launcher_does_not_depend_on_the_mcp_install);

    g_test_add_func("/guest-desktop/flavour/arch-is-not-a-substring",
                    test_an_ordinary_path_is_not_arch);

    return g_test_run();
}
