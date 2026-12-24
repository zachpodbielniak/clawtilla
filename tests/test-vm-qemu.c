/*
 * test-vm-qemu.c - Starting and stopping a qemu that is ours
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * The qemu backend has no hypervisor to ask, so what is known about the
 * guest is the child process and nothing else.  These drive it with a
 * stand-in: a script that makes the QMP socket, holds the disk the way
 * qemu's image lock does, and takes a moment to go when it is told to.
 */

#include <clawtilla.h>

#include <gio/gunixsocketaddress.h>
#include <glib/gstdio.h>
#include <signal.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "clawt-test-util.h"

/* Where everything of this binary's lives, set once in main(). */
static gchar *root = NULL;

typedef struct {
	gchar         *dir;
	gchar         *qemu;
	gchar         *pid_file;
	gchar         *starts;
	gchar         *refuse;
	ClawtComputer *computer;
} Guest;

static void
write_program(
	const gchar *path,
	const gchar *body
){
	g_autofree gchar *text = g_strconcat("#!/bin/bash\n", body, NULL);

	g_assert_true(g_file_set_contents(path, text, -1, NULL));
	g_assert_cmpint(g_chmod(path, 0755), ==, 0);
}

static void
guest_setup(
	Guest       *guest,
	const gchar *agent
){
	g_autofree gchar *image = NULL;
	g_autofree gchar *script = NULL;

	guest->dir = g_build_filename(root, agent, NULL);
	g_assert_cmpint(g_mkdir_with_parents(guest->dir, 0700), ==, 0);
	guest->qemu = g_build_filename(guest->dir, "qemu", NULL);
	guest->pid_file = g_build_filename(guest->dir, "pid", NULL);
	guest->starts = g_build_filename(guest->dir, "starts", NULL);
	guest->refuse = g_build_filename(guest->dir, "refuse", NULL);
	image = g_build_filename(guest->dir, "base.qcow2", NULL);
	g_assert_true(g_file_set_contents(image, "base", -1, NULL));

	/*
	 * `disk` is a directory, made by one and only one at a time.  The
	 * socket is left behind at exit, as a killed qemu leaves it.
	 */
	script = g_strdup_printf(
		"cd '%s' || exit 1\n"
		"if [ -e refuse ]; then echo 'no such machine' >&2; exit 1; fi\n"
		"mkdir disk || { echo 'the disk is in use' >&2; exit 1; }\n"
		"trap 'sleep 0.6; rmdir disk; exit 0' TERM\n"
		"echo $$ > pid; echo x >> starts\n"
		"for word in \"$@\"; do\n"
		"  case \"$word\" in unix:*,server=on*)\n"
		"    word=${word#unix:}; : > \"${word%%%%,*}\";;\n"
		"  esac\n"
		"done\n"
		"while [ ! -e die ]; do sleep 0.05; done\n"
		"rmdir disk\n", guest->dir);
	write_program(guest->qemu, script);

	guest->computer = clawt_vm_computer_new(agent, CLAWT_VM_BACKEND_QEMU,
	                                        NULL);
	clawt_vm_computer_set_image(CLAWT_VM_COMPUTER(guest->computer), image);
	clawt_vm_computer_set_emulator(CLAWT_VM_COMPUTER(guest->computer),
	                               guest->qemu);
	clawt_vm_computer_set_ssh(CLAWT_VM_COMPUTER(guest->computer), NULL, NULL,
	                          "127.0.0.1", 1);
	clawt_vm_computer_set_cloud_init(CLAWT_VM_COMPUTER(guest->computer),
	                                 FALSE);
}

static guint
guest_starts(
	Guest *guest
){
	g_autofree gchar *text = NULL;

	if (!g_file_get_contents(guest->starts, &text, NULL, NULL))
		return 0;

	return clawt_test_count_substrings(text, "x");
}

static GPid
guest_pid(
	Guest *guest
){
	g_autofree gchar *text = NULL;

	g_assert_true(g_file_get_contents(guest->pid_file, &text, NULL, NULL));

	return (GPid)g_ascii_strtoll(text, NULL, 10);
}

static void
guest_teardown(
	Guest *guest
){
	g_autoptr(GError) error = NULL;

	g_assert_true(clawt_computer_stop(guest->computer, &error));
	g_assert_no_error(error);
	g_clear_object(&guest->computer);
	g_free(guest->dir);
	g_free(guest->qemu);
	g_free(guest->pid_file);
	g_free(guest->starts);
	g_free(guest->refuse);
}

