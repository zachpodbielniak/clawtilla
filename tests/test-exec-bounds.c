/*
 * test-exec-bounds.c - A command's output and its time, bounded while it runs
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * VENTURE #786: the host, ssh and VM backends read a command's whole
 * output and cut it afterwards, so `yes` grew the daemon until it ran out
 * of memory.  VENTURE #752: the VM backend's timeout reached ssh only as
 * ConnectTimeout, so `sleep infinity` in a guest held the turn for ever.
 * VENTURE #751: a host command with no working directory ran in the
 * daemon's, so a slash-free `cat .netrc` read the operator's home.
 *
 * The ssh and VM backends share clawt_exec_run(); the VM one is driven
 * here through a fake `ssh` on PATH, so nothing leaves the machine.
 */

#include <clawtilla.h>

#include "computer/clawt-exec-output.h"
#include "computer/clawt-vm-computer-private.h"
#include "clawt-test-util.h"

#include <glib/gstdio.h>
#include <signal.h>
#include <string.h>

/* The accumulator keeps the limit and counts the rest. */
static void
test_the_accumulator_keeps_only_the_limit(void)
{
    ClawtExecOutput *output = clawt_exec_output_new(16);
    g_autofree gchar *text = NULL;
    gchar chunk[1000];
    gboolean truncated = FALSE;
    guint i;

    memset(chunk, 'a', sizeof chunk);

    for (i = 0; i < 1000; i++)
        clawt_exec_output_append(output, chunk, sizeof chunk);

    g_assert_cmpuint(clawt_exec_output_get_produced(output), ==, 1000000);

    text = clawt_exec_output_finish(output, &truncated);
    g_assert_true(truncated);
    g_assert_true(g_str_has_prefix(text, "aaaaaaaaaaaaaaaa\n\n[... output "
                                         "truncated at 16 bytes; 1000000 "
                                         "bytes were produced."));
}

/* A cut through a character takes the character with it. */
static void
test_a_cut_never_splits_a_character(void)
{
    ClawtExecOutput *output = clawt_exec_output_new(4);
    g_autofree gchar *text = NULL;
    gboolean truncated = FALSE;

    /* "abc" then a two-byte e-acute, cut after its first byte. */
    clawt_exec_output_append(output, "abc\xc3\xa9xyz", 8);

    text = clawt_exec_output_finish(output, &truncated);
    g_assert_true(truncated);
    g_assert_true(g_str_has_prefix(text, "abc\n\n[..."));
    g_assert_true(g_utf8_validate(text, -1, NULL));
}

/*
 * Output past the limit is counted and dropped as it arrives, and the
 * command still finishes normally.
 */
static void
test_run_bounds_the_output(void)
{
    const gchar *argv[] = { "/bin/sh", "-c",
                            "head -c 3000000 /dev/zero | tr '\\000' a",
                            NULL };
    g_autofree gchar *out = NULL;
    g_autofree gchar *err = NULL;
    g_autoptr(GError) error = NULL;
    gboolean truncated = FALSE;
    gint status = -1;

    g_assert_true(clawt_exec_run(argv, NULL, NULL, 60, 1, NULL, &status,
                                 &out, &err, &truncated, &error));
    g_assert_no_error(error);
    g_assert_cmpint(status, ==, 0);
    g_assert_true(truncated);
    g_assert_cmpuint(strlen(out), <,
                     (gsize)CLAWT_COMPUTER_MAX_OUTPUT_BYTES + 256);
    g_assert_nonnull(strstr(out, "3000000 bytes were produced"));
}

/*
 * The deadline is two-stage: a command that ignores SIGTERM is killed
 * after the grace, and the caller hears about the deadline.
 */
