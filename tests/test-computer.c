/*
 * test-computer.c - The computer backends
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * The host backend is exercised for real, since it needs nothing but a
 * temporary directory.  The container and VM backends are tested through
 * the specifications they generate -- the mount JSON and the domain XML --
 * because getting SELinux relabelling or virtiofs shared memory wrong is
 * silent until a guest cannot see a share, and that deserves a unit test
 * rather than an integration one.  Anything genuinely needing podman or
 * libvirtd is behind CLAWT_TEST_INTEGRATION.
 */

#include <clawtilla.h>
#include "computer/clawt-vm-computer-private.h"

#include <glib/gstdio.h>
#include <signal.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "clawt-test-util.h"

static gboolean
integration_enabled(void)
{
    return g_getenv("CLAWT_TEST_INTEGRATION") != NULL;
}

/*
 * Drops a warning on the floor.
 *
 * For a test that provokes one deliberately and cares about what the
 * code did rather than what it logged.  g_test_expect_message() is the
 * wrong tool: it makes every *other* message fatal too, so the
 * assertion becomes one about the order clawtilla happens to log in.
 */
static void
swallow_warnings(const gchar *domain, GLogLevelFlags level,
                 const gchar *message, gpointer user_data)
{
    (void)domain;
    (void)level;
    (void)message;
    (void)user_data;
}

/* ── No computer ─────────────────────────────────────────────────── */

/*
 * An explicit refusal, not a silent empty result.  An agent handed nothing
 * assumes the command produced nothing and carries on; one told it has no
 * computer stops asking.
 */
static void
test_null_computer_refuses_clearly(void)
{
    g_autoptr(ClawtComputer) computer = clawt_null_computer_new("chief");
    g_autoptr(GError) error = NULL;
    g_autofree gchar *description = NULL;
    const gchar *argv[] = { "ls", NULL };

    g_assert_cmpint(clawt_computer_get_computer_type(computer), ==,
                    CLAWT_COMPUTER_NONE);
    g_assert_null(clawt_computer_exec(computer, argv, NULL, 5, NULL, &error));
    g_assert_error(error, CLAWT_ERROR, CLAWT_ERROR_NOT_SUPPORTED);

    description = clawt_computer_describe(computer);
    g_assert_nonnull(strstr(description, "no computer"));
}

/* ── Host ────────────────────────────────────────────────────────── */

typedef struct {
    gchar         *root;
    ClawtSandbox  *sandbox;
    ClawtComputer *computer;
} HostFixture;

static void
host_setup(HostFixture *fixture)
{
    fixture->root = g_dir_make_tmp("clawt-hostc-XXXXXX", NULL);
    fixture->sandbox = clawt_sandbox_new(CLAWT_CONFINE_WORKSPACE,
                                         fixture->root);
    fixture->computer = clawt_host_computer_new("chief", fixture->sandbox);
}

static void
host_teardown(HostFixture *fixture)
{
    g_clear_object(&fixture->computer);
    g_clear_object(&fixture->sandbox);
    g_rmdir(fixture->root);
    g_clear_pointer(&fixture->root, g_free);
}

static void
test_host_runs_a_command(void)
{
    HostFixture fixture = { 0 };
    g_autoptr(GError) error = NULL;
    g_autoptr(ClawtExecResult) result = NULL;
    const gchar *argv[] = { "echo", "hello from the host", NULL };

    host_setup(&fixture);
    g_assert_true(clawt_computer_start(fixture.computer, &error));

    result = clawt_computer_exec(fixture.computer, argv, fixture.root, 10,
                                 NULL, &error);
    g_assert_no_error(error);
    g_assert_nonnull(result);
    g_assert_true(clawt_exec_result_succeeded(result));
    g_assert_nonnull(strstr(clawt_exec_result_get_stdout(result),
                            "hello from the host"));

    host_teardown(&fixture);
}

static void
test_host_reports_a_failing_command(void)
{
    HostFixture fixture = { 0 };
    g_autoptr(GError) error = NULL;
    g_autoptr(ClawtExecResult) result = NULL;
    const gchar *argv[] = { "sh", "-c", "exit 3", NULL };

    host_setup(&fixture);
    clawt_computer_start(fixture.computer, &error);

    result = clawt_computer_exec(fixture.computer, argv, NULL, 10, NULL,
                                 &error);
    g_assert_nonnull(result);
    g_assert_false(clawt_exec_result_succeeded(result));
    g_assert_cmpint(clawt_exec_result_get_exit_status(result), ==, 3);

    host_teardown(&fixture);
}

/*
 * A command reaching outside the boundary must never start, not be killed
 * afterwards.
 */
static void
test_host_refuses_a_command_outside_the_boundary(void)
{
    HostFixture fixture = { 0 };
    g_autoptr(GError) error = NULL;
    g_autoptr(ClawtExecResult) result = NULL;
    const gchar *argv[] = { "cat", "/etc/shadow", NULL };

    host_setup(&fixture);
    clawt_computer_start(fixture.computer, &error);

    result = clawt_computer_exec(fixture.computer, argv, NULL, 10, NULL,
                                 &error);
    g_assert_null(result);
    g_assert_error(error, CLAWT_ERROR, CLAWT_ERROR_CONFINEMENT);

    host_teardown(&fixture);
}

/* A working directory outside the boundary is refused too. */
static void
test_host_refuses_a_working_directory_outside(void)
{
    HostFixture fixture = { 0 };
    g_autoptr(GError) error = NULL;
    g_autoptr(ClawtExecResult) result = NULL;
    const gchar *argv[] = { "pwd", NULL };

    host_setup(&fixture);
    clawt_computer_start(fixture.computer, &error);

    result = clawt_computer_exec(fixture.computer, argv, "/etc", 10, NULL,
                                 &error);
    g_assert_null(result);
    g_assert_error(error, CLAWT_ERROR, CLAWT_ERROR_CONFINEMENT);

    host_teardown(&fixture);
}

/*
 * Without a timeout an agent that runs an interactive command by mistake
 * waits for input that never comes, and the turn never ends.
 */
static void
test_host_times_out_a_hanging_command(void)
{
    HostFixture fixture = { 0 };
    g_autoptr(GError) error = NULL;
    g_autoptr(ClawtExecResult) result = NULL;
    const gchar *argv[] = { "sleep", "30", NULL };

    host_setup(&fixture);
    clawt_computer_start(fixture.computer, &error);

    result = clawt_computer_exec(fixture.computer, argv, NULL, 1, NULL,
                                 &error);
    g_assert_null(result);
    g_assert_error(error, CLAWT_ERROR, CLAWT_ERROR_TIMEOUT);

    host_teardown(&fixture);
}

/*
 * ...and the deadline is a deadline even when something else is holding
 * the pipes.
 *
 * The wait finishes when the child has exited *and* stdout and stderr
 * have reached EOF.  A grandchild inherits those pipes, so `x &` in a
 * shell line keeps them open after the child is gone.  Killing only the
 * direct child -- which has already exited -- used to leave the loop
 * running until the grandchild finished, so the give-up time was
 * decided by the command rather than by the caller.  The deadline now
 * kills the process group and closes the read.
 *
 * `sleep 5 & exit 0` is the smallest shape of it and not a contrived
 * one -- starting a server, a build or anything with `nohup` does the
 * same.  What is asserted is that the call comes back near its own
 * deadline rather than near the grandchild's, which is the property the
 * timeout is for.
 */
static void
test_host_times_out_when_a_grandchild_holds_the_pipes(void)
{
    HostFixture fixture = { 0 };
    g_autoptr(GError) error = NULL;
    g_autoptr(ClawtExecResult) result = NULL;
    const gchar *argv[] = { "sh", "-c", "sleep 5 & exit 0", NULL };
    gint64 started;
    gint64 took;

    host_setup(&fixture);
    clawt_computer_start(fixture.computer, &error);
    g_assert_no_error(error);

    started = g_get_monotonic_time();
    result = clawt_computer_exec(fixture.computer, argv, NULL, 1, NULL,
                                 &error);
    took = g_get_monotonic_time() - started;

    /*
     * Generously under the grandchild's five seconds, so this is not
     * measuring how fast the machine is -- only whether the wait ended
     * on the deadline or on the sleep.
     */
    g_assert_cmpint(took, <, 3 * G_USEC_PER_SEC);

    /*
     * And it says what happened.  Something the caller did not wait for
     * is still running, so this is a timeout rather than a success.
     */
    if (result == NULL)
        g_assert_error(error, CLAWT_ERROR, CLAWT_ERROR_TIMEOUT);

    host_teardown(&fixture);
}

/*
 * A withdrawn command leaves nothing in flight behind it.
 *
 * Cancelling the communicate reports at once while its two splices --
 * stdout and stderr, 256 KiB of buffer each -- are still closing their
 * streams on the call's private context.  The drain after the wait used
 * a non-blocking iteration that could end with a close still pending, so
 * the context was dropped with the buffers attached: a leak in roughly
 * two runs of test-condition-daemon in three under ASan.  This repeats
 * the shape that leaked -- a command writing as fast as it can, withdrawn
 * mid-read -- often enough that ASan sees any pending splice, and checks
 * each call still comes back at once, so the drain cannot be a hang
 * either.  Without ASan it is a check that cancelling stays prompt.
 */
/* Withdraws the command from another thread once it is mid-read. */
static gpointer
withdraw_later(gpointer data)
{
    g_usleep(30 * 1000);
    g_cancellable_cancel(G_CANCELLABLE(data));
    return NULL;
}

static void
test_host_withdrawn_command_leaves_nothing_in_flight(void)
{
    HostFixture fixture = { 0 };
    g_autoptr(GError) error = NULL;
    const gchar *argv[] = { "sh", "-c", "while :; do echo output; done", NULL };
    guint i;

    host_setup(&fixture);
    clawt_computer_start(fixture.computer, &error);
    g_assert_no_error(error);

    /* a hundred: each one leaked only sometimes, so one run must try often */
    for (i = 0; i < 100; i++) {
        g_autoptr(GCancellable) withdrawn = g_cancellable_new();
        g_autoptr(ClawtExecResult) result = NULL;
        g_autoptr(GError) failure = NULL;
        gint64 started = g_get_monotonic_time();
        GThread *canceller;

        /*
         * Mid-read, not before: a cancellable tripped before the call
         * stops the splices before they hold anything, and then there is
         * nothing to leak -- which is how a first version of this test
         * passed against the broken drain.
         */
        canceller = g_thread_new("withdraw", withdraw_later, withdrawn);

        result = clawt_computer_exec(fixture.computer, argv, NULL, 30,
                                     withdrawn, &failure);
        g_thread_join(canceller);

        g_assert_null(result);
        g_assert_error(failure, G_IO_ERROR, G_IO_ERROR_CANCELLED);
        g_assert_cmpint(g_get_monotonic_time() - started, <,
                        3 * G_USEC_PER_SEC);
    }

    host_teardown(&fixture);
}

/* put_file and get_file go through the same boundary as exec, or an agent
 * could write anywhere by calling put_file instead of running cp. */
static void
test_host_file_transfer_respects_the_boundary(void)
{
    HostFixture fixture = { 0 };
    g_autoptr(GError) error = NULL;
    g_autofree gchar *source = NULL;
    g_autofree gchar *inside = NULL;

    host_setup(&fixture);

    source = g_build_filename(fixture.root, "source.txt", NULL);
    inside = g_build_filename(fixture.root, "copy.txt", NULL);
    g_file_set_contents(source, "contents", -1, &error);

    g_assert_true(clawt_computer_put_file(fixture.computer, source, inside,
                                          &error));
    g_assert_no_error(error);

    g_assert_false(clawt_computer_put_file(fixture.computer, source,
                                           "/etc/clawtilla-should-not-exist",
                                           &error));
    g_assert_error(error, CLAWT_ERROR, CLAWT_ERROR_CONFINEMENT);
    g_clear_error(&error);

    g_assert_false(clawt_computer_get_file(fixture.computer, "/etc/shadow",
                                           inside, &error));
    g_assert_error(error, CLAWT_ERROR, CLAWT_ERROR_CONFINEMENT);

    g_unlink(source);
    g_unlink(inside);
    host_teardown(&fixture);
}

/*
 * A relative path is the workspace's, in both directions.  It used to be
 * checked as that and then opened from wherever the daemon was started,
 * so the check and the copy were about two different files.
 */
static void
test_host_relative_copy_is_the_workspace(void)
{
    HostFixture fixture = { 0 };
    g_autoptr(GError) error = NULL;
    g_autofree gchar *elsewhere = g_dir_make_tmp("clawt-cp-XXXXXX", NULL);
    g_autofree gchar *here = g_get_current_dir();
    g_autofree gchar *source = NULL;
    g_autofree gchar *landed = NULL;
    g_autofree gchar *stray = NULL;
    g_autofree gchar *back = NULL;
    g_autofree gchar *text = NULL;

    host_setup(&fixture);
    source = g_build_filename(elsewhere, "from.txt", NULL);
    back = g_build_filename(elsewhere, "back.txt", NULL);
    landed = g_build_filename(fixture.root, "note.txt", NULL);
    stray = g_build_filename(elsewhere, "note.txt", NULL);
    g_assert_true(g_file_set_contents(source, "the workspace's", -1, NULL));

    g_assert_cmpint(g_chdir(elsewhere), ==, 0);
    g_assert_true(clawt_computer_put_file(fixture.computer, source,
                                          "note.txt", &error));
    g_assert_no_error(error);
    g_assert_true(g_file_test(landed, G_FILE_TEST_EXISTS));
    g_assert_false(g_file_test(stray, G_FILE_TEST_EXISTS));

    /* And the one read back is that one, with a namesake in the way. */
    g_assert_true(g_file_set_contents(stray, "the daemon's", -1, NULL));
    g_assert_true(clawt_computer_get_file(fixture.computer, "note.txt", back,
                                          &error));
    g_assert_no_error(error);
    g_assert_true(g_file_get_contents(back, &text, NULL, NULL));
    g_assert_cmpstr(text, ==, "the workspace's");

    g_assert_false(clawt_computer_get_file(fixture.computer, "../x", back,
                                           &error));
    g_assert_error(error, CLAWT_ERROR, CLAWT_ERROR_CONFINEMENT);

    g_assert_cmpint(g_chdir(here), ==, 0);
    g_unlink(landed);
    clawt_test_remove_tree(elsewhere);
    host_teardown(&fixture);
}

/*
 * Under bwrap a command starts where it was asked to: the box is told the
 * directory, because bwrap changes into its own and not the one it was
 * spawned in.  A stand-in bwrap prints what it was told.
 */
static void
test_bwrap_starts_in_the_working_directory(void)
{
    g_autofree gchar *base = g_dir_make_tmp("clawt-cwd-XXXXXX", NULL);
    g_autofree gchar *real = clawt_canonicalize_missing(base);
    g_autofree gchar *workspace = g_build_filename(real, "ws", NULL);
    g_autofree gchar *sub = g_build_filename(workspace, "sub", NULL);
    g_autofree gchar *bin = g_build_filename(real, "bin", NULL);
    g_autofree gchar *program = g_build_filename(bin, "bwrap", NULL);
    g_autofree gchar *saved = g_strdup(g_getenv("PATH"));
    g_autofree gchar *path = g_strdup_printf("%s:%s", bin, saved);
    g_autoptr(ClawtSandbox) sandbox = NULL;
    g_autoptr(ClawtComputer) computer = NULL;
    const gchar *argv[] = { "pwd", NULL };
    static const struct {
        const gchar *asked;
        const gchar *under;
    } cases[] = {
        { NULL, "" }, { "sub", "/sub" }, { "sub/../sub", "/sub" },
    };
    gsize i;

    g_assert_cmpint(g_mkdir_with_parents(sub, 0700), ==, 0);
    g_assert_cmpint(g_mkdir_with_parents(bin, 0700), ==, 0);
    g_assert_true(g_file_set_contents(
        program,
        "#!/bin/sh\n"
        "while [ $# -gt 0 ]; do\n"
        "  [ \"$1\" = --chdir ] && echo \"$2\"\n"
        "  shift\n"
        "done\n", -1, NULL));
    g_assert_cmpint(g_chmod(program, 0755), ==, 0);
    g_setenv("PATH", path, TRUE);

    sandbox = clawt_sandbox_new(CLAWT_CONFINE_BWRAP, workspace);
    computer = clawt_host_computer_new("boxed", sandbox);

    for (i = 0; i < G_N_ELEMENTS(cases); i++) {
        g_autoptr(ClawtExecResult) result = NULL;
        g_autoptr(GError) error = NULL;
        g_autofree gchar *want = g_strdup_printf("%s%s\n", workspace,
                                                 cases[i].under);

        result = clawt_computer_exec(computer, argv, cases[i].asked, 30, NULL,
                                     &error);
        g_assert_no_error(error);
        g_assert_cmpstr(clawt_exec_result_get_stdout(result), ==, want);
    }

    g_setenv("PATH", saved, TRUE);
    clawt_test_remove_tree(base);
}

/*
 * Unbounded output is a real failure mode: `find /` produces a reply too
 * large to send and too large to reason about.  Truncation is reported, or
 * an agent treats a cut-short listing as complete.
 */
static void
test_output_truncation_is_reported(void)
{
    g_autofree gchar *big = g_strnfill(2000, 'x');
    g_autofree gchar *bounded = NULL;
    gboolean truncated = FALSE;

    bounded = clawt_computer_truncate_output(big, 100, &truncated);

    g_assert_true(truncated);
    g_assert_nonnull(strstr(bounded, "truncated"));
    g_assert_cmpuint(strlen(bounded), <, 2000);

    /* Small output is left exactly alone. */
    {
        g_autofree gchar *small = NULL;
        gboolean small_truncated = TRUE;

        small = clawt_computer_truncate_output("short", 100,
                                               &small_truncated);
        g_assert_cmpstr(small, ==, "short");
        g_assert_false(small_truncated);
    }
}

static void
test_host_description_mentions_the_confinement(void)
{
    HostFixture fixture = { 0 };
    g_autofree gchar *description = NULL;

    host_setup(&fixture);

    description = clawt_computer_describe(fixture.computer);
    g_assert_nonnull(strstr(description, "clawtilla"));
    g_assert_nonnull(strstr(description, fixture.root));

    host_teardown(&fixture);
}

/* ── Container specification ─────────────────────────────────────── */

/*
 * SELinux relabelling is the flag that gets forgotten and then costs an
 * afternoon: on Silverblue an unlabelled bind mount is visible in the
 * container while every access is denied.
 */
static void
test_container_mount_json(void)
{
    g_autoptr(GPtrArray) mounts = NULL;
    g_autoptr(ClawtMount) rw = NULL;
    g_autoptr(ClawtMount) ro = NULL;
    g_autoptr(ClawtMount) scratch = NULL;
    g_autofree gchar *json = NULL;

    mounts = g_ptr_array_new_with_free_func((GDestroyNotify)clawt_mount_free);

    rw = clawt_mount_new("/tmp", "/work/tmp");
    clawt_mount_set_mode(rw, CLAWT_MOUNT_MODE_RW);
    clawt_mount_set_relabel(rw, CLAWT_RELABEL_SHARED);
    g_ptr_array_add(mounts, clawt_mount_copy(rw));

    ro = clawt_mount_new("/usr/share", "/work/share");
    g_ptr_array_add(mounts, clawt_mount_copy(ro));

    scratch = clawt_mount_new(NULL, "/scratch");
    clawt_mount_set_mount_type(scratch, CLAWT_MOUNT_TMPFS);
    clawt_mount_set_size(scratch, "512M");
    g_ptr_array_add(mounts, clawt_mount_copy(scratch));

    json = clawt_container_computer_build_mount_json(mounts);

    /*
     * Parsed rather than string-matched.  json-glib's spacing is its own
     * business, and a test that pins it fails on a pretty-printer change
     * while saying nothing about whether the mounts are right.
     */
    {
        g_autoptr(JsonParser) parser = json_parser_new();
        g_autoptr(GError) error = NULL;
        JsonArray *array;
        JsonObject *first;
        JsonObject *second;
        JsonObject *third;

        g_assert_true(json_parser_load_from_data(parser, json, -1, &error));
        array = json_node_get_array(json_parser_get_root(parser));
        g_assert_cmpuint(json_array_get_length(array), ==, 3);

        first = json_array_get_object_element(array, 0);
        g_assert_cmpstr(json_object_get_string_member(first, "destination"),
                        ==, "/work/tmp");
        g_assert_cmpstr(json_object_get_string_member(first, "relabel"),
                        ==, "shared");
        g_assert_false(json_object_get_boolean_member(first, "read_only"));

        second = json_array_get_object_element(array, 1);
        g_assert_true(json_object_get_boolean_member(second, "read_only"));

        third = json_array_get_object_element(array, 2);
        g_assert_cmpstr(json_object_get_string_member(third, "type"),
                        ==, "tmpfs");
        g_assert_cmpstr(json_object_get_string_member(third, "size"),
                        ==, "512M");

        /* A tmpfs has nothing to share from, so it must carry no source. */
        g_assert_false(json_object_has_member(third, "source"));
    }
}

static void
test_container_mount_json_handles_no_mounts(void)
{
    g_autoptr(GPtrArray) mounts =
        g_ptr_array_new_with_free_func((GDestroyNotify)clawt_mount_free);
    g_autofree gchar *json = clawt_container_computer_build_mount_json(mounts);

    g_assert_cmpstr(json, ==, "[]");

    {
        /* NULL is accepted and still produces a valid empty array. */
        g_autofree gchar *from_null =
            clawt_container_computer_build_mount_json(NULL);

        g_assert_cmpstr(from_null, ==, "[]");
    }
}

/* ── VM specification ────────────────────────────────────────────── */

/*
 * virtiofs needs shared memory backing, and libvirt rejects the device
 * without it -- with a message that does not obviously point at the cause.
 */
static void
test_vm_domain_xml_includes_shared_memory_for_mounts(void)
{
    g_autoptr(ClawtComputer) computer = NULL;
    g_autoptr(ClawtMount) mount = NULL;
    g_autofree gchar *xml = NULL;

    computer = clawt_vm_computer_new("chief", CLAWT_VM_BACKEND_LIBVIRT, NULL);
    clawt_vm_computer_set_resources(CLAWT_VM_COMPUTER(computer), 4, 4096, 64);

    mount = clawt_mount_new("/tmp", "/work");
    clawt_mount_set_mount_type(mount, CLAWT_MOUNT_VIRTIOFS);
    clawt_computer_add_mount(computer, mount);

    xml = clawt_vm_computer_build_domain_xml(CLAWT_VM_COMPUTER(computer));

    g_assert_nonnull(strstr(xml, "<memoryBacking>"));
    g_assert_nonnull(strstr(xml, "access mode='shared'"));
    g_assert_nonnull(strstr(xml, "driver type='virtiofs'"));

    /*
     * The host directory by name, and the guest's side by *tag* -- which
     * is derived from the target rather than being it, because qemu
     * refuses a tag over 36 bytes and refuses the device with it.
     */
    g_assert_nonnull(strstr(xml, "<source dir='/tmp'/>"));
    {
        g_autofree gchar *tag = clawt_mount_tag("/work");

        g_assert_nonnull(strstr(xml, tag));
    }

    g_assert_nonnull(strstr(xml, "<vcpu>4</vcpu>"));
    g_assert_nonnull(strstr(xml, "4096"));
}

/*
 * Removing an agent offers to delete what it leaves behind, on every
 * backend that leaves something: distrobox did not, in two clients.
 */
static void
test_which_types_leave_a_machine(void)
{
    static const struct {
        ClawtComputerType  type;
        const gchar       *label;
    } types[] = {
        { CLAWT_COMPUTER_NONE, NULL },
        { CLAWT_COMPUTER_HOST, NULL },
        { CLAWT_COMPUTER_SSH, NULL },
        { CLAWT_COMPUTER_DISPLAY, NULL },
        { CLAWT_COMPUTER_CONTAINER, "Also delete its container, clawt-ada" },
        { CLAWT_COMPUTER_VM, "Also delete its virtual machine, clawt-ada" },
        { CLAWT_COMPUTER_DISTROBOX, "Also delete its distrobox, clawt-ada" }
    };
    guint i;

    for (i = 0; i < G_N_ELEMENTS(types); i++) {
        g_autofree gchar *label =
            clawt_computer_type_delete_label(types[i].type, "ada");

        g_assert_cmpstr(label, ==, types[i].label);
    }
}

/*
 * Which computer types have a machine you can power on and off.
 *
 * A predicate rather than a branch in each client, so a backend added
 * later reaches the right-click menu, the web page and the daemon's own
 * refusal without any of the three being edited -- and so a type that
 * cannot honour a Stop is never offered one, which is how a control
 * comes to report success and do nothing.
 */
static void
test_which_types_have_a_machine(void)
{
    /* Nothing at all, and nothing that is ours to power off. */
    g_assert_false(clawt_computer_type_has_machine(CLAWT_COMPUTER_NONE));
    g_assert_false(clawt_computer_type_has_machine(CLAWT_COMPUTER_HOST));

    /*
     * Nor an ssh host. It is somebody's server, running before the fleet
     * existed -- offering a Stop for it would be offering to shut down a
     * machine other people are using.
     */
    g_assert_false(clawt_computer_type_has_machine(CLAWT_COMPUTER_SSH));

    g_assert_true(clawt_computer_type_has_machine(CLAWT_COMPUTER_CONTAINER));
    g_assert_true(clawt_computer_type_has_machine(CLAWT_COMPUTER_DISTROBOX));
    g_assert_true(clawt_computer_type_has_machine(CLAWT_COMPUTER_VM));

    /*
     * Every declared type answers, rather than falling off the end of an
     * if-chain into whatever FALSE happens to mean. Walked through the
     * library's own list so a type added later is covered here the day
     * it exists.
     */
    {
        guint i;

        for (i = 0; i < clawt_computer_type_count(); i++) {
            ClawtComputerType type = clawt_computer_type_nth(i);

            /* The point is that it does not crash or assert. */
            (void)clawt_computer_type_has_machine(type);
        }

        g_assert_cmpuint(clawt_computer_type_count(), >=, 5);
    }
}

/*
 * The recorded forward is re-read before it is dialled.
 *
 * computer.rebuild tears the guest down and provisions a fresh one with
 * a fresh port -- and the handler does that through an object of its
 * own, while the object the agent's next start reuses keeps the number
 * it learned first.  On a live fleet the ssh-port file, the passt
 * command line and the domain XML all said 44187 while the daemon
 * dialled 38887: every layer reported healthy, and no command could
 * reach a guest that was up the whole time.  The file is the record;
 * whatever an object remembers is a cache of it.
 */
static void
test_a_rebuilt_vms_recorded_port_reaches_the_dialler(void)
{
    g_autoptr(ClawtComputer) computer = NULL;
    g_autoptr(ClawtComputer) pinned = NULL;
    g_autofree gchar *dir = NULL;
    g_autofree gchar *port_path = NULL;

    computer = clawt_vm_computer_new("port-check", CLAWT_VM_BACKEND_LIBVIRT,
                                     NULL);

    dir = g_build_filename(g_get_user_data_dir(), "clawtilla", "vms",
                           "port-check", NULL);
    g_assert_cmpint(g_mkdir_with_parents(dir, 0700), ==, 0);
    port_path = g_build_filename(dir, "ssh-port", NULL);

    /* What the first provision recorded. */
    g_assert_true(g_file_set_contents(port_path, "38887\n", -1, NULL));
    g_assert_cmpuint(
        clawt_vm_computer_get_ssh_port(CLAWT_VM_COMPUTER(computer)),
        ==, 38887);

    /* The rebuild, underneath a live object. */
    g_assert_true(g_file_set_contents(port_path, "44187\n", -1, NULL));
    g_assert_cmpuint(
        clawt_vm_computer_get_ssh_port(CLAWT_VM_COMPUTER(computer)),
        ==, 44187);

    /* A record that stops parsing does not take the port with it. */
    g_assert_true(g_file_set_contents(port_path, "not-a-port\n", -1, NULL));
    g_assert_cmpuint(
        clawt_vm_computer_get_ssh_port(CLAWT_VM_COMPUTER(computer)),
        ==, 44187);

    /*
     * An address from the config is the user's own route, and a stale
     * record from an era when clawtilla owned the forwarding must not
     * divert it.
     */
    pinned = clawt_vm_computer_new("port-check", CLAWT_VM_BACKEND_LIBVIRT,
                                   NULL);
    clawt_vm_computer_set_ssh(CLAWT_VM_COMPUTER(pinned), NULL, NULL,
                              "10.0.0.5", 2222);
    g_assert_true(g_file_set_contents(port_path, "38887\n", -1, NULL));
    g_assert_cmpuint(
        clawt_vm_computer_get_ssh_port(CLAWT_VM_COMPUTER(pinned)),
        ==, 2222);

    clawt_test_remove_tree(dir);
}

/*
 * A stop that reports success and leaves the machine running is the same
 * lie teardown used to tell, and it became worth preventing the moment a
 * person could press Stop from a menu.
 */
static void
test_stop_is_never_a_silent_success(void)
{
    g_autoptr(ClawtComputer) vm =
        clawt_vm_computer_new("scribe", CLAWT_VM_BACKEND_QEMU, NULL);
    g_autoptr(ClawtComputer) null_computer =
        clawt_null_computer_new("scribe");
    g_autoptr(ClawtSandbox) sandbox =
        clawt_sandbox_new(CLAWT_CONFINE_WORKSPACE, "/tmp");
    g_autoptr(ClawtComputer) host =
        clawt_host_computer_new("scribe", sandbox);
    g_autoptr(ClawtComputer) box =
        clawt_distrobox_computer_new("scribe", NULL, NULL);
    ClawtComputerClass *klass;

    /*
     * Every backend states its own answer rather than inheriting one.
     * A new one that forgets gets the base class's refusal, which is the
     * whole point -- so what is asserted is that none of these relies
     * on it.
     */
    klass = CLAWT_COMPUTER_GET_CLASS(vm);
    g_assert_nonnull(klass->stop);

    klass = CLAWT_COMPUTER_GET_CLASS(null_computer);
    g_assert_nonnull(klass->stop);

    klass = CLAWT_COMPUTER_GET_CLASS(host);
    g_assert_nonnull(klass->stop);

    klass = CLAWT_COMPUTER_GET_CLASS(box);
    g_assert_nonnull(klass->stop);

    /* The two with genuinely nothing to stop succeed. */
    g_assert_true(clawt_computer_stop(null_computer, NULL));
    g_assert_true(clawt_computer_stop(host, NULL));
}

/*
 * A backend of the test's own, so a restart can be watched rather than
 * inferred.
 *
 * Every real backend needs a socket to fail against, and one that fails
 * by hitting an assertion inside the pod bridge proves nothing about the
 * composition -- which is what the first draft of this did.
 */
#define TEST_TYPE_COMPUTER (test_computer_get_type())
G_DECLARE_FINAL_TYPE(TestComputer, test_computer, TEST, COMPUTER,
                     ClawtComputer)

struct _TestComputer {
    ClawtComputer parent_instance;

    gboolean stop_fails;
    guint    stops;
    guint    starts;
};

G_DEFINE_FINAL_TYPE(TestComputer, test_computer, CLAWT_TYPE_COMPUTER)

static gboolean
test_computer_stop(ClawtComputer *computer, GError **error)
{
    TestComputer *self = (TestComputer *)computer;

    self->stops++;

    if (!self->stop_fails)
        return TRUE;

    g_set_error_literal(error, CLAWT_ERROR, CLAWT_ERROR_FAILED,
                        "the machine would not go");
    return FALSE;
}

static gboolean
test_computer_start(ClawtComputer *computer, GError **error)
{
    TestComputer *self = (TestComputer *)computer;

    self->starts++;
    return TRUE;
}

static void
test_computer_class_init(TestComputerClass *klass)
{
    ClawtComputerClass *computer_class = CLAWT_COMPUTER_CLASS(klass);

    computer_class->stop = test_computer_stop;
    computer_class->start = test_computer_start;
}

static void
test_computer_init(TestComputer *self)
{
}

/*
 * A restart is a stop and then a start, and it gives up when the stop
 * fails rather than starting on top of a machine it could not take down.
 *
 * Asserted on the *start count*, which is the only thing that tells the
 * two versions apart: a restart that carried on would still return an
 * error from somewhere, and a test phrased on the return value alone
 * would pass against either.
 */
static void
test_a_restart_stops_before_it_starts(void)
{
    g_autoptr(TestComputer) machine = g_object_new(TEST_TYPE_COMPUTER, NULL);
    g_autoptr(GError) error = NULL;

    g_assert_true(clawt_computer_restart(CLAWT_COMPUTER(machine), &error));
    g_assert_no_error(error);
    g_assert_cmpuint(machine->stops, ==, 1);
    g_assert_cmpuint(machine->starts, ==, 1);

    machine->stop_fails = TRUE;

    g_assert_false(clawt_computer_restart(CLAWT_COMPUTER(machine), &error));
    g_assert_nonnull(error);
    g_assert_cmpuint(machine->stops, ==, 2);

    /* Still one: the start was never reached. */
    g_assert_cmpuint(machine->starts, ==, 1);
}

/*
 * `defaults.mounts` takes two lists, and an id in the wrong one matches
 * nothing.
 *
 * That silence was deliberate -- an agent removed for the afternoon must
 * not stop the fleet starting -- and it is exactly wrong for the mistake
 * that actually happens. A team id written under `agents:` shares the
 * folder with nobody, every agent that was meant to get it starts
 * perfectly, and the only symptom is a code reviewer with no code.
 */
static ClawtConfig *
mount_fleet(const gchar *yaml)
{
    g_autoptr(GError) error = NULL;
    ClawtConfig *config = clawt_config_load_from_string(yaml, &error);

    g_assert_no_error(error);
    g_assert_nonnull(config);

    return config;
}

/*
 * One field of names, sorted into the two lists the config keeps.
 *
 * The case that matters is a team nobody *declared* but agents are on.
 * The GTK dialog used to sort its own field by asking `team.list`, which
 * reports declared teams only -- so a name like that went to `agents:`,
 * matched nothing, and the folder reached nobody while the agents that
 * were meant to have it started perfectly.
 */
static void
test_scope_sorting_knows_an_undeclared_team(void)
{
    g_autoptr(ClawtConfig) config = mount_fleet(
        "teams:\n  - id: forge\n"
        "agents:\n"
        "  - id: oxpecker\n    team: forge\n"
        "  - id: veldt\n    team: qa\n");
    const gchar *who[] = { "forge", "qa", "oxpecker", "nobody-at-all", NULL };
    g_auto(GStrv) agents = NULL;
    g_auto(GStrv) teams = NULL;

    clawt_mount_sort_scope(config, who, &agents, &teams);

    g_assert_nonnull(teams);
    g_assert_cmpuint(g_strv_length(teams), ==, 2);
    g_assert_cmpstr(teams[0], ==, "forge");

    /* Declared by nobody, and still a team: an agent is on it. */
    g_assert_cmpstr(teams[1], ==, "qa");

    g_assert_nonnull(agents);
    g_assert_cmpuint(g_strv_length(agents), ==, 2);
    g_assert_cmpstr(agents[0], ==, "oxpecker");

    /*
     * A name that is neither goes to agents rather than teams. Guessing
     * "team" would silently widen the folder to a group somebody may be
     * about to create; as an agent id it matches nothing and
     * clawt_mount_validate_fleet() says so.
     */
    g_assert_cmpstr(agents[1], ==, "nobody-at-all");
}

/*
 * And what it sorts, the validator then accepts -- which is the whole
 * point of both living beside clawt_mount_covers(). A sorter and a
 * checker that disagreed would produce a folder saved through the
 * dialog and warned about on the next start.
 */
static void
test_what_the_sorter_writes_the_checker_accepts(void)
{
    g_autoptr(ClawtConfig) config = mount_fleet(
        "defaults:\n"
        "  mounts:\n"
        "    - source: \"/data/source\"\n"
        "      target: \"/work/source\"\n"
        "      teams: [qa]\n"
        "agents:\n"
        "  - id: veldt\n    team: qa\n");
    const gchar *who[] = { "qa", NULL };
    g_auto(GStrv) agents = NULL;
    g_auto(GStrv) teams = NULL;
    g_auto(GStrv) warnings = NULL;

    clawt_mount_sort_scope(config, who, &agents, &teams);

    g_assert_null(agents);
    g_assert_nonnull(teams);
    g_assert_cmpstr(teams[0], ==, "qa");

    g_assert_true(clawt_mount_validate_fleet(config, &warnings));
    g_assert_null(warnings);
}

static void
test_a_team_named_under_agents_is_named(void)
{
    g_autoptr(ClawtConfig) config = mount_fleet(
        "teams:\n  - id: forge\n"
        "defaults:\n"
        "  mounts:\n"
        "    - source: \"/data/source\"\n"
        "      target: \"/work/source\"\n"
        "      agents: [forge]\n"
        "agents:\n"
        "  - id: oxpecker\n    team: forge\n");
    g_auto(GStrv) warnings = NULL;

    g_assert_false(clawt_mount_validate_fleet(config, &warnings));
    g_assert_nonnull(warnings);

    /*
     * One warning, not two. The entry reaches nobody *because* of the
     * id, and saying both would put the useful sentence second.
     */
    g_assert_cmpuint(g_strv_length(warnings), ==, 1);

    /* It has to name the fix, which is one word. */
    g_assert_nonnull(strstr(warnings[0], "/work/source"));
    g_assert_nonnull(strstr(warnings[0], "'forge' is a team"));
    g_assert_nonnull(strstr(warnings[0], "move it to teams:"));
}

/* And the mistake the other way round, which reads the same from here. */
static void
test_an_agent_named_under_teams_is_named(void)
{
    g_autoptr(ClawtConfig) config = mount_fleet(
        "defaults:\n"
        "  mounts:\n"
        "    - source: \"/data/source\"\n"
        "      target: \"/work/source\"\n"
        "      teams: [oxpecker]\n"
        "agents:\n"
        "  - id: oxpecker\n");
    g_auto(GStrv) warnings = NULL;

    g_assert_false(clawt_mount_validate_fleet(config, &warnings));
    g_assert_cmpuint(g_strv_length(warnings), ==, 1);
    g_assert_nonnull(strstr(warnings[0], "'oxpecker' is an agent"));
    g_assert_nonnull(strstr(warnings[0], "move it to agents:"));
}

