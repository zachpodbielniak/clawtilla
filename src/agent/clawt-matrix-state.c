/*
 * clawt-matrix-state.c - An agent's Matrix end-to-end encryption state
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * libreclaw's matrix-glib channel (VENTURE #472/#473) keeps an agent's
 * Matrix device -- identity keys, room keys, a SQLCipher store and the
 * root key everything is sealed under -- in a directory of its own under
 * the agent's session directory.  clawtillad never links that code
 * (decision 0b6f1393: SQLCipher would replace the plain SQLite the daemon
 * needs), so this file only knows where the state is and how to ask the
 * libreclaw executable to delete it (VENTURE #475).
 */

#include "clawtilla.h"
#include "agent/clawt-matrix-state.h"

#include <errno.h>
#include <string.h>
#include <glib/gstdio.h>

/* The most of libreclaw's answer an error message carries. */
#define FORGET_OUTPUT_LIMIT (512)

/*
 * What only a libreclaw with the matrix-glib channel contains: the name of
 * the subcommand its main() dispatches under LC_HAVE_MATRIX_GLIB.
 */
#define MATRIX_GLIB_MARKER "matrix-forget"

/* One file's answer, and what the file was when it was given. */
typedef struct {
	dev_t    device;
	ino_t    inode;
	goffset  size;
	gint64   mtime;
	gboolean has;
} MatrixGlibProbe;

G_LOCK_DEFINE_STATIC(matrix_glib_probes);
static GHashTable *matrix_glib_probes = NULL;

gchar *
clawt_matrix_state_dir(const gchar *agent_state_dir,
                       const gchar *agent_name)
{
	g_return_val_if_fail(agent_state_dir != NULL, NULL);
	g_return_val_if_fail(agent_name != NULL, NULL);

	/*
	 * <persist_dir>/agents/<agent.name>/matrix, with persist_dir as
	 * clawt-config-render.c writes it: <state_dir>/sessions.
	 */
	return g_build_filename(agent_state_dir, "sessions", "agents",
	                        agent_name, "matrix", NULL);
}

gboolean
clawt_matrix_state_present(const gchar *agent_state_dir)
{
	g_autofree gchar *agents = NULL;
	g_autoptr(GDir) dir = NULL;
	const gchar *name;

	g_return_val_if_fail(agent_state_dir != NULL, FALSE);

	agents = g_build_filename(agent_state_dir, "sessions", "agents", NULL);
	dir = g_dir_open(agents, 0, NULL);

	if (dir == NULL)
		return FALSE;

	/* Any name: an agent renamed since it last ran left its state under the old one. */
	while ((name = g_dir_read_name(dir)) != NULL) {
		g_autofree gchar *matrix = g_build_filename(agents, name, "matrix",
		                                            NULL);

		if (g_file_test(matrix, G_FILE_TEST_EXISTS) ||
		    g_file_test(matrix, G_FILE_TEST_IS_SYMLINK))
			return TRUE;
	}

	return FALSE;
}

/* ── Running `libreclaw matrix-forget` ─────────────────────────────── */

typedef struct {
	GSubprocess  *process;      /* not owned */
	GCancellable *cancellable;  /* not owned */
	gboolean      done;
	gboolean      timed_out;
	gchar        *output;
	GError       *error;
} Forget;

static void
on_forget_communicated(GObject      *source,
                       GAsyncResult *result,
                       gpointer      user_data)
{
	Forget *forget = user_data;

	g_subprocess_communicate_utf8_finish(G_SUBPROCESS(source), result,
	                                     &forget->output, NULL,
	                                     &forget->error);
	forget->done = TRUE;
}

/*
 * The deadline.  The process is killed, and the wait is cancelled too:
 * a child of libreclaw's still holding the pipe would otherwise keep the
 * read open after libreclaw itself was gone.
 */
static gboolean
on_forget_timeout(gpointer user_data)
{
	Forget *forget = user_data;

	forget->timed_out = TRUE;
	g_subprocess_force_exit(forget->process);
	g_cancellable_cancel(forget->cancellable);

	return G_SOURCE_REMOVE;
}