static void
test_run_enforces_the_deadline(void)
{
    g_autofree gchar *dir = g_dir_make_tmp("clawt-deadline-XXXXXX", NULL);
    g_autofree gchar *pid_file = g_build_filename(dir, "pid", NULL);
    g_autofree gchar *script = g_strdup_printf(
        "trap '' TERM; sleep 30 & echo $! > '%s'; wait; sleep 30", pid_file);
    const gchar *argv[] = { "/bin/sh", "-c", script, NULL };
    g_autoptr(GError) error = NULL;
    g_autofree gchar *pid_text = NULL;
    gint64 started = g_get_monotonic_time();
    gint64 took_ms;

    g_assert_false(clawt_exec_run(argv, NULL, NULL, 1, 1, NULL, NULL, NULL,
                                  NULL, NULL, &error));
    took_ms = (g_get_monotonic_time() - started) / 1000;

    g_assert_error(error, CLAWT_ERROR, CLAWT_ERROR_TIMEOUT);
    g_assert_cmpint(took_ms, <, 15000);

    /* The grandchild that held the pipes is the test's to end. */
    if (g_file_get_contents(pid_file, &pid_text, NULL, NULL))
        kill((pid_t)g_ascii_strtoll(pid_text, NULL, 10), SIGKILL);

    clawt_test_remove_tree(dir);
}

/*
 * A grandchild that inherited the pipes does not hold the wait once the
 * command itself has exited.
 */
static void
test_a_grandchild_does_not_hold_the_wait(void)
{
    const gchar *argv[] = { "/bin/sh", "-c", "sleep 30 & echo $!; echo done",
                            NULL };
    g_autofree gchar *out = NULL;
    g_autoptr(GError) error = NULL;
    gint64 started = g_get_monotonic_time();
    gchar *rest = NULL;
    gint64 pid;

    g_assert_true(clawt_exec_run(argv, NULL, NULL, 60, 1, NULL, NULL, &out,
                                 NULL, NULL, &error));
    g_assert_no_error(error);

    /* The grandchild's pid first, so the test can end it. */
    pid = g_ascii_strtoll(out, &rest, 10);
    g_assert_cmpint(pid, >, 0);
    kill((pid_t)pid, SIGKILL);
    g_assert_cmpstr(rest, ==, "\ndone\n");
    g_assert_cmpint((g_get_monotonic_time() - started) / 1000, <, 15000);
}

/*
 * A deadline that falls after the command exited, while a grandchild
 * still holds its pipes, is not a timeout (VENTURE #906 item 3): the
 * command finished, and its output and status are the answer.  The
 * command exits at once; its grandchild keeps stdout open past the one
 * second deadline, inside the two seconds the pipes are drained after
 * an exit.
 *
 * clawt-test: serial /exec-bounds/deadline-after-exit-is-not-a-timeout
 * (it needs the command to exit well inside its one-second deadline)
 */
static void
test_a_deadline_after_exit_is_not_a_timeout(void)
{
    const gchar *argv[] = { "/bin/sh", "-c",
                            "sleep 30 & echo $!; echo done; exit 3", NULL };
    g_autofree gchar *out = NULL;
    g_autoptr(GError) error = NULL;
    gchar *rest = NULL;
    gint status = 0;
    gint64 pid;

    g_assert_true(clawt_exec_run(argv, NULL, NULL, 1, 1, NULL, &status,
                                 &out, NULL, NULL, &error));
    g_assert_no_error(error);
    g_assert_cmpint(status, ==, 3);

    pid = g_ascii_strtoll(out, &rest, 10);
    g_assert_cmpint(pid, >, 0);
    kill((pid_t)pid, SIGKILL);
    g_assert_cmpstr(rest, ==, "\ndone\n");
}

/* A directory with a fake `ssh` in it, first on PATH. */
typedef struct {
    gchar *dir;
    gchar *saved_path;
} FakeSsh;

static void
fake_program_install(FakeSsh *fake, const gchar *name, const gchar *body)
{
    g_autofree gchar *script = NULL;
    g_autofree gchar *path = NULL;

    fake->dir = g_dir_make_tmp("clawt-fake-ssh-XXXXXX", NULL);
    script = g_build_filename(fake->dir, name, NULL);
    path = g_strdup_printf("#!/bin/sh\n%s\n", body);
    g_assert_true(g_file_set_contents(script, path, -1, NULL));
    g_assert_cmpint(g_chmod(script, 0755), ==, 0);

    fake->saved_path = g_strdup(g_getenv("PATH"));
    g_clear_pointer(&path, g_free);
    path = g_strdup_printf("%s:/usr/bin:/bin", fake->dir);
    g_setenv("PATH", path, TRUE);
}

