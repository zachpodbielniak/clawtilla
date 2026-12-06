/*
 * test-host-exec-group.c - A host exec timeout kills the process group
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * g_subprocess_force_exit() on the direct child left `bash -c 'sleep 60 &'`
 * alive: the shell had already exited, and the sleep was still in the
 * group holding the pipes.  These tests find that process by an argv
 * marker, never by the name "sleep", so an unrelated sleep on the machine
 * cannot satisfy them.
 */

#include <clawtilla.h>

#include <errno.h>
#include <signal.h>
#include <string.h>
#include <unistd.h>

#include <glib/gstdio.h>

#include "clawt-test-util.h"

/*
 * Whether any process has @marker as one whole argv element.
 *
 * /proc/pid/cmdline is NUL-separated.  Matching an element, rather than a
 * substring, keeps the bash -c script that contains the marker from
 * looking like the sleeper it started.
 */
static gboolean
marker_alive(const gchar *marker)
{
	GDir *proc;
	const gchar *name;
	gboolean found = FALSE;

	proc = g_dir_open("/proc", 0, NULL);

	if (proc == NULL)
		return FALSE;

	while (!found && (name = g_dir_read_name(proc)) != NULL) {
		g_autofree gchar *path = NULL;
		g_autofree gchar *contents = NULL;
		gsize length = 0;
		gsize i;

		if (!g_ascii_isdigit(name[0]))
			continue;

		path = g_strdup_printf("/proc/%s/cmdline", name);

		if (!g_file_get_contents(path, &contents, &length, NULL))
			continue;

		for (i = 0; i < length; i += strlen(contents + i) + 1) {
			if (g_strcmp0(contents + i, marker) == 0) {
				found = TRUE;
				break;
			}
		}
	}

	g_dir_close(proc);

	return found;
}

/* SIGKILL every process whose argv contains @marker, so a survivor of a
 * setsid case or a failed assertion does not outlive the test. */
static void
marker_kill(const gchar *marker)
{
	GDir *proc;
	const gchar *name;

	proc = g_dir_open("/proc", 0, NULL);

	if (proc == NULL)
		return;

	while ((name = g_dir_read_name(proc)) != NULL) {
		g_autofree gchar *path = NULL;
		g_autofree gchar *contents = NULL;
		gsize length = 0;
		gsize i;

		if (!g_ascii_isdigit(name[0]))
			continue;

		path = g_strdup_printf("/proc/%s/cmdline", name);

		if (!g_file_get_contents(path, &contents, &length, NULL))
			continue;

		for (i = 0; i < length; i += strlen(contents + i) + 1) {
			if (g_strcmp0(contents + i, marker) == 0) {
				pid_t pid = (pid_t)g_ascii_strtoll(name, NULL, 10);

				if (pid > 1)
					(void)kill(pid, SIGKILL);

				break;
			}
		}
	}

	g_dir_close(proc);
}

/*
 * TRUE once nothing with @marker is left, or FALSE if it lasts the whole
 * two seconds.  Polling returns as soon as it is gone; the bound is what
 * "2 s later" means, not a sleep the passing case has to sit through.
 */
static gboolean
marker_gone(const gchar *marker)
{
	gint64 deadline;

	deadline = g_get_monotonic_time() + 2 * G_USEC_PER_SEC;

	do {
		if (!marker_alive(marker))
			return TRUE;

		g_usleep(50 * 1000);
	} while (g_get_monotonic_time() < deadline);

	return !marker_alive(marker);
}

typedef struct {
	gchar         *root;
	ClawtSandbox  *sandbox;
	ClawtComputer *computer;
} HostFixture;

static void
host_setup(HostFixture *fixture)
{
	fixture->root = g_dir_make_tmp("clawt-host-exec-XXXXXX", NULL);
	fixture->sandbox = clawt_sandbox_new(CLAWT_CONFINE_WORKSPACE,
	                                     fixture->root);
	fixture->computer = clawt_host_computer_new("chief", fixture->sandbox);
	g_assert_true(clawt_computer_start(fixture->computer, NULL));
}

static void
host_teardown(HostFixture *fixture)
{
	g_clear_object(&fixture->computer);
	g_clear_object(&fixture->sandbox);
	/* g_rmdir leaves a non-empty fixture (the redirect sink, the X
	 * server's files) and the suite litter check fails the run. */
	clawt_test_remove_tree(fixture->root);
	g_clear_pointer(&fixture->root, g_free);
}