/*
 * A stop is over when qemu has gone, so a start straight after it finds
 * the disk free.  It used to signal and forget, and the next qemu ran
 * against a disk the last one still held.
 */
static void
test_stop_waits_for_qemu(
	void
){
	Guest guest = { 0 };
	g_autoptr(GError) error = NULL;
	GPid pid;

	guest_setup(&guest, "waits");
	g_assert_true(clawt_computer_start(guest.computer, &error));
	g_assert_no_error(error);
	pid = guest_pid(&guest);
	g_assert_cmpint(kill(pid, 0), ==, 0);

	g_assert_true(clawt_computer_stop(guest.computer, &error));
	g_assert_no_error(error);
	g_assert_cmpint(kill(pid, 0), !=, 0);

	g_assert_true(clawt_computer_start(guest.computer, &error));
	g_assert_no_error(error);
	g_assert_cmpuint(guest_starts(&guest), ==, 2);

	guest_teardown(&guest);
}

/*
 * A guest that shut itself down is started again.  The child was gone and
 * the state still said running, so every later start said yes and did
 * nothing.
 */
static void
test_start_after_the_guest_went(
	void
){
	Guest guest = { 0 };
	g_autoptr(GError) error = NULL;
	g_autofree gchar *die = NULL;
	gint64 until = g_get_monotonic_time() + 20 * G_USEC_PER_SEC;
	GPid pid;

	guest_setup(&guest, "went");
	die = g_build_filename(guest.dir, "die", NULL);
	g_assert_true(clawt_computer_start(guest.computer, &error));
	g_assert_no_error(error);
	pid = guest_pid(&guest);

	g_assert_true(g_file_set_contents(die, "", -1, NULL));
	while (kill(pid, 0) == 0) {
		g_assert_cmpint(g_get_monotonic_time(), <, until);
		g_usleep(10 * 1000);
	}
	/* Reaped, and GLib's own thread has recorded it a moment later. */
	g_usleep(100 * 1000);
	g_unlink(die);

	g_assert_true(clawt_computer_start(guest.computer, &error));
	g_assert_no_error(error);
	g_assert_cmpuint(guest_starts(&guest), ==, 2);
	g_assert_cmpint(clawt_computer_get_state(guest.computer), ==,
	                CLAWT_COMPUTER_STATE_RUNNING);

	guest_teardown(&guest);
}

/*
 * The last run's QMP socket is not evidence that this one came up: a qemu
 * that refuses its command line is a failed start, in its own words.
 */
static void
test_an_old_socket_is_not_a_start(
	void
){
	Guest guest = { 0 };
	g_autoptr(GError) error = NULL;

	guest_setup(&guest, "stale");
	g_assert_true(clawt_computer_start(guest.computer, &error));
	g_assert_no_error(error);
	g_assert_true(clawt_computer_stop(guest.computer, &error));
	g_assert_no_error(error);

	g_assert_true(g_file_set_contents(guest.refuse, "", -1, NULL));
	g_assert_false(clawt_computer_start(guest.computer, &error));
	g_assert_error(error, CLAWT_ERROR, CLAWT_ERROR_COMPUTER_PROVISION);
	g_assert_nonnull(strstr(error->message, "no such machine"));
	g_clear_error(&error);
	g_assert_cmpint(clawt_computer_get_state(guest.computer), ==,
	                CLAWT_COMPUTER_STATE_ERROR);

	guest_teardown(&guest);
}

/*
 * The recorded ssh port was taken by something else while the guest was
 * off: the guest starts on another, and that one is recorded and handed
 * to qemu.
 */