static void
fake_ssh_install(FakeSsh *fake, const gchar *body)
{
    fake_program_install(fake, "ssh", body);
}

static void
fake_ssh_remove(FakeSsh *fake)
{
    if (fake->saved_path != NULL)
        g_setenv("PATH", fake->saved_path, TRUE);

    clawt_test_remove_tree(fake->dir);
    g_free(fake->dir);
    g_free(fake->saved_path);
}

/*
 * A container's input path runs as the other backends do (VENTURE #906
 * item 5): through clawt_exec_run(), which bounds each stream as it is
 * read and stops the command when the caller cancels.  It went through
 * a g_subprocess_communicate_utf8() of its own, which read the whole
 * output before cutting it and, once started, waited out the deadline
 * whatever the cancellable said.  podman is a script on PATH.
 */
static gpointer
cancel_soon(gpointer data)
{
    g_usleep(300 * 1000);
    g_cancellable_cancel(G_CANCELLABLE(data));
    return NULL;
}

static void
test_container_input_runs_bounded(void)
{
    FakeSsh fake = { 0 };
    g_autoptr(ClawtPodBridge) bridge = clawt_pod_bridge_new(NULL);
    g_autoptr(ClawtComputer) box = clawt_container_computer_new(
        "bounded", bridge, "registry.fedoraproject.org/fedora:45");
    const gchar *argv[] = { "cat", NULL };

    /* Whatever podman is asked, it prints 3 MiB -- or, held, waits. */
    fake_program_install(&fake, "podman",
        "if [ -e \"$(dirname \"$0\")/hold\" ]; then exec sleep 30; fi\n"
        "head -c 3145728 /dev/zero | tr '\\0' a");

    {
        g_autoptr(GError) error = NULL;
        g_autoptr(ClawtExecResult) result = clawt_computer_exec_input(
            box, argv, NULL, "in", 30, NULL, &error);

        g_assert_no_error(error);
        g_assert_nonnull(result);
        g_assert_true(clawt_exec_result_get_truncated(result));
        g_assert_cmpuint(strlen(clawt_exec_result_get_stdout(result)), <=,
                         CLAWT_COMPUTER_MAX_OUTPUT_BYTES + 1024);
    }

    /* Held, the way a command reads input it never gets to the end of.
     * A file, not a variable: the child's environment is the allowlist. */
    {
        g_autofree gchar *hold = g_build_filename(fake.dir, "hold", NULL);

        g_assert_true(g_file_set_contents(hold, "", 0, NULL));
    }
    {
        g_autoptr(GError) error = NULL;
        g_autoptr(GCancellable) cancellable = g_cancellable_new();
        g_autoptr(ClawtExecResult) result = NULL;
        GThread *canceller = g_thread_new("cancel", cancel_soon,
                                          cancellable);
        gint64 started = g_get_monotonic_time();

        result = clawt_computer_exec_input(box, argv, NULL, "in", 20,
                                           cancellable, &error);
        g_thread_join(canceller);
        g_assert_null(result);
        g_assert_error(error, G_IO_ERROR, G_IO_ERROR_CANCELLED);
        g_assert_cmpint((g_get_monotonic_time() - started) / 1000, <, 10000);
    }

    fake_ssh_remove(&fake);
}

static ClawtComputer *
reachable_vm(void)
{
    ClawtComputer *vm = clawt_vm_computer_new("bounded", CLAWT_VM_BACKEND_QEMU,
                                              NULL);

    clawt_vm_computer_set_ssh(CLAWT_VM_COMPUTER(vm), "root", NULL,
                              "127.0.0.1", 2222);

    return vm;
}

/* A guest command that never ends is stopped at its deadline (#752). */
static void
test_a_vm_command_is_stopped_at_its_deadline(void)
{
    FakeSsh fake = { 0 };
    g_autoptr(ClawtComputer) vm = NULL;
    g_autoptr(ClawtExecResult) result = NULL;
    g_autoptr(GError) error = NULL;
    const gchar *argv[] = { "sleep", "infinity", NULL };
    gint64 started;

    fake_ssh_install(&fake, "exec sleep 20");
    vm = reachable_vm();

    started = g_get_monotonic_time();
    result = clawt_computer_exec(vm, argv, NULL, 1, NULL, &error);

    g_assert_null(result);
    g_assert_error(error, CLAWT_ERROR, CLAWT_ERROR_TIMEOUT);
    g_assert_cmpint((g_get_monotonic_time() - started) / 1000, <, 15000);

    fake_ssh_remove(&fake);
}