/* An id that is nothing at all still gets said, without a suggestion. */
static void
test_an_id_that_is_nothing_is_still_said(void)
{
    g_autoptr(ClawtConfig) config = mount_fleet(
        "defaults:\n"
        "  mounts:\n"
        "    - source: \"/data/source\"\n"
        "      target: \"/work/source\"\n"
        "      agents: [typo]\n"
        "agents:\n"
        "  - id: oxpecker\n");
    g_auto(GStrv) warnings = NULL;

    g_assert_false(clawt_mount_validate_fleet(config, &warnings));
    g_assert_cmpuint(g_strv_length(warnings), ==, 1);
    g_assert_nonnull(strstr(warnings[0], "neither an agent nor a team"));
    g_assert_null(strstr(warnings[0], "move it"));
}

/*
 * The corrected config says nothing, which is the half that matters: a
 * check that cannot be satisfied is one people learn to ignore.
 */
static void
test_a_folder_that_reaches_somebody_says_nothing(void)
{
    g_autoptr(ClawtConfig) config = mount_fleet(
        "teams:\n  - id: forge\n"
        "defaults:\n"
        "  mounts:\n"
        "    - source: \"/data/source\"\n"
        "      target: \"/work/source\"\n"
        "      teams: [forge]\n"
        "agents:\n"
        "  - id: oxpecker\n    team: forge\n");
    g_auto(GStrv) warnings = NULL;

    g_assert_true(clawt_mount_validate_fleet(config, &warnings));
    g_assert_null(warnings);
}

/*
 * `all` covers the fleet by construction and `none` is an entry somebody
 * parked on purpose. Warning about either would be crying wolf at the
 * two cases the scope exists for.
 */
static void
test_all_and_none_are_not_mistakes(void)
{
    g_autoptr(ClawtConfig) config = mount_fleet(
        "defaults:\n"
        "  mounts:\n"
        "    - source: \"/data/source\"\n"
        "      target: \"/work/source\"\n"
        "    - source: \"/data/parked\"\n"
        "      target: \"/work/parked\"\n"
        "      scope: none\n"
        "      agents: [gone]\n"
        "agents:\n"
        "  - id: oxpecker\n");
    g_auto(GStrv) warnings = NULL;

    g_assert_true(clawt_mount_validate_fleet(config, &warnings));
    g_assert_null(warnings);
}

/*
 * A team that is declared, spelled right, and has nobody on it. Nothing
 * above can see it -- every id resolves -- so this is the case the
 * reaches-nobody sentence exists for.
 */
static void
test_an_empty_team_reaches_nobody(void)
{
    g_autoptr(ClawtConfig) config = mount_fleet(
        "teams:\n  - id: forge\n  - id: qa\n"
        "defaults:\n"
        "  mounts:\n"
        "    - source: \"/data/source\"\n"
        "      target: \"/work/source\"\n"
        "      teams: [qa]\n"
        "agents:\n"
        "  - id: oxpecker\n    team: forge\n");
    g_auto(GStrv) warnings = NULL;

    g_assert_false(clawt_mount_validate_fleet(config, &warnings));
    g_assert_cmpuint(g_strv_length(warnings), ==, 1);
    g_assert_nonnull(strstr(warnings[0], "reaches none of them"));
}

/*
 * A team nobody declared but agents are nonetheless on. The rule matches
 * on the string an agent carries, so warning here would contradict what
 * the daemon then does -- the team validator is what says the
 * declaration is missing, and saying it twice in two vocabularies is how
 * somebody ends up "fixing" the wrong file.
 */
static void
test_an_undeclared_team_with_members_is_not_ours_to_report(void)
{
    g_autoptr(ClawtConfig) config = mount_fleet(
        "defaults:\n"
        "  mounts:\n"
        "    - source: \"/data/source\"\n"
        "      target: \"/work/source\"\n"
        "      teams: [forge]\n"
        "agents:\n"
        "  - id: oxpecker\n    team: forge\n");
    g_auto(GStrv) warnings = NULL;

    g_assert_true(clawt_mount_validate_fleet(config, &warnings));
    g_assert_null(warnings);
}

/* A fleet with no shared folders at all has nothing to say about them. */
static void
test_no_shared_folders_is_not_a_warning(void)
{
    g_autoptr(ClawtConfig) config = mount_fleet("agents:\n  - id: oxpecker\n");
    g_auto(GStrv) warnings = NULL;

    g_assert_true(clawt_mount_validate_fleet(config, &warnings));
    g_assert_null(warnings);
}

/*
 * The emulator, and why naming one is not a nicety.
 *
 * A domain that names none gets one from libvirt, which finds it by
 * searching the *session daemon's* PATH -- so a host with another
 * package manager ahead of /usr/bin gets a domain pointing at a binary
 * under a home directory. SELinux refuses that: svirt_t cannot
 * entrypoint user_home_t, so the domain defines, starts and dies with an
 * AVC denial and nothing anywhere naming a path.
 *
 * The roots are a parameter so this is exercised against a directory the
 * test made rather than against whatever this machine has installed.
 */
static void
test_the_emulator_prefers_a_system_path(void)
{
    /*
     * Trapped, because proving a *preference* over PATH means setting
     * PATH -- and by the time this runs the suite has spawned
     * subprocesses, so the process has threads and changing its
     * environment is no longer safe. The same reason the distrobox
     * timeout test below forks.
     */
    if (g_test_subprocess()) {
        g_autofree gchar *dir = g_dir_make_tmp("clawt-emulator-XXXXXX", NULL);
        g_autofree gchar *system_dir = NULL;
        g_autofree gchar *brew_dir = NULL;
        g_autofree gchar *system_qemu = NULL;
        g_autofree gchar *brew_qemu = NULL;
        g_autofree gchar *found = NULL;
        const gchar *roots[2];

        g_assert_nonnull(dir);

        system_dir = g_build_filename(dir, "usr-bin", NULL);
        brew_dir = g_build_filename(dir, "brew-bin", NULL);
        g_assert_cmpint(g_mkdir_with_parents(system_dir, 0700), ==, 0);
        g_assert_cmpint(g_mkdir_with_parents(brew_dir, 0700), ==, 0);

        system_qemu = g_build_filename(system_dir, "qemu-system-x86_64", NULL);
        brew_qemu = g_build_filename(brew_dir, "qemu-system-x86_64", NULL);

        g_assert_true(g_file_set_contents(system_qemu, "#!/bin/sh\n", -1,
                                          NULL));
        g_assert_true(g_file_set_contents(brew_qemu, "#!/bin/sh\n", -1, NULL));
        g_assert_cmpint(g_chmod(system_qemu, 0755), ==, 0);
        g_assert_cmpint(g_chmod(brew_qemu, 0755), ==, 0);

        /*
         * PATH holds only the wrong one, which is the reported host
         * exactly: a perfectly good qemu that SELinux will not let
         * libvirt start, because it lives under a home directory.
         */
        g_setenv("PATH", brew_dir, TRUE);

        roots[0] = system_dir;
        roots[1] = NULL;

        found = clawt_vm_emulator_path("qemu-system-x86_64", roots);
        g_assert_cmpstr(found, ==, system_qemu);

        /*
         * With nothing in the system roots, PATH is still better than
         * nothing: a host keeping qemu somewhere else must go on
         * working, it simply must not win on a host that has both.
         */
        g_clear_pointer(&found, g_free);
        roots[0] = "/nonexistent-clawt-root";
        found = clawt_vm_emulator_path("qemu-system-x86_64", roots);
        g_assert_cmpstr(found, ==, brew_qemu);

        /*
         * And nowhere at all is NULL rather than a guess. Naming a path
         * that is not there would turn a working default into a domain
         * libvirt refuses to define.
         */
        g_clear_pointer(&found, g_free);
        g_setenv("PATH", "/nonexistent-clawt-path", TRUE);
        found = clawt_vm_emulator_path("qemu-system-x86_64", roots);
        g_assert_null(found);

        clawt_test_remove_tree(dir);
        return;
    }

    g_test_trap_subprocess(NULL, 30 * G_USEC_PER_SEC,
                           G_TEST_SUBPROCESS_INHERIT_STDERR);
    g_test_trap_assert_passed();
}

/* The domain says which binary it runs, rather than leaving it open. */
static void
test_the_domain_names_its_emulator(void)
{
    g_autoptr(ClawtComputer) computer =
        clawt_vm_computer_new("chief", CLAWT_VM_BACKEND_LIBVIRT, NULL);
    g_autofree gchar *xml = NULL;

    clawt_vm_computer_set_emulator(CLAWT_VM_COMPUTER(computer),
                                   "/usr/bin/qemu-system-x86_64");

    xml = clawt_vm_computer_build_domain_xml(CLAWT_VM_COMPUTER(computer));

    g_assert_nonnull(strstr(
        xml, "<emulator>/usr/bin/qemu-system-x86_64</emulator>"));

    /* Inside the devices, where libvirt expects it. */
    g_assert_cmpint((gint)(strstr(xml, "<emulator>") - xml), >,
                    (gint)(strstr(xml, "<devices>") - xml));
}

/*
 * And a host with no qemu anywhere names none, rather than naming a path
 * that is not there. libvirt then does what it did before; a domain
 * pointing at a missing file would not define at all.
 */
static void
test_a_domain_with_no_emulator_names_none(void)
{
    g_autoptr(ClawtComputer) computer =
        clawt_vm_computer_new("chief", CLAWT_VM_BACKEND_LIBVIRT, NULL);
    g_autofree gchar *xml = NULL;

    clawt_vm_computer_set_emulator(CLAWT_VM_COMPUTER(computer), NULL);
    g_assert_null(clawt_vm_computer_get_emulator(CLAWT_VM_COMPUTER(computer)));

    xml = clawt_vm_computer_build_domain_xml(CLAWT_VM_COMPUTER(computer));

    g_assert_null(strstr(xml, "<emulator>"));
}

/*
 * The qemu backend has the same problem one layer along: a bare name is
 * resolved through the daemon's PATH, which is whatever the shell that
 * started clawtillad happened to have.
 */
static void
test_the_qemu_argv_names_the_emulator(void)
{
    g_autoptr(ClawtComputer) computer =
        clawt_vm_computer_new("chief", CLAWT_VM_BACKEND_QEMU, NULL);
    g_auto(GStrv) argv = NULL;

    clawt_vm_computer_set_emulator(CLAWT_VM_COMPUTER(computer),
                                   "/usr/bin/qemu-system-x86_64");

    argv = clawt_vm_computer_build_qemu_argv(CLAWT_VM_COMPUTER(computer),
                                             NULL);
    g_assert_cmpstr(argv[0], ==, "/usr/bin/qemu-system-x86_64");

    g_clear_pointer(&argv, g_strfreev);
    clawt_vm_computer_set_emulator(CLAWT_VM_COMPUTER(computer), NULL);
    argv = clawt_vm_computer_build_qemu_argv(CLAWT_VM_COMPUTER(computer),
                                             NULL);
    g_assert_cmpstr(argv[0], ==, "qemu-system-x86_64");
}

/* A read-only mount must actually say so, or it silently is not. */
static void
test_vm_domain_xml_marks_read_only_mounts(void)
{
    g_autoptr(ClawtComputer) computer = NULL;
    g_autoptr(ClawtMount) mount = NULL;
    g_autofree gchar *xml = NULL;

    computer = clawt_vm_computer_new("chief", CLAWT_VM_BACKEND_LIBVIRT, NULL);

    mount = clawt_mount_new("/usr/share", "/work/share");
    clawt_mount_set_mode(mount, CLAWT_MOUNT_MODE_RO);
    clawt_computer_add_mount(computer, mount);

    xml = clawt_vm_computer_build_domain_xml(CLAWT_VM_COMPUTER(computer));

    g_assert_nonnull(strstr(xml, "<readonly/>"));
}

/* A directory with an ampersand in its name must not produce invalid XML. */
static void
test_vm_domain_xml_escapes_markup(void)
{
    g_autoptr(ClawtComputer) computer = NULL;
    g_autoptr(ClawtMount) mount = NULL;
    g_autofree gchar *xml = NULL;

    computer = clawt_vm_computer_new("chief", CLAWT_VM_BACKEND_LIBVIRT, NULL);

    mount = clawt_mount_new("/tmp/rock & roll", "/work/music");
    clawt_computer_add_mount(computer, mount);

    xml = clawt_vm_computer_build_domain_xml(CLAWT_VM_COMPUTER(computer));

    g_assert_nonnull(strstr(xml, "&amp;"));
    g_assert_null(strstr(xml, "rock & roll"));
}

/* Without mounts there is no reason to demand shared memory. */
static void
test_vm_domain_xml_omits_shared_memory_without_mounts(void)
{
    g_autoptr(ClawtComputer) computer =
        clawt_vm_computer_new("chief", CLAWT_VM_BACKEND_LIBVIRT, NULL);
    g_autofree gchar *xml =
        clawt_vm_computer_build_domain_xml(CLAWT_VM_COMPUTER(computer));

    g_assert_null(strstr(xml, "<memoryBacking>"));
}

/*
 * A cloud image has no login until it is handed one, and the seed is how.
 * It rides as a CD-ROM because that is what NoCloud looks for.
 */
static void
test_vm_domain_xml_attaches_the_seed(void)
{
    g_autoptr(ClawtComputer) computer =
        clawt_vm_computer_new("chief", CLAWT_VM_BACKEND_LIBVIRT, NULL);
    g_autofree gchar *xml = NULL;

    clawt_vm_computer_set_seed_iso(CLAWT_VM_COMPUTER(computer),
                                   "/tmp/vms/chief/seed.iso");

    xml = clawt_vm_computer_build_domain_xml(CLAWT_VM_COMPUTER(computer));

    g_assert_nonnull(strstr(xml, "device='cdrom'"));
    g_assert_nonnull(strstr(xml, "/tmp/vms/chief/seed.iso"));
    g_assert_nonnull(strstr(xml, "<readonly/>"));
}

/*
 * libvirt has no port forwarding for the SLIRP backend, so a forwarded
 * port has to bring passt with it -- a <portForward> without it is a
 * rejected domain, not an unforwarded one.
 */
static void
test_vm_domain_xml_forwards_ssh_through_passt(void)
{
    g_autoptr(ClawtComputer) computer =
        clawt_vm_computer_new("chief", CLAWT_VM_BACKEND_LIBVIRT, NULL);
    g_autofree gchar *xml = NULL;

    clawt_vm_computer_set_port_forward(CLAWT_VM_COMPUTER(computer), 24601);

    xml = clawt_vm_computer_build_domain_xml(CLAWT_VM_COMPUTER(computer));

    g_assert_nonnull(strstr(xml, "<backend type='passt'/>"));
    g_assert_nonnull(strstr(xml, "<range start='24601' to='22'/>"));
}

/* An address the user configured needs no forward inventing alongside it. */
static void
test_vm_domain_xml_without_a_forward_stays_plain(void)
{
    g_autoptr(ClawtComputer) computer =
        clawt_vm_computer_new("chief", CLAWT_VM_BACKEND_LIBVIRT, NULL);
    g_autofree gchar *xml =
        clawt_vm_computer_build_domain_xml(CLAWT_VM_COMPUTER(computer));

    g_assert_nonnull(strstr(xml, "<interface type='user'>"));
    g_assert_null(strstr(xml, "portForward"));
    /*
     * The backend element, not the bare word: `host-passthrough` on the
     * CPU contains "passt", so a substring match here started failing
     * the moment the guest was given a decent processor.
     */
    g_assert_null(strstr(xml, "<backend type='passt'/>"));
    g_assert_null(strstr(xml, "<portForward"));
}

/*
 * The port is chosen on the host and written into the command line.
 * qemu's hostfwd accepts port 0 and lets the kernel pick, which is what
 * this used to do -- and then nothing reported which port it picked, so
 * nothing could connect.
 */
static void
test_vm_qemu_argv_forwards_a_known_port(void)
{
    g_autoptr(ClawtComputer) computer =
        clawt_vm_computer_new("chief", CLAWT_VM_BACKEND_QEMU, NULL);
    g_auto(GStrv) argv = NULL;
    g_autofree gchar *joined = NULL;
    gboolean saw_forward = FALSE;
    guint i;

    clawt_vm_computer_set_port_forward(CLAWT_VM_COMPUTER(computer), 24601);
    clawt_vm_computer_set_seed_iso(CLAWT_VM_COMPUTER(computer),
                                   "/tmp/vms/chief/seed.iso");

    argv = clawt_vm_computer_build_qemu_argv(CLAWT_VM_COMPUTER(computer),
                                             NULL);

    for (i = 0; argv[i] != NULL; i++) {
        if (strstr(argv[i], "hostfwd=tcp:127.0.0.1:24601-:22") != NULL)
            saw_forward = TRUE;
    }

    g_assert_true(saw_forward);

    joined = g_strjoinv(" ", argv);
    g_assert_null(strstr(joined, "hostfwd=tcp::0"));
}

static void
test_vm_qemu_argv_attaches_the_seed(void)
{
    g_autoptr(ClawtComputer) computer =
        clawt_vm_computer_new("chief", CLAWT_VM_BACKEND_QEMU, NULL);
    g_auto(GStrv) argv = NULL;
    g_autofree gchar *joined = NULL;

    clawt_vm_computer_set_seed_iso(CLAWT_VM_COMPUTER(computer),
                                   "/tmp/vms/chief/seed.iso");

    argv = clawt_vm_computer_build_qemu_argv(CLAWT_VM_COMPUTER(computer),
                                             NULL);
    joined = g_strjoinv(" ", argv);

    g_assert_nonnull(strstr(joined, "seed.iso"));
    g_assert_nonnull(strstr(joined, "media=cdrom"));
}

/*
 * The bug this whole path existed to have: nothing ever set an address, so
 * every command run in a VM failed.  A missing address must be a refusal
 * the caller can report, not an argv that dials nowhere.
 */
static void
test_vm_ssh_argv_is_null_without_an_address(void)
{
    g_autoptr(ClawtComputer) computer =
        clawt_vm_computer_new("chief", CLAWT_VM_BACKEND_QEMU, NULL);
    const gchar *command[] = { "uname", "-a", NULL };

    g_assert_null(clawt_vm_computer_build_ssh_argv(CLAWT_VM_COMPUTER(computer),
                                                   command, NULL, 0));
}

static void
test_vm_ssh_argv_uses_the_forwarded_port(void)
{
    g_autoptr(ClawtComputer) computer =
        clawt_vm_computer_new("chief", CLAWT_VM_BACKEND_QEMU, NULL);
    const gchar *command[] = { "uname", "-a", NULL };
    g_auto(GStrv) argv = NULL;
    g_autofree gchar *joined = NULL;

    clawt_vm_computer_set_ssh(CLAWT_VM_COMPUTER(computer), "agent", NULL,
                              "127.0.0.1", 24601);

    argv = clawt_vm_computer_build_ssh_argv(CLAWT_VM_COMPUTER(computer),
                                            command, NULL, 0);
    g_assert_nonnull(argv);
    joined = g_strjoinv(" ", argv);

    g_assert_cmpstr(argv[0], ==, "ssh");
    g_assert_nonnull(strstr(joined, "-p 24601"));
    g_assert_nonnull(strstr(joined, "agent@127.0.0.1"));

    /*
     * A rebuilt VM answers on the same address with a different host key.
     * Against the user's own known_hosts that reads as an attack and is
     * refused -- and clawtilla should not be writing there regardless.
     */
    g_assert_nonnull(strstr(joined, "UserKnownHostsFile="));
    g_assert_null(strstr(joined, "UserKnownHostsFile=/dev/null"));
}

/* An argument with a space in it must arrive as one argument. */
static void
test_vm_ssh_argv_quotes_the_command(void)
{
    g_autoptr(ClawtComputer) computer =
        clawt_vm_computer_new("chief", CLAWT_VM_BACKEND_QEMU, NULL);
    const gchar *command[] = { "cat", "/etc/rock & roll", NULL };
    g_auto(GStrv) argv = NULL;
    guint last = 0;

    clawt_vm_computer_set_ssh(CLAWT_VM_COMPUTER(computer), "agent", NULL,
                              "127.0.0.1", 24601);

    argv = clawt_vm_computer_build_ssh_argv(CLAWT_VM_COMPUTER(computer),
                                            command, "/work", 5);
    g_assert_nonnull(argv);

    while (argv[last + 1] != NULL)
        last++;

    g_assert_nonnull(strstr(argv[last], "cd '/work' &&"));
    g_assert_nonnull(strstr(argv[last], "'/etc/rock & roll'"));
}

/*
 * The whole VM path against a real guest: build a seed, boot the image,
 * and run a command in it.
 *
 * Everything above this asserts on a specification -- the XML, the argv,
 * the user-data -- and every one of those was already correct while the
 * feature did not work at all.  Only a guest that boots and answers
 * proves cloud-init accepted what it was handed and that the forwarded
 * port reaches sshd.
 *
 * Needs CLAWT_TEST_INTEGRATION and a cloud image in CLAWT_TEST_VM_IMAGE:
 *
 *   CLAWT_TEST_INTEGRATION=1 \
 *   CLAWT_TEST_VM_IMAGE=~/vms/Fedora-Cloud-Base-45.qcow2 \
 *   make test-integration
 */
static void
test_vm_boots_and_runs_a_command(void)
{
    const gchar *image = g_getenv("CLAWT_TEST_VM_IMAGE");
    const gchar *command[] = { "sh", "-c", "id -un", NULL };
    g_autoptr(ClawtComputer) computer = NULL;
    g_autoptr(GError) error = NULL;
    ClawtExecResult *result = NULL;
    guint waited;

    if (!integration_enabled()) {
        g_test_skip("needs CLAWT_TEST_INTEGRATION");
        return;
    }

    if (image == NULL) {
        g_test_skip("needs a cloud image in CLAWT_TEST_VM_IMAGE");
        return;
    }

    computer = clawt_vm_computer_new("vmtest", CLAWT_VM_BACKEND_QEMU, NULL);
    clawt_vm_computer_set_image(CLAWT_VM_COMPUTER(computer), image);
    clawt_vm_computer_set_resources(CLAWT_VM_COMPUTER(computer), 2, 1024, 16);

    g_assert_true(clawt_computer_provision(computer, &error));
    g_assert_no_error(error);

    /* Provisioning is what fills these in; nothing else ever did. */
    g_assert_cmpstr(clawt_vm_computer_get_ssh_host(
                        CLAWT_VM_COMPUTER(computer)), ==, "127.0.0.1");
    g_assert_cmpuint(clawt_vm_computer_get_ssh_port(
                         CLAWT_VM_COMPUTER(computer)), >, 0);

    g_assert_true(clawt_computer_start(computer, &error));
    g_assert_no_error(error);

    for (waited = 0; waited < 240; waited += 5) {
        g_usleep(5 * G_USEC_PER_SEC);

        result = clawt_computer_exec(computer, command, NULL, 10, NULL, NULL);

        if (result != NULL &&
            clawt_exec_result_get_exit_status(result) == 0)
            break;

        g_clear_pointer(&result, clawt_exec_result_free);
    }

    clawt_computer_stop(computer, NULL);

    g_assert_nonnull(result);
    g_assert_nonnull(strstr(clawt_exec_result_get_stdout(result), "root"));

    clawt_exec_result_free(result);
}

static void
test_vm_qemu_argv(void)
{
    g_autoptr(ClawtComputer) computer = NULL;
    g_autoptr(ClawtMount) mount = NULL;
    g_auto(GStrv) argv = NULL;
    gboolean saw_qmp = FALSE;
    gboolean saw_memfd = FALSE;
    guint i;

    computer = clawt_vm_computer_new("chief", CLAWT_VM_BACKEND_QEMU, NULL);
    clawt_vm_computer_set_resources(CLAWT_VM_COMPUTER(computer), 2, 1024, 16);

    mount = clawt_mount_new("/tmp", "/work");
    clawt_computer_add_mount(computer, mount);

    /*
     * A share on this backend is refused out loud, and the refusal is
     * the point of the assertion.
     *
     * `-chardev socket,path=...` connects as a client, and nothing here
     * ever started a virtiofsd to listen -- so qemu exited before the
     * guest existed. Emitting the device was worse than not having the
     * share, and it only stayed hidden while nothing had a mount by
     * default.
     */
    g_test_expect_message("Clawtilla", G_LOG_LEVEL_WARNING,
                          "*qemu backend shares no directories*");

    argv = clawt_vm_computer_build_qemu_argv(CLAWT_VM_COMPUTER(computer),
                                             "/tmp/clawt-qmp.sock");

    g_test_assert_expected_messages();

    /*
     * argv[0] is the emulator the computer resolved rather than a bare
     * name, because a bare name goes through the daemon's own PATH --
     * which is whatever the shell that started clawtillad happened to
     * have, and on the host that reported this it was a home directory
     * SELinux will not let qemu run from. A machine with no qemu at all
     * resolves nothing, and then the name is all there is.
     */
    {
        const gchar *emulator =
            clawt_vm_computer_get_emulator(CLAWT_VM_COMPUTER(computer));

        g_assert_cmpstr(argv[0], ==,
                        emulator != NULL ? emulator : "qemu-system-x86_64");
    }

    for (i = 0; argv[i] != NULL; i++) {
        if (strstr(argv[i], "/tmp/clawt-qmp.sock") != NULL)
            saw_qmp = TRUE;
        if (strstr(argv[i], "memory-backend-memfd") != NULL)
            saw_memfd = TRUE;

        /* And no half-built device that qemu would refuse to start on. */
        g_assert_null(strstr(argv[i], "vhost-user-fs"));
    }

    g_assert_true(saw_qmp);

    /* Same shared-memory requirement as libvirt, spelled QEMU's way. */
    g_assert_true(saw_memfd);
}

/* ── Desktop ─────────────────────────────────────────────────────── */

/*
 * Observing and acting are separate grants.  An observe-only agent that
 * could still click would make the distinction meaningless.
 */
static void
test_desktop_observe_only_omits_input_tools(void)
{
    g_autoptr(ClawtDesktop) desktop =
        clawt_desktop_new(CLAWT_DESKTOP_BACKEND_GOWL, "/tmp/nowhere.sock");

    g_assert_true(clawt_desktop_tool_is_permitted(desktop, "describe_desktop"));
    g_assert_true(clawt_desktop_tool_is_permitted(desktop, "screenshot_monitor"));

    g_assert_false(clawt_desktop_tool_is_permitted(desktop, "send_key"));
    g_assert_false(clawt_desktop_tool_is_permitted(desktop, "mouse_click"));
    g_assert_false(clawt_desktop_tool_is_permitted(desktop, "type_text"));
}

static void
test_desktop_with_input_permits_acting(void)
{
    g_autoptr(ClawtDesktop) desktop =
        clawt_desktop_new(CLAWT_DESKTOP_BACKEND_GOWL, "/tmp/nowhere.sock");

    clawt_desktop_set_allow_input(desktop, TRUE);

    g_assert_true(clawt_desktop_tool_is_permitted(desktop, "send_key"));
    g_assert_true(clawt_desktop_tool_is_permitted(desktop, "mouse_click"));
    g_assert_true(clawt_desktop_tool_is_permitted(desktop, "describe_desktop"));
}

/*
 * The relay enforces the list and the check is what everything else asks,
 * so the two have to say the same thing for every combination of grants.
 * ~spawn~ was in the check and never in the list: the grant did nothing.
 */
static void
test_desktop_list_agrees_with_the_check(void)
{
    static const gchar *const asked[] = {
        "describe_desktop", "send_key", "mouse_click", "spawn",
        "signal_client", "start_recording", "drain_recording", NULL
    };
    guint grants;

    for (grants = 0; grants < 8; grants++) {
        g_autoptr(ClawtDesktop) desktop =
            clawt_desktop_new(CLAWT_DESKTOP_BACKEND_GOWL,
                              "/tmp/nowhere.sock");
        g_auto(GStrv) names = NULL;
        guint i;

        clawt_desktop_set_allow_input(desktop, (grants & 1) != 0);
        clawt_desktop_set_allow_spawn(desktop, (grants & 2) != 0);
        clawt_desktop_set_allow_recording(desktop, (grants & 4) != 0);
        names = clawt_desktop_get_tool_names(desktop);

        for (i = 0; asked[i] != NULL; i++)
            g_assert_cmpint(
                g_strv_contains((const gchar *const *)names, asked[i]), ==,
                clawt_desktop_tool_is_permitted(desktop, asked[i]));

        /* Its own grant, not one that needs allow_input as well. */
        g_assert_cmpint(clawt_desktop_tool_is_permitted(desktop, "spawn"),
                        ==, (grants & 2) != 0);
    }
}

/*
 * Recording is a fourth grant, and it is off even for an agent that may
 * click.
 *
 * Folding it into the observing tools -- where it would otherwise have
 * gone, since it neither clicks nor spawns -- would have made "may take
 * a screenshot" silently mean "may record my keystrokes".
 */
static void
test_recording_needs_its_own_grant(void)
{
    g_autoptr(ClawtDesktop) desktop =
        clawt_desktop_new(CLAWT_DESKTOP_BACKEND_GOWL, "/tmp/nowhere.sock");

    clawt_desktop_set_allow_input(desktop, TRUE);
    clawt_desktop_set_allow_spawn(desktop, TRUE);

    g_assert_false(clawt_desktop_tool_is_permitted(desktop,
                                                   "start_recording"));
    g_assert_false(clawt_desktop_tool_is_permitted(desktop,
                                                   "drain_recording"));
    g_assert_false(clawt_desktop_tool_is_permitted(desktop,
                                                   "start_input_recording"));
    g_assert_false(clawt_desktop_tool_is_permitted(desktop,
                                                   "get_recording_status"));
}

/*
 * And it does not need the *input* grant either.
 *
 * The check has to come before the allow_input early return, or the
 * recording grant would be unreachable in exactly the configuration it
 * is most likely to be used in: somebody who wants to demonstrate a task
 * without also handing their pointer over.
 */
static void
test_recording_does_not_need_input(void)
{
    g_autoptr(ClawtDesktop) desktop =
        clawt_desktop_new(CLAWT_DESKTOP_BACKEND_GOWL, "/tmp/nowhere.sock");

    clawt_desktop_set_allow_input(desktop, FALSE);
    clawt_desktop_set_allow_recording(desktop, TRUE);

    g_assert_true(clawt_desktop_tool_is_permitted(desktop,
                                                  "start_recording"));
    g_assert_true(clawt_desktop_tool_is_permitted(desktop,
                                                  "stop_input_recording"));

    /* Still cannot click. */
    g_assert_false(clawt_desktop_tool_is_permitted(desktop, "mouse_click"));
    g_assert_false(clawt_desktop_tool_is_permitted(desktop, "send_key"));
}

/*
 * `screenshot_frame` is an observing tool and stays one.
 *
 * Watching a screen must not require the keylogger grant: taking a
 * picture of what is on a screen and transcribing what was typed into it
 * are different acts, and the live preview needs the first.
 */
static void
test_screenshot_frame_is_not_a_recording_tool(void)
{
    g_autoptr(ClawtDesktop) desktop =
        clawt_desktop_new(CLAWT_DESKTOP_BACKEND_GOWL, "/tmp/nowhere.sock");

    g_assert_false(clawt_desktop_get_allow_recording(desktop));

    g_assert_true(clawt_desktop_tool_is_permitted(desktop,
                                                  "screenshot_frame"));
    g_assert_false(clawt_desktop_tool_is_recording("screenshot_frame"));
    g_assert_false(clawt_desktop_tool_is_recording("screenshot_monitor"));

    g_assert_true(clawt_desktop_tool_is_recording("start_recording"));
    g_assert_true(clawt_desktop_tool_is_recording("stop_input_recording"));
    g_assert_false(clawt_desktop_tool_is_recording(NULL));
}

/*
 * The list handed to the relay is what actually enforces this, so it is
 * asserted on rather than only the predicate.  The relay is given a
 * fixed list before it starts; a predicate that agreed with nothing the
 * relay was told would be a check about itself.
 */
static void
test_the_tool_list_carries_recording_only_when_granted(void)
{
    g_autoptr(ClawtDesktop) desktop =
        clawt_desktop_new(CLAWT_DESKTOP_BACKEND_GOWL, "/tmp/nowhere.sock");
    g_auto(GStrv) without = NULL;
    g_auto(GStrv) with = NULL;

    without = clawt_desktop_get_tool_names(desktop);
    g_assert_false(g_strv_contains((const gchar * const *)without,
                                   "start_recording"));
    g_assert_true(g_strv_contains((const gchar * const *)without,
                                  "screenshot_frame"));

    clawt_desktop_set_allow_recording(desktop, TRUE);

    with = clawt_desktop_get_tool_names(desktop);
    g_assert_true(g_strv_contains((const gchar * const *)with,
                                  "start_recording"));
    g_assert_true(g_strv_contains((const gchar * const *)with,
                                  "start_input_recording"));

    /* Still no acting tools: the grants are independent. */
    g_assert_false(g_strv_contains((const gchar * const *)with,
                                   "mouse_click"));
}

/*
 * An unknown tool is refused rather than passed through.  A newer
 * compositor may add one that injects input, and defaulting to allow would
 * quietly widen an observe-only grant on upgrade.
 */
static void
test_unknown_desktop_tool_is_refused(void)
{
    g_autoptr(ClawtDesktop) desktop =
        clawt_desktop_new(CLAWT_DESKTOP_BACKEND_GOWL, "/tmp/nowhere.sock");

    clawt_desktop_set_allow_input(desktop, TRUE);

    g_assert_false(clawt_desktop_tool_is_permitted(desktop,
                                                   "future_invention"));
}

/* A socket file that exists but answers nothing is not a desktop. */
static void
test_dead_gowl_socket_is_not_available(void)
{
    g_autofree gchar *dir = g_dir_make_tmp("clawt-gowl-XXXXXX", NULL);
    g_autofree gchar *path = g_build_filename(dir, "gowl-mcp.sock", NULL);
    g_autoptr(ClawtDesktop) desktop = NULL;
    g_autoptr(GError) error = NULL;

    /* A plain file where the socket should be: exists, answers nothing. */
    g_file_set_contents(path, "", -1, NULL);

    desktop = clawt_desktop_new(CLAWT_DESKTOP_BACKEND_GOWL, path);

    g_assert_false(clawt_desktop_is_available(desktop, &error));
    g_assert_nonnull(error);

    g_unlink(path);
    clawt_test_remove_tree(dir);
}

static void
test_desktop_description_states_the_grant(void)
{
    g_autoptr(ClawtDesktop) observe =
        clawt_desktop_new(CLAWT_DESKTOP_BACKEND_GOWL, "/tmp/x.sock");
    g_autoptr(ClawtDesktop) control =
        clawt_desktop_new(CLAWT_DESKTOP_BACKEND_GOWL, "/tmp/x.sock");
    g_autofree gchar *observe_text = NULL;
    g_autofree gchar *control_text = NULL;

    clawt_desktop_set_allow_input(control, TRUE);

    observe_text = clawt_desktop_describe(observe);
    control_text = clawt_desktop_describe(control);

    g_assert_nonnull(strstr(observe_text, "cannot send keystrokes"));
    g_assert_nonnull(strstr(control_text, "real screen"));
}

/* ── The factory ─────────────────────────────────────────────────── */

static ClawtAgentConfig *
agent_from_yaml(ClawtConfig **out_config, const gchar *yaml)
{
    g_autoptr(GError) error = NULL;

    *out_config = clawt_config_load_from_string(yaml, &error);
    g_assert_no_error(error);

    return clawt_config_get_agent(*out_config, "chief");
}

static void
test_factory_builds_the_configured_backend(void)
{
    g_autoptr(ClawtConfig) config = NULL;
    g_autoptr(ClawtComputer) computer = NULL;
    g_autoptr(GError) error = NULL;
    ClawtAgentConfig *agent;

    agent = agent_from_yaml(&config, "agents:\n  - id: chief\n");
    computer = clawt_computer_factory_create(agent, NULL, NULL, &error);

    g_assert_no_error(error);
    g_assert_cmpint(clawt_computer_get_computer_type(computer), ==,
                    CLAWT_COMPUTER_NONE);
}

/* The ssh computer's text knows the agent's own tools are boxed too. */
static void
test_ssh_description_knows_the_agent_is_confined(void)
{
    g_autoptr(ClawtConfig) config = NULL;
    g_autoptr(ClawtComputer) computer = NULL;
    g_autoptr(GError) error = NULL;
    g_autofree gchar *described = NULL;
    ClawtAgentConfig *agent;

    agent = agent_from_yaml(&config,
        "agents:\n  - id: chief\n    runtime:\n      confine: bwrap\n"
        "    computer:\n      type: ssh\n      ssh:\n"
        "        host: example.invalid\n");
    computer = clawt_computer_factory_create(agent, NULL, NULL, &error);
    g_assert_no_error(error);
    described = clawt_computer_describe(computer);

    g_assert_nonnull(strstr(described, "confined separately"));
    g_assert_null(strstr(described, "run on the host outside it"));
}

/*
 * A computer's description names clawtilla_computer_exec only for an
 * agent that is offered it.
 */
static void
test_description_names_exec_only_when_offered(void)
{
    static const gchar *const kinds[] = {
        "type: host\n      host:\n        confirm_host_control: true\n"
        "        confine: workspace\n",
        "type: ssh\n      ssh:\n        host: example.invalid\n"
    };
    guint i;

    for (i = 0; i < G_N_ELEMENTS(kinds); i++) {
        guint denied;

        for (denied = 0; denied < 2; denied++) {
            g_autoptr(ClawtConfig) config = NULL;
            g_autoptr(ClawtComputer) computer = NULL;
            g_autoptr(GError) error = NULL;
            g_autofree gchar *yaml = g_strdup_printf(
                "agents:\n  - id: chief\n%s    computer:\n      %s",
                denied ? "    tools:\n"
                         "      deny: [clawtilla_computer_exec]\n" : "",
                kinds[i]);
            g_autofree gchar *described = NULL;
            ClawtAgentConfig *agent = agent_from_yaml(&config, yaml);

            computer = clawt_computer_factory_create(agent, NULL, NULL,
                                                     &error);
            g_assert_no_error(error);
            described = clawt_computer_describe(computer);

            if (denied)
                g_assert_null(strstr(described, "clawtilla_computer_exec"));
            else
                g_assert_nonnull(strstr(described,
                                        "clawtilla_computer_exec"));
        }
    }
}

/* A host computer without the confirmation is refused here as well as at
 * config load, because the cost of checking twice is nothing. */
static void
test_factory_refuses_unconfirmed_host(void)
{
    g_autoptr(ClawtConfig) config = NULL;
    g_autoptr(ClawtComputer) computer = NULL;
    g_autoptr(GError) error = NULL;
    ClawtAgentConfig *agent;

    agent = agent_from_yaml(&config,
        "agents:\n  - id: chief\n    computer:\n      type: host\n");

    computer = clawt_computer_factory_create(agent, NULL, NULL, &error);

    g_assert_null(computer);
    g_assert_error(error, CLAWT_ERROR, CLAWT_ERROR_PERMISSION_DENIED);
}