static void
test_a_taken_port_is_moved(
	void
){
	Guest guest = { 0 };
	g_autoptr(GSocketListener) other = g_socket_listener_new();
	g_autoptr(GError) error = NULL;
	g_autoptr(ClawtComputer) unpinned = NULL;
	g_autofree gchar *image = NULL;
	g_autofree gchar *state = NULL;
	g_autofree gchar *path = NULL;
	g_autofree gchar *text = NULL;
	g_autofree gchar *line = NULL;
	g_autofree gchar *forward = NULL;
	g_auto(GStrv) argv = NULL;
	guint16 taken;
	guint moved;

	guest_setup(&guest, "taken");

	/* The fixture's names its own route; this one leaves it to clawtilla. */
	image = g_build_filename(guest.dir, "base.qcow2", NULL);
	unpinned = clawt_vm_computer_new("taken", CLAWT_VM_BACKEND_QEMU, NULL);
	clawt_vm_computer_set_image(CLAWT_VM_COMPUTER(unpinned), image);
	clawt_vm_computer_set_emulator(CLAWT_VM_COMPUTER(unpinned), guest.qemu);
	clawt_vm_computer_set_cloud_init(CLAWT_VM_COMPUTER(unpinned), FALSE);

	taken = g_socket_listener_add_any_inet_port(other, NULL, &error);
	g_assert_no_error(error);
	state = g_build_filename(g_get_user_data_dir(), "clawtilla", "vms",
	                         "taken", NULL);
	g_assert_cmpint(g_mkdir_with_parents(state, 0700), ==, 0);
	path = g_build_filename(state, "ssh-port", NULL);
	text = g_strdup_printf("%u\n", taken);
	g_assert_true(g_file_set_contents(path, text, -1, NULL));

	g_assert_true(clawt_computer_start(unpinned, &error));
	g_assert_no_error(error);

	moved = clawt_vm_computer_get_ssh_port(CLAWT_VM_COMPUTER(unpinned));
	g_assert_cmpuint(moved, !=, taken);
	g_clear_pointer(&text, g_free);
	g_assert_true(g_file_get_contents(path, &text, NULL, NULL));
	g_assert_cmpuint((guint)g_ascii_strtoull(text, NULL, 10), ==, moved);

	argv = clawt_vm_computer_build_qemu_argv(CLAWT_VM_COMPUTER(unpinned),
	                                         "/nowhere");
	line = g_strjoinv(" ", argv);
	forward = g_strdup_printf(":%u-", moved);
	g_assert_nonnull(strstr(line, forward));

	g_assert_true(clawt_computer_stop(unpinned, &error));
	g_assert_no_error(error);
	g_socket_listener_close(other);
	guest_teardown(&guest);
}

/* Another object for the same guest, as `computer start` and an agent's
 * own start each make one. */
static ClawtComputer *
guest_again(
	Guest       *guest,
	const gchar *agent
){
	ClawtComputer *again = clawt_vm_computer_new(agent, CLAWT_VM_BACKEND_QEMU,
	                                             NULL);
	g_autofree gchar *image = g_build_filename(guest->dir, "base.qcow2", NULL);

	clawt_vm_computer_set_image(CLAWT_VM_COMPUTER(again), image);
	clawt_vm_computer_set_emulator(CLAWT_VM_COMPUTER(again), guest->qemu);
	clawt_vm_computer_set_ssh(CLAWT_VM_COMPUTER(again), NULL, NULL,
	                          "127.0.0.1", 1);
	clawt_vm_computer_set_cloud_init(CLAWT_VM_COMPUTER(again), FALSE);

	return again;
}

/*
 * The guest outlives the object that started it, and the next object
 * joins it and can stop it.  Freeing the first sent qemu SIGTERM.
 */
static void
test_the_guest_outlives_its_object(
	void
){
	Guest guest = { 0 };
	g_autoptr(GError) error = NULL;
	g_autoptr(ClawtComputer) first = NULL;
	GPid pid;

	guest_setup(&guest, "outlives");
	first = guest_again(&guest, "outlives");
	g_assert_true(clawt_computer_start(first, &error));
	g_assert_no_error(error);
	pid = guest_pid(&guest);
	g_clear_object(&first);

	/* Longer than the stand-in takes to go when it is told to. */
	g_usleep(1200 * 1000);
	g_assert_cmpint(kill(pid, 0), ==, 0);

	g_assert_true(clawt_computer_start(guest.computer, &error));
	g_assert_no_error(error);
	g_assert_cmpuint(guest_starts(&guest), ==, 1);
	g_assert_cmpint(clawt_computer_get_state(guest.computer), ==,
	                CLAWT_COMPUTER_STATE_RUNNING);

	/* a third, that never started anything, takes it down */
	first = guest_again(&guest, "outlives");
	g_assert_true(clawt_computer_stop(first, &error));
	g_assert_no_error(error);
	g_assert_cmpint(kill(pid, 0), !=, 0);

	/* and the second does not go on believing it runs */
	g_assert_true(clawt_computer_start(guest.computer, &error));
	g_assert_no_error(error);
	g_assert_cmpuint(guest_starts(&guest), ==, 2);

	/* the process's end is the guest's */
	pid = guest_pid(&guest);
	clawt_vm_computer_end_qemus(20);
	g_assert_cmpint(kill(pid, 0), !=, 0);

	guest_teardown(&guest);
}

/*
 * A qemu this process did not start answers on the guest's socket: no
 * second one is run, it is not called stopped, and its disk is kept.
 */