/* And a guest command printing without end is bounded as it reads (#786). */
static void
test_a_vm_commands_output_is_bounded(void)
{
    FakeSsh fake = { 0 };
    g_autoptr(ClawtComputer) vm = NULL;
    g_autoptr(ClawtExecResult) result = NULL;
    g_autoptr(GError) error = NULL;
    const gchar *argv[] = { "cat", "/dev/zero", NULL };

    fake_ssh_install(&fake, "head -c 3000000 /dev/zero | tr '\\000' b");
    vm = reachable_vm();

    result = clawt_computer_exec(vm, argv, NULL, 60, NULL, &error);

    g_assert_no_error(error);
    g_assert_nonnull(result);
    g_assert_true(clawt_exec_result_get_truncated(result));
    g_assert_cmpuint(strlen(clawt_exec_result_get_stdout(result)), <,
                     (gsize)CLAWT_COMPUTER_MAX_OUTPUT_BYTES + 256);

    fake_ssh_remove(&fake);
}

/*
 * A byte that is not UTF-8 costs that byte: the command ran, and its exit
 * status, the rest of its output and its other stream are the answer.
 */
static void
test_output_that_is_not_utf8_is_still_an_answer(void)
{
    const gchar *argv[] = { "/bin/sh", "-c",
                            "printf 'a\\377b\\000c'; echo oops >&2; exit 3",
                            NULL };
    g_autofree gchar *made = g_dir_make_tmp("clawt-utf8-XXXXXX", NULL);
    g_autofree gchar *out = NULL;
    g_autofree gchar *err = NULL;
    g_autoptr(ClawtSandbox) sandbox = NULL;
    g_autoptr(ClawtComputer) host = NULL;
    g_autoptr(ClawtExecResult) result = NULL;
    g_autoptr(GError) error = NULL;
    gint status = -1;

    g_assert_true(clawt_exec_run(argv, NULL, NULL, 30, 1, NULL, &status, &out,
                                 &err, NULL, &error));
    g_assert_no_error(error);
    g_assert_cmpint(status, ==, 3);
    g_assert_cmpstr(out, ==, "a\xef\xbf\xbd" "b\xef\xbf\xbd" "c");
    g_assert_cmpstr(err, ==, "oops\n");

    sandbox = clawt_sandbox_new(CLAWT_CONFINE_NONE, made);
    host = clawt_host_computer_new("bytes", sandbox);
    result = clawt_computer_exec(host, argv, NULL, 30, NULL, &error);
    g_assert_no_error(error);
    g_assert_cmpint(clawt_exec_result_get_exit_status(result), ==, 3);
    g_assert_cmpstr(clawt_exec_result_get_stdout(result), ==, out);
    g_assert_cmpstr(clawt_exec_result_get_stderr(result), ==, "oops\n");

    clawt_test_remove_tree(made);
}

/*
 * A command in the guest's graphical session has a deadline of its own.
 * Only the connection had one, so a guest that hung after that held the
 * thread that takes pictures of it for ever.
 */