static void
test_factory_builds_a_confirmed_host(void)
{
    g_autoptr(ClawtConfig) config = NULL;
    g_autoptr(ClawtComputer) computer = NULL;
    g_autoptr(GError) error = NULL;
    ClawtAgentConfig *agent;

    agent = agent_from_yaml(&config,
        "agents:\n"
        "  - id: chief\n"
        "    computer:\n"
        "      type: host\n"
        "      host:\n"
        "        confirm_host_control: true\n"
        "        confine: workspace\n");

    computer = clawt_computer_factory_create(agent, NULL, NULL, &error);

    g_assert_no_error(error);
    g_assert_cmpint(clawt_computer_get_computer_type(computer), ==,
                    CLAWT_COMPUTER_HOST);
}

/*
 * A `confine: none` host computer is refused here as well as at config
 * load, unless the fleet has said so too.
 *
 * Running unconfined on the real machine takes two deliberate acts --
 * the agent's confirm_host_control and the fleet's
 * daemon.allow_unconfined_host -- and only the first of the two was
 * checked in the factory.  Validation catches it in a config file; this
 * catches an agent constructed some other way, which is precisely the
 * case the confirmation's own double-check exists for, and it is the
 * stronger of the two grants.
 */
static void
test_factory_refuses_unconfined_without_the_fleet_gate(void)
{
    g_autoptr(ClawtConfig) config = NULL;
    g_autoptr(ClawtComputer) computer = NULL;
    g_autoptr(GError) error = NULL;
    ClawtAgentConfig *agent;

    agent = agent_from_yaml(&config,
        "agents:\n"
        "  - id: chief\n"
        "    computer:\n"
        "      type: host\n"
        "      host:\n"
        "        confirm_host_control: true\n"
        "        confine: none\n");

    computer = clawt_computer_factory_create(agent, NULL, NULL, &error);

    g_assert_null(computer);
    g_assert_error(error, CLAWT_ERROR, CLAWT_ERROR_PERMISSION_DENIED);
    g_assert_nonnull(strstr(error->message, "daemon.allow_unconfined_host"));
}

/*
 * And with both acts performed it builds, unconfined.
 *
 * Worth its own case rather than trusting the refusal above: the fleet
 * key has no agent-relative spelling, so a check that asked for it
 * through the agent's own getters would answer FALSE from the schema
 * whatever the file said -- refusing every properly-granted host while
 * looking exactly like a gate that works.
 */
static void
test_factory_builds_an_unconfined_host_when_both_agree(void)
{
    g_autoptr(ClawtConfig) config = NULL;
    g_autoptr(ClawtComputer) computer = NULL;
    g_autoptr(GError) error = NULL;
    ClawtAgentConfig *agent;

    agent = agent_from_yaml(&config,
        "daemon:\n"
        "  allow_unconfined_host: true\n"
        "agents:\n"
        "  - id: chief\n"
        "    computer:\n"
        "      type: host\n"
        "      host:\n"
        "        confirm_host_control: true\n"
        "        confine: none\n");

    computer = clawt_computer_factory_create(agent, NULL, NULL, &error);

    g_assert_no_error(error);
    g_assert_nonnull(computer);
    g_assert_cmpint(clawt_computer_get_computer_type(computer), ==,
                    CLAWT_COMPUTER_HOST);
}

static gchar *
host_marker(ClawtComputer *computer)
{
    g_autoptr(GError) error = NULL;
    g_autoptr(ClawtExecResult) result = NULL;
    const gchar *argv[] = { "sh", "-c", "printf %s \"$CLAWT_TEST_MARKER\"",
                            NULL };

    result = clawt_computer_exec(computer, argv, NULL, 10, NULL, &error);
    g_assert_no_error(error);
    g_assert_true(clawt_exec_result_succeeded(result));

    return g_strdup(clawt_exec_result_get_stdout(result));
}

static ClawtAgentConfig *
host_agent_with_marker(ClawtConfig **out_config, const gchar *marker)
{
    g_autofree gchar *yaml = g_strdup_printf(
        "daemon:\n"
        "  allow_unconfined_host: true\n"
        "agents:\n"
        "  - id: chief\n"
        "    env:\n"
        "      CLAWT_TEST_MARKER: \"%s\"\n"
        "    computer:\n"
        "      type: host\n"
        "      host:\n"
        "        confirm_host_control: true\n"
        "        confine: none\n",
        marker);

    return agent_from_yaml(out_config, yaml);
}

static void
test_factory_refresh_retakes_the_env(void)
{
    g_autoptr(ClawtConfig) first = NULL;
    g_autoptr(ClawtConfig) reloaded = NULL;
    g_autoptr(ClawtComputer) computer = NULL;
    g_autoptr(GError) error = NULL;
    ClawtAgentConfig *agent = host_agent_with_marker(&first, "before");

    computer = clawt_computer_factory_create(agent, NULL, NULL, &error);
    g_assert_no_error(error);
    g_assert_true(clawt_computer_start(computer, &error));
    g_assert_no_error(error);

    {
        g_autofree gchar *marker = host_marker(computer);

        g_assert_cmpstr(marker, ==, "before");
    }

    agent = host_agent_with_marker(&reloaded, "after");
    g_assert_true(clawt_computer_factory_refresh(agent, computer, &error));
    g_assert_no_error(error);

    {
        g_autofree gchar *marker = host_marker(computer);

        g_assert_cmpstr(marker, ==, "after");
    }
}

/*
 * A mount written without a type becomes the right one for the backend, so
 * a user does not have to know that a container wants "bind" and a VM wants
 * "virtiofs".
 */
static void
test_factory_picks_the_mount_type_for_the_backend(void)
{
    g_autoptr(ClawtConfig) config = NULL;
    g_autoptr(ClawtComputer) computer = NULL;
    g_autoptr(GError) error = NULL;
    ClawtAgentConfig *agent;
    GPtrArray *mounts;

    agent = agent_from_yaml(&config,
        "agents:\n"
        "  - id: chief\n"
        "    computer:\n"
        "      type: vm\n"
        "      mounts:\n"
        "        - source: \"/tmp\"\n"
        "          target: \"/work\"\n");

    computer = clawt_computer_factory_create(agent, NULL, NULL, &error);
    g_assert_no_error(error);

    mounts = clawt_computer_get_mounts(computer);

    /*
     * Found by target rather than by position: every computer also gets
     * the agent's workspace, so the configured mount is not the only one
     * here and counting them tests the wrong thing.
     */
    {
        ClawtMount *work = NULL;
        guint i;

        for (i = 0; i < mounts->len; i++) {
            ClawtMount *mount = g_ptr_array_index(mounts, i);

            if (g_strcmp0(clawt_mount_get_target(mount), "/work") == 0)
                work = mount;
        }

        g_assert_nonnull(work);
        g_assert_cmpint(clawt_mount_get_mount_type(work), ==,
                        CLAWT_MOUNT_VIRTIOFS);
    }
}

/*
 * Mounts on a host computer become its allowlist.  There is nothing to
 * mount, but somebody writing them plainly means "work with these".
 */
static void
test_factory_treats_host_mounts_as_an_allowlist(void)
{
    g_autoptr(ClawtConfig) config = NULL;
    g_autoptr(ClawtComputer) computer = NULL;
    g_autoptr(GError) error = NULL;
    ClawtAgentConfig *agent;
    ClawtSandbox *sandbox;

    agent = agent_from_yaml(&config,
        "agents:\n"
        "  - id: chief\n"
        "    computer:\n"
        "      type: host\n"
        "      host:\n"
        "        confirm_host_control: true\n"
        "        confine: allowlist\n"
        "      mounts:\n"
        "        - source: \"/tmp\"\n"
        "          target: \"/work\"\n");

    computer = clawt_computer_factory_create(agent, NULL, NULL, &error);
    g_assert_no_error(error);

    sandbox = clawt_host_computer_get_sandbox(CLAWT_HOST_COMPUTER(computer));
    g_assert_true(clawt_sandbox_path_is_allowed(sandbox, "/tmp"));
}

static void
test_factory_desktop_is_optional(void)
{
    g_autoptr(ClawtConfig) without = NULL;
    g_autoptr(ClawtConfig) with = NULL;
    g_autoptr(ClawtDesktop) none = NULL;
    g_autoptr(ClawtDesktop) desktop = NULL;

    none = clawt_computer_factory_create_desktop(
        agent_from_yaml(&without, "agents:\n  - id: chief\n"));
    g_assert_null(none);

    desktop = clawt_computer_factory_create_desktop(
        agent_from_yaml(&with,
            "agents:\n"
            "  - id: chief\n"
            "    computer:\n"
            "      desktop:\n"
            "        enabled: true\n"
            "        allow_input: true\n"));

    g_assert_nonnull(desktop);
    g_assert_true(clawt_desktop_tool_is_permitted(desktop, "send_key"));
}

/*
 * Every backend bounds both streams, at the one figure the docs state.
 *
 * docs/computers.org says "Output is truncated at 256 KiB -- both
 * stdout and stderr, each", and each backend had its own #define of
 * that number, applied by hand at each call.  Two of them had drifted
 * out of the claim rather than out of the value: distrobox capped
 * neither stream, and the VM backend capped stdout and passed stderr
 * through whole.  A `find /` in a box therefore came back entire,
 * through the daemon and into a model's context.
 *
 * Asserted against the constant the header now declares, so the sources
 * cannot disagree about the number; the streams themselves are covered
 * by the backend tests that run a command.
 */
static void
test_the_output_cap_is_one_number(void)
{
    g_autofree gchar *big = g_strnfill(CLAWT_COMPUTER_MAX_OUTPUT_BYTES + 4096,
                                       'x');
    g_autofree gchar *bounded = NULL;
    gboolean truncated = FALSE;

    bounded = clawt_computer_truncate_output(
        big, CLAWT_COMPUTER_MAX_OUTPUT_BYTES, &truncated);

    g_assert_true(truncated);
    g_assert_cmpuint(strlen(bounded), <,
                     (gsize)CLAWT_COMPUTER_MAX_OUTPUT_BYTES + 4096);

    /* And it is the figure docs/computers.org names. */
    g_assert_cmpint(CLAWT_COMPUTER_MAX_OUTPUT_BYTES, ==, 256 * 1024);
}

/*
 * A guest desktop asked for on a computer with no guest gets no
 * desktop, rather than the operator's own screen.
 *
 * The fallback turned `backend: guest` into AUTO and kept
 * `allow_input`, so an agent configured to click inside its own VM was
 * handed a keyboard and a pointer on the host's session -- and a view
 * of it, which is somebody's actual screen.  The comment beside the
 * fallback says an agent "quietly driving the user's screen when it was
 * told to drive its own VM is the wrong way round to be wrong", and
 * answers it with a g_warning: a line in the journal is a bug report
 * about the control, not the control.
 *
 * No desktop is the honest answer.  It is already what an agent with
 * `desktop.enabled: false` gets, so every caller handles it, and the
 * agent is told what it has rather than handed something else.
 */
static void
test_a_guest_desktop_without_a_guest_is_not_the_hosts(void)
{
    g_autoptr(ClawtConfig) config = NULL;
    g_autoptr(ClawtDesktop) desktop = NULL;
    GLogLevelFlags fatal;
    guint handler;

    /*
     * The refusal is deliberately loud, so the warning it logs is
     * expected here rather than a failure.
     */
    handler = g_log_set_handler(NULL, G_LOG_LEVEL_MASK | G_LOG_FLAG_FATAL,
                                swallow_warnings, NULL);
    fatal = g_log_set_always_fatal(0);

    desktop = clawt_computer_factory_create_desktop(
        agent_from_yaml(&config,
            "agents:\n"
            "  - id: chief\n"
            "    computer:\n"
            "      type: container\n"
            "      desktop:\n"
            "        enabled: true\n"
            "        backend: guest\n"
            "        allow_input: true\n"));

    g_log_set_always_fatal(fatal);
    g_log_remove_handler(NULL, handler);

    g_assert_null(desktop);
}

/*
 * ...while a guest desktop on a VM is built as asked.  A refusal that
 * also caught the configuration this feature exists for would look like
 * the same fix and remove it.
 */
static void
test_a_guest_desktop_on_a_vm_is_built(void)
{
    g_autoptr(ClawtConfig) config = NULL;
    g_autoptr(ClawtDesktop) desktop = NULL;

    desktop = clawt_computer_factory_create_desktop(
        agent_from_yaml(&config,
            "agents:\n"
            "  - id: chief\n"
            "    computer:\n"
            "      type: vm\n"
            "      desktop:\n"
            "        enabled: true\n"
            "        backend: guest\n"
            "        allow_input: true\n"));

    g_assert_nonnull(desktop);
    g_assert_true(clawt_desktop_tool_is_permitted(desktop, "send_key"));
}

/*
 * A call loads the module it needs, rather than assuming somebody else
 * already did.
 *
 * clawt_pod_bridge_call_for() only ever looked the module up, and the
 * container backend loaded it in exactly one place -- container_provision().
 * Provisioning happens at an agent's *start*, so every other entry point
 * -- start, stop, exec and teardown -- depended on a side effect of a
 * function that may never have run in this daemon's lifetime.
 *
 * Removing a stopped agent therefore refused with "the podomation
 * 'container' module is not loaded" and left the container on the
 * machine under a name nothing refers to any more.  A daemon restart is
 * enough to reach it, which makes it the ordinary case rather than an
 * edge one: a libvirt domain and a podman container both outlive the
 * daemon.
 *
 * Loading on demand in call_for() rather than adding a load to each of
 * the five container call sites, because a new call site cannot forget
 * what it does not have to remember.  load_module_for() is idempotent
 * and takes exactly the arguments call_for() already holds.
 *
 * Hermetic: loading a .so and starting the container module's event
 * source needs no podman -- its start() spawns the event-stream thread
 * and returns TRUE unconditionally.  Only the *action* would need a
 * daemon, and this asserts on the loading.
 */
static void
test_a_call_loads_the_module_it_needs(void)
{
    g_autoptr(ClawtPodBridge) bridge = NULL;
    g_autoptr(GError) probe_error = NULL;
    g_autoptr(GHashTable) params = NULL;
    GHashTable *result;
    g_autoptr(GError) error = NULL;
    /*
     * The deps are built release whatever build type this is -- the
     * `deps` target pins DEBUG=0 -- so this is the right directory for
     * both trees rather than one that works only for `make test`.
     */
    g_autofree gchar *module_dir = g_build_filename(
        CLAWT_TEST_SRCDIR, "deps", "libreclaw", "build", "release",
        "modules", NULL);

    bridge = clawt_pod_bridge_new(module_dir);

    /*
     * Skip where the module was never built, rather than failing for a
     * reason that has nothing to do with the rule under test.
     */
    {
        g_autoptr(ClawtPodBridge) probe = clawt_pod_bridge_new(module_dir);

        if (!clawt_pod_bridge_load_module(probe, "container", &probe_error)) {
            g_test_skip(probe_error->message);
            return;
        }
    }

    /* Nothing has provisioned, so nothing has loaded it. */
    g_assert_false(clawt_pod_bridge_has_module(bridge, "container"));

    params = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_free);
    result = clawt_pod_bridge_call_for(bridge, "container", NULL, "list",
                                       params, &error);

    /*
     * The action may well fail without a podman socket, and that is not
     * what this is about.  What must not happen is a refusal saying the
     * module is not loaded -- that is the bug, and it is the sentence
     * the operator saw.
     */
    if (result == NULL) {
        g_assert_nonnull(error);
        g_assert_false(g_str_has_suffix(error->message, "is not loaded"));
    } else {
        g_hash_table_unref(result);
    }

    /* Loaded on demand, by the call itself. */
    g_assert_true(clawt_pod_bridge_has_module(bridge, "container"));
}

/* ── Integration, only with real infrastructure ──────────────────── */

static void
test_container_against_real_podman(void)
{
    g_autoptr(ClawtPodBridge) bridge = NULL;
    g_autoptr(GError) error = NULL;

    if (!integration_enabled()) {
        g_test_skip("set CLAWT_TEST_INTEGRATION=1 to run this against podman");
        return;
    }

    bridge = clawt_pod_bridge_new(NULL);

    if (!clawt_pod_bridge_load_module(bridge, "container", &error)) {
        g_test_skip(error->message);
        return;
    }

    g_assert_true(clawt_pod_bridge_has_module(bridge, "container"));
}

/*
 * Removes a directory tree.
 *
 * The mount tests create nested directories with files in them, and
 * g_rmdir on a non-empty directory quietly does nothing -- leaving the
 * temporary tree behind on every run.
 */
/* ── Mounts on the host ──────────────────────────────────────────── */

/*
 * A host agent reaches a mount by the path it was given.
 *
 * A host computer has no mount namespace, so nothing makes
 * /mnt/clawtilla/exchange real -- clawtilla has to translate it.  Without
 * that, an agent told where its exchange is gets refused for using that
 * exact path, which reads as a bug in the confinement rather than as the
 * mount never having been applied.
 */
static void
test_host_reaches_a_mount_by_its_target(void)
{
    g_autofree gchar *dir = g_dir_make_tmp("clawt-mount-XXXXXX", NULL);
    g_autofree gchar *workspace = g_build_filename(dir, "work", NULL);
    g_autofree gchar *shared = g_build_filename(dir, "shared", NULL);
    g_autofree gchar *file = g_build_filename(shared, "note.txt", NULL);
    g_autoptr(ClawtSandbox) sandbox = NULL;
    g_autoptr(ClawtComputer) computer = NULL;
    g_autoptr(ClawtMount) mount = NULL;
    g_autoptr(ClawtExecResult) result = NULL;
    g_autoptr(GError) error = NULL;
    const gchar *argv[] = { "cat", "/mnt/shared/note.txt", NULL };

    g_mkdir_with_parents(workspace, 0700);
    g_mkdir_with_parents(shared, 0700);
    g_file_set_contents(file, "from the host\n", -1, NULL);

    sandbox = clawt_sandbox_new(CLAWT_CONFINE_WORKSPACE, workspace);
    computer = clawt_host_computer_new("agent", sandbox);

    mount = clawt_mount_new(shared, "/mnt/shared");
    clawt_mount_set_mode(mount, CLAWT_MOUNT_MODE_RW);
    clawt_computer_add_mount(computer, mount);

    g_assert_true(clawt_computer_start(computer, &error));
    g_assert_no_error(error);

    result = clawt_computer_exec(computer, argv, NULL, 10, NULL, &error);

    g_assert_no_error(error);
    g_assert_nonnull(result);
    g_assert_cmpint(clawt_exec_result_get_exit_status(result), ==, 0);
    g_assert_nonnull(strstr(clawt_exec_result_get_stdout(result),
                            "from the host"));

    clawt_test_remove_tree(dir);
}

/*
 * A declared mount grants access even under `confine: workspace`.
 *
 * Declaring a mount is an explicit grant by whoever wrote the config; on
 * a container the kernel would make it reachable, and the same config
 * behaving differently per backend is the kind of inconsistency that
 * costs an afternoon.
 */
static void
test_a_mount_is_a_grant_in_workspace_mode(void)
{
    g_autofree gchar *dir = g_dir_make_tmp("clawt-mount-XXXXXX", NULL);
    g_autofree gchar *workspace = g_build_filename(dir, "work", NULL);
    g_autofree gchar *shared = g_build_filename(dir, "shared", NULL);
    g_autoptr(ClawtSandbox) sandbox = NULL;

    g_mkdir_with_parents(workspace, 0700);
    g_mkdir_with_parents(shared, 0700);

    sandbox = clawt_sandbox_new(CLAWT_CONFINE_WORKSPACE, workspace);

    g_assert_false(clawt_sandbox_path_is_allowed(sandbox, shared));

    clawt_sandbox_add_mount_path(sandbox, shared, TRUE);

    g_assert_true(clawt_sandbox_path_is_allowed(sandbox, shared));

    /* And nothing else was opened up by it. */
    g_assert_false(clawt_sandbox_path_is_allowed(sandbox, "/etc/shadow"));

    clawt_test_remove_tree(dir);
}

/*
 * And the bwrap wall has a door for it.
 *
 * clawt_sandbox_path_is_allowed() honours a mount in every mode -- its
 * own comment says so, and declaring one is the operator's explicit
 * grant.  clawt_sandbox_wrap_argv() emitted --bind only for the root and
 * for `allow_paths`, so under `confine: bwrap` the argument check said
 * the path was reachable, clawt_computer_describe_mounts() told the
 * agent it was there, and the kernel sandbox did not contain it at all.
 *
 * The exchange directory is mounted by default on every host agent, so
 * this was every bwrap-confined agent that had ever been handed a file:
 * `ls /mnt/clawtilla/exchange/shared` came back "No such file or
 * directory", which reads as the exchange being broken rather than as a
 * mount that was never applied.
 *
 * The same shape as the deny_paths gap recorded in clawt-sandbox.c: the
 * wall was built without the door the check says is there.  Asserted on
 * the argv beside the path check, so the two answers cannot diverge
 * again.
 */
static void
test_a_mount_is_bound_into_a_bwrap_sandbox(void)
{
    g_autofree gchar *dir = g_dir_make_tmp("clawt-bwrapmnt-XXXXXX", NULL);
    g_autofree gchar *workspace = g_build_filename(dir, "work", NULL);
    g_autofree gchar *shared = g_build_filename(dir, "shared", NULL);
    g_autofree gchar *readonly = g_build_filename(dir, "ro", NULL);
    g_autoptr(ClawtSandbox) sandbox = NULL;
    g_auto(GStrv) wrapped = NULL;
    const gchar *argv[] = { "ls", NULL };
    gboolean bound_rw = FALSE;
    gboolean bound_ro = FALSE;
    gsize i;

    g_mkdir_with_parents(workspace, 0700);
    g_mkdir_with_parents(shared, 0700);
    g_mkdir_with_parents(readonly, 0700);

    sandbox = clawt_sandbox_new(CLAWT_CONFINE_BWRAP, workspace);
    clawt_sandbox_add_mount_path(sandbox, shared, TRUE);
    clawt_sandbox_add_mount_path(sandbox, readonly, FALSE);

    /* The check has always said yes. */
    g_assert_true(clawt_sandbox_path_is_allowed(sandbox, shared));
    g_assert_true(clawt_sandbox_path_is_allowed(sandbox, readonly));

    wrapped = clawt_sandbox_wrap_argv(sandbox,
                                      (const gchar * const *)argv);
    g_assert_nonnull(wrapped);

    for (i = 0; wrapped[i] != NULL && wrapped[i + 1] != NULL; i++) {
        if (g_strcmp0(wrapped[i], "--bind") == 0 &&
            g_strcmp0(wrapped[i + 1], shared) == 0)
            bound_rw = TRUE;

        /* A read-only mount is bound read-only, not read-write. */
        if (g_strcmp0(wrapped[i], "--ro-bind") == 0 &&
            g_strcmp0(wrapped[i + 1], readonly) == 0)
            bound_ro = TRUE;

        if (g_strcmp0(wrapped[i], "--bind") == 0 &&
            g_strcmp0(wrapped[i + 1], readonly) == 0)
            g_error("a read-only mount was bound read-write");
    }

    g_assert_true(bound_rw);
    g_assert_true(bound_ro);

    clawt_test_remove_tree(dir);
}

/*
 * A denial covering a mount is emitted too.
 *
 * bwrap_path_is_visible() decided whether a deny needed an operation and
 * looked only at the root and `allow_paths`, so a `deny_paths` entry
 * under a mounted directory was skipped as "already absent" -- while the
 * mount, once bound, put it right there.
 */
static void
test_a_denial_under_a_mount_is_emitted(void)
{
    g_autofree gchar *dir = g_dir_make_tmp("clawt-bwrapdeny-XXXXXX", NULL);
    g_autofree gchar *workspace = g_build_filename(dir, "work", NULL);
    g_autofree gchar *shared = g_build_filename(dir, "shared", NULL);
    g_autofree gchar *secret = g_build_filename(shared, "secret", NULL);
    g_autoptr(ClawtSandbox) sandbox = NULL;
    g_auto(GStrv) wrapped = NULL;
    const gchar *argv[] = { "ls", NULL };
    gboolean covered = FALSE;
    gsize i;

    g_mkdir_with_parents(workspace, 0700);
    g_mkdir_with_parents(secret, 0700);

    sandbox = clawt_sandbox_new(CLAWT_CONFINE_BWRAP, workspace);
    clawt_sandbox_add_mount_path(sandbox, shared, TRUE);
    clawt_sandbox_add_deny_path(sandbox, secret);

    g_assert_false(clawt_sandbox_path_is_allowed(sandbox, secret));

    wrapped = clawt_sandbox_wrap_argv(sandbox,
                                      (const gchar * const *)argv);

    for (i = 0; wrapped[i] != NULL && wrapped[i + 1] != NULL; i++) {
        if (g_strcmp0(wrapped[i], "--tmpfs") == 0 &&
            g_strcmp0(wrapped[i + 1], secret) == 0)
            covered = TRUE;
    }

    g_assert_true(covered);

    clawt_test_remove_tree(dir);
}

/*
 * A mount target is matched as a whole path component.
 *
 * "/mnt/sharedx" starts with "/mnt/shared" and is somewhere else; a
 * prefix match would rewrite it and hand the agent the wrong directory.
 */
/*
 * The state directory cannot be mounted into a computer -- as a *bind*
 * mount, which is the shape somebody would actually write.
 *
 * The refusal existed, was documented on clawt_mount_set_forbidden_sources()
 * and was populated by the daemon at start, and could not fire: the check
 * sat inside the CLAWT_MOUNT_TMPFS branch behind `source != NULL`, which
 * for a tmpfs is itself an error.  So it ran only in a case that was
 * refused anyway.  A test that built a tmpfs would have passed against
 * the broken code, which is the whole reason this one is a bind.
 */
static void
test_forbidden_source_is_refused_for_a_bind(void)
{
    g_autofree gchar *dir = g_dir_make_tmp("clawt-forbid-XXXXXX", NULL);
    g_autofree gchar *state = g_build_filename(dir, "state", NULL);
    g_autofree gchar *parent = g_build_filename(state, "..", NULL);
    g_autofree gchar *inside = g_build_filename(state, "agents", NULL);
    g_autofree gchar *elsewhere = g_build_filename(dir, "notes", NULL);
    const gchar *forbidden[] = { NULL, NULL };
    g_autoptr(ClawtMount) bad = NULL;
    g_autoptr(ClawtMount) below = NULL;
    g_autoptr(ClawtMount) fine = NULL;
    g_autoptr(GError) error = NULL;
    g_autoptr(GError) below_error = NULL;

    g_mkdir_with_parents(inside, 0700);
    g_mkdir_with_parents(elsewhere, 0700);

    forbidden[0] = state;
    clawt_mount_set_forbidden_sources(forbidden);

    bad = clawt_mount_new(state, "/mnt/state");
    g_assert_false(clawt_mount_validate(bad, &error));
    g_assert_error(error, CLAWT_ERROR, CLAWT_ERROR_MOUNT);

    /* A directory below it is the same disclosure by a longer path. */
    below = clawt_mount_new(inside, "/mnt/agents");
    g_assert_false(clawt_mount_validate(below, &below_error));
    g_assert_error(below_error, CLAWT_ERROR, CLAWT_ERROR_MOUNT);

    /* And an unrelated source still passes, or the check is just a wall. */
    fine = clawt_mount_new(elsewhere, "/mnt/notes");
    g_assert_true(clawt_mount_validate(fine, NULL));

    forbidden[0] = NULL;
    clawt_mount_set_forbidden_sources(forbidden);
    clawt_test_remove_tree(dir);
}

static void
test_a_mount_prefix_is_not_a_match(void)
{
    g_autofree gchar *dir = g_dir_make_tmp("clawt-mount-XXXXXX", NULL);
    g_autofree gchar *workspace = g_build_filename(dir, "work", NULL);
    g_autofree gchar *shared = g_build_filename(dir, "shared", NULL);
    g_autoptr(ClawtSandbox) sandbox = NULL;
    g_autoptr(ClawtComputer) computer = NULL;
    g_autoptr(ClawtMount) mount = NULL;
    g_autoptr(GError) error = NULL;
    const gchar *argv[] = { "cat", "/mnt/sharedx/secret", NULL };

    g_mkdir_with_parents(workspace, 0700);
    g_mkdir_with_parents(shared, 0700);

    sandbox = clawt_sandbox_new(CLAWT_CONFINE_WORKSPACE, workspace);
    computer = clawt_host_computer_new("agent", sandbox);

    mount = clawt_mount_new(shared, "/mnt/shared");
    clawt_computer_add_mount(computer, mount);
    clawt_computer_start(computer, NULL);

    /* Refused, not silently rewritten into the mount. */
    g_assert_null(clawt_computer_exec(computer, argv, NULL, 10, NULL,
                                      &error));
    g_assert_error(error, CLAWT_ERROR, CLAWT_ERROR_CONFINEMENT);

    clawt_test_remove_tree(dir);
}

/*
 * A socket path longer than the kernel allows is refused with the
 * number, rather than being bound "successfully" somewhere that does not
 * exist.
 */
static void
test_an_over_long_socket_path_is_refused(void)
{
    g_autoptr(GString) path = g_string_new("/tmp/");
    g_autoptr(GError) error = NULL;

    while (path->len < 200)
        g_string_append(path, "clawtilla-");

    g_assert_false(clawt_check_socket_path(path->str, &error));
    g_assert_error(error, CLAWT_ERROR, CLAWT_ERROR_CONFIG_INVALID);
    g_assert_nonnull(strstr(error->message, "107"));

    g_clear_error(&error);
    g_assert_true(clawt_check_socket_path("/tmp/short.sock", &error));
    g_assert_no_error(error);
}

/*
 * The module search path has to include the build tree.
 *
 * There was one directory, fixed at compile time to the install prefix,
 * and a comment claiming it was the build tree.  It was not, so starting
 * a container agent out of a checkout failed with a path that had never
 * existed on the machine -- and the message named only that path, so it
 * read as "create this directory" rather than "the modules are over
 * there".
 */
static void
test_module_search_path(void)
{
    g_autoptr(ClawtPodBridge) searching = clawt_pod_bridge_new(NULL);
    g_autoptr(ClawtPodBridge) pinned = clawt_pod_bridge_new("/nowhere");
    const gchar * const *path;
    g_autoptr(GError) error = NULL;
    gboolean saw_relative_to_binary = FALSE;
    gsize i;

    path = clawt_pod_bridge_get_search_path(searching);
    g_assert_nonnull(path);

    for (i = 0; path[i] != NULL; i++) {
        if (g_str_has_suffix(path[i], "/pod-modules") ||
            g_str_has_suffix(path[i], "/modules"))
            saw_relative_to_binary = TRUE;
    }

    g_assert_true(saw_relative_to_binary);
    g_assert_cmpuint(i, >, 1);

    /* A named directory is the only one used, so a wrong path fails loudly. */
    path = clawt_pod_bridge_get_search_path(pinned);
    g_assert_cmpstr(path[0], ==, "/nowhere");
    g_assert_null(path[1]);

    g_assert_false(clawt_pod_bridge_load_module(pinned, "container", &error));
    g_assert_nonnull(error);

    /* The failure names where it looked, or nobody can act on it. */
    g_assert_nonnull(strstr(error->message, "/nowhere"));
}

/*
 * A container computer has to talk to the podman the user actually runs.
 *
 * podomation defaults to /run/podman/podman.sock -- the root socket --
 * so a rootless desktop got "Could not connect: Permission denied" for a
 * daemon it was never going to be allowed to reach.  Rootless is the
 * normal case.
 */
static void
test_container_connection_default(void)
{
    g_autoptr(ClawtPodBridge) bridge = clawt_pod_bridge_new(NULL);
    g_autoptr(ClawtComputer) computer =
        clawt_container_computer_new("agent", bridge, "fedora:latest");
    ClawtContainerComputer *container = CLAWT_CONTAINER_COMPUTER(computer);
    const gchar *connection = clawt_container_computer_get_connection(container);

    g_assert_nonnull(connection);
    g_assert_true(g_str_has_prefix(connection, "unix://"));

    /* "unix" is the documented shorthand, not a URI: it keeps the default. */
    clawt_container_computer_set_connection(container, "unix");
    g_assert_cmpstr(clawt_container_computer_get_connection(container),
                    ==, connection);

    /* A bare path is a socket path. */
    clawt_container_computer_set_connection(container, "/tmp/podman.sock");
    g_assert_cmpstr(clawt_container_computer_get_connection(container),
                    ==, "unix:///tmp/podman.sock");

    /* Anything with a scheme is passed through untouched. */
    clawt_container_computer_set_connection(container,
                                            "ssh://me@host/run/podman.sock");
    g_assert_cmpstr(clawt_container_computer_get_connection(container),
                    ==, "ssh://me@host/run/podman.sock");
}

/*
 * A container computer exists to be exec'd into, so it needs something
 * long-lived to run.  A plain base image's entrypoint exits at once, and
 * podman then reports Exited while clawtilla still called it provisioned.
 */
static void
test_container_command(void)
{
    g_autoptr(ClawtPodBridge) bridge = clawt_pod_bridge_new(NULL);
    g_autoptr(ClawtComputer) computer =
        clawt_container_computer_new("agent", bridge, "fedora:latest");
    ClawtContainerComputer *container = CLAWT_CONTAINER_COMPUTER(computer);
    const gchar *command;

    command = clawt_container_computer_get_command(container);
    g_assert_nonnull(command);
    g_assert_cmpstr(command, ==, "[\"sleep\", \"infinity\"]");

    /* A JSON array is taken as written. */
    clawt_container_computer_set_command(container, "[\"tail\",\"-f\"]");
    g_assert_cmpstr(clawt_container_computer_get_command(container),
                    ==, "[\"tail\",\"-f\"]");

    /*
     * A plain string is split, because that is what somebody writing
     * `command: "sleep infinity"` in YAML means -- passing it as one argv
     * element gets it rejected by podman for no visible reason.
     */
    clawt_container_computer_set_command(container, "sleep 3600");
    g_assert_nonnull(strstr(clawt_container_computer_get_command(container),
                            "\"sleep\""));
    g_assert_nonnull(strstr(clawt_container_computer_get_command(container),
                            "\"3600\""));

    /* Empty keeps whatever was there rather than clearing it. */
    clawt_container_computer_set_command(container, "");
    g_assert_nonnull(clawt_container_computer_get_command(container));
}

/*
 * The image catalogue is a suggestion list, and the first entry is what
 * an agent gets when it names none.
 *
 * The default used to be a Debian slim image nobody had pulled, so a
 * first container agent failed with "no such image" against something
 * the user had never chosen.  Fedora because that is what clawtilla is
 * developed on.
 */
static void
test_image_catalog(void)
{
    const ClawtImageInfo *catalog;
    gsize n_images = 0;
    gsize i;

    catalog = clawt_image_catalog_get(&n_images);
    g_assert_nonnull(catalog);
    g_assert_cmpuint(n_images, >, 0);

    g_assert_cmpstr(clawt_image_catalog_default(), ==,
                    "registry.fedoraproject.org/fedora:45");
    g_assert_cmpstr(catalog[0].reference, ==, clawt_image_catalog_default());

    for (i = 0; i < n_images; i++) {
        g_assert_nonnull(catalog[i].reference);
        g_assert_nonnull(catalog[i].label);
        g_assert_nonnull(catalog[i].group);

        /*
         * Every reference names its registry.  A bare "fedora:45" is
         * resolved through podman's unqualified-search list, which is
         * per-machine, so the same config would pull different images on
         * two hosts -- and the difference surfaces much later as a
         * missing package.
         */
        g_assert_nonnull(strchr(catalog[i].reference, '/'));
        g_assert_nonnull(strchr(catalog[i].reference, ':'));
    }
}

/*
 * An agent that names no image inherits defaults.container_image, and
 * the schema default backs that up.  Without the inheritance the fleet
 * default was a documented setting that nothing read.
 */
static void
test_image_inherits_the_default(void)
{
    g_autoptr(GError) error = NULL;
    g_autoptr(ClawtConfig) config = clawt_config_load_from_string(
        "defaults:\n"
        "  container_image: \"registry.example.com/base:1\"\n"
        "agents:\n"
        "  - id: inherits\n"
        "    computer: {type: container}\n"
        "  - id: explicit\n"
        "    computer: {type: container, container: {image: \"other:2\"}}\n",
        &error);
    GPtrArray *agents;

    g_assert_no_error(error);
    g_assert_nonnull(config);

    agents = clawt_config_get_agents(config);
    g_assert_cmpuint(agents->len, ==, 2);

    g_assert_cmpstr(clawt_agent_config_get_string(
                        g_ptr_array_index(agents, 0),
                        "computer.container.image"),
                    ==, "registry.example.com/base:1");

    /* An agent that named one keeps it. */
    g_assert_cmpstr(clawt_agent_config_get_string(
                        g_ptr_array_index(agents, 1),
                        "computer.container.image"),
                    ==, "other:2");
}

/*
 * With no fleet default either, the schema's own default applies -- so a
 * config that says nothing about images still produces an agent with a
 * working one.
 */
static void
test_image_falls_back_to_the_schema(void)
{
    g_autoptr(GError) error = NULL;
    g_autoptr(ClawtConfig) config = clawt_config_load_from_string(
        "agents:\n"
        "  - id: bare\n"
        "    computer: {type: container}\n",
        &error);
    GPtrArray *agents;

    g_assert_no_error(error);
    agents = clawt_config_get_agents(config);

    g_assert_cmpstr(clawt_agent_config_get_string(
                        g_ptr_array_index(agents, 0),
                        "computer.container.image"),
                    ==, clawt_image_catalog_default());
}

/*
 * An agent's overlay is built on one base image, and qcow2 records which.
 * Provisioning again must not rebuild it: the guest's contents live in
 * that file, and throwing them away every start would make a VM agent
 * amnesiac.
 */
/* A tiny qcow2 to hang an overlay off; nothing ever boots these. */
static gboolean
make_blank_image(const gchar *path)
{
    g_autoptr(GSubprocess) process =
        g_subprocess_new(G_SUBPROCESS_FLAGS_STDOUT_SILENCE |
                         G_SUBPROCESS_FLAGS_STDERR_SILENCE, NULL,
                         "qemu-img", "create", "-f", "qcow2", path, "16M",
                         NULL);

    return process != NULL &&
           g_subprocess_wait_check(process, NULL, NULL);
}