static void
test_a_stray_qemu_keeps_its_disk(
	void
){
	Guest guest = { 0 };
	g_autoptr(GSocketListener) stray = g_socket_listener_new();
	g_autoptr(GSocketAddress) address = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *dir = NULL;
	g_autofree gchar *path = NULL;
	g_autofree gchar *disk = NULL;
	g_autofree gchar *pid = NULL;

	guest_setup(&guest, "stray");
	g_assert_true(clawt_computer_provision(guest.computer, &error));
	g_assert_no_error(error);
	disk = g_build_filename(g_get_user_data_dir(), "clawtilla", "vms",
	                        "stray", "overlay.qcow2", NULL);
	g_assert_true(g_file_test(disk, G_FILE_TEST_EXISTS));

	dir = g_build_filename(g_get_user_runtime_dir(), "clawtilla", "vm", NULL);
	g_assert_cmpint(g_mkdir_with_parents(dir, 0700), ==, 0);
	path = g_build_filename(dir, "clawt-stray", NULL);
	g_unlink(path);
	address = g_unix_socket_address_new(path);
	g_assert_true(g_socket_listener_add_address(
		stray, address, G_SOCKET_TYPE_STREAM, G_SOCKET_PROTOCOL_DEFAULT, NULL,
		NULL, &error));
	g_assert_no_error(error);
	pid = g_strdup_printf("(pid %d)", (gint)getpid());

	g_assert_false(clawt_computer_start(guest.computer, &error));
	g_assert_error(error, CLAWT_ERROR, CLAWT_ERROR_COMPUTER_PROVISION);
	g_assert_nonnull(strstr(error->message, pid));
	g_clear_error(&error);
	g_assert_cmpuint(guest_starts(&guest), ==, 0);

	g_assert_false(clawt_computer_stop(guest.computer, &error));
	g_clear_error(&error);
	g_assert_false(clawt_computer_teardown(guest.computer, &error));
	g_assert_nonnull(strstr(error->message, pid));
	g_clear_error(&error);
	g_assert_true(g_file_test(disk, G_FILE_TEST_EXISTS));

	/* gone, with its socket left behind */
	g_socket_listener_close(stray);
	g_assert_true(clawt_computer_teardown(guest.computer, &error));
	g_assert_no_error(error);
	g_assert_false(g_file_test(disk, G_FILE_TEST_EXISTS));

	guest_teardown(&guest);
}

gint
main(
	gint    argc,
	gchar **argv
){
	g_autofree gchar *bin = NULL;
	g_autofree gchar *data = NULL;
	g_autofree gchar *runtime = NULL;
	g_autofree gchar *path = NULL;
	g_autofree gchar *tool = NULL;
	gint status;

	/* Before anything asks GLib for either directory: it remembers. */
	root = g_dir_make_tmp("clawt-qemu-XXXXXX", NULL);
	g_assert_nonnull(root);
	bin = g_build_filename(root, "bin", NULL);
	data = g_build_filename(root, "data", NULL);
	runtime = g_build_filename(root, "run", NULL);
	g_assert_cmpint(g_mkdir_with_parents(bin, 0700), ==, 0);
	g_assert_cmpint(g_mkdir_with_parents(runtime, 0700), ==, 0);
	g_setenv("XDG_DATA_HOME", data, TRUE);
	g_setenv("XDG_RUNTIME_DIR", runtime, TRUE);
	path = g_strdup_printf("%s:%s", bin, g_getenv("PATH"));
	g_setenv("PATH", path, TRUE);

	/* `create ... OVERLAY SIZE` makes it; `info` cannot say. */
	tool = g_build_filename(bin, "qemu-img", NULL);
	write_program(tool, "[ \"$1\" = create ] && : > \"${@: -2:1}\"\n");

	g_test_init(&argc, &argv, NULL);
	g_test_add_func("/vm-qemu/stop-waits", test_stop_waits_for_qemu);
	g_test_add_func("/vm-qemu/start-after-it-went",
	                test_start_after_the_guest_went);
	g_test_add_func("/vm-qemu/old-socket", test_an_old_socket_is_not_a_start);

	g_test_add_func("/vm-qemu/taken-port", test_a_taken_port_is_moved);
	g_test_add_func("/vm-qemu/outlives-its-object",
	                test_the_guest_outlives_its_object);
	g_test_add_func("/vm-qemu/a-stray-keeps-its-disk",
	                test_a_stray_qemu_keeps_its_disk);

	status = g_test_run();

	clawt_test_remove_tree(root);
	g_free(root);

	return status;
}