/* `bash -c 'exec -a MARKER sleep 60 &'` with a 1 s timeout. */
static void
assert_timeout_kills_marker(ClawtComputer *computer, const gchar *script,
                            const gchar *marker)
{
	g_autoptr(GError) error = NULL;
	g_autoptr(ClawtExecResult) result = NULL;
	const gchar *argv[] = { "bash", "-c", script, NULL };
	gint64 started;
	gboolean gone;

	started = g_get_monotonic_time();
	result = clawt_computer_exec(computer, argv, NULL, 1, NULL, &error);

	g_assert_cmpint(g_get_monotonic_time() - started, <, 3 * G_USEC_PER_SEC);
	g_assert_null(result);
	g_assert_error(error, CLAWT_ERROR, CLAWT_ERROR_TIMEOUT);

	gone = marker_gone(marker);

	if (!gone)
		marker_kill(marker);

	g_assert_true(gone);
}

static void
test_timeout_kills_background(void)
{
	HostFixture fixture = { 0 };
	g_autofree gchar *marker = NULL;
	g_autofree gchar *script = NULL;

	marker = g_strdup_printf("clawt81-bg-%u", g_random_int());
	script = g_strdup_printf("exec -a %s sleep 60 &", marker);

	host_setup(&fixture);
	assert_timeout_kills_marker(fixture.computer, script, marker);
	host_teardown(&fixture);
}

/* A shell between the sleeper and the leader: `bash -c 'bash -c "sleep" &'`. */
static void
test_timeout_kills_nested(void)
{
	HostFixture fixture = { 0 };
	g_autofree gchar *marker = NULL;
	g_autofree gchar *script = NULL;

	marker = g_strdup_printf("clawt81-nest-%u", g_random_int());
	script = g_strdup_printf("bash -c 'exec -a %s sleep 60' &", marker);

	host_setup(&fixture);
	assert_timeout_kills_marker(fixture.computer, script, marker);
	host_teardown(&fixture);
}

/*
 * A command that finishes is the same command it was: both streams, the
 * status, and stdin at /dev/null so a read returns immediately.
 */
static void
test_normal_exit_and_status(void)
{
	HostFixture fixture = { 0 };
	g_autoptr(GError) error = NULL;
	g_autoptr(ClawtExecResult) result = NULL;
	const gchar *argv[] = {
		"bash", "-c",
		"echo hello-out; echo hello-err >&2; "
		"if read -r line; then echo \"got:$line\"; else echo eof; fi; "
		"exit 3",
		NULL
	};

	host_setup(&fixture);
	result = clawt_computer_exec(fixture.computer, argv, NULL, 5, NULL,
	                             &error);
	g_assert_no_error(error);
	g_assert_nonnull(result);
	g_assert_cmpint(clawt_exec_result_get_exit_status(result), ==, 3);
	g_assert_nonnull(strstr(clawt_exec_result_get_stdout(result),
	                        "hello-out"));
	g_assert_nonnull(strstr(clawt_exec_result_get_stdout(result), "eof"));
	g_assert_nonnull(strstr(clawt_exec_result_get_stderr(result),
	                        "hello-err"));
	host_teardown(&fixture);
}

/*
 * A normal exit does not kill the group.  The sleep is redirected, so it
 * does not hold the pipes and the shell's exit is a real exit -- the
 * deadline never fires, and the sleeper is still there afterwards.
 */
static void
test_normal_exit_leaves_redirected_background(void)
{
	HostFixture fixture = { 0 };
	g_autoptr(GError) error = NULL;
	g_autoptr(ClawtExecResult) result = NULL;
	g_autofree gchar *marker = NULL;
	g_autofree gchar *script = NULL;
	const gchar *argv[] = { "bash", "-c", NULL, NULL };
	gint64 started;
	gboolean alive;

	marker = g_strdup_printf("clawt81-keep-%u", g_random_int());

	host_setup(&fixture);

	/*
	 * Redirect at a relative name, in the workspace.  Any "/" in the
	 * shell string is treated as a path and the whole string is refused,
	 * and /dev/null is outside the workspace anyway.  The sink is not
	 * the pipe, so the shell's exit is real.
	 */
	script = g_strdup_printf(
		"bash -c 'exec -a %s sleep 60' > sink 2>&1 & echo kept",
		marker);
	argv[2] = script;
	started = g_get_monotonic_time();
	result = clawt_computer_exec(fixture.computer, argv, fixture.root, 5,
	                             NULL, &error);

	g_assert_cmpint(g_get_monotonic_time() - started, <, 2 * G_USEC_PER_SEC);
	g_assert_no_error(error);
	g_assert_nonnull(result);
	g_assert_cmpint(clawt_exec_result_get_exit_status(result), ==, 0);
	g_assert_nonnull(strstr(clawt_exec_result_get_stdout(result), "kept"));

	/* Give a kill-on-exit a moment to land, then record and reap. */
	g_usleep(200 * 1000);
	alive = marker_alive(marker);
	marker_kill(marker);
	g_assert_true(marker_gone(marker));
	g_assert_true(alive);

	host_teardown(&fixture);
}