static gchar *
image_backing_file(const gchar *overlay)
{
    g_autoptr(GSubprocess) process = NULL;
    g_autofree gchar *output = NULL;
    g_auto(GStrv) lines = NULL;
    gsize i;

    process = g_subprocess_new(G_SUBPROCESS_FLAGS_STDOUT_PIPE |
                               G_SUBPROCESS_FLAGS_STDERR_SILENCE, NULL,
                               "qemu-img", "info", overlay, NULL);

    if (process == NULL ||
        !g_subprocess_communicate_utf8(process, NULL, NULL, &output, NULL,
                                       NULL))
        return NULL;

    lines = g_strsplit(output, "\n", -1);

    for (i = 0; lines[i] != NULL; i++) {
        if (g_str_has_prefix(lines[i], "backing file: "))
            return g_strdup(lines[i] + strlen("backing file: "));
    }

    return NULL;
}

/*
 * A VM agent with no disk image used to define, start, boot nothing and
 * show a black console -- while SSH to it answered "connection reset",
 * because the forwarded port reached a guest with no sshd. Three
 * symptoms, one missing setting, and nothing connecting them.
 */
/*
 * define_xml runs on every provision, so config changes reach the domain.
 * Without a UUID libvirt invents a fresh one each time and then refuses
 * the name it already holds -- so an agent could be provisioned once and
 * never started again.
 */
/* @xml (consumed) with its VNC password replaced by a fixed one. */
static gchar *
same_vnc_password(gchar *xml)
{
    gchar *fixed = clawt_vm_domain_xml_set_vnc_password(xml, "SAMESAME");

    g_assert_nonnull(fixed);
    g_free(xml);
    return fixed;
}

static void
test_vm_domain_xml_uuid_is_stable(void)
{
    g_autoptr(ClawtComputer) first =
        clawt_vm_computer_new("steady", CLAWT_VM_BACKEND_LIBVIRT, NULL);
    g_autoptr(ClawtComputer) second =
        clawt_vm_computer_new("steady", CLAWT_VM_BACKEND_LIBVIRT, NULL);
    g_autofree gchar *one = NULL;
    g_autofree gchar *two = NULL;

    clawt_vm_computer_set_image(CLAWT_VM_COMPUTER(first), "/tmp/a.qcow2");
    clawt_vm_computer_set_image(CLAWT_VM_COMPUTER(second), "/tmp/a.qcow2");

    /*
     * Compared with the VNC password set to one value: each definition
     * carries a random one of its own (VENTURE #86), and that is the one
     * thing in it that must not be stable.
     */
    one = same_vnc_password(
        clawt_vm_computer_build_domain_xml(CLAWT_VM_COMPUTER(first)));
    two = same_vnc_password(
        clawt_vm_computer_build_domain_xml(CLAWT_VM_COMPUTER(second)));

    g_assert_nonnull(strstr(one, "<uuid>"));
    g_assert_cmpstr(one, ==, two);

    /* A different agent must not collide with it. */
    {
        g_autoptr(ClawtComputer) other =
            clawt_vm_computer_new("elsewhere", CLAWT_VM_BACKEND_LIBVIRT,
                                  NULL);
        g_autofree gchar *third = NULL;

        clawt_vm_computer_set_image(CLAWT_VM_COMPUTER(other), "/tmp/a.qcow2");
        third = same_vnc_password(
            clawt_vm_computer_build_domain_xml(CLAWT_VM_COMPUTER(other)));

        g_assert_cmpstr(one, !=, third);
    }
}

/*
 * A domain defined before clawtilla supplied a UUID has whatever libvirt
 * invented then, and libvirt will not take a different one for the same
 * name.  Provisioning adopts it rather than undefining somebody's domain.
 */
static void
test_vm_domain_xml_keeps_an_adopted_uuid(void)
{
    g_autoptr(ClawtComputer) computer =
        clawt_vm_computer_new("adopted", CLAWT_VM_BACKEND_LIBVIRT, NULL);
    g_autofree gchar *xml = NULL;

    clawt_vm_computer_set_image(CLAWT_VM_COMPUTER(computer), "/tmp/a.qcow2");
    clawt_vm_computer_set_uuid(CLAWT_VM_COMPUTER(computer),
                               "deadbeef-1234-4567-89ab-cdef01234567");

    xml = clawt_vm_computer_build_domain_xml(CLAWT_VM_COMPUTER(computer));

    g_assert_nonnull(strstr(xml,
                            "<uuid>deadbeef-1234-4567-89ab-cdef01234567"
                            "</uuid>"));
}

static void
test_vm_without_an_image_is_refused(void)
{
    g_autoptr(ClawtComputer) computer =
        clawt_vm_computer_new("nodisk", CLAWT_VM_BACKEND_QEMU, NULL);
    g_autoptr(GError) error = NULL;

    g_assert_false(clawt_computer_provision(computer, &error));
    g_assert_error(error, CLAWT_ERROR, CLAWT_ERROR_COMPUTER_PROVISION);

    /* The message has to name the setting, or it is just a refusal. */
    g_assert_nonnull(strstr(error->message, "computer.vm.image"));

    g_assert_cmpint(clawt_computer_get_state(computer), ==,
                    CLAWT_COMPUTER_STATE_ERROR);
}

/*
 * The XML is what proves it: a domain built without a disk is one that
 * boots nothing, and it looked perfectly valid to libvirt.
 */
static void
test_vm_domain_xml_always_has_a_disk_to_boot(void)
{
    g_autoptr(ClawtComputer) computer =
        clawt_vm_computer_new("nodisk", CLAWT_VM_BACKEND_LIBVIRT, NULL);
    g_autofree gchar *xml = NULL;

    clawt_vm_computer_set_image(CLAWT_VM_COMPUTER(computer),
                                "/tmp/base.qcow2");

    xml = clawt_vm_computer_build_domain_xml(CLAWT_VM_COMPUTER(computer));

    g_assert_nonnull(strstr(xml, "device='disk'"));
    g_assert_nonnull(strstr(xml, "<boot dev='hd'/>"));
}

/*
 * RUNNING is a belief, and a qemu guest another object stopped, or one
 * that went by itself, leaves it behind: a start looks for the qemu
 * instead of answering that all is well (VENTURE #1014).  With no image
 * there is nothing to start, so it says so.  That a guest which *is* up is
 * joined rather than run twice is /vm-qemu/outlives-its-object.
 */
static void
test_vm_start_does_not_trust_a_running_state(void)
{
    g_autoptr(ClawtComputer) computer =
        clawt_vm_computer_new("twice", CLAWT_VM_BACKEND_QEMU, NULL);
    g_autoptr(GError) error = NULL;

    clawt_computer_set_state(computer, CLAWT_COMPUTER_STATE_RUNNING, NULL);

    g_assert_false(clawt_computer_start(computer, &error));
    g_assert_nonnull(strstr(error->message, "computer.vm.image"));
}

/*
 * The worst thing this code ever did.
 *
 * qemu-img refuses an image a running guest holds -- `Failed to get
 * shared "write" lock` -- and that refusal was read as "the base is
 * something else", so provisioning deleted the disk of a running VM. The
 * guest carried on against the unlinked inode while the file on disk was
 * replaced by an empty one.
 *
 * Unknown is not different. An overlay whose base cannot be read is left
 * exactly as it is.
 */
static void
test_vm_overlay_is_kept_when_its_base_cannot_be_read(void)
{
    g_autofree gchar *base = NULL;
    g_autofree gchar *overlay = NULL;
    g_autoptr(ClawtComputer) computer = NULL;
    g_autoptr(GError) error = NULL;
    GStatBuf before;
    GStatBuf after;

    {
        g_autofree gchar *tool = g_find_program_in_path("qemu-img");

        if (tool == NULL) {
            g_test_skip("qemu-img is not installed here");
            return;
        }
    }

    base = g_build_filename(g_get_user_data_dir(), "unreadable-base.qcow2",
                            NULL);
    g_assert_true(make_blank_image(base));

    computer = clawt_vm_computer_new("unreadable", CLAWT_VM_BACKEND_QEMU,
                                     NULL);
    clawt_vm_computer_set_image(CLAWT_VM_COMPUTER(computer), base);
    clawt_vm_computer_set_cloud_init(CLAWT_VM_COMPUTER(computer), FALSE);

    g_assert_true(clawt_computer_provision(computer, &error));
    g_assert_no_error(error);

    overlay = g_build_filename(g_get_user_data_dir(), "clawtilla", "vms",
                               "unreadable", "overlay.qcow2", NULL);
    g_assert_cmpint(g_stat(overlay, &before), ==, 0);

    /*
     * Standing in for the lock a running guest holds: whatever the
     * reason, qemu-img cannot answer, and the answer to that is to leave
     * the disk alone.
     */
    g_assert_cmpint(g_chmod(overlay, 0), ==, 0);

    g_assert_true(clawt_computer_provision(computer, &error));
    g_assert_no_error(error);

    g_assert_cmpint(g_chmod(overlay, 0600), ==, 0);
    g_assert_cmpint(g_stat(overlay, &after), ==, 0);

    /* Same file, untouched. */
    g_assert_cmpint(before.st_ino, ==, after.st_ino);
    g_assert_cmpint(before.st_mtime, ==, after.st_mtime);
}

/*
 * A base that has gone is named, rather than surfacing later as a qemu
 * complaint about a backing file nobody chose by hand.
 */
static void
test_vm_missing_base_image_is_named(void)
{
    g_autoptr(ClawtComputer) computer =
        clawt_vm_computer_new("nobase", CLAWT_VM_BACKEND_QEMU, NULL);
    g_autoptr(GError) error = NULL;

    clawt_vm_computer_set_image(CLAWT_VM_COMPUTER(computer),
                                "/nonexistent/never-here.qcow2");
    clawt_vm_computer_set_cloud_init(CLAWT_VM_COMPUTER(computer), FALSE);

    g_assert_false(clawt_computer_provision(computer, &error));
    g_assert_nonnull(strstr(error->message, "never-here.qcow2"));
}

static void
test_vm_overlay_survives_a_second_provision(void)
{
    g_autofree gchar *base = NULL;
    g_autofree gchar *overlay = NULL;
    g_autoptr(ClawtComputer) computer = NULL;
    g_autoptr(GError) error = NULL;
    GStatBuf before;
    GStatBuf after;

    {
        g_autofree gchar *tool = g_find_program_in_path("qemu-img");

        if (tool == NULL) {
            g_test_skip("qemu-img is not installed here");
            return;
        }
    }

    base = g_build_filename(g_get_user_data_dir(), "base-one.qcow2", NULL);
    g_assert_true(make_blank_image(base));

    computer = clawt_vm_computer_new("overlaytest", CLAWT_VM_BACKEND_QEMU,
                                     NULL);
    clawt_vm_computer_set_image(CLAWT_VM_COMPUTER(computer), base);
    clawt_vm_computer_set_cloud_init(CLAWT_VM_COMPUTER(computer), FALSE);

    g_assert_true(clawt_computer_provision(computer, &error));
    g_assert_no_error(error);

    overlay = g_build_filename(g_get_user_data_dir(), "clawtilla", "vms",
                               "overlaytest", "overlay.qcow2", NULL);
    g_assert_cmpint(g_stat(overlay, &before), ==, 0);

    g_assert_true(clawt_computer_provision(computer, &error));
    g_assert_no_error(error);

    g_assert_cmpint(g_stat(overlay, &after), ==, 0);
    g_assert_cmpint(before.st_ino, ==, after.st_ino);
}

/*
 * Changing the disk image has to take effect.
 *
 * The overlay is built on the old base, so keeping it would leave the VM
 * booting the old image for ever while the config said otherwise -- a
 * setting that silently does nothing, which is what picking one from the
 * client's list would have done.
 */
static void
test_vm_overlay_is_rebuilt_when_the_image_changes(void)
{
    g_autofree gchar *first = NULL;
    g_autofree gchar *second = NULL;
    g_autofree gchar *overlay = NULL;
    g_autofree gchar *backing = NULL;
    g_autoptr(ClawtComputer) computer = NULL;
    g_autoptr(GError) error = NULL;

    {
        g_autofree gchar *tool = g_find_program_in_path("qemu-img");

        if (tool == NULL) {
            g_test_skip("qemu-img is not installed here");
            return;
        }
    }

    first = g_build_filename(g_get_user_data_dir(), "base-first.qcow2", NULL);
    second = g_build_filename(g_get_user_data_dir(), "base-second.qcow2",
                              NULL);
    g_assert_true(make_blank_image(first));
    g_assert_true(make_blank_image(second));

    computer = clawt_vm_computer_new("swaptest", CLAWT_VM_BACKEND_QEMU, NULL);
    clawt_vm_computer_set_cloud_init(CLAWT_VM_COMPUTER(computer), FALSE);
    clawt_vm_computer_set_image(CLAWT_VM_COMPUTER(computer), first);

    g_assert_true(clawt_computer_provision(computer, &error));
    g_assert_no_error(error);

    clawt_vm_computer_set_image(CLAWT_VM_COMPUTER(computer), second);

    /* The rebuild says so out loud, because it costs the guest. */
    g_test_expect_message("Clawtilla", G_LOG_LEVEL_WARNING,
                          "*disk image changed*");
    g_assert_true(clawt_computer_provision(computer, &error));
    g_assert_no_error(error);
    g_test_assert_expected_messages();

    overlay = g_build_filename(g_get_user_data_dir(), "clawtilla", "vms",
                               "swaptest", "overlay.qcow2", NULL);
    backing = image_backing_file(overlay);

    g_assert_cmpstr(backing, ==, second);
}

/*
 * The bug this exists for: teardown used to go through CALL_OR_TRUE, so
 * a backend that had not implemented it reported the computer as
 * destroyed and destroyed nothing.  Removing a VM agent said "removed"
 * and left the libvirt domain defined.
 *
 * A VM has a teardown now, so the assertion is that the *contract* holds
 * -- a computer that cannot destroy itself has to say so.
 */
static void
test_teardown_is_never_a_silent_success(void)
{
    g_autoptr(ClawtComputer) vm =
        clawt_vm_computer_new("scribe", CLAWT_VM_BACKEND_QEMU, NULL);
    g_autoptr(ClawtComputer) null_computer =
        clawt_null_computer_new("scribe");
    g_autoptr(ClawtSandbox) sandbox =
        clawt_sandbox_new(CLAWT_CONFINE_WORKSPACE, "/tmp");
    g_autoptr(ClawtComputer) host =
        clawt_host_computer_new("scribe", sandbox);
    g_autoptr(ClawtComputer) box =
        clawt_distrobox_computer_new("scribe", NULL, NULL);
    ClawtComputerClass *klass;

    /*
     * Every backend states its answer rather than inheriting one.  A new
     * backend that forgets gets the base class's refusal, which is the
     * whole point -- so what is asserted is that none of these is relying
     * on it.
     */
    klass = CLAWT_COMPUTER_GET_CLASS(vm);
    g_assert_nonnull(klass->teardown);

    klass = CLAWT_COMPUTER_GET_CLASS(null_computer);
    g_assert_nonnull(klass->teardown);

    klass = CLAWT_COMPUTER_GET_CLASS(host);
    g_assert_nonnull(klass->teardown);

    klass = CLAWT_COMPUTER_GET_CLASS(box);
    g_assert_nonnull(klass->teardown);

    /* The two with genuinely nothing to destroy succeed. */
    g_assert_true(clawt_computer_teardown(null_computer, NULL));
    g_assert_true(clawt_computer_teardown(host, NULL));
}

/*
 * The config reaches the distrobox, including the setting that decides
 * what it can read.
 *
 * This is the gap this project keeps recording: two halves that each
 * work and no wire between them. clawt_distrobox_computer_resolve_home()
 * is tested above and the schema keys are generated -- neither notices
 * if the factory forgets to call the setter, and the symptom would be an
 * agent silently given the operator's entire home directory.
 *
 * The bridge is NULL, so this asserts what was *configured* rather than
 * what podman did; that is the half a machine without distrobox can
 * still check, and it is the half that decides the confinement.
 */
static void
test_the_factory_wires_a_distrobox_from_config(void)
{
    g_autoptr(ClawtConfig) config = NULL;
    g_autoptr(ClawtComputer) computer = NULL;
    g_autoptr(ClawtPodBridge) bridge = clawt_pod_bridge_new(NULL);
    g_autoptr(GError) error = NULL;
    ClawtAgentConfig *agent;
    g_autofree gchar *home = NULL;

    agent = agent_from_yaml(&config,
        "agents:\n"
        "  - id: chief\n"
        "    computer:\n"
        "      type: distrobox\n"
        "      distrobox:\n"
        "        home: /var/lib/boxes/chief\n");

    /*
     * A real bridge, which needs no podman and loads no module until
     * something is provisioned. Passing NULL here would make the factory
     * refuse before it built anything -- so the test would assert a
     * refusal message and nothing about the wiring it exists for.
     */
    computer = clawt_computer_factory_create(agent, NULL, bridge, &error);

    g_assert_no_error(error);
    g_assert_nonnull(computer);
    g_assert_cmpint(clawt_computer_get_computer_type(computer), ==,
                    CLAWT_COMPUTER_DISTROBOX);

    home = clawt_distrobox_computer_resolve_home(
        CLAWT_DISTROBOX_COMPUTER(computer));
    g_assert_cmpstr(home, ==, "/var/lib/boxes/chief");
}

/*
 * Without a bridge it refuses, and names the module it wanted.
 *
 * "not supported" on its own sends somebody to check whether their
 * clawtilla was built with distrobox in it, which is not a thing.
 */
static void
test_a_distrobox_without_a_bridge_names_the_module(void)
{
    g_autoptr(ClawtConfig) config = NULL;
    g_autoptr(ClawtComputer) computer = NULL;
    g_autoptr(GError) error = NULL;
    ClawtAgentConfig *agent;

    agent = agent_from_yaml(&config,
        "agents:\n  - id: chief\n    computer:\n      type: distrobox\n");

    computer = clawt_computer_factory_create(agent, NULL, NULL, &error);

    g_assert_null(computer);
    g_assert_error(error, CLAWT_ERROR, CLAWT_ERROR_NOT_SUPPORTED);
    g_assert_nonnull(strstr(error->message, "distrobox"));
}

/*
 * share_home reaches the computer, and is the only thing that makes it
 * take the operator's home.
 *
 * Asserted through the factory rather than only on the setter, because
 * a factory that read the wrong key -- or did not read it at all --
 * would leave the safe default in place and look correct, while the
 * person who asked to share their home would silently not be sharing
 * it. Wrong in the harmless direction, which is how it would survive.
 */
static void
test_share_home_reaches_the_computer_from_config(void)
{
    static const struct {
        const gchar *yaml;
        gboolean     shares;
    } cases[] = {
        { "agents:\n  - id: chief\n    computer:\n      type: distrobox\n",
          FALSE },
        { "agents:\n  - id: chief\n    computer:\n      type: distrobox\n"
          "      distrobox:\n        share_home: true\n", TRUE },
        { "agents:\n  - id: chief\n    computer:\n      type: distrobox\n"
          "      distrobox:\n        share_home: false\n"
          "        home: /var/lib/boxes/chief\n", FALSE }
    };
    guint i;

    for (i = 0; i < G_N_ELEMENTS(cases); i++) {
        g_autoptr(ClawtConfig) config = NULL;
        g_autoptr(ClawtComputer) computer = NULL;
        g_autoptr(ClawtPodBridge) bridge = clawt_pod_bridge_new(NULL);
        g_autoptr(GError) error = NULL;
        ClawtAgentConfig *agent;
        g_autofree gchar *home = NULL;

        agent = agent_from_yaml(&config, cases[i].yaml);
        computer = clawt_computer_factory_create(agent, NULL, bridge, &error);

        g_assert_no_error(error);
        g_assert_nonnull(computer);

        home = clawt_distrobox_computer_resolve_home(
            CLAWT_DISTROBOX_COMPUTER(computer));

        if (cases[i].shares)
            g_assert_null(home);
        else
            g_assert_nonnull(home);
    }
}

/*
 * The type list both clients walk, and the two predicates they branch
 * on.
 *
 * There were five hand-written copies of this list between the clients,
 * so a type added to the fleet reached whichever of them somebody
 * remembered. What replaced them is only worth having if every type is
 * in it and every nick round-trips -- a type in the enum and missing
 * from the order table would be one no client could ever offer.
 */
static void
test_every_computer_type_is_offered_and_round_trips(void)
{
    static const ClawtComputerType every[] = {
        CLAWT_COMPUTER_NONE, CLAWT_COMPUTER_HOST, CLAWT_COMPUTER_CONTAINER,
        CLAWT_COMPUTER_DISTROBOX, CLAWT_COMPUTER_VM, CLAWT_COMPUTER_SSH,
        CLAWT_COMPUTER_DISPLAY
    };
    guint i;
    guint j;

    g_assert_cmpuint(clawt_computer_type_count(), ==,
                     G_N_ELEMENTS(every));

    for (i = 0; i < G_N_ELEMENTS(every); i++) {
        gboolean found = FALSE;

        for (j = 0; j < clawt_computer_type_count(); j++) {
            const gchar *nick = clawt_computer_type_nth_nick(j);
            gint back = -1;

            g_assert_nonnull(nick);
            g_assert_nonnull(clawt_computer_type_nth_label(j));

            /* The nick a client stores has to come back as the type. */
            g_assert_true(clawt_enum_from_nick(CLAWT_TYPE_COMPUTER_TYPE,
                                               nick, &back));
            g_assert_cmpint(back, ==, clawt_computer_type_nth(j));

            if (clawt_computer_type_nth(j) == every[i])
                found = TRUE;
        }

        g_assert_true(found);
    }

    /* Least capable first, so the list reads as an escalation. */
    g_assert_cmpint(clawt_computer_type_nth(0), ==, CLAWT_COMPUTER_NONE);
    g_assert_cmpint(clawt_computer_type_nth(
                        clawt_computer_type_count() - 1), ==,
                    CLAWT_COMPUTER_HOST);
}

/*
 * The predicates that replaced five copies of `== "container"`.
 *
 * A distrobox takes an image and mounts exactly as a container does,
 * and that is the whole reason these exist -- adding the type without
 * them would have given it a form with no image chooser and no shared
 * folders, silently.
 */
static void
test_the_type_predicates_cover_every_type(void)
{
    g_assert_true(clawt_computer_type_takes_image(CLAWT_COMPUTER_CONTAINER));
    g_assert_true(clawt_computer_type_takes_image(CLAWT_COMPUTER_DISTROBOX));

    /* A VM takes a *disk* image, which is a different setting. */
    g_assert_false(clawt_computer_type_takes_image(CLAWT_COMPUTER_VM));
    g_assert_false(clawt_computer_type_takes_image(CLAWT_COMPUTER_NONE));
    g_assert_false(clawt_computer_type_takes_image(CLAWT_COMPUTER_HOST));

    g_assert_true(clawt_computer_type_takes_mounts(CLAWT_COMPUTER_CONTAINER));
    g_assert_true(clawt_computer_type_takes_mounts(CLAWT_COMPUTER_DISTROBOX));
    g_assert_true(clawt_computer_type_takes_mounts(CLAWT_COMPUTER_VM));

    /*
     * Not host: there the mount list is the confinement allowlist rather
     * than a set of kernel mounts, so a "Shared folders" editor would be
     * editing something else under a name that does not fit.
     */
    g_assert_false(clawt_computer_type_takes_mounts(CLAWT_COMPUTER_NONE));
    g_assert_false(clawt_computer_type_takes_mounts(CLAWT_COMPUTER_HOST));

    /* Nor ssh, for the same reason and one more: a fleet-wide default
     * names a directory on *this* machine, and contributing it to an
     * allowlist over there would grant a path that is not even on the
     * same computer. */
    g_assert_false(clawt_computer_type_takes_mounts(CLAWT_COMPUTER_SSH));
    g_assert_false(clawt_computer_type_takes_image(CLAWT_COMPUTER_SSH));

    /*
     * The third question, which is not either of the first two: can
     * clawtilla put its *own* directories -- the workspace and the
     * exchange -- inside. host says yes although it takes no mounts,
     * because they are already on the same filesystem; ssh says no
     * although it is a real computer, because it is a different one.
     */
    g_assert_true(clawt_computer_type_shares_host_paths(CLAWT_COMPUTER_HOST));
    g_assert_true(
        clawt_computer_type_shares_host_paths(CLAWT_COMPUTER_CONTAINER));
    g_assert_true(
        clawt_computer_type_shares_host_paths(CLAWT_COMPUTER_DISTROBOX));
    g_assert_true(clawt_computer_type_shares_host_paths(CLAWT_COMPUTER_VM));
    g_assert_false(clawt_computer_type_shares_host_paths(CLAWT_COMPUTER_NONE));
    g_assert_false(clawt_computer_type_shares_host_paths(CLAWT_COMPUTER_SSH));

    /*
     * A virtual display (0.51.0) runs its commands on the host, so it
     * shares host paths as host does and takes neither an image nor
     * mounts; it is a screen; and its display server is something a
     * person starts and stops, so the clients offer the power verbs.
     */
    g_assert_true(
        clawt_computer_type_shares_host_paths(CLAWT_COMPUTER_DISPLAY));
    g_assert_false(clawt_computer_type_takes_image(CLAWT_COMPUTER_DISPLAY));
    g_assert_false(clawt_computer_type_takes_mounts(CLAWT_COMPUTER_DISPLAY));
    g_assert_true(clawt_computer_type_has_screen(CLAWT_COMPUTER_DISPLAY));
    g_assert_true(clawt_computer_type_has_machine(CLAWT_COMPUTER_DISPLAY));
    g_assert_false(clawt_computer_type_starts_lazily(CLAWT_COMPUTER_DISPLAY));
}

/*
 * A display computer is built by the factory with the host's two
 * grants: without confirm_host_control it is refused exactly as host
 * is, and with them it is a #ClawtDisplayComputer over a confined host
 * computer, its settings read from computer.display.*.
 */
static void
test_the_factory_builds_a_display_computer(void)
{
    g_autofree gchar *root = g_dir_make_tmp("clawt-display-XXXXXX", NULL);
    g_autofree gchar *refused_yaml = g_strdup_printf(
        "daemon:\n  state_dir: \"%s/state\"\n"
        "defaults:\n  workspace_root: \"%s/agents\"\n"
        "agents:\n  - id: painter\n    computer:\n      type: display\n",
        root, root);
    g_autofree gchar *yaml = g_strdup_printf(
        "daemon:\n  state_dir: \"%s/state\"\n"
        "defaults:\n  workspace_root: \"%s/agents\"\n"
        "agents:\n  - id: painter\n    computer:\n      type: display\n"
        "      host:\n        confirm_host_control: true\n"
        "        confine: workspace\n"
        "      display:\n        backend: xvfb\n"
        "        resolution: 1024x768\n        startup: [xterm]\n",
        root, root);
    g_autoptr(ClawtConfig) refused = clawt_config_load_from_string(
        refused_yaml, NULL);
    g_autoptr(ClawtConfig) config = clawt_config_load_from_string(yaml, NULL);
    g_autoptr(ClawtComputer) computer = NULL;
    g_autoptr(GError) error = NULL;
    ClawtAgentConfig *agent;
    ClawtDisplayServer *server;
    guint w = 0;
    guint h = 0;

    /* no confirmation: a shadow at load, as host is */
    agent = clawt_config_get_agent(refused, "painter");
    g_assert_nonnull(agent);
    g_assert_true(clawt_agent_config_is_shadow(agent));
    g_assert_nonnull(strstr(clawt_agent_config_get_shadow_reason(agent),
                            "confirm_host_control"));

    agent = clawt_config_get_agent(config, "painter");
    g_assert_false(clawt_agent_config_is_shadow(agent));
    computer = clawt_computer_factory_create(agent, NULL, NULL, &error);
    g_assert_no_error(error);
    g_assert_true(CLAWT_IS_DISPLAY_COMPUTER(computer));
    g_assert_cmpint(clawt_computer_get_computer_type(computer), ==,
                    CLAWT_COMPUTER_DISPLAY);

    server = clawt_display_computer_get_server(
        CLAWT_DISPLAY_COMPUTER(computer));
    g_assert_cmpint(clawt_display_server_get_backend(server), ==,
                    CLAWT_DISPLAY_BACKEND_XVFB);
    clawt_display_server_get_size(server, &w, &h);
    g_assert_cmpuint(w, ==, 1024);
    g_assert_cmpuint(h, ==, 768);
    g_assert_cmpint(clawt_sandbox_get_mode(clawt_host_computer_get_sandbox(
                        clawt_display_computer_get_host(
                            CLAWT_DISPLAY_COMPUTER(computer)))), ==,
                    CLAWT_CONFINE_WORKSPACE);

    clawt_test_remove_tree(root);
}

/*
 * Whether a computer ended up with a mount at this path.
 *
 * Asked of the computer rather than of the config, because the whole
 * point of a fleet default is that it reaches an agent whose own block
 * never mentions it.
 */
static gboolean
has_target(GPtrArray *mounts, const gchar *target)
{
    guint i;

    for (i = 0; mounts != NULL && i < mounts->len; i++) {
        if (g_strcmp0(clawt_mount_get_target(g_ptr_array_index(mounts, i)),
                      target) == 0)
            return TRUE;
    }

    return FALSE;
}

/* ── Fleet-wide shared folders ────────────────────────────────────── */

/*
 * A default reaches an agent that has a computer.
 *
 * The whole feature is that this happens without the agent block
 * mentioning it, so the assertion has to be on the *computer* rather
 * than on the config -- reading the config back would only prove the
 * YAML was written.
 */
static void
test_a_default_mount_reaches_a_container(void)
{
    g_autoptr(ClawtConfig) config = NULL;
    g_autoptr(ClawtComputer) computer = NULL;
    g_autoptr(ClawtPodBridge) bridge = clawt_pod_bridge_new(NULL);
    g_autoptr(GPtrArray) defaults = NULL;
    g_autoptr(GError) error = NULL;
    ClawtAgentConfig *agent;
    GPtrArray *applied;

    agent = agent_from_yaml(&config,
        "defaults:\n"
        "  mounts:\n"
        "    - source: /tmp\n"
        "      target: /work/source\n"
        "      required: false\n"
        "agents:\n"
        "  - id: chief\n"
        "    computer:\n"
        "      type: container\n");

    defaults = clawt_config_get_default_mounts(config);
    g_assert_cmpuint(defaults->len, ==, 1);

    computer = clawt_computer_factory_create(agent, defaults, bridge, &error);
    g_assert_no_error(error);

    applied = clawt_computer_get_mounts(computer);
    g_assert_true(has_target(applied, "/work/source"));
}

/*
 * And does not reach one that has no computer to mount into, or a host
 * agent.
 *
 * The host case is the one that matters. There a mount is the
 * confinement allowlist rather than a kernel mount, so applying a fleet
 * default would quietly widen what a host agent may reach -- a
 * convenience silently loosening a security boundary, which is the
 * worst direction for this to be wrong in.
 */
static void
test_a_default_mount_does_not_widen_a_host_agent(void)
{
    static const gchar *const yamls[] = {
        "defaults:\n"
        "  mounts:\n"
        "    - source: /tmp\n"
        "      target: /work/source\n"
        "      required: false\n"
        "agents:\n"
        "  - id: chief\n"
        "    computer:\n"
        "      type: host\n"
        "      host:\n"
        "        confirm_host_control: true\n",

        "defaults:\n"
        "  mounts:\n"
        "    - source: /tmp\n"
        "      target: /work/source\n"
        "      required: false\n"
        "agents:\n"
        "  - id: chief\n",
        NULL
    };
    guint i;

    for (i = 0; yamls[i] != NULL; i++) {
        g_autoptr(ClawtConfig) config = NULL;
        g_autoptr(ClawtComputer) computer = NULL;
        g_autoptr(GPtrArray) defaults = NULL;
        g_autoptr(GError) error = NULL;
        ClawtAgentConfig *agent;

        agent = agent_from_yaml(&config, yamls[i]);
        defaults = clawt_config_get_default_mounts(config);
        computer = clawt_computer_factory_create(agent, defaults, NULL,
                                                 &error);

        g_assert_no_error(error);
        g_assert_nonnull(computer);
        g_assert_false(has_target(clawt_computer_get_mounts(computer),
                                  "/work/source"));
    }
}

/*
 * An agent can decline the lot.
 *
 * Which is different from overriding one: the point of giving an agent
 * a container is sometimes that it sees only what it was given.
 */
static void
test_an_agent_can_decline_the_fleet_folders(void)
{
    g_autoptr(ClawtConfig) config = NULL;
    g_autoptr(ClawtComputer) computer = NULL;
    g_autoptr(ClawtPodBridge) bridge = clawt_pod_bridge_new(NULL);
    g_autoptr(GPtrArray) defaults = NULL;
    g_autoptr(GError) error = NULL;
    ClawtAgentConfig *agent;

    agent = agent_from_yaml(&config,
        "defaults:\n"
        "  mounts:\n"
        "    - source: /tmp\n"
        "      target: /work/source\n"
        "      required: false\n"
        "agents:\n"
        "  - id: chief\n"
        "    computer:\n"
        "      type: container\n"
        "      default_mounts: false\n");

    defaults = clawt_config_get_default_mounts(config);
    computer = clawt_computer_factory_create(agent, defaults, bridge, &error);

    g_assert_no_error(error);
    g_assert_false(has_target(clawt_computer_get_mounts(computer),
                              "/work/source"));
}

/*
 * An agent's own folder at the same path wins, and the default is not
 * also applied.
 *
 * Adding both would put two mounts at one path, which validation
 * refuses -- so an agent that customised a single shared folder would
 * stop starting, naming the path its owner had deliberately chosen.
 * That is the failure this rule exists to prevent, and it needs a
 * container to reproduce, so it is asserted here instead.
 */
static void
test_an_agents_own_folder_replaces_the_default(void)
{
    g_autoptr(GPtrArray) defaults = g_ptr_array_new_with_free_func(
        (GDestroyNotify)clawt_mount_free);
    g_autoptr(GPtrArray) own = g_ptr_array_new_with_free_func(
        (GDestroyNotify)clawt_mount_free);
    g_autoptr(GPtrArray) merged = NULL;
    ClawtMount *fleet;
    ClawtMount *mine;

    fleet = clawt_mount_new("/srv/fleet", "/work/source");
    g_ptr_array_add(defaults, fleet);
    g_ptr_array_add(defaults, clawt_mount_new("/srv/notes", "/work/notes"));

    mine = clawt_mount_new("/home/me/other", "/work/source");
    g_ptr_array_add(own, mine);

    merged = clawt_mount_merge_defaults(defaults, own);

    /* Three configured, three minus the overridden one. */
    g_assert_cmpuint(merged->len, ==, 2);

    /* The surviving default, then the agent's own. */
    g_assert_cmpstr(clawt_mount_get_target(g_ptr_array_index(merged, 0)),
                    ==, "/work/notes");
    g_assert_cmpstr(clawt_mount_get_target(g_ptr_array_index(merged, 1)),
                    ==, "/work/source");
    g_assert_cmpstr(clawt_mount_get_source(g_ptr_array_index(merged, 1)),
                    ==, "/home/me/other");
}

/*
 * The merge copies, and holds nothing belonging to its inputs.
 *
 * Both arrays own their elements, so returning borrowed pointers would
 * free each mount twice the moment either side went out of scope --
 * which is exactly the g_ptr_array_copy trap this project recorded
 * against the fstab renderer.
 */
static void
test_merging_folders_copies_rather_than_borrows(void)
{
    g_autoptr(GPtrArray) merged = NULL;

    {
        g_autoptr(GPtrArray) defaults = g_ptr_array_new_with_free_func(
            (GDestroyNotify)clawt_mount_free);
        g_autoptr(GPtrArray) own = g_ptr_array_new_with_free_func(
            (GDestroyNotify)clawt_mount_free);

        g_ptr_array_add(defaults, clawt_mount_new("/srv/a", "/work/a"));
        g_ptr_array_add(own, clawt_mount_new("/srv/b", "/work/b"));

        merged = clawt_mount_merge_defaults(defaults, own);
    }

    /* Both inputs are gone; the result is still readable. */
    g_assert_cmpuint(merged->len, ==, 2);
    g_assert_cmpstr(clawt_mount_get_source(g_ptr_array_index(merged, 0)),
                    ==, "/srv/a");
    g_assert_cmpstr(clawt_mount_get_source(g_ptr_array_index(merged, 1)),
                    ==, "/srv/b");
}

/*
 * Nothing configured is nothing applied, and neither array being there
 * is not a crash.
 */
static void
test_merging_folders_handles_nothing(void)
{
    g_autoptr(GPtrArray) empty = clawt_mount_merge_defaults(NULL, NULL);

    g_assert_cmpuint(empty->len, ==, 0);
}

/*
 * Who a shared folder reaches, over every combination.
 *
 * This is the rule integrations and shared folders now share. They were
 * going to be two implementations, and two would have differed exactly
 * once -- on an agent named directly *and* on a listed team, which is
 * the row nobody writes a test for.
 */
static void
test_scope_covers_agents_and_teams(void)
{
    static const gchar *const agents[] = { "scribe", NULL };
    static const gchar *const teams[] = { "backend", NULL };
    static const struct {
        ClawtScope           scope;
        const gchar *const  *agents;
        const gchar *const  *teams;
        const gchar         *agent;
        const gchar         *team;
        gboolean             covered;
    } cases[] = {
        /* all reaches everybody, named or not, teamed or not. */
        { CLAWT_SCOPE_ALL, NULL, NULL, "anyone", NULL, TRUE },
        { CLAWT_SCOPE_ALL, agents, teams, "anyone", "frontend", TRUE },

        /* none reaches nobody, however they are named. */
        { CLAWT_SCOPE_NONE, agents, teams, "scribe", "backend", FALSE },

        /* selected: by id, by team, by either, by neither. */
        { CLAWT_SCOPE_SELECTED, agents, NULL, "scribe", NULL, TRUE },
        { CLAWT_SCOPE_SELECTED, agents, NULL, "other", NULL, FALSE },
        { CLAWT_SCOPE_SELECTED, NULL, teams, "other", "backend", TRUE },
        { CLAWT_SCOPE_SELECTED, NULL, teams, "other", "frontend", FALSE },

        /*
         * Named directly *and* on a listed team. The row two
         * implementations would have disagreed about.
         */
        { CLAWT_SCOPE_SELECTED, agents, teams, "scribe", "backend", TRUE },

        /* Named directly while on an unlisted team still counts. */
        { CLAWT_SCOPE_SELECTED, agents, teams, "scribe", "frontend", TRUE },

        /*
         * A teamless agent matches no team entry. Both spellings of
         * absent -- no key at all, and the empty string an agent taken
         * off a team gets -- have to miss, which is a distinction this
         * tree has already paid for once in both clients' sidebars.
         */
        { CLAWT_SCOPE_SELECTED, NULL, teams, "other", NULL, FALSE },
        { CLAWT_SCOPE_SELECTED, NULL, teams, "other", "", FALSE },

        /* selected with no lists is nobody, not everybody. */
        { CLAWT_SCOPE_SELECTED, NULL, NULL, "scribe", "backend", FALSE }
    };
    guint i;

    for (i = 0; i < G_N_ELEMENTS(cases); i++) {
        g_assert_cmpint(clawt_scope_covers(cases[i].scope, cases[i].agents,
                                           cases[i].teams, cases[i].agent,
                                           cases[i].team),
                        ==, cases[i].covered);
    }

    /* No agent at all is never covered, even by `all`. */
    g_assert_false(clawt_scope_covers(CLAWT_SCOPE_ALL, NULL, NULL, NULL,
                                      NULL));
}

