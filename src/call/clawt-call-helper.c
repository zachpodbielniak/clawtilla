/*
 * clawt-call-helper.c - Finding and starting clawtilla-call
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 */

#include "clawtilla.h"

#include <errno.h>
#include <fcntl.h>
#include <sys/socket.h>
#include <unistd.h>

#include "call/clawt-call-helper.h"
#include "computer/clawt-display-server.h"

#define HELPER_NAME "clawtilla-call"

gchar *
clawt_call_helper_find(void)
{
	g_autofree gchar *self = g_file_read_link("/proc/self/exe", NULL);

	if (self != NULL) {
		g_autofree gchar *here = g_path_get_dirname(self);
		g_autofree gchar *beside = g_build_filename(here, HELPER_NAME, NULL);
		g_autofree gchar *above = g_build_filename(here, "..", HELPER_NAME,
		                                           NULL);

		if (g_file_test(beside, G_FILE_TEST_IS_EXECUTABLE))
			return g_steal_pointer(&beside);
		/* build/<type>/tests/ for a test. */
		if (g_file_test(above, G_FILE_TEST_IS_EXECUTABLE))
			return g_canonicalize_filename(above, NULL);
	}
	return g_find_program_in_path(HELPER_NAME);
}

/* One end for this process, and one for the child as @child_fd. */
static GSocketConnection *
make_line(GSubprocessLauncher *launcher, gint child_fd, GError **error)
{
	g_autoptr(GSocket) socket = NULL;
	gint fds[2];

	if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, fds) != 0) {
		gint saved = errno;

		g_set_error(error, G_IO_ERROR, g_io_error_from_errno(saved),
		            "could not make a connection for the call: %s",
		            g_strerror(saved));
		return NULL;
	}
	g_subprocess_launcher_take_fd(launcher, fds[1], child_fd);
	socket = g_socket_new_from_fd(fds[0], error);
	if (socket == NULL) {
		close(fds[0]);
		return NULL;
	}
	return g_socket_connection_factory_create_connection(socket);
}

static GSubprocess *
start(GSubprocessLauncher *launcher, const gchar * const *argv,
      GError **error)
{
	g_autoptr(GHashTable) extra = g_hash_table_new(g_str_hash, g_str_equal);
	g_auto(GStrv) environment = NULL;
	const gchar *sherpa = g_getenv("AI_SHERPA_LIBRARY");

	if (sherpa != NULL)
		g_hash_table_insert(extra, (gpointer)"AI_SHERPA_LIBRARY",
		                    (gpointer)sherpa);
	environment = clawt_build_child_environment(extra);
	g_subprocess_launcher_set_environ(launcher, environment);
	return clawt_display_spawn_lasting(launcher, argv, error);
}

GSubprocess *
clawt_call_helper_start(const gchar *program, GSocketConnection **notes,
                        GSocketConnection **media, GError **error)
{
	const gchar *argv[] = { program, "--notes-fd=3", "--media-fd=4", NULL };
	g_autoptr(GSubprocessLauncher) launcher =
		g_subprocess_launcher_new(G_SUBPROCESS_FLAGS_NONE);
	g_autoptr(GSocketConnection) to_notes = NULL;
	g_autoptr(GSocketConnection) to_media = NULL;
	GSubprocess *process;

	g_return_val_if_fail(program != NULL, NULL);
	g_return_val_if_fail(notes != NULL && media != NULL, NULL);

	to_notes = make_line(launcher, 3, error);
	if (to_notes == NULL)
		return NULL;
	to_media = make_line(launcher, 4, error);
	if (to_media == NULL)
		return NULL;
	process = start(launcher, argv, error);
	/*
	 * The launcher keeps the child's ends open, and while it does a helper
	 * that dies is not seen to have gone.
	 */
	g_subprocess_launcher_close(launcher);
	if (process == NULL)
		return NULL;

	*notes = g_steal_pointer(&to_notes);
	*media = g_steal_pointer(&to_media);
	return process;
}

GSubprocess *
clawt_call_helper_start_check(const gchar *program, GError **error)
{
	const gchar *argv[] = { program, "--check", NULL };
	g_autoptr(GSubprocessLauncher) launcher = g_subprocess_launcher_new(
		G_SUBPROCESS_FLAGS_STDIN_PIPE | G_SUBPROCESS_FLAGS_STDOUT_PIPE);

	g_return_val_if_fail(program != NULL, NULL);

	return start(launcher, argv, error);
}