static void
test_a_vm_session_command_is_stopped_at_its_deadline(void)
{
    FakeSsh fake = { 0 };
    g_autoptr(ClawtComputer) vm = NULL;
    g_autoptr(ClawtGuestDesktop) desktop = clawt_guest_desktop_new("clawt");
    g_autoptr(GError) error = NULL;
    g_autofree gchar *none = NULL;
    g_autofree gchar *large = NULL;
    gchar *tail[] = { (gchar *)"gdbus", (gchar *)"call", NULL };
    gint64 started;

    fake_ssh_install(&fake, "exec sleep 20");
    vm = reachable_vm();
    clawt_vm_computer_set_desktop(CLAWT_VM_COMPUTER(vm), desktop);
    clawt_vm_computer_test_set_session_timeout(CLAWT_VM_COMPUTER(vm), 1);

    started = g_get_monotonic_time();
    none = clawt_vm_computer_session_run(CLAWT_VM_COMPUTER(vm), tail, &error);
    g_assert_null(none);
    g_assert_error(error, CLAWT_ERROR, CLAWT_ERROR_TIMEOUT);
    g_assert_cmpint((g_get_monotonic_time() - started) / 1000, <, 15000);
    g_clear_error(&error);
    fake_ssh_remove(&fake);

    /* And a frame, larger than any output an agent is shown, is whole. */
    memset(&fake, 0, sizeof fake);
    fake_ssh_install(&fake, "head -c 3000000 /dev/zero | tr '\\000' b");
    clawt_vm_computer_test_set_session_timeout(CLAWT_VM_COMPUTER(vm), 60);
    large = clawt_vm_computer_session_run(CLAWT_VM_COMPUTER(vm), tail, &error);
    g_assert_no_error(error);
    g_assert_cmpuint(strlen(large), ==, 3000000);

    fake_ssh_remove(&fake);
}

/*
 * A distrobox that could not be removed is still there: the error is
 * reported and the computer is not called absent, or the next start would
 * build over a box nobody removed.
 */
static void
test_a_distrobox_that_stays_is_not_absent(void)
{
    FakeSsh fake = { 0 };
    g_autoptr(ClawtPodBridge) bridge =
        clawt_pod_bridge_new(CLAWT_TEST_POD_MODULE_DIR);
    g_autoptr(ClawtComputer) box = NULL;
    g_autoptr(GError) error = NULL;
    g_autofree gchar *flag = NULL;

    fake_program_install(&fake, "distrobox",
        "[ \"$1\" = rm ] || exit 0\n"
        "[ -e \"$(dirname \"$0\")/ok\" ] && exit 0\n"
        "echo 'the box is in use' >&2; exit 1");
    flag = g_build_filename(fake.dir, "ok", NULL);

    if (!clawt_pod_bridge_load_module_for(bridge, "distrobox", NULL,
                                          &error)) {
        g_test_skip(error->message);
        fake_ssh_remove(&fake);
        return;
    }

    box = clawt_distrobox_computer_new("stays", bridge, NULL);
    clawt_computer_set_state(box, CLAWT_COMPUTER_STATE_RUNNING, NULL);

    g_assert_false(clawt_computer_teardown(box, &error));
    g_assert_nonnull(error);
    g_assert_cmpint(clawt_computer_get_state(box), ==,
                    CLAWT_COMPUTER_STATE_ERROR);
    g_clear_error(&error);

    g_assert_true(g_file_set_contents(flag, "", -1, NULL));
    g_assert_true(clawt_computer_teardown(box, &error));
    g_assert_no_error(error);
    g_assert_cmpint(clawt_computer_get_state(box), ==,
                    CLAWT_COMPUTER_STATE_ABSENT);

    fake_ssh_remove(&fake);
}

/*
 * A host command that names no directory runs in the root (#751), so a
 * relative name means the workspace's file.
 */
static void
test_a_host_command_runs_in_its_root(void)
{
    g_autofree gchar *made = g_dir_make_tmp("clawt-cwd-XXXXXX", NULL);
    g_autofree gchar *root = clawt_canonicalize_missing(made);
    g_autoptr(ClawtSandbox) sandbox = NULL;
    g_autoptr(ClawtComputer) host = NULL;
    g_autoptr(ClawtExecResult) result = NULL;
    g_autoptr(GError) error = NULL;
    g_autofree gchar *expected = NULL;
    const gchar *argv[] = { "pwd", NULL };

    sandbox = clawt_sandbox_new(CLAWT_CONFINE_WORKSPACE, root);
    host = clawt_host_computer_new("rooted", sandbox);

    result = clawt_computer_exec(host, argv, NULL, 10, NULL, &error);
    g_assert_no_error(error);
    expected = g_strconcat(root, "\n", NULL);
    g_assert_cmpstr(clawt_exec_result_get_stdout(result), ==, expected);

    clawt_test_remove_tree(root);
}

/*
 * The most specific mount decides whether put_file may write (#788).  It
 * used to be whichever mount matched last, so declaring the read-only
 * directory before the read-write one around it left it writable.
 */