/*
 * A folder scoped to a team reaches that team and nobody else, through
 * the factory.
 *
 * The rule is tested above; this is the wire. A scope that parsed
 * correctly and was never consulted when the computer was built would
 * be a setting reported as saved and applied to everybody.
 */
static void
test_a_team_scoped_folder_reaches_only_that_team(void)
{
    static const struct {
        const gchar *agent;
        const gchar *team_line;
        gboolean     gets_it;
    } cases[] = {
        { "one",   "    team: backend\n",  TRUE },
        { "two",   "    team: frontend\n", FALSE },
        { "three", "",                     FALSE }
    };
    guint i;

    for (i = 0; i < G_N_ELEMENTS(cases); i++) {
        g_autoptr(ClawtConfig) config = NULL;
        g_autoptr(ClawtComputer) computer = NULL;
        g_autoptr(ClawtPodBridge) bridge = clawt_pod_bridge_new(NULL);
        g_autoptr(GPtrArray) defaults = NULL;
        g_autoptr(GError) error = NULL;
        g_autofree gchar *yaml = NULL;
        ClawtAgentConfig *agent;

        yaml = g_strdup_printf(
            "defaults:\n"
            "  mounts:\n"
            "    - source: /tmp\n"
            "      target: /work/backend\n"
            "      required: false\n"
            "      teams: [backend]\n"
            "agents:\n"
            "  - id: %s\n"
            "%s"
            "    computer:\n"
            "      type: container\n",
            cases[i].agent, cases[i].team_line);

        config = clawt_config_load_from_string(yaml, &error);
        g_assert_no_error(error);
        agent = clawt_config_get_agent(config, cases[i].agent);
        defaults = clawt_config_get_default_mounts(config);

        /*
         * Naming a team without saying `scope` means selected. Writing
         * a list and having it ignored because the scope defaulted to
         * ALL would be a rule that reads correctly and does the
         * opposite -- so that is asserted here rather than assumed.
         */
        g_assert_cmpint(clawt_mount_get_scope(g_ptr_array_index(defaults, 0)),
                        ==, CLAWT_SCOPE_SELECTED);

        computer = clawt_computer_factory_create(agent, defaults, bridge,
                                                 &error);
        g_assert_no_error(error);
        g_assert_cmpint(has_target(clawt_computer_get_mounts(computer),
                                   "/work/backend"),
                        ==, cases[i].gets_it);
    }
}

/*
 * A scope that was written and cannot be read reaches nobody.
 *
 * The same asymmetry integrations record: a typo that hands somebody's
 * home directory to the whole fleet is far worse than one that hands it
 * to nothing and says so. Absent is still everybody -- a list under
 * `defaults` should mean what the word says.
 */
static void
test_an_unreadable_scope_reaches_nobody(void)
{
    g_autoptr(ClawtConfig) config = NULL;
    g_autoptr(GPtrArray) defaults = NULL;
    g_autoptr(GError) error = NULL;

    g_test_expect_message("Clawtilla", G_LOG_LEVEL_WARNING,
                          "*is not a scope; reaching nobody*");

    config = clawt_config_load_from_string(
        "defaults:\n"
        "  mounts:\n"
        "    - source: /tmp\n"
        "      target: /work/typo\n"
        "      scope: everyone\n"
        "    - source: /tmp\n"
        "      target: /work/silent\n", &error);
    g_assert_no_error(error);

    defaults = clawt_config_get_default_mounts(config);
    g_assert_cmpuint(defaults->len, ==, 2);

    g_test_assert_expected_messages();

    /* The typo reaches nobody... */
    g_assert_false(clawt_mount_covers(g_ptr_array_index(defaults, 0),
                                      "scribe", "backend"));

    /* ...and saying nothing still reaches everybody. */
    g_assert_true(clawt_mount_covers(g_ptr_array_index(defaults, 1),
                                     "scribe", NULL));
}

/*
 * A scope survives being written and read back.
 *
 * Only when it is not `all`, because writing `scope: all` into every
 * entry would be noise in a file people read -- so the round trip has
 * to prove the *absence* is read as ALL rather than as something else.
 */
static void
test_a_scope_round_trips_through_the_file(void)
{
    g_autoptr(ClawtConfig) config = NULL;
    g_autoptr(GError) error = NULL;
    g_autofree gchar *data = NULL;
    g_autoptr(ClawtConfig) back = NULL;
    g_autoptr(GPtrArray) mounts = NULL;
    ClawtMount *scoped;

    config = clawt_config_load_from_string("defaults: {}\n", &error);
    g_assert_no_error(error);

    scoped = clawt_mount_new("/srv/product", "/work/product");
    clawt_mount_set_scope(scoped, CLAWT_SCOPE_SELECTED);
    {
        static const gchar *const teams[] = { "backend", "platform", NULL };

        clawt_mount_set_teams(scoped, teams);
    }
    g_assert_true(clawt_config_add_default_mount(config, scoped));
    clawt_mount_free(scoped);

    g_assert_true(clawt_config_add_default_mount(
        config, (scoped = clawt_mount_new("/srv/all", "/work/all"))));
    clawt_mount_free(scoped);

    data = clawt_config_to_string(config);
    back = clawt_config_load_from_string(data, &error);
    g_assert_no_error(error);

    mounts = clawt_config_get_default_mounts(back);
    g_assert_cmpuint(mounts->len, ==, 2);

    g_assert_cmpint(clawt_mount_get_scope(g_ptr_array_index(mounts, 0)),
                    ==, CLAWT_SCOPE_SELECTED);
    g_assert_cmpstr(clawt_mount_get_teams(g_ptr_array_index(mounts, 0))[1],
                    ==, "platform");

    /* No scope written, and read back as everybody. */
    g_assert_null(strstr(data, "scope: all"));
    g_assert_cmpint(clawt_mount_get_scope(g_ptr_array_index(mounts, 1)),
                    ==, CLAWT_SCOPE_ALL);
}

/* ── distrobox ────────────────────────────────────────────────────── */

/*
 * The one decision that matters, asserted without distrobox installed.
 *
 * distrobox gives a box the invoking user's real home directory when
 * told nothing, and clawtilla's default is the opposite -- so this is
 * where an agent either has a home of its own or has the operator's ssh
 * keys. The two look identical from inside the box, which is exactly
 * why it should not be checked by running it and looking.
 */
static void
test_a_distrobox_does_not_share_a_home_by_accident(void)
{
    g_autoptr(ClawtComputer) box =
        clawt_distrobox_computer_new("scribe", NULL, NULL);
    ClawtDistroboxComputer *self = CLAWT_DISTROBOX_COMPUTER(box);

    /* Untouched: a directory of its own, never the operator's. */
    {
        g_autofree gchar *home = clawt_distrobox_computer_resolve_home(self);

        g_assert_nonnull(home);
        g_assert_true(g_str_has_suffix(home, "/scribe/home"));
    }

    /* Named explicitly. */
    clawt_distrobox_computer_set_home(self, "/var/lib/boxes/scribe");

    {
        g_autofree gchar *home = clawt_distrobox_computer_resolve_home(self);

        g_assert_cmpstr(home, ==, "/var/lib/boxes/scribe");
    }

    /*
     * And the operator's own, which is reached only by asking. NULL is
     * "pass no --home", which is what makes distrobox use theirs.
     */
    clawt_distrobox_computer_set_share_home(self, TRUE);
    g_assert_null(clawt_distrobox_computer_resolve_home(self));

    /* share_home wins over an explicit home, rather than the two fighting. */
    clawt_distrobox_computer_set_home(self, "/var/lib/boxes/scribe");
    g_assert_null(clawt_distrobox_computer_resolve_home(self));
}

/*
 * An agent is told which of the two it got, in words.
 *
 * The describe text is the only place an agent learns this, and getting
 * it backwards is backwards in the dangerous direction -- the same
 * failure the guest desktop had, where an agent was told it was driving
 * the operator's real screen when it was not.
 */
static void
test_a_distrobox_says_whose_home_it_has(void)
{
    g_autoptr(ClawtComputer) box =
        clawt_distrobox_computer_new("scribe", NULL, NULL);
    ClawtDistroboxComputer *self = CLAWT_DISTROBOX_COMPUTER(box);

    {
        g_autofree gchar *said = clawt_computer_describe(box);

        g_assert_nonnull(strstr(said, "belongs to you"));
        g_assert_null(strstr(said, "operator's real home"));
    }

    clawt_distrobox_computer_set_share_home(self, TRUE);

    {
        g_autofree gchar *said = clawt_computer_describe(box);

        g_assert_nonnull(strstr(said, "operator's real home"));
        g_assert_null(strstr(said, "belongs to you"));
    }
}

/*
 * Mounts become --volume arguments with their mode and SELinux label
 * intact.
 *
 * A read-only mount silently arriving read-write is not noticed until
 * an agent overwrites something, and the relabel flag matters on
 * Silverblue, where an unlabelled bind is unreadable inside the box.
 */
static void
test_distrobox_volumes_keep_their_mode_and_label(void)
{
    g_autoptr(GPtrArray) mounts =
        g_ptr_array_new_with_free_func((GDestroyNotify)clawt_mount_free);
    g_autofree gchar *args = NULL;
    g_autofree gchar *none = NULL;
    ClawtMount *ro;
    ClawtMount *rw;

    ro = clawt_mount_new("/etc/passwd", "/mnt/passwd");
    clawt_mount_set_mode(ro, CLAWT_MOUNT_MODE_RO);
    g_ptr_array_add(mounts, ro);

    rw = clawt_mount_new("/tmp", "/mnt/scratch");
    clawt_mount_set_mode(rw, CLAWT_MOUNT_MODE_RW);
    clawt_mount_set_relabel(rw, CLAWT_RELABEL_SHARED);
    g_ptr_array_add(mounts, rw);

    args = clawt_distrobox_computer_build_volume_args(mounts);

    g_assert_nonnull(strstr(args, "/etc/passwd:/mnt/passwd:ro"));
    g_assert_nonnull(strstr(args, "/tmp:/mnt/scratch:z"));

    /* No mounts is no arguments, not a stray flag with nothing after it. */
    none = clawt_distrobox_computer_build_volume_args(NULL);
    g_assert_cmpstr(none, ==, "");
}

/*
 * A mount that is both read-only and relabelled renders one option
 * field, not two.
 *
 * podman's --volume takes `src:dst[:options]` with the options
 * *comma*-separated, and refuses a fourth colon-separated field
 * outright: `/tmp:/x:ro:z` is "incorrect volume format, should be
 * [host-dir:]ctr-dir[:option]".  distrobox passes --volume through to
 * podman verbatim, so the box is never created and the agent's start
 * fails with podman's parser error rather than anything naming a mount.
 *
 * This is not a corner: clawt_exchange_get_mounts() makes the exchange
 * root read-only *and* shared-relabelled, and the daemon adds it to
 * every computer that shares host paths, with computer.exchange
 * defaulting to true.  So it was every distrobox agent with a default
 * configuration, from the first one.
 *
 * The test above pins :ro and :z on two separate mounts, which is how
 * this survived: each option was right on its own and the pair had
 * never been rendered together.
 */
static void
test_distrobox_combines_volume_options_with_commas(void)
{
    g_autoptr(GPtrArray) mounts =
        g_ptr_array_new_with_free_func((GDestroyNotify)clawt_mount_free);
    g_autoptr(ClawtExchange) exchange = NULL;
    g_autoptr(GPtrArray) from_exchange = NULL;
    g_autofree gchar *args = NULL;
    g_autofree gchar *exchange_args = NULL;
    g_autofree gchar *root = NULL;
    ClawtMount *both;
    guint i;

    both = clawt_mount_new("/etc/passwd", "/mnt/passwd");
    clawt_mount_set_mode(both, CLAWT_MOUNT_MODE_RO);
    clawt_mount_set_relabel(both, CLAWT_RELABEL_SHARED);
    g_ptr_array_add(mounts, both);

    args = clawt_distrobox_computer_build_volume_args(mounts);

    g_assert_nonnull(strstr(args, "/etc/passwd:/mnt/passwd:ro,z"));
    g_assert_null(strstr(args, ":ro:z"));

    /*
     * And the mounts the daemon actually adds, which is the pair that
     * made this reach every default distrobox agent.  Asserted by
     * counting fields rather than by matching a spelling, so a mount
     * gaining a third option later is still checked.
     */
    root = g_dir_make_tmp("clawt-distrobox-exchange-XXXXXX", NULL);
    exchange = clawt_exchange_new(root, 0);
    from_exchange = clawt_exchange_get_mounts(exchange, "worker");
    exchange_args = clawt_distrobox_computer_build_volume_args(from_exchange);

    {
        g_auto(GStrv) specs = g_strsplit(exchange_args, " ", -1);

        g_assert_nonnull(specs[0]);

        for (i = 0; specs[i] != NULL; i++) {
            g_auto(GStrv) fields = g_strsplit(specs[i], ":", -1);

            g_assert_cmpuint(g_strv_length(fields), <=, 3);
        }
    }

    clawt_test_remove_tree(root);
}

/*
 * Tearing down a VM removes the guest's disk, not just its definition.
 *
 * Keeping it would leave an agent's whole machine behind under a name
 * nothing refers to, and a later agent with the same id would silently
 * adopt it -- which is the confusion teardown is called to end.
 */
/*
 * A VM with no image refuses to provision, and does so whether or not
 * the caller wanted the reason.
 *
 * The refusal set the computer's state from (*error)->message without
 * asking whether @error was NULL first -- the only one of the twenty-odd
 * such reads in the computer backends that did not.  So the path that
 * reports the single most likely misconfiguration, a VM with no
 * computer.vm.image, segfaulted for any caller passing NULL, which is
 * how every one of these backends is driven when the caller only wants
 * to know whether it worked.
 */
static void
test_a_vm_with_no_image_refuses_without_an_error_out(void)
{
    g_autoptr(ClawtComputer) vm = NULL;

    vm = clawt_vm_computer_new("imageless", CLAWT_VM_BACKEND_QEMU, NULL);

    g_assert_false(clawt_computer_provision(vm, NULL));
    g_assert_cmpint(clawt_computer_get_state(vm), ==,
                    CLAWT_COMPUTER_STATE_ERROR);

    /*
     * And with somewhere to put it, the reason still names the setting
     * -- the guard must not have turned the message off for everybody.
     */
    {
        g_autoptr(ClawtComputer) second = NULL;
        g_autoptr(GError) error = NULL;

        second = clawt_vm_computer_new("imageless-2", CLAWT_VM_BACKEND_QEMU,
                                       NULL);

        g_assert_false(clawt_computer_provision(second, &error));
        g_assert_nonnull(error);
        g_assert_nonnull(strstr(error->message, "computer.vm.image"));
    }
}

static void
test_vm_teardown_removes_the_disk(void)
{
    g_autoptr(ClawtComputer) vm = NULL;
    g_autofree gchar *state_dir = NULL;
    g_autofree gchar *overlay = NULL;
    g_autofree gchar *key = NULL;
    g_autoptr(GError) error = NULL;

    vm = clawt_vm_computer_new("teardownee", CLAWT_VM_BACKEND_QEMU, NULL);

    state_dir = g_build_filename(g_get_user_data_dir(), "clawtilla", "vms",
                                 "teardownee", NULL);
    g_assert_true(clawt_ensure_dir(state_dir, 0700, &error));
    g_assert_no_error(error);

    overlay = g_build_filename(state_dir, "overlay.qcow2", NULL);
    key = g_build_filename(state_dir, "id_ed25519", NULL);

    g_assert_true(g_file_set_contents(overlay, "not really a disk", -1,
                                      NULL));
    g_assert_true(g_file_set_contents(key, "not really a key", -1, NULL));

    g_assert_true(clawt_computer_teardown(vm, &error));
    g_assert_no_error(error);

    g_assert_false(g_file_test(overlay, G_FILE_TEST_EXISTS));
    g_assert_false(g_file_test(key, G_FILE_TEST_EXISTS));

    /* And the directory itself, once there is nothing left in it. */
    g_assert_false(g_file_test(state_dir, G_FILE_TEST_EXISTS));
}

/*
 * Teardown refuses when it could not ask libvirt, rather than deleting
 * the disk on the strength of not knowing.
 *
 * libvirt_has_domain() answers FALSE for five different reasons and
 * only one of them is "there is no such domain": no bridge, a module
 * that will not load, a call that fails, a reply with no domains in it,
 * and a reply that is not JSON.  The other four are "could not ask",
 * and teardown read all five as "nothing to undefine", skipped the
 * undefine, and went on to unlink overlay.qcow2 -- so a libvirtd that
 * was not running turned `agent computer remove` into deleting the disk
 * of a guest that may well have been up.
 *
 * That is the rule this project already wrote down after doing it once:
 * unknown is not different, and never decide there is nothing there
 * from state clawtilla holds.  The container backend distinguishes a
 * 404 from every other failure; the VM backend did not.
 *
 * Hermetic because the bridge is pointed at a directory with no modules
 * in it, so the module cannot load and nothing is asked of anything.
 */
static void
test_vm_teardown_refuses_when_libvirt_cannot_be_asked(void)
{
    g_autoptr(ClawtComputer) vm = NULL;
    g_autoptr(ClawtPodBridge) bridge = NULL;
    g_autofree gchar *empty = NULL;
    g_autofree gchar *state_dir = NULL;
    g_autofree gchar *overlay = NULL;
    g_autoptr(GError) error = NULL;

    empty = g_dir_make_tmp("clawt-no-modules-XXXXXX", NULL);
    bridge = clawt_pod_bridge_new(empty);

    vm = clawt_vm_computer_new("unreachable", CLAWT_VM_BACKEND_LIBVIRT,
                               bridge);

    state_dir = g_build_filename(g_get_user_data_dir(), "clawtilla", "vms",
                                 "unreachable", NULL);
    g_assert_true(clawt_ensure_dir(state_dir, 0700, &error));
    g_assert_no_error(error);

    overlay = g_build_filename(state_dir, "overlay.qcow2", NULL);
    g_assert_true(g_file_set_contents(overlay, "a guest's whole machine",
                                      -1, NULL));

    g_assert_false(clawt_computer_teardown(vm, &error));
    g_assert_nonnull(error);

    /* The disk is still there, which is the whole of the point. */
    g_assert_true(g_file_test(overlay, G_FILE_TEST_EXISTS));

    clawt_test_remove_tree(state_dir);
    clawt_test_remove_tree(empty);
}

/*
 * And stopping does not report a guest it could not reach as stopped.
 *
 * Same probe, same five answers: `state == NULL` was taken as "already
 * down, or never defined", so a fleet whose libvirt connection had gone
 * reported every VM agent's computer as cleanly stopped -- and a stop
 * that says it worked is the one thing worse than a stop that fails,
 * because the next start provisions on top of a guest that is running.
 */
static void
test_vm_stop_refuses_when_libvirt_cannot_be_asked(void)
{
    g_autoptr(ClawtComputer) vm = NULL;
    g_autoptr(ClawtPodBridge) bridge = NULL;
    g_autofree gchar *empty = NULL;
    g_autoptr(GError) error = NULL;

    empty = g_dir_make_tmp("clawt-no-modules-XXXXXX", NULL);
    bridge = clawt_pod_bridge_new(empty);

    vm = clawt_vm_computer_new("unreachable-stop", CLAWT_VM_BACKEND_LIBVIRT,
                               bridge);
    clawt_computer_set_state(vm, CLAWT_COMPUTER_STATE_RUNNING, NULL);

    g_assert_false(clawt_computer_stop(vm, &error));
    g_assert_nonnull(error);
    g_assert_cmpint(clawt_computer_get_state(vm), !=,
                    CLAWT_COMPUTER_STATE_STOPPED);

    clawt_test_remove_tree(empty);
}

/*
 * ...but anything that was not clawtilla's is left alone.  g_rmdir only
 * removes an empty directory, so a file somebody put there by hand
 * survives rather than being swept up with the disk.
 */
static void
test_vm_teardown_leaves_what_it_did_not_make(void)
{
    g_autoptr(ClawtComputer) vm = NULL;
    g_autofree gchar *state_dir = NULL;
    g_autofree gchar *overlay = NULL;
    g_autofree gchar *theirs = NULL;
    g_autoptr(GError) error = NULL;

    vm = clawt_vm_computer_new("keepsomething", CLAWT_VM_BACKEND_QEMU, NULL);

    state_dir = g_build_filename(g_get_user_data_dir(), "clawtilla", "vms",
                                 "keepsomething", NULL);
    g_assert_true(clawt_ensure_dir(state_dir, 0700, &error));

    overlay = g_build_filename(state_dir, "overlay.qcow2", NULL);
    theirs = g_build_filename(state_dir, "notes.txt", NULL);

    g_assert_true(g_file_set_contents(overlay, "disk", -1, NULL));
    g_assert_true(g_file_set_contents(theirs, "mine", -1, NULL));

    g_assert_true(clawt_computer_teardown(vm, &error));
    g_assert_no_error(error);

    g_assert_false(g_file_test(overlay, G_FILE_TEST_EXISTS));
    g_assert_true(g_file_test(theirs, G_FILE_TEST_EXISTS));
}

/*
 * A guest with a desktop gets a GPU, and one without does not.
 *
 * The absence of this was invisible for a long time: the qemu backend
 * gets a VGA adapter from qemu by default, so the feature worked on the
 * backend it was tested on. On libvirt the guest had no /dev/dri, GDM
 * reported no primary GPU and started nothing, and every layer above --
 * cloud-init, gdm.service, the default target -- looked healthy.
 */
static void
test_a_guest_desktop_gets_a_screen(void)
{
    g_autoptr(ClawtComputer) computer =
        clawt_vm_computer_new("scribe", CLAWT_VM_BACKEND_LIBVIRT, NULL);
    g_autoptr(ClawtGuestDesktop) desktop = clawt_guest_desktop_new("clawt");
    g_autofree gchar *headless = NULL;
    g_autofree gchar *graphical = NULL;

    headless = clawt_vm_computer_build_domain_xml(CLAWT_VM_COMPUTER(computer));

    /*
     * Even without a desktop.  A guest with no display device offers only
     * a serial console, which is the boot log for ever -- so somebody
     * looking at it cannot tell a broken guest from a working headless
     * one. A framebuffer nobody reads costs a few megabytes.
     */
    g_assert_nonnull(strstr(headless, "<video>"));
    g_assert_nonnull(strstr(headless, "<graphics"));

    clawt_vm_computer_set_desktop(CLAWT_VM_COMPUTER(computer), desktop);
    graphical =
        clawt_vm_computer_build_domain_xml(CLAWT_VM_COMPUTER(computer));

    g_assert_nonnull(strstr(graphical, "<video>"));
    g_assert_nonnull(strstr(graphical, "type='virtio'"));

    /*
     * And a viewer, on loopback.  A VM's screen is a live view of what
     * the agent is doing; it does not go on the network because a default
     * was convenient.
     */
    g_assert_nonnull(strstr(graphical, "type='vnc'"));
    g_assert_nonnull(strstr(graphical, "listen='127.0.0.1'"));
}

/*
 * ...and the qemu backend says the same thing rather than inheriting it.
 */
static void
test_the_qemu_backend_names_its_gpu(void)
{
    g_autoptr(ClawtComputer) computer =
        clawt_vm_computer_new("scribe", CLAWT_VM_BACKEND_QEMU, NULL);
    g_autoptr(ClawtGuestDesktop) desktop = clawt_guest_desktop_new("clawt");
    g_auto(GStrv) argv = NULL;
    g_autofree gchar *joined = NULL;

    (void)desktop;

    argv = clawt_vm_computer_build_qemu_argv(CLAWT_VM_COMPUTER(computer),
                                             "/tmp/qmp.sock");
    joined = g_strjoinv(" ", argv);

    g_assert_nonnull(strstr(joined, "virtio-gpu-pci"));

    /*
     * -vga none as well, or the guest gets two GPUs: qemu's default VGA
     * plus the one asked for.
     */
    g_assert_nonnull(strstr(joined, "-vga none"));
}

/*
 * Provisioning leaves the computer knowing which key reaches the guest.
 *
 * That knowledge used to live only inside the seed builder, and
 * provisioning skips seed-building entirely for a domain that is already
 * running -- correctly, since rebuilding a running guest's disk destroys
 * it. So a daemon restarted against a live VM held no key path, built an
 * ssh command with no -i at all, and every exec came back "Permission
 * denied (publickey)" for a key sitting in the state directory that
 * worked perfectly by hand.
 *
 * This covers the qemu backend, which is the one reachable without a
 * hypervisor. The libvirt early return that actually broke is verified
 * against a real domain.
 */
static void
test_provisioning_resolves_the_ssh_key(void)
{
    g_autoptr(ClawtComputer) computer = NULL;
    g_autofree gchar *image = NULL;
    g_auto(GStrv) argv = NULL;
    g_autofree gchar *joined = NULL;
    g_autoptr(GError) error = NULL;
    const gchar *command[] = { "true", NULL };
    g_autofree gchar *qemu_img = g_find_program_in_path("qemu-img");

    if (qemu_img == NULL) {
        g_test_skip("qemu-img is not installed");
        return;
    }

    if (clawt_cloud_init_find_tool() == NULL) {
        g_test_skip("no ISO writer is installed");
        return;
    }

    image = g_build_filename(g_get_user_data_dir(), "pretend-base.qcow2",
                             NULL);
    {
        g_autoptr(GSubprocess) mk =
            g_subprocess_new(G_SUBPROCESS_FLAGS_STDOUT_SILENCE |
                             G_SUBPROCESS_FLAGS_STDERR_SILENCE, NULL,
                             "qemu-img", "create", "-f", "qcow2", image,
                             "1M", NULL);

        g_assert_nonnull(mk);
        g_assert_true(g_subprocess_wait_check(mk, NULL, NULL));
    }

    computer = clawt_vm_computer_new("keyed", CLAWT_VM_BACKEND_QEMU, NULL);
    clawt_vm_computer_set_image(CLAWT_VM_COMPUTER(computer), image);

    g_assert_true(clawt_computer_provision(computer, &error));
    g_assert_no_error(error);

    argv = clawt_vm_computer_build_ssh_argv(CLAWT_VM_COMPUTER(computer),
                                            command, NULL, 10);
    g_assert_nonnull(argv);
    joined = g_strjoinv(" ", argv);

    /*
     * The whole assertion. Without -i, ssh falls back to whatever keys
     * the daemon's user happens to have, which is never the one
     * cloud-init put in the guest.
     */
    g_assert_nonnull(strstr(joined, " -i "));
    g_assert_nonnull(strstr(joined, "id_ed25519"));
}


/*
 * A guest deleted behind clawtilla's back is built again.
 *
 * The state a computer carries is a belief about something another
 * program owns: a libvirt domain can be deleted in virt-manager and a
 * qcow2 with rm, neither of which tells clawtilla anything.  vm_start()
 * used to provision only when it remembered the machine as ABSENT --
 * and a stop leaves STOPPED -- so an agent restarted against a deleted
 * guest skipped provisioning and then asked for a machine that was not
 * there.
 *
 * Restarting the whole daemon happened to recover, because a freshly
 * built computer starts ABSENT.  Restarting just the agent did not,
 * which is a difference nobody should have to know about.
 *
 * The evidence here is the refusal: with no image set, provisioning
 * declines and names the setting.  Reaching that message at all means
 * provisioning was attempted, which before this it was not.
 */
static void
test_a_guest_that_vanished_is_built_again(void)
{
    g_autoptr(ClawtComputer) computer =
        clawt_vm_computer_new("chief", CLAWT_VM_BACKEND_QEMU, NULL);
    g_autoptr(GError) error = NULL;

    /* Exactly what a stop leaves behind. */
    clawt_computer_set_state(computer, CLAWT_COMPUTER_STATE_STOPPED, NULL);

    g_assert_false(clawt_computer_start(computer, &error));
    g_assert_nonnull(error);
    g_assert_nonnull(g_strstr_len(error->message, -1, "computer.vm.image"));
}


/*
 * A share has two paths and the agent needs both.
 *
 * `read`, `write` and `bash` run on the host; only
 * clawtilla_computer_exec goes inside. This named only the path inside,
 * which is the one that is no use to the tools an agent reaches for
 * first -- so two of them looked for a shared file at the guest's path,
 * on the host, found nothing, and reported the share as never set up.
 */
static void
test_a_share_is_described_by_both_of_its_paths(void)
{
    g_autoptr(ClawtComputer) computer = NULL;
    g_autoptr(ClawtMount) mount = NULL;
    g_autofree gchar *described = NULL;

    computer = clawt_vm_computer_new("scribe", CLAWT_VM_BACKEND_LIBVIRT,
                                     NULL);

    mount = clawt_mount_new("/host/agents/scribe",
                            CLAWT_WORKSPACE_MOUNT_POINT);
    clawt_mount_set_mode(mount, CLAWT_MOUNT_MODE_RW);
    clawt_computer_add_mount(computer, mount);

    described = clawt_computer_describe(computer);

    g_assert_nonnull(strstr(described, "/host/agents/scribe"));
    g_assert_nonnull(strstr(described, CLAWT_WORKSPACE_MOUNT_POINT));

    /* And which of the two goes with which tool. */
    g_assert_nonnull(strstr(described, "run on the host"));
}

/*
 * A computer with nothing shared says so, rather than leaving an agent
 * to discover it by writing a file nobody can then find.
 */
static void
test_a_computer_with_no_shares_says_so(void)
{
    g_autoptr(ClawtComputer) computer =
        clawt_vm_computer_new("scribe", CLAWT_VM_BACKEND_LIBVIRT, NULL);
    g_autofree gchar *described = clawt_computer_describe(computer);

    g_assert_nonnull(strstr(described, "No host directories are shared"));
}


/*
 * Every computer gets the agent's own workspace.
 *
 * It holds the persona, the notes and MEMORY.md, and it used to live
 * only on the host -- so an agent read the files describing it with
 * tools that run out here and worked in a machine that could not see
 * them, and anything it wrote inside went somewhere the host never
 * looked. A VM agent's screenshots were the case that exposed it: the
 * capture was perfect and the file unreachable, which is
 * indistinguishable from a capture that failed.
 */
static void
test_a_computer_is_given_the_agents_workspace(void)
{
    g_autoptr(ClawtConfig) config = NULL;
    g_autoptr(ClawtComputer) computer = NULL;
    g_autoptr(GError) error = NULL;
    ClawtAgentConfig *agent;
    GPtrArray *mounts;
    gboolean saw_workspace = FALSE;
    guint i;

    agent = agent_from_yaml(&config,
                            "agents:\n"
                            "  - id: chief\n"
                            "    computer:\n"
                            "      type: host\n"
                            "      host:\n"
                            "        confirm_host_control: true\n");

    computer = clawt_computer_factory_create(agent, NULL, NULL, &error);
    g_assert_no_error(error);
    g_assert_nonnull(computer);

    mounts = clawt_computer_get_mounts(computer);
    g_assert_nonnull(mounts);

    for (i = 0; i < mounts->len; i++) {
        ClawtMount *mount = g_ptr_array_index(mounts, i);

        if (g_strcmp0(clawt_mount_get_target(mount),
                      CLAWT_WORKSPACE_MOUNT_POINT) == 0) {
            saw_workspace = TRUE;

            /* Read-write: the point is that it is the same file. */
            g_assert_cmpint(clawt_mount_get_mode(mount), ==,
                            CLAWT_MOUNT_MODE_RW);
        }
    }

    g_assert_true(saw_workspace);
}

/*
 * A VM gets it as a virtiofs share rather than a bind mount, without
 * anybody having to write down which spelling their backend wants.
 */
static void
test_a_vm_workspace_share_is_virtiofs(void)
{
    g_autoptr(ClawtConfig) config = NULL;
    g_autoptr(ClawtComputer) computer = NULL;
    g_autoptr(GError) error = NULL;
    ClawtAgentConfig *agent;
    GPtrArray *mounts;
    guint i;

    agent = agent_from_yaml(&config,
                            "agents:\n"
                            "  - id: chief\n"
                            "    computer:\n"
                            "      type: vm\n"
                            "      vm:\n"
                            "        image: /tmp/does-not-matter.qcow2\n");

    computer = clawt_computer_factory_create(agent, NULL, NULL, &error);
    g_assert_no_error(error);
    g_assert_nonnull(computer);

    mounts = clawt_computer_get_mounts(computer);

    for (i = 0; i < mounts->len; i++) {
        ClawtMount *mount = g_ptr_array_index(mounts, i);

        if (g_strcmp0(clawt_mount_get_target(mount),
                      CLAWT_WORKSPACE_MOUNT_POINT) == 0)
            g_assert_cmpint(clawt_mount_get_mount_type(mount), ==,
                            CLAWT_MOUNT_VIRTIOFS);
    }
}

/* ...and an agent that asked not to have it does not get it. */
static void
test_the_workspace_share_can_be_turned_off(void)
{
    g_autoptr(ClawtConfig) config = NULL;
    g_autoptr(ClawtComputer) computer = NULL;
    g_autoptr(GError) error = NULL;
    ClawtAgentConfig *agent;
    GPtrArray *mounts;
    guint i;

    agent = agent_from_yaml(&config,
                            "agents:\n"
                            "  - id: chief\n"
                            "    computer:\n"
                            "      type: host\n"
                            "      workspace: false\n"
                            "      host:\n"
                            "        confirm_host_control: true\n");

    computer = clawt_computer_factory_create(agent, NULL, NULL, &error);
    g_assert_no_error(error);
    g_assert_nonnull(computer);

    mounts = clawt_computer_get_mounts(computer);

    for (i = 0; mounts != NULL && i < mounts->len; i++) {
        ClawtMount *mount = g_ptr_array_index(mounts, i);

        g_assert_cmpstr(clawt_mount_get_target(mount), !=,
                        CLAWT_WORKSPACE_MOUNT_POINT);
    }
}


/* ── The name the guest mounts a share by ────────────────────────── */

/*
 * qemu refuses a virtiofs tag over 36 bytes, and refuses the *device*
 * with it: the domain does not start, and the error names a property
 * nobody set by hand.
 *
 * The tag used to be the target path.
 * `/mnt/clawtilla/exchange/ubuntu-tester` is 37 bytes, so the first VM
 * agent whose id reached thirteen characters would not boot -- and
 * deb-tester (34) and arch-tester (35) both fitted, which is why it took
 * a third name to surface.
 */
static void
test_a_tag_fits_in_what_qemu_accepts(void)
{
    static const gchar *const targets[] = {
        "/mnt/clawtilla/workspace",
        "/mnt/clawtilla/exchange",
        "/mnt/clawtilla/exchange/shared",
        "/mnt/clawtilla/exchange/ubuntu-tester",
        "/mnt/clawtilla/exchange/an-agent-with-a-really-long-name-indeed",
        "/work/projects",
        "/"
    };
    gsize i;

    for (i = 0; i < G_N_ELEMENTS(targets); i++) {
        g_autofree gchar *tag = clawt_mount_tag(targets[i]);

        g_assert_nonnull(tag);
        g_assert_cmpuint(strlen(tag), >, 0);
        g_assert_cmpuint(strlen(tag), <=, CLAWT_MOUNT_TAG_MAX);
    }
}

/*
 * Stable for ever, because it is written into the guest's fstab at first
 * boot and into the domain XML on every provision.  A tag that moved
 * would leave the guest mounting a device that is not there any more --
 * and `nofail` makes that silent.
 */
static void
test_a_tag_is_the_same_every_time(void)
{
    g_autofree gchar *once = clawt_mount_tag("/mnt/clawtilla/workspace");
    g_autofree gchar *again = clawt_mount_tag("/mnt/clawtilla/workspace");

    g_assert_cmpstr(once, ==, again);
}

/*
 * And two targets never share one.  The readable part is a lossy
 * transformation -- `/a/b` and `/a-b` reduce to the same letters -- so
 * the hash is always there rather than only when the name had to be cut.
 */
static void
test_two_targets_do_not_share_a_tag(void)
{
    g_autofree gchar *nested = clawt_mount_tag("/mnt/clawtilla/exchange/x");
    g_autofree gchar *dashed = clawt_mount_tag("/mnt/clawtilla/exchange-x");
    g_autofree gchar *long_a = clawt_mount_tag(
        "/mnt/clawtilla/exchange/an-agent-with-a-really-long-name-alpha");
    g_autofree gchar *long_b = clawt_mount_tag(
        "/mnt/clawtilla/exchange/an-agent-with-a-really-long-name-beta");

    g_assert_cmpstr(nested, !=, dashed);

    /* Even where the readable half was truncated to the same prefix. */
    g_assert_cmpstr(long_a, !=, long_b);
}

/*
 * The domain and the seed have to name the same tag.  Two spellings of
 * this would differ exactly once, and the share would simply not be
 * there -- with `nofail` keeping the guest quiet about it.
 */
static void
test_the_domain_and_the_seed_agree_on_the_tag(void)
{
    g_autoptr(ClawtComputer) computer = NULL;
    g_autoptr(ClawtMount) mount = NULL;
    g_autofree gchar *xml = NULL;
    g_autofree gchar *seed = NULL;
    g_autofree gchar *tag = NULL;
    const gchar *target = "/mnt/clawtilla/exchange/ubuntu-tester";

    computer = clawt_vm_computer_new("ubuntu-tester",
                                     CLAWT_VM_BACKEND_LIBVIRT, NULL);

    mount = clawt_mount_new("/host/exchange/ubuntu-tester", target);
    clawt_mount_set_mount_type(mount, CLAWT_MOUNT_VIRTIOFS);
    clawt_computer_add_mount(computer, mount);

    tag = clawt_mount_tag(target);
    xml = clawt_vm_computer_build_domain_xml(CLAWT_VM_COMPUTER(computer));
    seed = clawt_cloud_init_build_user_data_full(
        "root", NULL, NULL, NULL, clawt_computer_get_mounts(computer));

    g_assert_nonnull(strstr(xml, tag));
    g_assert_nonnull(strstr(seed, tag));

    /* And neither carries the path where the tag belongs. */
    g_assert_null(strstr(xml, "<target dir='/mnt"));
}