/* libreclaw's answer, one line, bounded: it goes into a log line. */
static gchar *
forget_output_summary(const gchar *output)
{
	g_autofree gchar *copy = NULL;

	if (output == NULL)
		return g_strdup("");

	copy = clawt_utf8_cap(output, FORGET_OUTPUT_LIMIT);
	g_strdelimit(copy, "\r\n", ' ');

	return g_strdup(g_strstrip(copy));
}

gboolean
clawt_matrix_state_forget(const gchar  *libreclaw,
                          const gchar  *agent_state_dir,
                          guint         timeout_seconds,
                          GError      **error)
{
	g_autoptr(GMainContext) context = NULL;
	g_autoptr(GSubprocessLauncher) launcher = NULL;
	g_autoptr(GSubprocess) process = NULL;
	g_autoptr(GCancellable) cancellable = NULL;
	g_autoptr(GSource) deadline = NULL;
	g_autofree gchar *config = NULL;
	g_autofree gchar *said = NULL;
	Forget forget = { NULL, NULL, FALSE, FALSE, NULL, NULL };
	gboolean ok = FALSE;

	g_return_val_if_fail(libreclaw != NULL, FALSE);
	g_return_val_if_fail(agent_state_dir != NULL, FALSE);

	/*
	 * The rule this whole function is shaped by: the daemon's loop never
	 * waits on a process.  A real error rather than a g_return_val_if_fail(),
	 * which G_DISABLE_CHECKS would compile out.
	 */
	if (g_main_context_is_owner(g_main_context_default())) {
		g_set_error_literal(error, CLAWT_ERROR, CLAWT_ERROR_FAILED,
		                    "libreclaw matrix-forget waits for a process; "
		                    "it runs on a worker thread, never the "
		                    "daemon's loop");
		return FALSE;
	}

	if (timeout_seconds == 0)
		timeout_seconds = CLAWT_MATRIX_FORGET_TIMEOUT_SECONDS;

	config = g_build_filename(agent_state_dir, "config.yaml", NULL);

	/*
	 * A context of this thread's own, pushed as its default, so the
	 * communicate and the deadline both dispatch here and nowhere else.
	 */
	context = g_main_context_new();
	g_main_context_push_thread_default(context);

	launcher = g_subprocess_launcher_new(G_SUBPROCESS_FLAGS_STDOUT_PIPE |
	                                     G_SUBPROCESS_FLAGS_STDERR_MERGE |
	                                     G_SUBPROCESS_FLAGS_STDIN_INHERIT);
	process = g_subprocess_launcher_spawn(launcher, error, libreclaw,
	                                      "matrix-forget", "-c", config,
	                                      "--yes", NULL);

	if (process == NULL) {
		g_main_context_pop_thread_default(context);
		return FALSE;
	}

	cancellable = g_cancellable_new();
	forget.process = process;
	forget.cancellable = cancellable;

	g_subprocess_communicate_utf8_async(process, NULL, cancellable,
	                                    on_forget_communicated, &forget);

	deadline = g_timeout_source_new_seconds(timeout_seconds);
	g_source_set_callback(deadline, on_forget_timeout, &forget, NULL);
	g_source_attach(deadline, context);

	while (!forget.done)
		g_main_context_iteration(context, TRUE);

	g_source_destroy(deadline);

	/*
	 * g_subprocess_force_exit() does not kill anything: it queues the
	 * SIGKILL on GLib's worker thread and returns.  The cancelled read
	 * ends the loop above at once, so under load this returned -- and a
	 * test binary exited -- before the worker had sent the signal, and
	 * the hung libreclaw was reparented to init still running (VENTURE
	 * #841, a `sleep 60` left by the timeout test).  "Was killed" is
	 * only true once the child has been reaped, so wait for that; it is
	 * bounded, because SIGKILL cannot be refused.
	 */
	if (forget.timed_out)
		g_subprocess_wait(process, NULL, NULL);

	said = forget_output_summary(forget.output);

	/* ── What happened ── */
	if (forget.timed_out) {
		g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_TIMEOUT,
		            "%s matrix-forget was still running after %u s and "
		            "was killed", libreclaw, timeout_seconds);
	} else if (forget.error != NULL) {
		g_propagate_prefixed_error(error, g_steal_pointer(&forget.error),
		                           "%s matrix-forget: ", libreclaw);
	} else if (!g_subprocess_get_if_exited(process) ||
	           g_subprocess_get_exit_status(process) != 0) {
		/*
		 * Most often a libreclaw built without MATRIX_GLIB=1: it has no
		 * matrix-forget, and its own option parser refuses --yes.
		 */
		g_autofree gchar *how = g_subprocess_get_if_exited(process)
			? g_strdup_printf("exit status %d",
			                  g_subprocess_get_exit_status(process))
			: g_strdup("killed by a signal");

		g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_FAILED,
		            "%s matrix-forget failed (%s); a libreclaw built "
		            "without `make MATRIX_GLIB=1` has no matrix-forget: %s",
		            libreclaw, how, said);
	} else {
		ok = TRUE;
	}

	g_clear_error(&forget.error);
	g_free(forget.output);

	/* Anything the cancelled read left queued is dispatched here, not later. */
	while (g_main_context_pending(context))
		g_main_context_iteration(context, FALSE);

	g_main_context_pop_thread_default(context);

	return ok;
}