static void
test_the_most_specific_mount_decides(void)
{
    g_autofree gchar *made = g_dir_make_tmp("clawt-mounts-XXXXXX", NULL);
    g_autofree gchar *base = clawt_canonicalize_missing(made);
    g_autofree gchar *root = g_build_filename(base, "workspace", NULL);
    g_autofree gchar *project = g_build_filename(base, "project", NULL);
    g_autofree gchar *keys = g_build_filename(project, "keys", NULL);
    g_autofree gchar *local = g_build_filename(base, "payload", NULL);
    g_autofree gchar *into_keys = g_build_filename(keys, "planted", NULL);
    g_autofree gchar *into_project = g_build_filename(project, "fine", NULL);
    g_autoptr(ClawtSandbox) sandbox = NULL;
    g_autoptr(ClawtComputer) host = NULL;
    g_autoptr(ClawtMount) ro = NULL;
    g_autoptr(ClawtMount) rw = NULL;
    g_autoptr(GError) error = NULL;

    g_assert_cmpint(g_mkdir_with_parents(root, 0700), ==, 0);
    g_assert_cmpint(g_mkdir_with_parents(keys, 0700), ==, 0);
    g_assert_true(g_file_set_contents(local, "x", -1, NULL));

    sandbox = clawt_sandbox_new(CLAWT_CONFINE_WORKSPACE, root);
    host = clawt_host_computer_new("mounted", sandbox);

    ro = clawt_mount_new(keys, keys);
    clawt_mount_set_mode(ro, CLAWT_MOUNT_MODE_RO);
    rw = clawt_mount_new(project, project);
    clawt_mount_set_mode(rw, CLAWT_MOUNT_MODE_RW);
    clawt_computer_add_mount(host, ro);
    clawt_computer_add_mount(host, rw);
    g_assert_true(clawt_computer_start(host, &error));
    g_assert_no_error(error);

    g_assert_false(clawt_computer_put_file(host, local, into_keys, &error));
    g_assert_error(error, CLAWT_ERROR, CLAWT_ERROR_CONFINEMENT);
    g_clear_error(&error);
    g_assert_false(g_file_test(into_keys, G_FILE_TEST_EXISTS));

    g_assert_true(clawt_computer_put_file(host, local, into_project,
                                          &error));
    g_assert_no_error(error);

    clawt_test_remove_tree(base);
}

int
main(int argc, char *argv[])
{
    g_test_init(&argc, &argv, NULL);

    g_test_add_func("/exec-bounds/accumulator-keeps-the-limit",
                    test_the_accumulator_keeps_only_the_limit);
    g_test_add_func("/exec-bounds/cut-never-splits-a-character",
                    test_a_cut_never_splits_a_character);
    g_test_add_func("/exec-bounds/run-bounds-output",
                    test_run_bounds_the_output);
    g_test_add_func("/exec-bounds/run-enforces-deadline",
                    test_run_enforces_the_deadline);
    g_test_add_func("/exec-bounds/container-input-runs-bounded",
                    test_container_input_runs_bounded);
    g_test_add_func("/exec-bounds/deadline-after-exit-is-not-a-timeout",
                    test_a_deadline_after_exit_is_not_a_timeout);
    g_test_add_func("/exec-bounds/grandchild-does-not-hold",
                    test_a_grandchild_does_not_hold_the_wait);
    g_test_add_func("/exec-bounds/vm-deadline",
                    test_a_vm_command_is_stopped_at_its_deadline);
    g_test_add_func("/exec-bounds/not-utf8-is-still-an-answer",
                    test_output_that_is_not_utf8_is_still_an_answer);
    g_test_add_func("/exec-bounds/vm-session-deadline",
                    test_a_vm_session_command_is_stopped_at_its_deadline);
    g_test_add_func("/exec-bounds/distrobox-that-stays",
                    test_a_distrobox_that_stays_is_not_absent);
    g_test_add_func("/exec-bounds/vm-output-bounded",
                    test_a_vm_commands_output_is_bounded);
    g_test_add_func("/exec-bounds/most-specific-mount-decides",
                    test_the_most_specific_mount_decides);
    g_test_add_func("/exec-bounds/host-runs-in-its-root",
                    test_a_host_command_runs_in_its_root);

    return g_test_run();
}