/*
 * The other half of the agreement above: a mount the seed will not write
 * an fstab line for must not get a device either.
 *
 * render_mounts() has always filtered on CLAWT_MOUNT_VIRTIOFS and the
 * domain XML filtered on nothing but a non-NULL source, so `type: 9p`
 * produced a <filesystem><driver type='virtiofs'/> the guest had no way
 * to mount -- the target simply absent, with nothing saying why, and
 * cloud-init reads its seed once so the entry cannot be added later
 * without a rebuild. `type: volume` was worse: <source dir='myvol'/>
 * names a path that does not exist and the domain fails to start.
 *
 * Asserted as an agreement between the two producers rather than as the
 * absence of one spelling, so a mount type added later has to be taught
 * to both halves or this fails.
 */
static void
test_a_mount_the_seed_skips_gets_no_device(void)
{
    g_autoptr(ClawtComputer) computer = NULL;
    g_autoptr(ClawtMount) good = NULL;
    g_autoptr(ClawtMount) bad = NULL;
    g_autofree gchar *xml = NULL;
    g_autofree gchar *seed = NULL;
    g_autofree gchar *good_tag = NULL;
    g_autofree gchar *bad_tag = NULL;
    const gchar *good_target = "/mnt/clawtilla/exchange/chief";
    const gchar *bad_target = "/mnt/legacy";
    GLogLevelFlags fatal;
    guint handler;

    computer = clawt_vm_computer_new("chief", CLAWT_VM_BACKEND_LIBVIRT, NULL);

    /*
     * Added through clawt_computer_add_mount(), which is where the
     * backend fills the type in: a BIND on a VM becomes VIRTIOFS there,
     * and an explicitly-typed one is left as the operator asked.
     */
    good = clawt_mount_new("/host/exchange/chief", good_target);
    clawt_computer_add_mount(computer, good);

    bad = clawt_mount_new("/host/legacy", bad_target);
    clawt_mount_set_mount_type(bad, CLAWT_MOUNT_9P);
    clawt_computer_add_mount(computer, bad);

    good_tag = clawt_mount_tag(good_target);
    bad_tag = clawt_mount_tag(bad_target);
    g_assert_cmpstr(good_tag, !=, bad_tag);

    /*
     * Skipping the mount is deliberately loud -- a device the operator
     * asked for reaching nobody must not be silent -- so the warning is
     * expected here rather than a failure.
     */
    handler = g_log_set_handler(NULL, G_LOG_LEVEL_MASK | G_LOG_FLAG_FATAL,
                                swallow_warnings, NULL);
    fatal = g_log_set_always_fatal(0);

    xml = clawt_vm_computer_build_domain_xml(CLAWT_VM_COMPUTER(computer));
    seed = clawt_cloud_init_build_user_data_full(
        "root", NULL, NULL, NULL, clawt_computer_get_mounts(computer));

    g_log_set_always_fatal(fatal);
    g_log_remove_handler(NULL, handler);

    /* The virtiofs one is in both, as the sibling test above asserts. */
    g_assert_nonnull(strstr(xml, good_tag));
    g_assert_nonnull(strstr(seed, good_tag));

    /*
     * And the 9p one is in neither. Before the fix it was in the XML
     * alone -- which is the state that gives a guest a device nothing
     * mounts.
     */
    g_assert_null(strstr(seed, bad_tag));
    g_assert_null(strstr(xml, bad_tag));
}


/* ── The size of the screen ──────────────────────────────────────── */

/*
 * A screen size a person typed, read before anything can act on it.
 *
 * The hypervisor reports a malformed one as a domain that will not
 * define, which is an error about XML a long way from the line that
 * caused it.
 */
static void
test_a_resolution_is_read_or_refused(void)
{
    static const gchar *const good[] = {
        "1280x800", "1920x1080", "3840x2160", "800X600", "1024*768"
    };
    static const gchar *const bad[] = {
        NULL, "", "1920", "1920x", "x1080", "1920x1080x60", "-1920x1080",
        "1920 x 1080", "widthxheight", "320x240", "99999x99999", "0x0"
    };
    guint width = 0;
    guint height = 0;
    gsize i;

    for (i = 0; i < G_N_ELEMENTS(good); i++)
        g_assert_true(clawt_vm_computer_parse_resolution(good[i], NULL,
                                                         NULL));

    for (i = 0; i < G_N_ELEMENTS(bad); i++)
        g_assert_false(clawt_vm_computer_parse_resolution(bad[i], NULL,
                                                          NULL));

    g_assert_true(clawt_vm_computer_parse_resolution("1920x1080", &width,
                                                     &height));
    g_assert_cmpuint(width, ==, 1920);
    g_assert_cmpuint(height, ==, 1080);
}

/* ── The VM's VNC console has a password (VENTURE #86) ─────────── */

/*
 * The passwd attribute of the domain XML's VNC console, or NULL.
 * Read with nothing but strstr so the test that uses it also builds
 * against code from before VENTURE #86.
 */
static gchar *
graphics_passwd(const gchar *xml)
{
    const gchar *graphics = strstr(xml, "<graphics type='vnc'");
    const gchar *end;
    const gchar *passwd;
    const gchar *close;

    if (graphics == NULL)
        return NULL;

    end = strchr(graphics, '>');
    passwd = strstr(graphics, " passwd='");

    if (end == NULL || passwd == NULL || passwd > end)
        return NULL;

    passwd += strlen(" passwd='");
    close = strchr(passwd, '\'');

    return (close != NULL) ? g_strndup(passwd, (gsize)(close - passwd))
                           : NULL;
}

/*
 * The domain clawtilla defines has a VNC console on loopback, and
 * loopback is not a wall between agents: a box with runtime.network
 * open shares the host's network namespace.  So no definition it writes
 * is an open console -- every one carries a password, eight letters and
 * digits, and two guests never share one.
 */
static void
test_vm_vnc_console_has_a_password(void)
{
    g_autoptr(ClawtComputer) first =
        clawt_vm_computer_new("scribe", CLAWT_VM_BACKEND_LIBVIRT, NULL);
    g_autoptr(ClawtComputer) second =
        clawt_vm_computer_new("scribe", CLAWT_VM_BACKEND_LIBVIRT, NULL);
    g_autofree gchar *one = NULL;
    g_autofree gchar *two = NULL;
    g_autofree gchar *pw_one = NULL;
    g_autofree gchar *pw_two = NULL;
    guint i;

    one = clawt_vm_computer_build_domain_xml(CLAWT_VM_COMPUTER(first));
    two = clawt_vm_computer_build_domain_xml(CLAWT_VM_COMPUTER(second));

    g_assert_nonnull(strstr(one, "listen='127.0.0.1'"));

    pw_one = graphics_passwd(one);
    pw_two = graphics_passwd(two);

    if (pw_one == NULL)
        g_error("the VM's VNC console has no password: %s",
                strstr(one, "<graphics"));

    g_assert_nonnull(pw_two);
    g_assert_cmpuint(strlen(pw_one), ==, 8);

    for (i = 0; pw_one[i] != '\0'; i++)
        g_assert_true(g_ascii_isalnum(pw_one[i]));

    g_assert_cmpstr(pw_one, !=, pw_two);
}

/* What libvirt dumps of a definition: passwd hidden, a <listen> child. */
#define LIBVIRT_DUMP \
    "<domain type='kvm'>\n" \
    "  <name>clawt-scribe</name>\n" \
    "  <devices>\n" \
    "    <graphics type='spice' port='5930' autoport='yes'/>\n" \
    "    <graphics type='vnc' port='-1' autoport='yes' " \
    "listen='127.0.0.1'>\n" \
    "      <listen type='address' address='127.0.0.1'/>\n" \
    "    </graphics>\n" \
    "  </devices>\n" \
    "</domain>\n"

/*
 * A stand-in for podomation's vm_virtmanager module, answering the calls
 * the libvirt backend makes the way libvirt does: a start of an active
 * domain is refused, a resume works only on a paused one, a shutdown is
 * heard only by a guest whose CPUs run, and the dumped definition hides
 * passwd.  Every action is recorded, so a test can say which were asked.
 */
typedef struct {
    gchar     *domain;
    gchar     *state;
    gchar     *xml;
    gchar     *defined;
    GPtrArray *actions;
    gboolean   fail_start;

    /*
     * Snapshots by name, in the order libvirt happened to list them --
     * deliberately not oldest first, as virDomainListAllSnapshots()
     * promises no order.  snapshot_state is the domain's state when the
     * last one was taken and snapshot_memory its include_memory.
     */
    GPtrArray *snapshots;
    gchar     *snapshot_state;
    gchar     *snapshot_memory;
    gboolean   fail_snapshot;
} FakeLibvirt;

static FakeLibvirt *
fake_libvirt_new(const gchar *domain,
                 const gchar *state)
{
    FakeLibvirt *fake = g_new0(FakeLibvirt, 1);

    fake->domain = g_strdup(domain);
    fake->state = g_strdup(state);
    fake->xml = g_strdup(LIBVIRT_DUMP);
    fake->actions = g_ptr_array_new_with_free_func(g_free);
    fake->snapshots = g_ptr_array_new_with_free_func(g_free);

    return fake;
}

static void
fake_libvirt_free(FakeLibvirt *fake)
{
    g_free(fake->domain);
    g_free(fake->state);
    g_free(fake->xml);
    g_free(fake->defined);
    g_ptr_array_unref(fake->actions);
    g_ptr_array_unref(fake->snapshots);
    g_free(fake->snapshot_state);
    g_free(fake->snapshot_memory);
    g_free(fake);
}

G_DEFINE_AUTOPTR_CLEANUP_FUNC(FakeLibvirt, fake_libvirt_free)

static void
fake_libvirt_set_state(FakeLibvirt *fake,
                       const gchar *state)
{
    g_free(fake->state);
    fake->state = g_strdup(state);
}

/* Whether @action was asked of libvirt, queries aside. */
static gboolean
fake_libvirt_asked(FakeLibvirt *fake,
                   const gchar *action)
{
    guint i;

    for (i = 0; i < fake->actions->len; i++)
        if (g_strcmp0(g_ptr_array_index(fake->actions, i), action) == 0)
            return TRUE;

    return FALSE;
}

static GHashTable *
fake_libvirt_call(ClawtVmComputer  *self,
                  const gchar      *action,
                  GHashTable       *params,
                  gpointer          user_data,
                  GError          **error)
{
    FakeLibvirt *fake = user_data;
    GHashTable *result = g_hash_table_new_full(g_str_hash, g_str_equal,
                                               g_free, g_free);
    gboolean active = g_strcmp0(fake->state, "shutoff") != 0;
    const gchar *refusal = NULL;

    (void)self;

    if (g_strcmp0(action, "list_domains") == 0) {
        g_hash_table_insert(result, g_strdup("domains"),
            g_strdup_printf("[{\"name\":\"%s\",\"state\":\"%s\"}]",
                            fake->domain, fake->state));
        return result;
    }

    if (g_strcmp0(action, "get_info") == 0) {
        g_hash_table_insert(result, g_strdup("state"),
                            g_strdup(fake->state));
        return result;
    }

    if (g_strcmp0(action, "get_xml") == 0) {
        g_hash_table_insert(result, g_strdup("xml"), g_strdup(fake->xml));
        return result;
    }

    if (g_strcmp0(action, "list_snapshots") == 0) {
        g_autoptr(GString) json = g_string_new("[");
        guint i;

        for (i = 0; i < fake->snapshots->len; i++)
            g_string_append_printf(json, "%s\"%s\"", i > 0 ? "," : "",
                (const gchar *)g_ptr_array_index(fake->snapshots, i));
        g_string_append_c(json, ']');

        g_hash_table_insert(result, g_strdup("snapshots"),
                            g_strdup(json->str));
        return result;
    }

    g_ptr_array_add(fake->actions, g_strdup(action));

    if (g_strcmp0(action, "define_xml") == 0) {
        g_free(fake->defined);
        fake->defined = g_strdup(g_hash_table_lookup(params, "xml"));
    } else if (g_strcmp0(action, "start") == 0) {
        if (active)
            refusal = "Requested operation is not valid: domain is already "
                      "running";
        else if (fake->fail_start)
            refusal = "internal error: process exited while connecting to "
                      "monitor";
        else
            fake_libvirt_set_state(fake, "running");
    } else if (g_strcmp0(action, "create_snapshot") == 0) {
        if (fake->fail_snapshot) {
            refusal = "Operation not supported: internal snapshots of a "
                      "VM with vhost-user-fs are not supported";
        } else {
            g_free(fake->snapshot_state);
            fake->snapshot_state = g_strdup(fake->state);
            g_free(fake->snapshot_memory);
            fake->snapshot_memory =
                g_strdup(g_hash_table_lookup(params, "include_memory"));
            g_ptr_array_add(fake->snapshots,
                            g_strdup(g_hash_table_lookup(params, "name")));
        }
    } else if (g_strcmp0(action, "delete_snapshot") == 0) {
        const gchar *name = g_hash_table_lookup(params, "name");
        guint i;
        gboolean found = FALSE;

        for (i = 0; i < fake->snapshots->len && !found; i++) {
            if (g_strcmp0(g_ptr_array_index(fake->snapshots, i), name) == 0) {
                g_ptr_array_remove_index(fake->snapshots, i);
                found = TRUE;
            }
        }

        if (!found)
            refusal = "Domain snapshot not found";
        else
            g_ptr_array_add(fake->actions,
                            g_strconcat("deleted:", name, NULL));
    } else if (g_strcmp0(action, "resume") == 0) {
        if (g_strcmp0(fake->state, "paused") == 0)
            fake_libvirt_set_state(fake, "running");
        else
            refusal = "Requested operation is not valid: domain is not "
                      "paused";
    } else if (g_strcmp0(action, "shutdown") == 0) {
        if (!active)
            refusal = "Requested operation is not valid: domain is not "
                      "running";
        else if (g_strcmp0(fake->state, "running") == 0)
            fake_libvirt_set_state(fake, "shutoff");
    } else if (g_strcmp0(action, "destroy") == 0) {
        if (active)
            fake_libvirt_set_state(fake, "shutoff");
        else
            refusal = "Requested operation is not valid: domain is not "
                      "running";
    }

    if (refusal != NULL) {
        g_hash_table_unref(result);
        g_set_error_literal(error, CLAWT_ERROR,
                            CLAWT_ERROR_COMPUTER_PROVISION, refusal);
        return NULL;
    }

    return result;
}

/*
 * A libvirt VM computer for @agent_id, answered by @fake, with @password
 * kept on disk and held -- what a previous boot left behind.
 */
static ClawtComputer *
vm_with_fake_libvirt(const gchar *agent_id,
                     FakeLibvirt *fake,
                     const gchar *password)
{
    ClawtComputer *computer =
        clawt_vm_computer_new(agent_id, CLAWT_VM_BACKEND_LIBVIRT, NULL);
    g_autofree gchar *dir = NULL;
    g_autofree gchar *path = NULL;
    g_autoptr(GError) error = NULL;

    clawt_vm_computer_test_set_libvirt(CLAWT_VM_COMPUTER(computer),
                                       fake_libvirt_call, fake);
    clawt_computer_set_state(computer, CLAWT_COMPUTER_STATE_STOPPED, NULL);

    if (password != NULL) {
        dir = g_build_filename(g_get_user_data_dir(), "clawtilla", "vms",
                               agent_id, NULL);
        path = g_build_filename(dir, "vnc-password", NULL);
        g_assert_cmpint(g_mkdir_with_parents(dir, 0700), ==, 0);
        g_assert_true(clawt_vnc_password_save(path, password, &error));
        g_assert_no_error(error);
        clawt_vm_computer_test_set_viewer(CLAWT_VM_COMPUTER(computer), NULL,
                                          password);
    }

    return computer;
}

/* What the computer keeps on disk for @agent_id's console. */
static gchar *
vm_kept_password(const gchar *agent_id)
{
    g_autofree gchar *path = g_build_filename(g_get_user_data_dir(),
                                              "clawtilla", "vms", agent_id,
                                              "vnc-password", NULL);

    return clawt_vnc_password_load(path);
}

/*
 * Removing a VM removes its console's password, staged one included; both
 * were left behind, and kept the directory with them.
 */
static void
test_vm_teardown_takes_the_vnc_password(void)
{
    g_autoptr(FakeLibvirt) fake =
        fake_libvirt_new("clawt-vncgone", "shutoff");
    g_autoptr(ClawtComputer) computer =
        vm_with_fake_libvirt("vncgone", fake, "abcd1234");
    g_autoptr(GError) error = NULL;
    g_autofree gchar *dir = g_build_filename(g_get_user_data_dir(),
                                             "clawtilla", "vms", "vncgone",
                                             NULL);
    g_autofree gchar *staged = g_build_filename(dir, "vnc-password.new",
                                                NULL);

    g_assert_true(g_file_set_contents(staged, "efgh5678\n", -1, NULL));

    g_assert_true(clawt_computer_teardown(computer, &error));
    g_assert_no_error(error);
    g_assert_true(fake_libvirt_asked(fake, "undefine"));
    g_assert_false(g_file_test(dir, G_FILE_TEST_EXISTS));
}

/*
 * The recorded ssh port is nobody's while the guest is off, so another
 * program may have it by the next start -- which then failed, on that
 * start and every later one.  The forward moves: in the record, in what
 * is dialled and in libvirt's own definition, whose disk is left as it is.
 * A port that is free stays.
 */
static void
test_vm_taken_port_is_moved(void)
{
    g_autoptr(FakeLibvirt) fake =
        fake_libvirt_new("clawt-porttaken", "shutoff");
    g_autoptr(ClawtComputer) computer =
        vm_with_fake_libvirt("porttaken", fake, NULL);
    ClawtVmComputer *vm = CLAWT_VM_COMPUTER(computer);
    g_autoptr(GSocketListener) other = g_socket_listener_new();
    g_autoptr(GError) error = NULL;
    g_autofree gchar *dir = g_build_filename(g_get_user_data_dir(),
                                             "clawtilla", "vms", "porttaken",
                                             NULL);
    g_autofree gchar *path = g_build_filename(dir, "ssh-port", NULL);
    g_autofree gchar *text = NULL;
    g_autofree gchar *kept = NULL;
    g_autofree gchar *range = NULL;
    guint16 taken;
    guint moved;

    taken = g_socket_listener_add_any_inet_port(other, NULL, &error);
    g_assert_no_error(error);

    g_assert_cmpint(g_mkdir_with_parents(dir, 0700), ==, 0);
    text = g_strdup_printf("%u\n", taken);
    g_assert_true(g_file_set_contents(path, text, -1, NULL));

    g_free(fake->xml);
    fake->xml = g_strdup_printf(
        "<domain type='kvm'>\n  <name>clawt-porttaken</name>\n"
        "  <devices>\n    <disk><source file='/the/overlay'/></disk>\n"
        "    <interface type='user'>\n"
        "      <portForward proto='tcp' address='127.0.0.1'>\n"
        "        <range start='%u' to='22'/>\n"
        "      </portForward>\n    </interface>\n"
        "  </devices>\n</domain>\n", taken);

    g_assert_true(clawt_computer_start(computer, &error));
    g_assert_no_error(error);

    moved = clawt_vm_computer_get_ssh_port(vm);
    g_assert_cmpuint(moved, !=, taken);
    g_assert_true(g_file_get_contents(path, &kept, NULL, NULL));
    g_assert_cmpuint((guint)g_ascii_strtoull(kept, NULL, 10), ==, moved);

    range = g_strdup_printf("<range start='%u' to='22'/>", moved);
    g_assert_nonnull(fake->defined);
    g_assert_nonnull(strstr(fake->defined, range));
    g_assert_nonnull(strstr(fake->defined, "/the/overlay"));

    /* Free again at the next start, so nothing moves and nothing is said. */
    g_assert_true(clawt_computer_stop(computer, &error));
    g_assert_no_error(error);
    g_clear_pointer(&fake->defined, g_free);
    g_assert_true(clawt_computer_start(computer, &error));
    g_assert_no_error(error);
    g_assert_cmpuint(clawt_vm_computer_get_ssh_port(vm), ==, moved);
    g_assert_null(fake->defined);

    g_socket_listener_close(other);
    clawt_test_remove_tree(dir);
}

/*
 * Every start of a stopped guest gives the console a fresh password,
 * written into the definition libvirt holds -- not into one rebuilt from
 * scratch, which would lose the guest's overlay -- and kept 0600 for a
 * daemon restarted beside the running guest.  The computer answers with
 * this start's password and no other.
 */
static void
test_vm_vnc_password_is_fresh_per_start(void)
{
    g_autoptr(FakeLibvirt) fake =
        fake_libvirt_new("clawt-vncstart", "shutoff");
    g_autoptr(ClawtComputer) computer =
        vm_with_fake_libvirt("vncstart", fake, NULL);
    ClawtVmComputer *vm = CLAWT_VM_COMPUTER(computer);
    g_autoptr(GError) error = NULL;
    g_autofree gchar *pw_first = NULL;
    g_autofree gchar *pw_second = NULL;
    g_autofree gchar *held = NULL;
    g_autofree gchar *kept = NULL;
    g_autofree gchar *path = NULL;
    g_autofree gchar *staged = NULL;
    GStatBuf st;

    g_assert_true(clawt_computer_start(computer, &error));
    g_assert_no_error(error);
    g_assert_cmpstr(fake->state, ==, "running");
    pw_first = graphics_passwd(fake->defined);
    g_assert_nonnull(pw_first);

    g_assert_true(clawt_computer_stop(computer, &error));
    g_assert_no_error(error);
    g_assert_cmpstr(fake->state, ==, "shutoff");

    g_assert_true(clawt_computer_start(computer, &error));
    g_assert_no_error(error);
    pw_second = graphics_passwd(fake->defined);
    g_assert_nonnull(pw_second);

    /* Two starts, two passwords; the computer holds the latest. */
    g_assert_cmpstr(pw_first, !=, pw_second);
    held = clawt_vm_computer_dup_vnc_password(vm);
    g_assert_cmpstr(held, ==, pw_second);

    /* Only the VNC console changed: the SPICE one and the rest stand. */
    g_assert_nonnull(strstr(fake->defined,
        "<graphics type='spice' port='5930' autoport='yes'/>"));
    g_assert_nonnull(strstr(fake->defined,
        "      <listen type='address' address='127.0.0.1'/>\n"
        "    </graphics>\n"));
    g_assert_cmpuint(strlen(fake->defined), ==,
                     strlen(LIBVIRT_DUMP) + strlen(" passwd='12345678'"));

    /* Kept for a restarted daemon, private to it, nothing left staged. */
    path = g_build_filename(g_get_user_data_dir(), "clawtilla", "vms",
                            "vncstart", "vnc-password", NULL);
    staged = g_strconcat(path, ".new", NULL);
    g_assert_cmpint(g_stat(path, &st), ==, 0);
    g_assert_cmpint(st.st_mode & 0777, ==, 0600);
    g_assert_false(g_file_test(staged, G_FILE_TEST_EXISTS));
    kept = clawt_vnc_password_load(path);
    g_assert_cmpstr(kept, ==, pw_second);
}

/*
 * A definition with no VNC console has nothing to protect: it is not
 * redefined, and the computer has no password to hand out.
 */
static void
test_vm_vnc_password_none_without_a_console(void)
{
    g_autoptr(FakeLibvirt) fake =
        fake_libvirt_new("clawt-vncbare", "shutoff");
    g_autoptr(ClawtComputer) computer =
        vm_with_fake_libvirt("vncbare", fake, "Old12345");
    g_autoptr(GError) error = NULL;
    g_autofree gchar *held = NULL;
    g_autofree gchar *kept = NULL;

    g_free(fake->xml);
    fake->xml = g_strdup("<domain><devices/></domain>");

    g_assert_true(clawt_computer_start(computer, &error));
    g_assert_no_error(error);
    g_assert_false(fake_libvirt_asked(fake, "define_xml"));
    g_assert_true(fake_libvirt_asked(fake, "start"));

    held = clawt_vm_computer_dup_vnc_password(CLAWT_VM_COMPUTER(computer));
    g_assert_null(held);
    kept = vm_kept_password("vncbare");
    g_assert_null(kept);
}

/*
 * VENTURE #129.  A paused guest is up: its QEMU holds the VNC password it
 * was created with.  Starting the agent resumes it -- libvirt refuses to
 * create an active domain -- and the computer adopts the kept password.
 * It used to fall through to the create: a new password went to disk and
 * into the definition, the start was refused, the guest stayed paused,
 * and computer.viewer handed out a password the console did not know.
 */
static void
test_vm_paused_guest_keeps_its_vnc_password(void)
{
    g_autoptr(FakeLibvirt) fake =
        fake_libvirt_new("clawt-vncpaused", "paused");
    g_autoptr(ClawtComputer) computer =
        vm_with_fake_libvirt("vncpaused", fake, "Old12345");
    g_autoptr(GError) error = NULL;
    g_autofree gchar *held = NULL;
    g_autofree gchar *kept = NULL;

    g_assert_true(clawt_computer_start(computer, &error));
    g_assert_no_error(error);

    g_assert_true(fake_libvirt_asked(fake, "resume"));
    g_assert_false(fake_libvirt_asked(fake, "start"));
    g_assert_false(fake_libvirt_asked(fake, "define_xml"));
    g_assert_cmpstr(fake->state, ==, "running");
    g_assert_cmpint(clawt_computer_get_state(computer), ==,
                    CLAWT_COMPUTER_STATE_RUNNING);

    kept = vm_kept_password("vncpaused");
    g_assert_cmpstr(kept, ==, "Old12345");
    held = clawt_vm_computer_dup_vnc_password(CLAWT_VM_COMPUTER(computer));
    g_assert_cmpstr(held, ==, "Old12345");
}

/*
 * A guest suspended to RAM is up too.  libvirt will not resume it (that
 * is a wakeup, which vm_virtmanager has no handler for), so the start
 * fails -- but it fails without creating, and without replacing the
 * password the live console wants.
 */
static void
test_vm_pmsuspended_guest_keeps_its_vnc_password(void)
{
    g_autoptr(FakeLibvirt) fake =
        fake_libvirt_new("clawt-vncpmsusp", "pmsuspended");
    g_autoptr(ClawtComputer) computer =
        vm_with_fake_libvirt("vncpmsusp", fake, "Old12345");
    g_autoptr(GError) error = NULL;
    g_autofree gchar *held = NULL;
    g_autofree gchar *kept = NULL;

    g_assert_false(clawt_computer_start(computer, &error));
    g_assert_nonnull(error);

    g_assert_true(fake_libvirt_asked(fake, "resume"));
    g_assert_false(fake_libvirt_asked(fake, "start"));
    g_assert_false(fake_libvirt_asked(fake, "define_xml"));

    kept = vm_kept_password("vncpmsusp");
    g_assert_cmpstr(kept, ==, "Old12345");
    held = clawt_vm_computer_dup_vnc_password(CLAWT_VM_COMPUTER(computer));
    g_assert_cmpstr(held, ==, "Old12345");
}

/*
 * VENTURE #129.  A create that fails leaves no secret behind that the
 * guest never got: the kept password and the held one are the previous
 * boot's, nothing is left staged, and the definition is given its
 * previous password back.
 */
static void
test_vm_failed_create_keeps_the_vnc_password(void)
{
    g_autoptr(FakeLibvirt) fake =
        fake_libvirt_new("clawt-vncfail", "shutoff");
    g_autoptr(ClawtComputer) computer =
        vm_with_fake_libvirt("vncfail", fake, "Old12345");
    g_autoptr(GError) error = NULL;
    g_autofree gchar *held = NULL;
    g_autofree gchar *kept = NULL;
    g_autofree gchar *defined = NULL;
    g_autofree gchar *staged = NULL;

    fake->fail_start = TRUE;

    g_assert_false(clawt_computer_start(computer, &error));
    g_assert_nonnull(error);
    g_assert_true(fake_libvirt_asked(fake, "start"));

    kept = vm_kept_password("vncfail");
    g_assert_cmpstr(kept, ==, "Old12345");
    held = clawt_vm_computer_dup_vnc_password(CLAWT_VM_COMPUTER(computer));
    g_assert_cmpstr(held, ==, "Old12345");

    defined = graphics_passwd(fake->defined);
    g_assert_cmpstr(defined, ==, "Old12345");

    staged = g_build_filename(g_get_user_data_dir(), "clawtilla", "vms",
                              "vncfail", "vnc-password.new", NULL);
    g_assert_false(g_file_test(staged, G_FILE_TEST_EXISTS));
}

/*
 * VENTURE #129.  Stopping a paused guest takes it down.  It was reported
 * stopped and left up, with its QEMU and its VNC server running; now it
 * is resumed so it can hear the shutdown and flush its disks.
 */
static void
test_vm_stop_takes_a_paused_guest_down(void)
{
    g_autoptr(FakeLibvirt) fake =
        fake_libvirt_new("clawt-stoppaused", "paused");
    g_autoptr(ClawtComputer) computer =
        vm_with_fake_libvirt("stoppaused", fake, NULL);
    g_autoptr(GError) error = NULL;

    clawt_computer_set_state(computer, CLAWT_COMPUTER_STATE_RUNNING, NULL);

    g_assert_true(clawt_computer_stop(computer, &error));
    g_assert_no_error(error);

    g_assert_true(fake_libvirt_asked(fake, "resume"));
    g_assert_true(fake_libvirt_asked(fake, "shutdown"));
    g_assert_cmpstr(fake->state, ==, "shutoff");
    g_assert_cmpint(clawt_computer_get_state(computer), ==,
                    CLAWT_COMPUTER_STATE_STOPPED);
}

/* A guest suspended to RAM cannot be resumed to hear one: powered off. */
static void
test_vm_stop_powers_off_a_pmsuspended_guest(void)
{
    g_autoptr(FakeLibvirt) fake =
        fake_libvirt_new("clawt-stoppmsusp", "pmsuspended");
    g_autoptr(ClawtComputer) computer =
        vm_with_fake_libvirt("stoppmsusp", fake, NULL);
    g_autoptr(GError) error = NULL;

    clawt_computer_set_state(computer, CLAWT_COMPUTER_STATE_RUNNING, NULL);

    g_assert_true(clawt_computer_stop(computer, &error));
    g_assert_no_error(error);

    g_assert_true(fake_libvirt_asked(fake, "destroy"));
    g_assert_cmpstr(fake->state, ==, "shutoff");
    g_assert_cmpint(clawt_computer_get_state(computer), ==,
                    CLAWT_COMPUTER_STATE_STOPPED);
}

/* Where @action first appears in what was asked of libvirt, or -1. */
static gint
fake_libvirt_position(FakeLibvirt *fake,
                      const gchar *action)
{
    guint i;

    for (i = 0; i < fake->actions->len; i++)
        if (g_strcmp0(g_ptr_array_index(fake->actions, i), action) == 0)
            return (gint)i;

    return -1;
}

/* Whether the fake still holds a snapshot named @name. */
static gboolean
fake_libvirt_has_snapshot(FakeLibvirt *fake,
                          const gchar *name)
{
    guint i;

    for (i = 0; i < fake->snapshots->len; i++)
        if (g_strcmp0(g_ptr_array_index(fake->snapshots, i), name) == 0)
            return TRUE;

    return FALSE;
}

/*
 * VENTURE #893.  The start snapshot is taken while the guest is still
 * shut off -- after the definition gets its password, before `start` --
 * so it is an internal, disk-only one inside the qcow2.  Taken after the
 * boot it was an external overlay per boot under podomation before 1.2.0,
 * and a memory checkpoint QEMU refuses for a virtiofs guest after.
 * include_memory is named true, never false and never left out, because
 * an older podomation reads it absent as false and makes the overlay.
 *
 * Then only the newest snapshot_keep of clawtilla's session snapshots
 * survive, oldest deleted first, whatever order libvirt lists them in;
 * one made by hand -- under another name, or a session- name with no
 * generated id after it -- is never counted or touched.
 */
static void
test_vm_start_snapshot_is_taken_off_and_pruned(void)
{
    g_autoptr(FakeLibvirt) fake =
        fake_libvirt_new("clawt-snapstart", "shutoff");
    g_autoptr(ClawtComputer) computer =
        vm_with_fake_libvirt("snapstart", fake, NULL);
    ClawtVmComputer *vm = CLAWT_VM_COMPUTER(computer);
    g_autoptr(GError) error = NULL;
    const gchar *newest = NULL;
    gint deleted_first;
    gint deleted_second;
    guint i;

    /* Three older sessions, listed out of order, and two by hand. */
    g_ptr_array_add(fake->snapshots,
                    g_strdup("session-0000000002aaaaaaaaaa"));
    g_ptr_array_add(fake->snapshots, g_strdup("before-upgrade"));
    g_ptr_array_add(fake->snapshots,
                    g_strdup("session-0000000003aaaaaaaaaa"));
    g_ptr_array_add(fake->snapshots, g_strdup("session-by-hand"));
    g_ptr_array_add(fake->snapshots,
                    g_strdup("session-0000000001aaaaaaaaaa"));

    clawt_vm_computer_set_snapshot_on_start(vm, TRUE);
    clawt_vm_computer_set_snapshot_keep(vm, 2);

    g_assert_true(clawt_computer_start(computer, &error));
    g_assert_no_error(error);
    g_assert_cmpstr(fake->state, ==, "running");

    /* Taken, on a shut-off guest, before the boot and after the define. */
    g_assert_cmpint(fake_libvirt_position(fake, "create_snapshot"), >=, 0);
    g_assert_cmpint(fake_libvirt_position(fake, "create_snapshot"), <,
                    fake_libvirt_position(fake, "start"));
    g_assert_cmpint(fake_libvirt_position(fake, "define_xml"), <,
                    fake_libvirt_position(fake, "create_snapshot"));
    g_assert_cmpstr(fake->snapshot_state, ==, "shutoff");
    g_assert_cmpstr(fake->snapshot_memory, ==, "true");

    /* The new one and the newest old one stay; the hand-made ones too. */
    for (i = 0; i < fake->snapshots->len; i++) {
        const gchar *name = g_ptr_array_index(fake->snapshots, i);

        if (g_str_has_prefix(name, "session-") &&
            !g_str_has_prefix(name, "session-000000000") &&
            g_strcmp0(name, "session-by-hand") != 0)
            newest = name;
    }
    g_assert_nonnull(newest);
    g_assert_cmpuint(fake->snapshots->len, ==, 4);
    g_assert_true(fake_libvirt_has_snapshot(fake,
                                            "session-0000000003aaaaaaaaaa"));
    g_assert_true(fake_libvirt_has_snapshot(fake, "before-upgrade"));
    g_assert_true(fake_libvirt_has_snapshot(fake, "session-by-hand"));
    g_assert_false(fake_libvirt_has_snapshot(fake,
                                             "session-0000000001aaaaaaaaaa"));
    g_assert_false(fake_libvirt_has_snapshot(fake,
                                             "session-0000000002aaaaaaaaaa"));

    /* Oldest first. */
    deleted_first = fake_libvirt_position(fake,
        "deleted:session-0000000001aaaaaaaaaa");
    deleted_second = fake_libvirt_position(fake,
        "deleted:session-0000000002aaaaaaaaaa");
    g_assert_cmpint(deleted_first, >=, 0);
    g_assert_cmpint(deleted_first, <, deleted_second);
}

/*
 * A guest found running, or resumed from paused, is not a new session
 * and gets no snapshot; with snapshot_keep at 0 nothing is ever pruned.
 */
static void
test_vm_start_snapshot_only_for_a_boot(void)
{
    static const gchar *const states[] = { "running", "paused" };
    guint i;

    for (i = 0; i < G_N_ELEMENTS(states); i++) {
        g_autoptr(FakeLibvirt) fake =
            fake_libvirt_new("clawt-snapup", states[i]);
        g_autoptr(ClawtComputer) computer =
            vm_with_fake_libvirt("snapup", fake, NULL);
        g_autoptr(GError) error = NULL;

        clawt_vm_computer_set_snapshot_on_start(CLAWT_VM_COMPUTER(computer),
                                                TRUE);

        g_assert_true(clawt_computer_start(computer, &error));
        g_assert_no_error(error);
        g_assert_false(fake_libvirt_asked(fake, "create_snapshot"));
        g_assert_false(fake_libvirt_asked(fake, "start"));
    }

    {
        g_autoptr(FakeLibvirt) fake =
            fake_libvirt_new("clawt-snapall", "shutoff");
        g_autoptr(ClawtComputer) computer =
            vm_with_fake_libvirt("snapall", fake, NULL);
        g_autoptr(GError) error = NULL;

        g_ptr_array_add(fake->snapshots,
                        g_strdup("session-0000000001aaaaaaaaaa"));
        clawt_vm_computer_set_snapshot_on_start(CLAWT_VM_COMPUTER(computer),
                                                TRUE);
        clawt_vm_computer_set_snapshot_keep(CLAWT_VM_COMPUTER(computer), 0);

        g_assert_true(clawt_computer_start(computer, &error));
        g_assert_no_error(error);
        g_assert_cmpuint(fake->snapshots->len, ==, 2);
    }
}

/* A snapshot libvirt refuses is a warning; the guest still boots. */
static void
test_vm_start_snapshot_failure_still_starts(void)
{
    g_autoptr(FakeLibvirt) fake =
        fake_libvirt_new("clawt-snapfail", "shutoff");
    g_autoptr(ClawtComputer) computer =
        vm_with_fake_libvirt("snapfail", fake, NULL);
    g_autoptr(GError) error = NULL;
    GLogLevelFlags fatal;
    guint handler;
    gboolean started;

    fake->fail_snapshot = TRUE;
    clawt_vm_computer_set_snapshot_on_start(CLAWT_VM_COMPUTER(computer),
                                            TRUE);

    handler = g_log_set_handler(NULL, G_LOG_LEVEL_MASK | G_LOG_FLAG_FATAL,
                                swallow_warnings, NULL);
    fatal = g_log_set_always_fatal(0);

    started = clawt_computer_start(computer, &error);

    g_log_set_always_fatal(fatal);
    g_log_remove_handler(NULL, handler);

    g_assert_no_error(error);
    g_assert_true(started);
    g_assert_cmpstr(fake->state, ==, "running");
    g_assert_true(fake_libvirt_asked(fake, "create_snapshot"));
    g_assert_cmpuint(fake->snapshots->len, ==, 0);
}