/*
 * Whether @data holds @needle, without memmem(): gnu89 and glibc's
 * feature macros make it a declaration we would have to ask for, and
 * this runs once per build of a binary.
 */
static gboolean
bytes_contain(const gchar *data, gsize length, const gchar *needle)
{
	gsize needle_length = strlen(needle);
	const gchar *at = data;
	const gchar *end = data + length;

	if (needle_length == 0 || length < needle_length)
		return FALSE;

	while ((gsize)(end - at) >= needle_length) {
		const gchar *first = memchr(at, needle[0],
		                            (gsize)(end - at) - needle_length + 1);

		if (first == NULL)
			return FALSE;

		if (memcmp(first, needle, needle_length) == 0)
			return TRUE;

		at = first + 1;
	}

	return FALSE;
}

gboolean
clawt_libreclaw_has_matrix_glib(const gchar  *libreclaw,
                                gboolean     *out_has,
                                GError      **error)
{
	GStatBuf st;
	MatrixGlibProbe *probe;
	g_autoptr(GMappedFile) mapped = NULL;
	GError *local = NULL;
	gboolean has;

	g_return_val_if_fail(libreclaw != NULL, FALSE);
	g_return_val_if_fail(out_has != NULL, FALSE);

	*out_has = FALSE;

	if (g_stat(libreclaw, &st) != 0) {
		gint saved = errno;

		g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_NOT_FOUND,
		            "cannot read %s to see whether it has the "
		            "matrix-glib channel: %s", libreclaw,
		            g_strerror(saved));
		return FALSE;
	}

	/* A rebuild in place changes the size or the time, a mv the inode. */
	G_LOCK(matrix_glib_probes);

	probe = (matrix_glib_probes != NULL)
	        ? g_hash_table_lookup(matrix_glib_probes, libreclaw) : NULL;

	if (probe != NULL && probe->device == st.st_dev &&
	    probe->inode == st.st_ino && probe->size == (goffset)st.st_size &&
	    probe->mtime == (gint64)st.st_mtime) {
		*out_has = probe->has;
		G_UNLOCK(matrix_glib_probes);
		return TRUE;
	}

	G_UNLOCK(matrix_glib_probes);

	mapped = g_mapped_file_new(libreclaw, FALSE, &local);

	if (mapped == NULL) {
		g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_FAILED,
		            "cannot read %s to see whether it has the "
		            "matrix-glib channel: %s", libreclaw, local->message);
		g_error_free(local);
		return FALSE;
	}

	has = bytes_contain(g_mapped_file_get_contents(mapped),
	                    g_mapped_file_get_length(mapped),
	                    MATRIX_GLIB_MARKER);

	G_LOCK(matrix_glib_probes);

	if (matrix_glib_probes == NULL)
		matrix_glib_probes = g_hash_table_new_full(g_str_hash,
		                                           g_str_equal, g_free,
		                                           g_free);

	probe = g_new0(MatrixGlibProbe, 1);
	probe->device = st.st_dev;
	probe->inode = st.st_ino;
	probe->size = (goffset)st.st_size;
	probe->mtime = (gint64)st.st_mtime;
	probe->has = has;
	g_hash_table_replace(matrix_glib_probes, g_strdup(libreclaw), probe);

	G_UNLOCK(matrix_glib_probes);

	*out_has = has;
	return TRUE;
}