/*
 * setsid leaves the group.  The timeout kills the leader and not the
 * sleeper: that limit is deliberate (no cgroup), and this test fails if
 * a later change starts killing it without being asked to.
 */
static void
test_setsid_survives_timeout(void)
{
	HostFixture fixture = { 0 };
	g_autoptr(GError) error = NULL;
	g_autoptr(ClawtExecResult) result = NULL;
	g_autofree gchar *setsid = NULL;
	g_autofree gchar *marker = NULL;
	g_autofree gchar *script = NULL;
	const gchar *argv[] = { "bash", "-c", NULL, NULL };
	gboolean alive;

	setsid = g_find_program_in_path("setsid");

	if (setsid == NULL) {
		g_test_skip("setsid is not installed");
		return;
	}

	marker = g_strdup_printf("clawt81-sid-%u", g_random_int());

	host_setup(&fixture);

	/* Same redirection constraint as the normal-exit test.  wait keeps
	 * the leader alive until the deadline, so this is a timeout rather
	 * than a normal exit that leaves the sleeper alone. */
	script = g_strdup_printf(
		"setsid bash -c 'exec -a %s sleep 60' > sink 2>&1 & wait",
		marker);
	argv[2] = script;
	result = clawt_computer_exec(fixture.computer, argv, fixture.root, 1,
	                             NULL, &error);
	g_assert_null(result);
	g_assert_error(error, CLAWT_ERROR, CLAWT_ERROR_TIMEOUT);

	alive = marker_alive(marker);
	marker_kill(marker);
	g_assert_true(marker_gone(marker));
	g_assert_true(alive);

	host_teardown(&fixture);
}

/* display_exec() is the host's exec.  The server is constructed
 * unstarted and then started, and the group kill has to hold there too. */
static void
test_display_timeout_kills_background(void)
{
	HostFixture fixture = { 0 };
	g_autoptr(ClawtDisplayServer) server = NULL;
	g_autoptr(ClawtComputer) display = NULL;
	g_autofree gchar *marker = NULL;
	g_autofree gchar *script = NULL;

	g_autofree gchar *xvfb = g_find_program_in_path("Xvfb");

	/* The screen is a real X server; without one there is nothing to
	 * start, and the group kill is covered by the host tests above. */
	if (xvfb == NULL) {
		g_test_skip("Xvfb is not installed");
		return;
	}

	marker = g_strdup_printf("clawt81-disp-%u", g_random_int());
	script = g_strdup_printf("exec -a %s sleep 60 &", marker);

	host_setup(&fixture);
	server = clawt_display_server_new(CLAWT_DISPLAY_BACKEND_XVFB,
	                                  fixture.root, 640, 480);
	display = clawt_display_computer_new(
		"painter", CLAWT_HOST_COMPUTER(fixture.computer), server);

	/*
	 * Start the screen before the timed call.  ensure_started would
	 * do it inside the call, and an X server's boot is not part of
	 * the one-second deadline the assertion measures.
	 */
	g_assert_true(clawt_computer_start(display, NULL));
	assert_timeout_kills_marker(display, script, marker);
	/* Stop the screen before the workspace goes, so its files are
	 * not recreated under the directory teardown just removed. */
	g_clear_object(&display);
	g_clear_object(&server);
	host_teardown(&fixture);
}

int
main(int argc, char *argv[])
{
	g_test_init(&argc, &argv, NULL);

	g_test_add_func("/host-exec-group/timeout-kills-background",
	                test_timeout_kills_background);
	g_test_add_func("/host-exec-group/timeout-kills-nested",
	                test_timeout_kills_nested);
	g_test_add_func("/host-exec-group/normal-exit-and-status",
	                test_normal_exit_and_status);
	g_test_add_func("/host-exec-group/normal-exit-leaves-redirected-background",
	                test_normal_exit_leaves_redirected_background);
	g_test_add_func("/host-exec-group/setsid-survives-timeout",
	                test_setsid_survives_timeout);
	g_test_add_func("/host-exec-group/display-timeout-kills-background",
	                test_display_timeout_kills_background);

	return g_test_run();
}