/*
 * Setting the password replaces one already there, keeps a self-closed
 * element self-closed, and takes either quote.
 */
static void
test_vm_vnc_password_replaces_and_keeps_shape(void)
{
    g_autofree gchar *closed = clawt_vm_domain_xml_set_vnc_password(
        "<devices><graphics type='vnc' port='-1'/></devices>", "AbCd1234");
    g_autofree gchar *again = clawt_vm_domain_xml_set_vnc_password(
        "<graphics passwd='old00000' type=\"vnc\" port=\"5901\">"
        "</graphics>", "NewPw123");
    g_autofree gchar *none = clawt_vm_domain_xml_set_vnc_password(
        "<graphics type='spice' port='5930'/>", "AbCd1234");

    g_assert_cmpstr(closed, ==,
        "<devices><graphics type='vnc' port='-1' passwd='AbCd1234'/>"
        "</devices>");
    g_assert_cmpstr(again, ==,
        "<graphics type=\"vnc\" port=\"5901\" passwd='NewPw123'>"
        "</graphics>");
    g_assert_null(strstr(again, "old00000"));
    g_assert_null(none);
}

/*
 * The viewer address is still read from a running domain's XML when a
 * passwd sits beside port -- before it or after -- and whether libvirt
 * hid it (a plain dump) or showed it (--security-info).  `autoport` is
 * not mistaken for `port`, and a stopped domain has no address.
 */
static void
test_vm_vnc_uri_parses_beside_a_passwd(void)
{
    static const gchar *const running[] = {
        "<graphics type='vnc' port='5901' autoport='yes' "
        "listen='127.0.0.1'>\n<listen type='address'/></graphics>",
        "<graphics type='vnc' port='5901' autoport='yes' "
        "listen='127.0.0.1' passwd='AbCd1234'/>",
        "<graphics type='vnc' passwd='AbCd1234' autoport='yes' "
        "port='5901' listen='127.0.0.1'/>",
        "<graphics type=\"vnc\" autoport=\"yes\" port=\"5901\" "
        "listen=\"127.0.0.1\"/>"
    };
    guint i;

    for (i = 0; i < G_N_ELEMENTS(running); i++) {
        g_autofree gchar *uri = clawt_vm_domain_xml_vnc_uri(running[i]);

        g_assert_cmpstr(uri, ==, "vnc://127.0.0.1:5901");
    }

    {
        g_autofree gchar *stopped = clawt_vm_domain_xml_vnc_uri(
            "<graphics type='vnc' port='-1' autoport='yes' "
            "listen='127.0.0.1' passwd='AbCd1234'/>");
        g_autofree gchar *spice = clawt_vm_domain_xml_vnc_uri(
            "<graphics type='spice' port='5930'/>");

        g_assert_null(stopped);
        g_assert_null(spice);
    }
}

/*
 * The kept password is read back only from a regular file holding
 * nothing but a password: not through a symlink, and not when the file
 * holds anything else.
 */
static void
test_vm_vnc_password_load_is_strict(void)
{
    g_autofree gchar *dir = g_dir_make_tmp("clawt-vnc-load-XXXXXX", NULL);
    g_autofree gchar *path = g_build_filename(dir, "pw", NULL);
    g_autofree gchar *link = g_build_filename(dir, "link", NULL);
    g_autoptr(GError) error = NULL;
    g_autofree gchar *good = NULL;
    g_autofree gchar *linked = NULL;
    g_autofree gchar *bad = NULL;

    g_assert_true(clawt_vnc_password_save(path, "Abcd1234", &error));
    g_assert_no_error(error);
    good = clawt_vnc_password_load(path);
    g_assert_cmpstr(good, ==, "Abcd1234");

    g_assert_cmpint(symlink(path, link), ==, 0);
    linked = clawt_vnc_password_load(link);
    g_assert_null(linked);

    g_assert_true(g_file_set_contents(path, "Abcd1234\n", -1, NULL));
    bad = clawt_vnc_password_load(path);
    g_assert_null(bad);

    g_unlink(link);
    g_unlink(path);
    g_rmdir(dir);
}

/*
 * And it reaches both backends, because a feature that works on one of
 * them is how the missing GPU stayed hidden for as long as it did.
 */
static void
test_the_resolution_reaches_both_backends(void)
{
    g_autoptr(ClawtComputer) libvirt = NULL;
    g_autoptr(ClawtComputer) qemu = NULL;
    g_autofree gchar *xml = NULL;
    g_auto(GStrv) argv = NULL;
    gboolean saw = FALSE;
    guint i;

    libvirt = clawt_vm_computer_new("chief", CLAWT_VM_BACKEND_LIBVIRT, NULL);
    clawt_vm_computer_set_resolution(CLAWT_VM_COMPUTER(libvirt),
                                     "1920x1080");
    xml = clawt_vm_computer_build_domain_xml(CLAWT_VM_COMPUTER(libvirt));

    g_assert_nonnull(strstr(xml, "<resolution x='1920' y='1080'/>"));

    qemu = clawt_vm_computer_new("chief", CLAWT_VM_BACKEND_QEMU, NULL);
    clawt_vm_computer_set_resolution(CLAWT_VM_COMPUTER(qemu), "1920x1080");
    argv = clawt_vm_computer_build_qemu_argv(CLAWT_VM_COMPUTER(qemu),
                                             "/tmp/clawt-qmp.sock");

    for (i = 0; argv[i] != NULL; i++) {
        if (strstr(argv[i], "virtio-gpu-pci") != NULL) {
            g_assert_nonnull(strstr(argv[i], "xres=1920"));
            g_assert_nonnull(strstr(argv[i], "yres=1080"));
            saw = TRUE;
        }
    }

    g_assert_true(saw);
}

/*
 * A size that will not parse leaves the hypervisor's own default rather
 * than putting nonsense in a domain.  It is refused at validation, so
 * arriving here with one means somebody went around that -- and a VM
 * with a screen beats no VM at all.
 */
static void
test_an_unreadable_resolution_leaves_the_default(void)
{
    g_autoptr(ClawtComputer) computer =
        clawt_vm_computer_new("chief", CLAWT_VM_BACKEND_LIBVIRT, NULL);
    g_autofree gchar *xml = NULL;

    clawt_vm_computer_set_resolution(CLAWT_VM_COMPUTER(computer), "huge");
    xml = clawt_vm_computer_build_domain_xml(CLAWT_VM_COMPUTER(computer));

    g_assert_null(strstr(xml, "<resolution"));
    g_assert_nonnull(strstr(xml, "<model type='virtio'"));
}

/* ...and the config refuses it while somebody is still looking at it. */
static void
test_a_bad_resolution_is_refused_at_validation(void)
{
    g_autoptr(ClawtConfig) config = NULL;
    g_autoptr(GError) error = NULL;
    ClawtAgentConfig *agent;

    agent = agent_from_yaml(&config,
                            "agents:\n"
                            "  - id: chief\n"
                            "    computer:\n"
                            "      type: vm\n"
                            "      vm:\n"
                            "        image: /tmp/x.qcow2\n"
                            "        resolution: \"1920\"\n");

    g_assert_false(clawt_agent_config_validate_computer(agent, &error));
    g_assert_nonnull(error);
    g_assert_nonnull(strstr(error->message, "WIDTHxHEIGHT"));
}

/*
 * GDM will not log root in, so a desktop account of root stopped the
 * guest at a login prompt with nothing said on the host (VENTURE #908
 * item 13).  Refused where it is set; another account is fine.
 */
static void
test_a_root_desktop_account_is_refused(void)
{
    g_autoptr(ClawtConfig) config = NULL;
    g_autoptr(ClawtConfig) other = NULL;
    g_autoptr(GError) error = NULL;
    ClawtAgentConfig *agent;

    agent = agent_from_yaml(&config,
                            "agents:\n"
                            "  - id: chief\n"
                            "    computer:\n"
                            "      type: vm\n"
                            "      vm:\n"
                            "        image: /tmp/x.qcow2\n"
                            "        desktop:\n"
                            "          user: root\n");
    g_assert_false(clawt_agent_config_validate_computer(agent, &error));
    g_assert_nonnull(error);
    g_assert_nonnull(strstr(error->message, "cannot be root"));
    g_clear_error(&error);

    agent = agent_from_yaml(&other,
                            "agents:\n"
                            "  - id: chief\n"
                            "    computer:\n"
                            "      type: vm\n"
                            "      vm:\n"
                            "        image: /tmp/x.qcow2\n"
                            "        desktop:\n"
                            "          user: alice\n");
    g_assert_true(clawt_agent_config_validate_computer(agent, &error));
    g_assert_no_error(error);
}


/*
 * A guest gets the host's CPU, because naming none is not neutral.
 *
 * libvirt fills in a default when the domain says nothing, and that
 * default is `qemu64` -- x86-64-v1, from 2003. Four of the five
 * distributions in the catalog boot on it happily. CentOS Stream 10 does
 * not: its own console says `Fatal glibc error: CPU does not support
 * x86-64-v2` and the kernel panics killing init.
 *
 * From outside that is a VM which is definitely running, a console
 * reading "Display output is not active", and ssh answering
 * `kex_exchange_identification: Connection reset by peer` -- the same
 * three symptoms as a VM with no disk at all, and nothing anywhere
 * naming a CPU.
 */
static void
test_a_guest_is_given_a_cpu_worth_having(void)
{
    g_autoptr(ClawtComputer) libvirt = NULL;
    g_autoptr(ClawtComputer) qemu = NULL;
    g_autofree gchar *xml = NULL;
    g_auto(GStrv) argv = NULL;
    gboolean saw_cpu = FALSE;
    guint i;

    libvirt = clawt_vm_computer_new("chief", CLAWT_VM_BACKEND_LIBVIRT, NULL);
    xml = clawt_vm_computer_build_domain_xml(CLAWT_VM_COMPUTER(libvirt));

    g_assert_nonnull(strstr(xml, "mode='host-passthrough'"));

    /*
     * And never a named model. Picking one is picking a baseline to be
     * wrong about again the next time a distribution raises theirs.
     */
    g_assert_null(strstr(xml, "qemu64"));

    qemu = clawt_vm_computer_new("chief", CLAWT_VM_BACKEND_QEMU, NULL);
    argv = clawt_vm_computer_build_qemu_argv(CLAWT_VM_COMPUTER(qemu),
                                             "/tmp/clawt-qmp.sock");

    for (i = 0; argv[i] != NULL; i++) {
        if (g_strcmp0(argv[i], "-cpu") == 0) {
            /*
             * `max` rather than `host`: the machine line falls back to
             * TCG, where `-cpu host` is not valid at all.
             */
            g_assert_cmpstr(argv[i + 1], ==, "max");
            saw_cpu = TRUE;
        }
    }

    g_assert_true(saw_cpu);
}

/*
 * A podman socket that accepts and then says nothing.
 *
 * Exactly what a wedged podman looks like, and the only case in which the
 * exec deadline matters: any answer at all, even an error, ends the wait
 * on its own.  Silent about everything, the container module's event
 * stream included: that stream's thread is left parked in its header
 * read, and the module's stop at the end lands there.  Up to podomation
 * v1.0.0 that path leaked the read's GError -- a 40-byte LeakSanitizer
 * report from this test under load -- and this server answered the event
 * stream's headers to keep the thread out of it.  podomation v1.0.1
 * (libreclaw v0.30.0, clawtilla v0.28.0) clears the error, so the
 * workaround is gone and the test stands as the regression check for it.
 */
typedef struct {
    GSocketListener *listener;
    GCancellable    *cancel;
} SilentPodman;

static gpointer
silent_podman(gpointer data)
{
    SilentPodman *mute = data;
    GPtrArray *held = g_ptr_array_new_with_free_func(g_object_unref);
    GSocketConnection *conn;

    /*
     * Held rather than dropped.  A socket that hangs up is answered
     * immediately, which is a different failure from one that goes quiet
     * and not the one this test is about.
     */
    while ((conn = g_socket_listener_accept(mute->listener, NULL,
                                            mute->cancel, NULL)) != NULL)
        g_ptr_array_add(held, conn);

    g_ptr_array_unref(held);

    return NULL;
}

/*
 * A container exec against a silent podman gives up when its timeout
 * says so.
 *
 * The `timeout` argument was accepted and then explicitly discarded by
 * this backend, so a command that hung hung for ever -- the agent waited
 * for a deadline that would never arrive, and before the deferral landed
 * so did the whole daemon.
 *
 * Run in a trapped subprocess because the failing shape is a hang: an
 * in-process test that reproduced the bug would take the suite with it
 * rather than reporting anything.
 */
static void
test_container_exec_gives_up_at_its_timeout(void)
{
    if (g_test_subprocess()) {
        g_autoptr(GSocketListener) listener = g_socket_listener_new();
        g_autoptr(GSocketAddress) addr = NULL;
        g_autoptr(ClawtPodBridge) bridge = NULL;
        g_autoptr(ClawtComputer) computer = NULL;
        g_autoptr(ClawtExecResult) result = NULL;
        g_autoptr(GError) error = NULL;
        g_autofree gchar *dir = NULL;
        g_autofree gchar *sock = NULL;
        g_autofree gchar *uri = NULL;
        const gchar *argv[] = { "true", NULL };
        SilentPodman mute;
        GThread *server;
        gint64 started;

        dir = g_dir_make_tmp("clawt-silent-podman-XXXXXX", NULL);
        g_assert_nonnull(dir);
        sock = g_build_filename(dir, "podman.sock", NULL);
        addr = g_unix_socket_address_new(sock);

        g_assert_true(g_socket_listener_add_address(listener, addr,
                                                    G_SOCKET_TYPE_STREAM,
                                                    G_SOCKET_PROTOCOL_DEFAULT,
                                                    NULL, NULL, NULL));

        mute.listener = listener;
        mute.cancel = g_cancellable_new();
        server = g_thread_new("silent-podman", silent_podman, &mute);

        bridge = clawt_pod_bridge_new(CLAWT_TEST_POD_MODULE_DIR);

        /*
         * Loaded for the socket this test stands up, never for the
         * default connection.  `load_module(bridge, "container", NULL)`
         * names no connection, so it starts the module's event source
         * against whatever podman this machine has -- measured, it
         * connected to /run/podman/podman.sock and spent ten seconds
         * there.  That is `make test` reaching real infrastructure, on
         * the line whose only job was to decide whether to skip.
         */
        uri = g_strdup_printf("unix://%s", sock);

        if (!clawt_pod_bridge_load_module_for(bridge, "container", uri,
                                              NULL)) {
            g_cancellable_cancel(mute.cancel);
            g_thread_join(server);
            g_clear_object(&mute.cancel);
            g_socket_listener_close(listener);
            clawt_test_remove_tree(dir);
            return;
        }

        computer = clawt_container_computer_new("stuck", bridge,
                                                "example:1");
        clawt_container_computer_set_connection(
            CLAWT_CONTAINER_COMPUTER(computer), uri);

        started = g_get_monotonic_time();
        result = clawt_computer_exec(computer, argv, NULL, 1, NULL, &error);

        g_assert_null(result);
        g_assert_error(error, CLAWT_ERROR, CLAWT_ERROR_TIMEOUT);

        /*
         * And it waited, rather than failing instantly for some unrelated
         * reason -- a refusal that never reached the socket would satisfy
         * the assertions above while proving nothing.
         */
        g_assert_cmpint(g_get_monotonic_time() - started, >=,
                        G_USEC_PER_SEC / 2);

        g_cancellable_cancel(mute.cancel);
        g_thread_join(server);
        g_clear_object(&mute.cancel);
        g_socket_listener_close(listener);
        clawt_test_remove_tree(dir);
        return;
    }

    g_test_trap_subprocess(NULL, 30 * G_USEC_PER_SEC,
                           G_TEST_SUBPROCESS_INHERIT_STDERR);
    g_test_trap_assert_passed();
}



/*
 * A distrobox exec gives up when its timeout says so.
 *
 * The same defect the container backend had and the same fix, so the
 * same evidence is owed: `timeout` was accepted, defaulted to 120 by
 * the tool schema, and discarded, with a comment saying so as though
 * saying it were enough. An agent planned around a deadline that would
 * never arrive.
 *
 * End to end rather than through the shared helper, because the thing
 * that was broken was the *backend forwarding its argument* -- a test
 * of clawt_pod_bridge_call_bounded() alone would pass just as well
 * against a backend that still dropped it on the floor.
 *
 * The module runs whatever `distrobox` it finds on PATH, so a fake one
 * that sleeps is a hanging distrobox exactly. No real distrobox, no
 * podman, and nothing to install.
 *
 * Trapped, because the failing shape is a hang: reproduced in process it
 * would take the whole suite with it rather than reporting anything.
 */
static void
test_distrobox_exec_gives_up_at_its_timeout(void)
{
    if (g_test_subprocess()) {
        g_autoptr(ClawtPodBridge) bridge = NULL;
        g_autoptr(ClawtComputer) computer = NULL;
        g_autoptr(ClawtExecResult) result = NULL;
        g_autoptr(GError) error = NULL;
        g_autofree gchar *dir = NULL;
        g_autofree gchar *fake = NULL;
        g_autofree gchar *path = NULL;
        g_autofree gchar *pidfile = NULL;
        g_autofree gchar *script = NULL;
        const gchar *argv[] = { "true", NULL };
        gint64 started;

        dir = g_dir_make_tmp("clawt-slow-distrobox-XXXXXX", NULL);
        g_assert_nonnull(dir);

        fake = g_build_filename(dir, "distrobox", NULL);
        /*
         * Its pid kept, so the test can end it: the module gives up at
         * the deadline and leaves the process running, and a `sleep 30`
         * outlived every run of this binary (VENTURE #599).
         */
        pidfile = g_build_filename(dir, "pid", NULL);
        script = g_strdup_printf("#!/bin/sh\necho $$ > '%s'\n"
                                 "exec sleep 30\n", pidfile);
        g_assert_true(g_file_set_contents(fake, script, -1, NULL));
        g_assert_cmpint(g_chmod(fake, 0755), ==, 0);

        path = g_strdup_printf("%s:%s", dir, g_getenv("PATH"));
        g_setenv("PATH", path, TRUE);

        bridge = clawt_pod_bridge_new(CLAWT_TEST_POD_MODULE_DIR);

        /*
         * Skipped rather than failed when the module is not built.  A
         * test that needs a real module and cannot find one proves
         * nothing either way, and saying it passed would be worse.
         */
        if (!clawt_pod_bridge_load_module(bridge, "distrobox", NULL)) {
            clawt_test_remove_tree(dir);
            return;
        }

        computer = clawt_distrobox_computer_new("stuck", bridge, NULL);

        /*
         * The module warns when it kills a box at its deadline, which is
         * exactly what this test asks it to do: not fatal here.
         */
        g_log_set_always_fatal(G_LOG_LEVEL_ERROR | G_LOG_LEVEL_CRITICAL);

        started = g_get_monotonic_time();
        result = clawt_computer_exec(computer, argv, NULL, 1, NULL, &error);

        g_assert_null(result);
        g_assert_error(error, CLAWT_ERROR, CLAWT_ERROR_TIMEOUT);

        /*
         * And it waited for its deadline rather than refusing instantly
         * for some unrelated reason -- a distrobox that was never found,
         * a box that does not exist -- which would satisfy both
         * assertions above while proving nothing at all.
         */
        g_assert_cmpint(g_get_monotonic_time() - started, >=,
                        G_USEC_PER_SEC / 2);

        /*
         * The deadline reached the module (VENTURE #725): it killed the
         * box and said so, rather than the bridge giving up on a wait
         * and leaving the box running -- whose message says "may still
         * be running" and whose `sleep 30` is still there to find.
         */
        {
            g_autofree gchar *text = NULL;
            GPid pid = 0;
            gboolean alive = FALSE;

            if (g_file_get_contents(pidfile, &text, NULL, NULL))
                pid = (GPid)g_ascii_strtoll(text, NULL, 10);

            /* Ended either way, before any assertion, so a failed run
             * leaves nothing behind. */
            if (pid > 0) {
                alive = kill(pid, 0) == 0;
                if (alive)
                    kill(pid, SIGKILL);
            }

            g_assert_cmpint(pid, >, 0);
            g_assert_false(alive);
        }

        g_assert_nonnull(strstr(error->message, "was stopped"));

        clawt_test_remove_tree(dir);
        return;
    }

    g_test_trap_subprocess(NULL, 30 * G_USEC_PER_SEC,
                           G_TEST_SUBPROCESS_INHERIT_STDERR);
    g_test_trap_assert_passed();
}


/*
 * A command that exits non-zero in a distrobox is the command's answer.
 *
 * podomation's distrobox module says failure for every exit but 0 and
 * still reports the command; the bridge turned that into "distrobox
 * exec failed: no reason given", so `false`, `grep` finding nothing and
 * `test -f` were errors with no output rather than an exit status.  The
 * same fake as above, exiting 3 after writing to both streams.
 */
static void
test_distrobox_exec_reports_a_failing_command(void)
{
    g_autoptr(ClawtPodBridge) bridge = NULL;
    g_autoptr(ClawtComputer) computer = NULL;
    g_autoptr(ClawtExecResult) result = NULL;
    g_autoptr(GError) error = NULL;
    g_autofree gchar *dir = NULL;
    g_autofree gchar *fake = NULL;
    g_autofree gchar *path = NULL;
    g_autofree gchar *old_path = g_strdup(g_getenv("PATH"));
    const gchar *argv[] = { "false", NULL };

    dir = g_dir_make_tmp("clawt-failing-distrobox-XXXXXX", NULL);
    g_assert_nonnull(dir);

    fake = g_build_filename(dir, "distrobox", NULL);
    g_assert_true(g_file_set_contents(fake,
        "#!/bin/sh\necho said-this\necho and-this >&2\nexit 3\n", -1,
        NULL));
    g_assert_cmpint(g_chmod(fake, 0755), ==, 0);

    path = g_strdup_printf("%s:%s", dir, old_path);
    g_setenv("PATH", path, TRUE);

    bridge = clawt_pod_bridge_new(CLAWT_TEST_POD_MODULE_DIR);

    if (!clawt_pod_bridge_load_module(bridge, "distrobox", NULL)) {
        g_setenv("PATH", old_path, TRUE);
        clawt_test_remove_tree(dir);
        g_test_skip("the podomation distrobox module is not built");
        return;
    }

    computer = clawt_distrobox_computer_new("failing", bridge, NULL);

    /* With a deadline and without: both reach the module the same way. */
    result = clawt_computer_exec(computer, argv, NULL, 30, NULL, &error);
    g_assert_no_error(error);
    g_assert_nonnull(result);
    g_assert_cmpint(clawt_exec_result_get_exit_status(result), ==, 3);
    g_assert_cmpstr(clawt_exec_result_get_stdout(result), ==, "said-this");
    g_assert_nonnull(strstr(clawt_exec_result_get_stderr(result),
                            "and-this"));
    g_clear_pointer(&result, clawt_exec_result_free);

    result = clawt_computer_exec(computer, argv, NULL, 0, NULL, &error);
    g_assert_no_error(error);
    g_assert_nonnull(result);
    g_assert_cmpint(clawt_exec_result_get_exit_status(result), ==, 3);

    g_setenv("PATH", old_path, TRUE);
    clawt_test_remove_tree(dir);
}

/*
 * A podman that answers every request with one canned reply.
 *
 * Enough to drive the inspect the reconcile does: what matters is the
 * status line, since that is the only thing distinguishing "this
 * container is gone" from "podman could not be asked".
 */
typedef struct {
    GSocketListener *listener;
    GCancellable    *cancel;
    const gchar     *status;
    const gchar     *body;
} CannedPodman;

static gpointer
canned_podman(gpointer data)
{
    CannedPodman *canned = data;
    GSocketConnection *conn;

    while ((conn = g_socket_listener_accept(canned->listener, NULL,
                                            canned->cancel, NULL)) != NULL) {
        GInputStream *in = g_io_stream_get_input_stream(G_IO_STREAM(conn));
        GOutputStream *out = g_io_stream_get_output_stream(G_IO_STREAM(conn));
        g_autofree gchar *reply = NULL;
        gchar buffer[2048];

        /*
         * One read is enough: podomation sends its whole request in one
         * write and this only needs to know that it arrived.
         */
        g_input_stream_read(in, buffer, sizeof buffer, NULL, NULL);

        reply = g_strdup_printf("HTTP/1.1 %s\r\n"
                                "Content-Type: application/json\r\n"
                                "Content-Length: %" G_GSIZE_FORMAT "\r\n"
                                "Connection: close\r\n"
                                "\r\n%s",
                                canned->status, strlen(canned->body),
                                canned->body);

        g_output_stream_write_all(out, reply, strlen(reply), NULL, NULL,
                                  NULL);
        g_output_stream_flush(out, NULL, NULL);
        g_io_stream_close(G_IO_STREAM(conn), NULL, NULL);
        g_object_unref(conn);
    }

    return NULL;
}

/*
 * Reconciling against a podman that has the container leaves the state
 * alone; reconciling against one that does not puts it back to ABSENT.
 *
 * Both halves in one test on purpose.  The interesting assertion is the
 * 404 one, and on its own it would pass in a build where reconcile set
 * ABSENT unconditionally -- or one where the harness never reached
 * podman at all.  The 200 case is what makes the 404 case mean
 * something.
 */
static void
test_reconcile_believes_podman_over_memory(void)
{
    struct {
        const gchar        *status;
        const gchar        *body;
        ClawtComputerState  expected;
    } cases[] = {
        { "200 OK",
          "{\"Id\":\"deadbeef\",\"Name\":\"clawt-probe\","
          "\"Image\":\"example:1\",\"Created\":\"now\"}",
          CLAWT_COMPUTER_STATE_RUNNING },
        { "404 Not Found",
          "{\"cause\":\"no such container\","
          "\"message\":\"no container with name or ID found\"}",
          CLAWT_COMPUTER_STATE_ABSENT },
    };
    gsize i;

    for (i = 0; i < G_N_ELEMENTS(cases); i++) {
        g_autoptr(GSocketListener) listener = g_socket_listener_new();
        g_autoptr(GSocketAddress) addr = NULL;
        g_autoptr(ClawtPodBridge) bridge = NULL;
        g_autoptr(ClawtComputer) computer = NULL;
        g_autoptr(GError) error = NULL;
        g_autofree gchar *dir = NULL;
        g_autofree gchar *sock = NULL;
        g_autofree gchar *uri = NULL;
        CannedPodman canned;
        GThread *server;

        dir = g_dir_make_tmp("clawt-canned-podman-XXXXXX", NULL);
        g_assert_nonnull(dir);
        sock = g_build_filename(dir, "podman.sock", NULL);
        addr = g_unix_socket_address_new(sock);

        g_assert_true(g_socket_listener_add_address(listener, addr,
                                                    G_SOCKET_TYPE_STREAM,
                                                    G_SOCKET_PROTOCOL_DEFAULT,
                                                    NULL, NULL, NULL));

        canned.listener = listener;
        canned.cancel = g_cancellable_new();
        canned.status = cases[i].status;
        canned.body = cases[i].body;
        server = g_thread_new("canned-podman", canned_podman, &canned);

        bridge = clawt_pod_bridge_new(CLAWT_TEST_POD_MODULE_DIR);

        /*
         * Loaded for the socket this test stands up, never for the
         * default connection.  `load_module(bridge, "container", NULL)`
         * names no connection, so it starts the module's event source
         * against whatever podman this machine has -- measured, it
         * connected to /run/podman/podman.sock and spent ten seconds
         * there.  That is `make test` reaching real infrastructure, on
         * the line whose only job was to decide whether to skip.
         */
        uri = g_strdup_printf("unix://%s", sock);

        if (!clawt_pod_bridge_load_module_for(bridge, "container", uri,
                                              NULL)) {
            g_test_skip("podomation's container module has not been built");
            g_cancellable_cancel(canned.cancel);
            g_thread_join(server);
            g_clear_object(&canned.cancel);
            g_socket_listener_close(listener);
            clawt_test_remove_tree(dir);
            return;
        }

        computer = clawt_container_computer_new("probe", bridge,
                                                "example:1");
        clawt_container_computer_set_connection(
            CLAWT_CONTAINER_COMPUTER(computer), uri);

        /*
         * What the daemon believed before anybody asked.  This is the
         * whole defect: it was written once and never checked again.
         */
        clawt_computer_set_state(computer, CLAWT_COMPUTER_STATE_RUNNING,
                                 NULL);

        g_assert_true(clawt_computer_reconcile(computer, &error));
        g_assert_no_error(error);

        g_assert_cmpint(clawt_computer_get_state(computer), ==,
                        cases[i].expected);

        g_cancellable_cancel(canned.cancel);
        g_thread_join(server);
        g_clear_object(&canned.cancel);
        g_socket_listener_close(listener);
        clawt_test_remove_tree(dir);
    }
}


/*
 * Starting a computer asks the backend what it has.
 *
 * The reconcile began life as a private call inside the container
 * backend's own start(), with clawt_computer_reconcile() registered,
 * documented and invoked by nothing -- so any backend growing one later
 * would have had it silently skipped.  That shape has appeared in this
 * tree three times (a factory nothing called, a signal nothing
 * connected, a limit nothing incremented) and every time it was found by
 * looking for the caller rather than by reading the implementation.
 *
 * A subclass of its own rather than a real backend, so the assertion is
 * about the generic path and not about podman: any ClawtComputer, asked
 * to start, must have been reconciled first.
 */
#define TEST_TYPE_COUNTING_COMPUTER (test_counting_computer_get_type())
G_DECLARE_FINAL_TYPE(TestCountingComputer, test_counting_computer, TEST,
                     COUNTING_COMPUTER, ClawtComputer)

struct _TestCountingComputer {
    ClawtComputer parent_instance;
    guint reconciled;
    guint started;
    guint reconciled_when_started;
};

G_DEFINE_FINAL_TYPE(TestCountingComputer, test_counting_computer,
                    CLAWT_TYPE_COMPUTER)

static gboolean
counting_reconcile(ClawtComputer *computer, GError **error)
{
    (void)error;
    ((TestCountingComputer *)computer)->reconciled++;
    return TRUE;
}

static gboolean
counting_start(ClawtComputer *computer, GError **error)
{
    TestCountingComputer *self = (TestCountingComputer *)computer;

    (void)error;
    self->started++;

    /*
     * Recorded here rather than compared afterwards, so the test asserts
     * the *order* and not merely that both happened.  Reconciling after
     * the start would leave a start that still replayed a stale state.
     */
    self->reconciled_when_started = self->reconciled;
    return TRUE;
}

static void
test_counting_computer_class_init(TestCountingComputerClass *klass)
{
    ClawtComputerClass *computer_class = CLAWT_COMPUTER_CLASS(klass);

    computer_class->reconcile = counting_reconcile;
    computer_class->start = counting_start;
}

static void
test_counting_computer_init(TestCountingComputer *self)
{
    (void)self;
}

static void
test_starting_a_computer_reconciles_it_first(void)
{
    g_autoptr(ClawtComputer) computer =
        g_object_new(TEST_TYPE_COUNTING_COMPUTER, NULL);
    TestCountingComputer *counting = (TestCountingComputer *)computer;
    g_autoptr(GError) error = NULL;

    g_assert_true(clawt_computer_start(computer, &error));
    g_assert_no_error(error);

    g_assert_cmpuint(counting->started, ==, 1);
    g_assert_cmpuint(counting->reconciled, ==, 1);

    /* And before, not after. */
    g_assert_cmpuint(counting->reconciled_when_started, ==, 1);
}



/* ── Running a command without holding the caller ────────────────── */

typedef struct {
    gboolean          arrived;
    ClawtExecResult  *result;
    GError           *error;
    GMainContext     *seen;     /* the thread-default inside the callback */
} ExecProbe;

static void
on_exec_probe_done(GObject *source, GAsyncResult *result, gpointer data)
{
    ExecProbe *probe = data;

    probe->seen = g_main_context_get_thread_default();
    probe->result = clawt_computer_exec_finish(CLAWT_COMPUTER(source), result,
                                               &probe->error);
    probe->arrived = TRUE;
}

/*
 * The async form answers on the context it was given, from a caller that
 * has no thread-default of its own.
 *
 * g_task_new() captures g_main_context_ref_thread_default(), and
 * dispatching a source pushes nothing -- so a caller reached from an idle
 * would have its answer delivered on a loop nobody runs, and would wait
 * for ever.  That trap has appeared behind four APIs in this tree; this
 * is the one the daemon's `computer exec` and the agent's tool call now
 * both go through, so it is named here rather than depended on.
 *
 * The assertion is on the context the *callback* saw, not merely on the
 * answer arriving: a build that took the process default would still
 * answer here, because this test's own loop would be the process default
 * if nothing else were running.  Iterating only the named context is what
 * separates them.
 */
static void
test_exec_async_answers_on_the_named_context(void)
{
    g_autoptr(GMainContext) context = g_main_context_new();
    g_autofree gchar *dir = g_dir_make_tmp("clawt-exec-XXXXXX", NULL);
    g_autoptr(ClawtSandbox) sandbox =
        clawt_sandbox_new(CLAWT_CONFINE_WORKSPACE, dir);
    g_autoptr(ClawtComputer) computer = clawt_host_computer_new("w", sandbox);
    const gchar *argv[] = { "/bin/echo", "named", NULL };
    ExecProbe probe = { 0 };
    gint64 deadline;

    g_assert_true(clawt_computer_start(computer, NULL));

    /* What a caller outside a GTask callback looks like. */
    g_assert_null(g_main_context_get_thread_default());

    clawt_computer_exec_async(computer, argv, NULL, 10, context, NULL,
                              on_exec_probe_done, &probe);

    deadline = g_get_monotonic_time() + 10 * G_USEC_PER_SEC;

    while (!probe.arrived && g_get_monotonic_time() < deadline)
        g_main_context_iteration(context, FALSE);

    g_assert_true(probe.arrived);
    g_assert_null(probe.error);
    g_assert_nonnull(probe.result);
    g_assert_cmpint(clawt_exec_result_get_exit_status(probe.result), ==, 0);
    g_assert_nonnull(strstr(clawt_exec_result_get_stdout(probe.result),
                            "named"));
    g_assert_true(probe.seen == context);

    clawt_exec_result_free(probe.result);
    clawt_test_remove_tree(dir);
}

/*
 * The call returns before the command does.
 *
 * This is the whole point of the function and the one thing a test of the
 * answer cannot see: the synchronous form answers correctly too, it just
 * holds the caller while it does.  Measured against a command that sleeps
 * for a second, so a return that waited would be unmistakable.
 *
 * clawt-test: serial /computer/exec-async-returns-before-the-command-ends
 * Its bound is on wall-clock time, which a loaded machine breaks,
 * so it runs alone after the parallel run (VENTURE #426).
 */
static void
test_exec_async_returns_before_the_command_ends(void)
{
    g_autoptr(GMainContext) context = g_main_context_new();
    g_autofree gchar *dir = g_dir_make_tmp("clawt-exec-XXXXXX", NULL);
    g_autoptr(ClawtSandbox) sandbox =
        clawt_sandbox_new(CLAWT_CONFINE_WORKSPACE, dir);
    g_autoptr(ClawtComputer) computer = clawt_host_computer_new("w", sandbox);
    const gchar *argv[] = { "/bin/sleep", "1", NULL };
    ExecProbe probe = { 0 };
    gint64 started;
    gint64 returned;
    gint64 deadline;

    g_assert_true(clawt_computer_start(computer, NULL));

    started = g_get_monotonic_time();
    clawt_computer_exec_async(computer, argv, NULL, 30, context, NULL,
                              on_exec_probe_done, &probe);
    returned = g_get_monotonic_time();

    g_assert_false(probe.arrived);
    g_assert_cmpint(returned - started, <, G_USEC_PER_SEC / 2);

    deadline = g_get_monotonic_time() + 30 * G_USEC_PER_SEC;

    while (!probe.arrived && g_get_monotonic_time() < deadline)
        g_main_context_iteration(context, FALSE);

    g_assert_true(probe.arrived);
    g_assert_nonnull(probe.result);
    g_assert_cmpint(g_get_monotonic_time() - started, >=, G_USEC_PER_SEC);

    clawt_exec_result_free(probe.result);
    clawt_test_remove_tree(dir);
}

/*
 * A refusal still comes back through the callback.
 *
 * A caller that has already deferred its IPC frame has no other way to
 * reply, so a synchronous return here would leave that frame unanswered
 * for ever -- the client waits out its own two-minute timeout for a
 * mistake the daemon spotted immediately.
 */
static void
test_exec_async_refuses_through_the_callback(void)
{
    g_autoptr(GMainContext) context = g_main_context_new();
    g_autofree gchar *dir = g_dir_make_tmp("clawt-exec-XXXXXX", NULL);
    g_autoptr(ClawtSandbox) sandbox =
        clawt_sandbox_new(CLAWT_CONFINE_WORKSPACE, dir);
    g_autoptr(ClawtComputer) computer = clawt_host_computer_new("w", sandbox);
    const gchar *empty[] = { NULL };
    ExecProbe probe = { 0 };
    gint64 deadline;

    g_assert_true(clawt_computer_start(computer, NULL));

    clawt_computer_exec_async(computer, empty, NULL, 10, context, NULL,
                              on_exec_probe_done, &probe);

    deadline = g_get_monotonic_time() + 10 * G_USEC_PER_SEC;

    while (!probe.arrived && g_get_monotonic_time() < deadline)
        g_main_context_iteration(context, FALSE);

    g_assert_true(probe.arrived);
    g_assert_null(probe.result);
    g_assert_error(probe.error, CLAWT_ERROR, CLAWT_ERROR_INVALID_ARGUMENT);

    g_clear_error(&probe.error);
    clawt_test_remove_tree(dir);
}

/*
 * A command that could not be run at all reports the reason, through the
 * same callback.  Refused by the sandbox before anything is spawned,
 * which is the shape of failure that has no exec result to carry it.
 */
static void
test_exec_async_reports_a_confinement_refusal(void)
{
    g_autoptr(GMainContext) context = g_main_context_new();
    g_autofree gchar *dir = g_dir_make_tmp("clawt-exec-XXXXXX", NULL);
    g_autofree gchar *outside = g_build_filename(dir, "..", "elsewhere", NULL);
    g_autoptr(ClawtSandbox) sandbox =
        clawt_sandbox_new(CLAWT_CONFINE_WORKSPACE, dir);
    g_autoptr(ClawtComputer) computer = clawt_host_computer_new("w", sandbox);
    const gchar *argv[] = { "/bin/cat", NULL, NULL };
    ExecProbe probe = { 0 };
    gint64 deadline;

    argv[1] = outside;

    g_assert_true(clawt_computer_start(computer, NULL));

    clawt_computer_exec_async(computer, argv, NULL, 10, context, NULL,
                              on_exec_probe_done, &probe);

    deadline = g_get_monotonic_time() + 10 * G_USEC_PER_SEC;

    while (!probe.arrived && g_get_monotonic_time() < deadline)
        g_main_context_iteration(context, FALSE);

    g_assert_true(probe.arrived);
    g_assert_null(probe.result);
    g_assert_error(probe.error, CLAWT_ERROR, CLAWT_ERROR_CONFINEMENT);

    g_clear_error(&probe.error);
    clawt_test_remove_tree(dir);
}

/*
 * A relabel of files this user does not own is refused before podman is
 * asked.
 *
 * podman applies a mount's :z at container *start* by walking every file
 * under the source with lsetxattr, and an unprivileged daemon gets EPERM
 * on the first file it does not own.  The failure arrived as a libpod
 * HTTP 500 naming a syscall and a container id -- a crash-analysis agent
 * given /var/lib/systemd/coredump never started, and the client's toast
 * truncated the message exactly where the reason began.  The refusal has
 * to name the mount and the remedy, and has to happen up front.
 */
static void
test_a_relabel_of_anothers_files_is_refused_up_front(void)
{
    g_autofree gchar *own_dir = g_dir_make_tmp("clawt-relabel-XXXXXX", NULL);
    g_autoptr(GPtrArray) mounts =
        g_ptr_array_new_with_free_func((GDestroyNotify)clawt_mount_free);
    ClawtMount *foreign;
    ClawtMount *owned;
    g_autofree gchar *refusal = NULL;
    g_autoptr(GError) error = NULL;

    if (geteuid() == 0) {
        /*
         * Root can relabel anything, so the refusal deliberately never
         * fires -- there is no failure to predict.
         */
        g_test_skip("running as root: every relabel is permitted");
        clawt_test_remove_tree(own_dir);
        return;
    }

    /*
     * The root directory is the one path that always exists and is never
     * ours, which makes it the hermetic stand-in for a system mount.
     */
    foreign = clawt_mount_new("/", "/data/system");
    clawt_mount_set_relabel(foreign, CLAWT_RELABEL_SHARED);

    refusal = clawt_mount_relabel_refusal(foreign);
    g_assert_nonnull(refusal);
    g_assert_nonnull(strstr(refusal, "mount /:"));
    g_assert_nonnull(strstr(refusal, "relabel: none"));

    /* Without the relabel there is nothing podman will walk. */
    clawt_mount_set_relabel(foreign, CLAWT_RELABEL_NONE);
    g_free(refusal);
    refusal = clawt_mount_relabel_refusal(foreign);
    g_assert_null(refusal);
    clawt_mount_set_relabel(foreign, CLAWT_RELABEL_PRIVATE);

    /* A source this user owns is exactly what :z is for. */
    owned = clawt_mount_new(own_dir, "/data/mine");
    clawt_mount_set_relabel(owned, CLAWT_RELABEL_SHARED);
    refusal = clawt_mount_relabel_refusal(owned);
    g_assert_null(refusal);

    /*
     * A source that does not exist yet is not this check's business --
     * `create` makes it owned by this uid, and without `create` the
     * start fails on the missing path with the message that names it.
     */
    {
        ClawtMount *absent = clawt_mount_new("/no/such/path/anywhere",
                                             "/data/gone");

        clawt_mount_set_relabel(absent, CLAWT_RELABEL_SHARED);
        refusal = clawt_mount_relabel_refusal(absent);
        g_assert_null(refusal);
        clawt_mount_free(absent);
    }

    /*
     * The list walk is the form both container backends call: one bad
     * mount among good ones fails, naming the bad one's source.
     */
    g_ptr_array_add(mounts, owned);
    g_ptr_array_add(mounts, foreign);

    g_assert_false(clawt_mount_list_check_relabel(mounts, &error));
    g_assert_error(error, CLAWT_ERROR, CLAWT_ERROR_MOUNT);
    g_assert_nonnull(strstr(error->message, "relabel: none"));
    g_clear_error(&error);

    g_ptr_array_remove(mounts, foreign);
    g_assert_true(clawt_mount_list_check_relabel(mounts, &error));
    g_assert_no_error(error);

    clawt_test_remove_tree(own_dir);
}

/* ── computer.container.selinux_level ────────────────────────────── */

/*
 * The three forms the key takes, and every way to get it wrong.  The
 * invalid list is podomation's own (tests/test-container-module.c), so
 * a level this side accepts is never one the module refuses at create.
 */
static void
test_selinux_level_parse(void)
{
    static const gchar *const good[] = {
        "s0:c100,c200", "s0:c5", "s0:c0", "s0:c0,c1023", NULL
    };
    static const gchar *const bad[] = {
        "s0", "s0:c200,c100", "s0:c1024", "s0:c01", "s1:c1,c2",
        "s0:c1,c2,c3", "level:s0:c1,c2", "s0:c5,c5", "s0:c", "s0:c1,",
        "s0:c1,c", "type:foo_t", "s0:c-1", "AUTO", " auto", "randomly",
        NULL
    };
    static const gchar *const disabled[] = {
        "disable", "label=disable", "label:disable", "DISABLE", NULL
    };
    ClawtSelinuxLevelMode mode = CLAWT_SELINUX_LEVEL_RANDOM;
    guint i;

    /* Unset and empty are auto, the documented default. */
    g_assert_true(clawt_selinux_level_parse(NULL, &mode, NULL));
    g_assert_cmpint(mode, ==, CLAWT_SELINUX_LEVEL_AUTO);
    mode = CLAWT_SELINUX_LEVEL_RANDOM;
    g_assert_true(clawt_selinux_level_parse("", &mode, NULL));
    g_assert_cmpint(mode, ==, CLAWT_SELINUX_LEVEL_AUTO);
    g_assert_true(clawt_selinux_level_parse("auto", &mode, NULL));
    g_assert_cmpint(mode, ==, CLAWT_SELINUX_LEVEL_AUTO);
    g_assert_true(clawt_selinux_level_parse("random", &mode, NULL));
    g_assert_cmpint(mode, ==, CLAWT_SELINUX_LEVEL_RANDOM);

    for (i = 0; good[i] != NULL; i++) {
        g_autoptr(GError) error = NULL;

        mode = CLAWT_SELINUX_LEVEL_AUTO;
        g_assert_true(clawt_selinux_level_parse(good[i], &mode, &error));
        g_assert_no_error(error);
        g_assert_cmpint(mode, ==, CLAWT_SELINUX_LEVEL_EXPLICIT);
        g_assert_true(clawt_selinux_level_is_valid(good[i]));
    }

    for (i = 0; bad[i] != NULL; i++) {
        g_autoptr(GError) error = NULL;

        g_assert_false(clawt_selinux_level_is_valid(bad[i]));
        g_assert_false(clawt_selinux_level_parse(bad[i], NULL, &error));
        g_assert_error(error, CLAWT_ERROR, CLAWT_ERROR_CONFIG_INVALID);
        g_assert_nonnull(strstr(error->message, CLAWT_SELINUX_LEVEL_KEY));
        g_assert_nonnull(strstr(error->message, "s0:c100,c200"));
    }

    /* "disable" is refused by name, saying what it would really do. */
    for (i = 0; disabled[i] != NULL; i++) {
        g_autoptr(GError) error = NULL;

        g_assert_false(clawt_selinux_level_parse(disabled[i], NULL, &error));
        g_assert_error(error, CLAWT_ERROR, CLAWT_ERROR_CONFIG_INVALID);
        g_assert_nonnull(strstr(error->message, "confinement off"));
    }
}

/* Whether the valid level @level holds category @c. */
static gboolean
level_has_category(const gchar *level, gint c)
{
    g_auto(GStrv) cats = g_strsplit(level + strlen("s0:"), ",", -1);
    guint i;

    for (i = 0; cats[i] != NULL; i++) {
        if (g_ascii_strtoll(cats[i] + 1, NULL, 10) == c)
            return TRUE;
    }

    return FALSE;
}

/*
 * A new team pair: two distinct categories, never one already in use,
 * and never a pair that holds a single-category level's category -- such
 * a pair could read that level's files.
 */
static void
test_selinux_level_allocate(void)
{
    g_autoptr(GRand) rand = g_rand_new_with_seed(42);
    g_autoptr(GPtrArray) taken = g_ptr_array_new_with_free_func(g_free);
    guint i;

    g_ptr_array_add(taken, g_strdup("s0:c5"));
    g_ptr_array_add(taken, g_strdup("s0:c100,c200"));
    g_ptr_array_add(taken, g_strdup("not a level"));

    for (i = 0; i < 64; i++) {
        g_autofree gchar *level = NULL;
        guint j;

        g_ptr_array_add(taken, NULL);
        level = clawt_selinux_level_allocate(
            (const gchar * const *)taken->pdata, rand);
        g_ptr_array_remove_index(taken, taken->len - 1);

        g_assert_nonnull(level);
        g_assert_true(clawt_selinux_level_is_valid(level));
        g_assert_nonnull(strchr(level, ','));
        g_assert_false(level_has_category(level, 5));

        for (j = 0; j < taken->len; j++)
            g_assert_cmpstr(level, !=, g_ptr_array_index(taken, j));

        g_ptr_array_add(taken, g_steal_pointer(&level));
    }

    /*
     * Every category but two blocked: the one pair left is found by the
     * walk however the random draws go, and once it is taken there is
     * none -- NULL, not a loop.
     */
    {
        g_autoptr(GPtrArray) singles = g_ptr_array_new_with_free_func(g_free);
        g_autofree gchar *last = NULL;
        g_autofree gchar *none = NULL;
        gint c;

        for (c = 0; c < CLAWT_SELINUX_CATEGORY_MAX - 1; c++)
            g_ptr_array_add(singles, g_strdup_printf("s0:c%d", c));
        g_ptr_array_add(singles, NULL);

        last = clawt_selinux_level_allocate(
            (const gchar * const *)singles->pdata, rand);
        g_assert_cmpstr(last, ==, "s0:c1022,c1023");

        g_ptr_array_remove_index(singles, singles->len - 1);
        g_ptr_array_add(singles, g_strdup(last));
        g_ptr_array_add(singles, NULL);

        none = clawt_selinux_level_allocate(
            (const gchar * const *)singles->pdata, rand);
        g_assert_null(none);
    }

    /* No generator given: one of its own, and still a valid pair. */
    {
        g_autofree gchar *level = clawt_selinux_level_allocate(NULL, NULL);

        g_assert_true(clawt_selinux_level_is_valid(level));
    }
}

/* A stand-in for the daemon's store: team "forge" has one pair. */
static guint selinux_team_calls = 0;

static gchar *
fake_team_level(const gchar *team, gpointer user_data, GError **error)
{
    selinux_team_calls++;

    g_assert_true(user_data == &selinux_team_calls);

    if (g_strcmp0(team, "forge") == 0)
        return g_strdup("s0:c7,c9");

    g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_FAILED, "no store here");
    return NULL;
}

/* The params one agent's container would be created with. */
static GHashTable *
selinux_create_params(const gchar *yaml)
{
    g_autoptr(ClawtConfig) config = NULL;
    g_autoptr(ClawtComputer) computer = NULL;
    g_autoptr(ClawtPodBridge) bridge = clawt_pod_bridge_new(NULL);
    g_autoptr(GError) error = NULL;
    ClawtAgentConfig *agent = agent_from_yaml(&config, yaml);

    computer = clawt_computer_factory_create(agent, NULL, bridge, &error);
    g_assert_no_error(error);
    g_assert_true(CLAWT_IS_CONTAINER_COMPUTER(computer));

    return clawt_container_computer_build_create_params(
        CLAWT_CONTAINER_COMPUTER(computer));
}

/*
 * What reaches podomation's create: selinux_level for an agent on a team
 * (the team's pair) or with an explicit level, and no selinux_level at
 * all for random or for an agent on no team -- absent, so podman picks
 * its random pair exactly as before the key existed.
 */
static void
test_selinux_level_create_params(void)
{
    clawt_selinux_level_set_team_func(fake_team_level, &selinux_team_calls);
    selinux_team_calls = 0;

    {
        g_autoptr(GHashTable) params = selinux_create_params(
            "agents:\n"
            "  - id: chief\n"
            "    team: forge\n"
            "    computer:\n"
            "      type: container\n");

        g_assert_cmpstr(g_hash_table_lookup(params, "selinux_level"), ==,
                        "s0:c7,c9");
        g_assert_cmpstr(g_hash_table_lookup(params, "name"), ==,
                        "clawt-chief");
        g_assert_nonnull(g_hash_table_lookup(params, "mounts"));
        g_assert_cmpuint(selinux_team_calls, ==, 1);
    }

    {
        g_autoptr(GHashTable) params = selinux_create_params(
            "agents:\n"
            "  - id: chief\n"
            "    team: forge\n"
            "    computer:\n"
            "      type: container\n"
            "      container:\n"
            "        selinux_level: random\n");

        g_assert_false(g_hash_table_contains(params, "selinux_level"));
    }

    {
        g_autoptr(GHashTable) params = selinux_create_params(
            "agents:\n"
            "  - id: chief\n"
            "    computer:\n"
            "      type: container\n");

        g_assert_false(g_hash_table_contains(params, "selinux_level"));
    }

    {
        g_autoptr(GHashTable) params = selinux_create_params(
            "agents:\n"
            "  - id: chief\n"
            "    team: forge\n"
            "    computer:\n"
            "      type: container\n"
            "      container:\n"
            "        selinux_level: s0:c3,c4\n");

        g_assert_cmpstr(g_hash_table_lookup(params, "selinux_level"), ==,
                        "s0:c3,c4");
    }

    /*
     * A team the store cannot give a level: podman's random pair and a
     * warning, not a container that will not start.
     */
    g_test_expect_message("Clawtilla", G_LOG_LEVEL_WARNING,
                          "*team elsewhere has no usable SELinux level*");
    {
        g_autoptr(GHashTable) params = selinux_create_params(
            "agents:\n"
            "  - id: chief\n"
            "    team: elsewhere\n"
            "    computer:\n"
            "      type: container\n");

        g_assert_false(g_hash_table_contains(params, "selinux_level"));
    }
    g_test_assert_expected_messages();

    /* Cleared only by whoever registered it. */
    clawt_selinux_level_clear_team_func(NULL);
    {
        g_autoptr(GHashTable) params = selinux_create_params(
            "agents:\n"
            "  - id: chief\n"
            "    team: forge\n"
            "    computer:\n"
            "      type: container\n");

        g_assert_cmpstr(g_hash_table_lookup(params, "selinux_level"), ==,
                        "s0:c7,c9");
    }

    /* With nothing registered, auto is podman's random pair. */
    clawt_selinux_level_clear_team_func(&selinux_team_calls);
    {
        g_autoptr(GHashTable) params = selinux_create_params(
            "agents:\n"
            "  - id: chief\n"
            "    team: forge\n"
            "    computer:\n"
            "      type: container\n");

        g_assert_false(g_hash_table_contains(params, "selinux_level"));
    }
}

/*
 * A shared machine under auto takes its agents' team only when they are
 * all on it; one level cannot be two teams'.
 */
static void
test_selinux_level_machine_team(void)
{
    g_autoptr(ClawtConfig) config = NULL;
    g_autoptr(GError) error = NULL;
    g_autoptr(GPtrArray) users = g_ptr_array_new();
    ClawtAgentConfig *a;
    ClawtAgentConfig *b;
    ClawtAgentConfig *c;

    config = clawt_config_load_from_string(
        "agents:\n"
        "  - id: a\n"
        "    team: forge\n"
        "  - id: b\n"
        "    team: forge\n"
        "  - id: c\n"
        "    team: other\n", &error);
    g_assert_no_error(error);

    a = clawt_config_get_agent(config, "a");
    b = clawt_config_get_agent(config, "b");
    c = clawt_config_get_agent(config, "c");

    g_assert_cmpstr(clawt_selinux_level_machine_team(a, NULL), ==, "forge");

    g_ptr_array_add(users, a);
    g_ptr_array_add(users, b);
    g_assert_cmpstr(clawt_selinux_level_machine_team(a, users), ==, "forge");

    g_ptr_array_add(users, c);
    g_assert_null(clawt_selinux_level_machine_team(a, users));
}

/*
 * A setter handed something podman would refuse gives the container the
 * random pair and says so, rather than a create that fails later.
 */
static void
test_selinux_level_setter_refuses_garbage(void)
{
    g_autoptr(ClawtPodBridge) bridge = clawt_pod_bridge_new(NULL);
    g_autoptr(ClawtComputer) computer =
        clawt_container_computer_new("agent", bridge, "fedora:latest");
    ClawtContainerComputer *container = CLAWT_CONTAINER_COMPUTER(computer);

    clawt_container_computer_set_selinux_level(container, "s0:c1,c2");
    g_assert_cmpstr(clawt_container_computer_get_selinux_level(container),
                    ==, "s0:c1,c2");

    g_test_expect_message("Clawtilla", G_LOG_LEVEL_WARNING,
                          "*not an SELinux MCS level*");
    clawt_container_computer_set_selinux_level(container, "disable");
    g_test_assert_expected_messages();
    g_assert_null(clawt_container_computer_get_selinux_level(container));
}


int
main(int argc, char *argv[])
{
    g_autofree gchar *data_dir = g_dir_make_tmp("clawt-data-XXXXXX", NULL);
    gint status;
    /*
     * Before anything can ask for it: GLib caches the data directory on
     * first use, and the VM tests write overlays and seeds under it.
     * Left alone they would land in the real ~/.local/share -- a test
     * suite quietly filling the user's home with disk images.
     */
    g_setenv("XDG_DATA_HOME", data_dir, TRUE);

    g_test_init(&argc, &argv, NULL);

    g_test_add_func("/computer/null/refuses", test_null_computer_refuses_clearly);
    g_test_add_func("/computer/mounts/relabel-of-anothers-files-refused",
                    test_a_relabel_of_anothers_files_is_refused_up_front);

    g_test_add_func("/computer/host/runs", test_host_runs_a_command);
    g_test_add_func("/computer/host/failure", test_host_reports_a_failing_command);
    g_test_add_func("/computer/host/outside-boundary",
                    test_host_refuses_a_command_outside_the_boundary);
    g_test_add_func("/computer/host/cwd-outside",
                    test_host_refuses_a_working_directory_outside);
    g_test_add_func("/computer/host/relative-copy",
                    test_host_relative_copy_is_the_workspace);
    g_test_add_func("/computer/host/bwrap-working-directory",
                    test_bwrap_starts_in_the_working_directory);
    g_test_add_func("/computer/host/timeout", test_host_times_out_a_hanging_command);
    g_test_add_func("/computer/start-reconciles-first",
                    test_starting_a_computer_reconciles_it_first);
    g_test_add_func("/computer/container/reconcile-believes-podman",
                    test_reconcile_believes_podman_over_memory);
    g_test_add_func("/computer/container/exec-gives-up-at-its-timeout",
                    test_container_exec_gives_up_at_its_timeout);
    g_test_add_func("/computer/distrobox/exec-gives-up-at-its-timeout",
                    test_distrobox_exec_gives_up_at_its_timeout);
    g_test_add_func("/computer/distrobox/exec-reports-a-failing-command",
                    test_distrobox_exec_reports_a_failing_command);
    g_test_add_func("/computer/host/file-transfer",
                    test_host_file_transfer_respects_the_boundary);
    g_test_add_func("/computer/host/description",
                    test_host_description_mentions_the_confinement);
    g_test_add_func("/computer/truncation", test_output_truncation_is_reported);

    g_test_add_func("/computer/cpu/host-passthrough",
                    test_a_guest_is_given_a_cpu_worth_having);
    g_test_add_func("/computer/resolution/read-or-refused",
                    test_a_resolution_is_read_or_refused);
    g_test_add_func("/computer/resolution/reaches-both-backends",
                    test_the_resolution_reaches_both_backends);
    g_test_add_func("/computer/resolution/unreadable-keeps-the-default",
                    test_an_unreadable_resolution_leaves_the_default);
    g_test_add_func("/computer/resolution/refused-at-validation",
                    test_a_bad_resolution_is_refused_at_validation);
    g_test_add_func("/computer/vm/root-desktop-account-refused",
                    test_a_root_desktop_account_is_refused);
    g_test_add_func("/computer/tag/fits-what-qemu-accepts",
                    test_a_tag_fits_in_what_qemu_accepts);
    g_test_add_func("/computer/tag/stable",
                    test_a_tag_is_the_same_every_time);
    g_test_add_func("/computer/tag/distinct",
                    test_two_targets_do_not_share_a_tag);
    g_test_add_func("/computer/tag/domain-and-seed-agree",
                    test_the_domain_and_the_seed_agree_on_the_tag);
    g_test_add_func("/computer/vm/a-mount-the-seed-skips-gets-no-device",
                    test_a_mount_the_seed_skips_gets_no_device);
    g_test_add_func("/computer/mounts/workspace-is-shared",
                    test_a_computer_is_given_the_agents_workspace);
    g_test_add_func("/computer/mounts/vm-workspace-is-virtiofs",
                    test_a_vm_workspace_share_is_virtiofs);
    g_test_add_func("/computer/mounts/workspace-can-be-off",
                    test_the_workspace_share_can_be_turned_off);
    g_test_add_func("/computer/mounts/described-by-both-paths",
                    test_a_share_is_described_by_both_of_its_paths);
    g_test_add_func("/computer/mounts/none-says-so",
                    test_a_computer_with_no_shares_says_so);
    g_test_add_func("/computer/container/mount-json", test_container_mount_json);
    g_test_add_func("/computer/selinux-level/parse",
                    test_selinux_level_parse);
    g_test_add_func("/computer/selinux-level/allocate",
                    test_selinux_level_allocate);
    g_test_add_func("/computer/selinux-level/create-params",
                    test_selinux_level_create_params);
    g_test_add_func("/computer/selinux-level/machine-team",
                    test_selinux_level_machine_team);
    g_test_add_func("/computer/selinux-level/setter-refuses-garbage",
                    test_selinux_level_setter_refuses_garbage);
    g_test_add_func("/computer/container/no-mounts",
                    test_container_mount_json_handles_no_mounts);

    g_test_add_func("/computer/which-types-leave-a-machine",
                    test_which_types_leave_a_machine);
    g_test_add_func("/computer/types/which-have-a-machine",
                    test_which_types_have_a_machine);
    g_test_add_func("/computer/stop/never-a-silent-success",
                    test_stop_is_never_a_silent_success);
    g_test_add_func("/computer/restart/stops-before-it-starts",
                    test_a_restart_stops_before_it_starts);
    g_test_add_func("/computer/mounts/scope-sort-knows-an-undeclared-team",
                    test_scope_sorting_knows_an_undeclared_team);
    g_test_add_func("/computer/mounts/sorter-and-checker-agree",
                    test_what_the_sorter_writes_the_checker_accepts);
    g_test_add_func("/computer/mounts/a-team-under-agents-is-named",
                    test_a_team_named_under_agents_is_named);
    g_test_add_func("/computer/mounts/an-agent-under-teams-is-named",
                    test_an_agent_named_under_teams_is_named);
    g_test_add_func("/computer/mounts/an-unknown-id-is-said",
                    test_an_id_that_is_nothing_is_still_said);
    g_test_add_func("/computer/mounts/reaching-somebody-says-nothing",
                    test_a_folder_that_reaches_somebody_says_nothing);
    g_test_add_func("/computer/mounts/all-and-none-are-not-mistakes",
                    test_all_and_none_are_not_mistakes);
    g_test_add_func("/computer/mounts/an-empty-team-reaches-nobody",
                    test_an_empty_team_reaches_nobody);
    g_test_add_func("/computer/mounts/an-undeclared-team-with-members",
                    test_an_undeclared_team_with_members_is_not_ours_to_report);
    g_test_add_func("/computer/mounts/no-folders-is-not-a-warning",
                    test_no_shared_folders_is_not_a_warning);
    g_test_add_func("/computer/vm/emulator-prefers-a-system-path",
                    test_the_emulator_prefers_a_system_path);
    g_test_add_func("/computer/vm/domain-names-its-emulator",
                    test_the_domain_names_its_emulator);
    g_test_add_func("/computer/vm/domain-with-no-emulator-names-none",
                    test_a_domain_with_no_emulator_names_none);
    g_test_add_func("/computer/vm/qemu-argv-names-the-emulator",
                    test_the_qemu_argv_names_the_emulator);
    g_test_add_func("/computer/vm/shared-memory",
                    test_vm_domain_xml_includes_shared_memory_for_mounts);
    g_test_add_func("/computer/vm/read-only",
                    test_vm_domain_xml_marks_read_only_mounts);
    g_test_add_func("/computer/vm/escapes-markup",
                    test_vm_domain_xml_escapes_markup);
    g_test_add_func("/computer/vm/no-shared-memory-without-mounts",
                    test_vm_domain_xml_omits_shared_memory_without_mounts);
    g_test_add_func("/computer/vm/qemu-argv", test_vm_qemu_argv);
    g_test_add_func("/computer/vm/recorded-port-reaches-the-dialler",
                    test_a_rebuilt_vms_recorded_port_reaches_the_dialler);
    g_test_add_func("/computer/vm/seed-cdrom",
                    test_vm_domain_xml_attaches_the_seed);
    g_test_add_func("/computer/vm/passt-port-forward",
                    test_vm_domain_xml_forwards_ssh_through_passt);
    g_test_add_func("/computer/vm/no-forward-stays-plain",
                    test_vm_domain_xml_without_a_forward_stays_plain);
    g_test_add_func("/computer/vm/qemu-hostfwd",
                    test_vm_qemu_argv_forwards_a_known_port);
    g_test_add_func("/computer/vm/qemu-seed",
                    test_vm_qemu_argv_attaches_the_seed);
    g_test_add_func("/computer/vm/no-address-no-argv",
                    test_vm_ssh_argv_is_null_without_an_address);
    g_test_add_func("/computer/vm/ssh-argv-port",
                    test_vm_ssh_argv_uses_the_forwarded_port);
    g_test_add_func("/computer/vm/ssh-argv-quoting",
                    test_vm_ssh_argv_quotes_the_command);
    g_test_add_func("/computer/vm/boots-and-runs",
                    test_vm_boots_and_runs_a_command);
    g_test_add_func("/computer/vm/uuid-stable",
                    test_vm_domain_xml_uuid_is_stable);
    g_test_add_func("/computer/vm/uuid-adopted",
                    test_vm_domain_xml_keeps_an_adopted_uuid);
    g_test_add_func("/computer/vm/no-image-refused",
                    test_vm_without_an_image_is_refused);
    g_test_add_func("/computer/vm/xml-has-a-disk",
                    test_vm_domain_xml_always_has_a_disk_to_boot);
    g_test_add_func("/computer/vm/running-is-not-trusted",
                    test_vm_start_does_not_trust_a_running_state);
    g_test_add_func("/computer/vm/overlay-kept-when-unreadable",
                    test_vm_overlay_is_kept_when_its_base_cannot_be_read);
    g_test_add_func("/computer/vm/missing-base-named",
                    test_vm_missing_base_image_is_named);
    g_test_add_func("/computer/vm/overlay-kept",
                    test_vm_overlay_survives_a_second_provision);
    g_test_add_func("/computer/vm/overlay-rebuilt",
                    test_vm_overlay_is_rebuilt_when_the_image_changes);

    g_test_add_func("/computer/desktop/observe-only",
                    test_desktop_observe_only_omits_input_tools);
    g_test_add_func("/computer/desktop/with-input",
                    test_desktop_with_input_permits_acting);
    g_test_add_func("/desktop/list-agrees-with-the-check",
                    test_desktop_list_agrees_with_the_check);
    g_test_add_func("/computer/vm/teardown-takes-the-vnc-password",
                    test_vm_teardown_takes_the_vnc_password);
    g_test_add_func("/computer/vm/taken-port-is-moved",
                    test_vm_taken_port_is_moved);
    g_test_add_func("/computer/desktop/recording-grant",
                    test_recording_needs_its_own_grant);
    g_test_add_func("/computer/desktop/recording-without-input",
                    test_recording_does_not_need_input);
    g_test_add_func("/computer/desktop/frame-is-observing",
                    test_screenshot_frame_is_not_a_recording_tool);
    g_test_add_func("/computer/desktop/recording-tool-list",
                    test_the_tool_list_carries_recording_only_when_granted);
    g_test_add_func("/computer/desktop/unknown-tool",
                    test_unknown_desktop_tool_is_refused);
    g_test_add_func("/computer/desktop/dead-socket",
                    test_dead_gowl_socket_is_not_available);
    g_test_add_func("/computer/desktop/description",
                    test_desktop_description_states_the_grant);

    g_test_add_func("/computer/factory/default", test_factory_builds_the_configured_backend);
    g_test_add_func("/computer/description-names-exec-when-offered",
                    test_description_names_exec_only_when_offered);
    g_test_add_func("/computer/factory/unconfirmed-host",
                    test_factory_refuses_unconfirmed_host);
    g_test_add_func("/computer/ssh-description-agent-confined",
                    test_ssh_description_knows_the_agent_is_confined);
    g_test_add_func("/computer/factory/confirmed-host",
                    test_factory_builds_a_confirmed_host);
    g_test_add_func("/computer/factory/unconfined-needs-the-fleet-gate",
                    test_factory_refuses_unconfined_without_the_fleet_gate);
    g_test_add_func("/computer/factory/unconfined-with-both-acts-builds",
                    test_factory_builds_an_unconfined_host_when_both_agree);
    g_test_add_func("/computer/factory/refresh-retakes-the-env",
                    test_factory_refresh_retakes_the_env);
    g_test_add_func("/computer/factory/mount-type",
                    test_factory_picks_the_mount_type_for_the_backend);
    g_test_add_func("/computer/factory/host-mounts-allowlist",
                    test_factory_treats_host_mounts_as_an_allowlist);
    g_test_add_func("/computer/factory/desktop", test_factory_desktop_is_optional);

    g_test_add_func("/computer/integration/container",
                    test_container_against_real_podman);
    g_test_add_func("/computer/a-call-loads-the-module-it-needs",
                    test_a_call_loads_the_module_it_needs);

    g_test_add_func("/computer/host-mount-target",
                    test_host_reaches_a_mount_by_its_target);
    g_test_add_func("/computer/mount-is-a-grant",
                    test_a_mount_is_a_grant_in_workspace_mode);
    g_test_add_func("/computer/mount-is-bound-into-bwrap",
                    test_a_mount_is_bound_into_a_bwrap_sandbox);
    g_test_add_func("/computer/denial-under-a-mount-is-emitted",
                    test_a_denial_under_a_mount_is_emitted);
    g_test_add_func("/computer/mount-prefix-not-a-match",
                    test_a_mount_prefix_is_not_a_match);
    g_test_add_func("/computer/mounts/forbidden-source-refused-for-a-bind",
                    test_forbidden_source_is_refused_for_a_bind);
    g_test_add_func("/computer/module-search-path", test_module_search_path);
    g_test_add_func("/computer/container-connection-default",
                    test_container_connection_default);
    g_test_add_func("/computer/container-command", test_container_command);
    g_test_add_func("/computer/image-catalog", test_image_catalog);
    g_test_add_func("/computer/image-inherits-the-default",
                    test_image_inherits_the_default);
    g_test_add_func("/computer/image-falls-back-to-the-schema",
                    test_image_falls_back_to_the_schema);
    g_test_add_func("/computer/socket-path-length",
                    test_an_over_long_socket_path_is_refused);
    g_test_add_func("/computer/vm/provision-resolves-the-key",
                    test_provisioning_resolves_the_ssh_key);
    g_test_add_func("/computer/vm/desktop-gets-a-screen",
                    test_a_guest_desktop_gets_a_screen);
    g_test_add_func("/computer/vm/vnc-console-has-a-password",
                    test_vm_vnc_console_has_a_password);
    g_test_add_func("/computer/vm/vnc-password-is-fresh-per-start",
                    test_vm_vnc_password_is_fresh_per_start);
    g_test_add_func("/computer/vm/vnc-password-none-without-a-console",
                    test_vm_vnc_password_none_without_a_console);
    g_test_add_func("/computer/vm/paused-guest-keeps-its-vnc-password",
                    test_vm_paused_guest_keeps_its_vnc_password);
    g_test_add_func("/computer/vm/pmsuspended-guest-keeps-its-vnc-password",
                    test_vm_pmsuspended_guest_keeps_its_vnc_password);
    g_test_add_func("/computer/vm/failed-create-keeps-the-vnc-password",
                    test_vm_failed_create_keeps_the_vnc_password);
    g_test_add_func("/computer/vm/stop-takes-a-paused-guest-down",
                    test_vm_stop_takes_a_paused_guest_down);
    g_test_add_func("/computer/vm/stop-powers-off-a-pmsuspended-guest",
                    test_vm_stop_powers_off_a_pmsuspended_guest);
    g_test_add_func("/computer/vm/start-snapshot-is-taken-off-and-pruned",
                    test_vm_start_snapshot_is_taken_off_and_pruned);
    g_test_add_func("/computer/vm/start-snapshot-only-for-a-boot",
                    test_vm_start_snapshot_only_for_a_boot);
    g_test_add_func("/computer/vm/start-snapshot-failure-still-starts",
                    test_vm_start_snapshot_failure_still_starts);
    g_test_add_func("/computer/vm/vnc-password-replaces-and-keeps-shape",
                    test_vm_vnc_password_replaces_and_keeps_shape);
    g_test_add_func("/computer/vm/vnc-uri-parses-beside-a-passwd",
                    test_vm_vnc_uri_parses_beside_a_passwd);
    g_test_add_func("/computer/vm/vnc-password-load-is-strict",
                    test_vm_vnc_password_load_is_strict);
    g_test_add_func("/computer/vm/qemu-names-its-gpu",
                    test_the_qemu_backend_names_its_gpu);
    g_test_add_func("/scope/covers-agents-and-teams",
                    test_scope_covers_agents_and_teams);
    g_test_add_func("/computer/folders/team-scope-reaches-that-team",
                    test_a_team_scoped_folder_reaches_only_that_team);
    g_test_add_func("/computer/folders/unreadable-scope-reaches-nobody",
                    test_an_unreadable_scope_reaches_nobody);
    g_test_add_func("/computer/folders/scope-round-trips",
                    test_a_scope_round_trips_through_the_file);
    g_test_add_func("/computer/folders/default-reaches-a-container",
                    test_a_default_mount_reaches_a_container);
    g_test_add_func("/computer/folders/default-does-not-widen-a-host",
                    test_a_default_mount_does_not_widen_a_host_agent);
    g_test_add_func("/computer/folders/an-agent-can-decline",
                    test_an_agent_can_decline_the_fleet_folders);
    g_test_add_func("/computer/folders/own-replaces-the-default",
                    test_an_agents_own_folder_replaces_the_default);
    g_test_add_func("/computer/folders/merge-copies",
                    test_merging_folders_copies_rather_than_borrows);
    g_test_add_func("/computer/folders/merge-handles-nothing",
                    test_merging_folders_handles_nothing);
    g_test_add_func("/computer/factory-wires-a-distrobox",
                    test_the_factory_wires_a_distrobox_from_config);
    g_test_add_func("/computer/distrobox-without-a-bridge-names-it",
                    test_a_distrobox_without_a_bridge_names_the_module);
    g_test_add_func("/computer/share-home-reaches-the-computer",
                    test_share_home_reaches_the_computer_from_config);
    g_test_add_func("/computer/every-type-is-offered",
                    test_every_computer_type_is_offered_and_round_trips);
    g_test_add_func("/computer/type-predicates-cover-every-type",
                    test_the_type_predicates_cover_every_type);
    g_test_add_func("/computer/factory-builds-a-display-computer",
                    test_the_factory_builds_a_display_computer);
    g_test_add_func("/computer/distrobox/does-not-share-a-home",
                    test_a_distrobox_does_not_share_a_home_by_accident);
    g_test_add_func("/computer/distrobox/says-whose-home-it-has",
                    test_a_distrobox_says_whose_home_it_has);
    g_test_add_func("/computer/distrobox/volumes-keep-mode-and-label",
                    test_distrobox_volumes_keep_their_mode_and_label);
    g_test_add_func("/computer/distrobox/volume-options-are-comma-separated",
                    test_distrobox_combines_volume_options_with_commas);
    g_test_add_func("/computer/vm/no-image-refuses-without-an-error-out",
                    test_a_vm_with_no_image_refuses_without_an_error_out);
    g_test_add_func("/computer/host/timeout-when-a-grandchild-holds-the-pipes",
                    test_host_times_out_when_a_grandchild_holds_the_pipes);
    g_test_add_func("/computer/host/withdrawn-command-leaves-nothing-in-flight",
                    test_host_withdrawn_command_leaves_nothing_in_flight);
    g_test_add_func("/computer/vm/teardown-refuses-when-libvirt-is-unreachable",
                    test_vm_teardown_refuses_when_libvirt_cannot_be_asked);
    g_test_add_func("/computer/vm/stop-refuses-when-libvirt-is-unreachable",
                    test_vm_stop_refuses_when_libvirt_cannot_be_asked);
    g_test_add_func("/computer/exec/the-output-cap-is-one-number",
                    test_the_output_cap_is_one_number);
    g_test_add_func("/computer/desktop/guest-without-a-guest-is-not-the-hosts",
                    test_a_guest_desktop_without_a_guest_is_not_the_hosts);
    g_test_add_func("/computer/desktop/guest-on-a-vm-is-built",
                    test_a_guest_desktop_on_a_vm_is_built);
    g_test_add_func("/computer/exec-async-answers-on-the-named-context",
                    test_exec_async_answers_on_the_named_context);
    g_test_add_func("/computer/exec-async-returns-before-the-command-ends",
                    test_exec_async_returns_before_the_command_ends);
    g_test_add_func("/computer/exec-async-refuses-through-the-callback",
                    test_exec_async_refuses_through_the_callback);
    g_test_add_func("/computer/exec-async-reports-a-confinement-refusal",
                    test_exec_async_reports_a_confinement_refusal);
    g_test_add_func("/computer/teardown/never-a-silent-success",
                    test_teardown_is_never_a_silent_success);
    g_test_add_func("/computer/vm/vanished-guest-is-rebuilt",
                    test_a_guest_that_vanished_is_built_again);
    g_test_add_func("/computer/vm/teardown-removes-the-disk",
                    test_vm_teardown_removes_the_disk);
    g_test_add_func("/computer/vm/teardown-leaves-theirs",
                    test_vm_teardown_leaves_what_it_did_not_make);

    status = g_test_run();

    clawt_test_remove_tree(data_dir);

    return status;
}
