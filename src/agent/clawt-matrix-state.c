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
#include "clawt-store-writer.h"
#include "agent/clawt-matrix-state.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include <glib/gstdio.h>
#include <yaml-glib.h>

/* The most of libreclaw's answer an error message carries. */
#define FORGET_OUTPUT_LIMIT (512)

/* An agent has one name, and one more per rename; it can make up others. */
#define STATE_NAMES_MAX (16)

/*
 * What only a libreclaw with the matrix-glib channel contains: the name of
 * the subcommand its main() dispatches under LC_HAVE_MATRIX_GLIB.
 */
#define MATRIX_GLIB_MARKER "matrix-forget"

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

/*
 * The names under @sessions' `agents` that hold a `matrix`, no link
 * followed: the whole of it is the agent's to write.  Any name, because
 * an agent renamed since it last ran left its state under the old one.
 */
static GPtrArray *
state_names(gint sessions)
{
	GPtrArray *names = g_ptr_array_new_with_free_func(g_free);
	gint agents = openat(sessions, "agents", O_RDONLY | O_DIRECTORY |
	                                         O_NOFOLLOW | O_CLOEXEC);
	DIR *listing = agents >= 0 ? fdopendir(agents) : NULL;
	struct dirent *entry;

	if (listing == NULL) {
		if (agents >= 0)
			close(agents);
		return names;
	}

	while (names->len < STATE_NAMES_MAX &&
	       (entry = readdir(listing)) != NULL) {
		struct stat info;
		gint own;

		if (strcmp(entry->d_name, ".") == 0 ||
		    strcmp(entry->d_name, "..") == 0)
			continue;

		own = openat(agents, entry->d_name, O_RDONLY | O_DIRECTORY |
		                                    O_NOFOLLOW | O_CLOEXEC);
		if (own < 0)
			continue;
		if (fstatat(own, "matrix", &info, AT_SYMLINK_NOFOLLOW) == 0)
			g_ptr_array_add(names, g_strdup(entry->d_name));
		close(own);
	}
	closedir(listing);

	return names;
}

gboolean
clawt_matrix_state_present(const gchar *agent_state_dir)
{
	g_autoptr(GPtrArray) names = NULL;
	gint sessions;

	g_return_val_if_fail(agent_state_dir != NULL, FALSE);

	sessions = clawt_beneath_open_dir(agent_state_dir, "sessions", FALSE,
	                                  NULL);
	if (sessions < 0)
		return FALSE;

	names = state_names(sessions);
	close(sessions);

	return names->len > 0;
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

/* One `matrix-forget -c @config --yes`, waited for. */
static gboolean
run_forget(const gchar  *libreclaw,
           const gchar  *config,
           guint         timeout_seconds,
           GError      **error)
{
	g_autoptr(GMainContext) context = NULL;
	g_autoptr(GSubprocessLauncher) launcher = NULL;
	g_autoptr(GSubprocess) process = NULL;
	g_autoptr(GCancellable) cancellable = NULL;
	g_autoptr(GSource) deadline = NULL;
	g_autofree gchar *said = NULL;
	Forget forget = { NULL, NULL, FALSE, FALSE, NULL, NULL };
	gboolean ok = FALSE;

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
 * The two settings matrix-forget reads, for the state under @name in the
 * directory @sessions is a descriptor of.
 *
 * Named through this process's descriptor: libreclaw opens the root of
 * the state following links, and by its path the agent could have put
 * one there that leads to another agent's.
 */
static gboolean
write_forget_config(const gchar  *path,
                    gint          sessions,
                    const gchar  *name,
                    GError      **error)
{
	g_autoptr(YamlNode) root = yaml_node_new_mapping(NULL);
	g_autoptr(YamlNode) agent = yaml_node_new_mapping(NULL);
	g_autoptr(YamlNode) session = yaml_node_new_mapping(NULL);
	g_autoptr(YamlGenerator) generator = yaml_generator_new();
	g_autofree gchar *persist = NULL;
	g_autofree gchar *text = NULL;
	const gchar *at;

	/* No variable to expand and no line of its own in the file. */
	for (at = name; *at != '\0'; at++) {
		if (g_ascii_iscntrl(*at) || *at == '$')
			break;
	}
	if (*at != '\0' || !g_utf8_validate(name, -1, NULL)) {
		g_autofree gchar *shown = g_strescape(name, NULL);

		g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_INVALID_ARGUMENT,
		            "\"%s\" is not a name clawtilla gives an agent", shown);
		return FALSE;
	}

	persist = g_strdup_printf("/proc/%d/fd/%d", (gint)getpid(), sessions);
	yaml_mapping_set_string_member(yaml_node_get_mapping(agent), "name",
	                               name);
	yaml_mapping_set_string_member(yaml_node_get_mapping(session),
	                               "persist_dir", persist);
	yaml_mapping_set_member(yaml_node_get_mapping(root), "agent", agent);
	yaml_mapping_set_member(yaml_node_get_mapping(root), "session",
	                        session);
	yaml_generator_set_root(generator, root);
	text = yaml_generator_to_data(generator, NULL, error);

	return text != NULL &&
	       clawt_write_file_atomic(path, text, -1, 0600, FALSE, error);
}

/* No agent is called this: an id does not start with a stop. */
#define FORGET_PREFIX ".forget-"

guint
clawt_matrix_state_tidy(
	const gchar *state_root
){
	g_autofree gchar *launch = NULL;
	g_autoptr(GDir) dir = NULL;
	const gchar *name;
	guint found = 0;

	g_return_val_if_fail(state_root != NULL, 0);

	launch = clawt_agent_launch_root(state_root);
	dir = g_dir_open(launch, 0, NULL);
	while (dir != NULL && (name = g_dir_read_name(dir)) != NULL) {
		g_autofree gchar *path = NULL;

		if (!g_str_has_prefix(name, FORGET_PREFIX))
			continue;
		path = g_build_filename(launch, name, NULL);
		clawt_store_writer_remove_tree(path, launch, "a leftover of "
		                                             "matrix-forget");
		found++;
	}

	return found;
}

gboolean
clawt_matrix_state_forget(const gchar  *libreclaw,
                          const gchar  *agent_state_dir,
                          guint         timeout_seconds,
                          GError      **error)
{
	g_autofree gchar *agents = NULL;
	g_autofree gchar *agents_name = NULL;
	g_autofree gchar *top = NULL;
	g_autofree gchar *launch = NULL;
	g_autofree gchar *dir = NULL;
	g_autofree gchar *config = NULL;
	g_autoptr(GPtrArray) names = NULL;
	g_autoptr(GError) first = NULL;
	gint64 until;
	gint sessions;
	guint i;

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

	/*
	 * A config of its own, beside the agents' launch directories, which
	 * no agent can write.  The one in the state directory is the agent's
	 * to edit when it is its workspace, and what it names is deleted; and
	 * a purge a restart finishes may find neither.
	 */
	agents = g_path_get_dirname(agent_state_dir);
	agents_name = g_path_get_basename(agents);
	if (g_strcmp0(agents_name, "agents") != 0) {
		g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_INVALID_ARGUMENT,
		            "%s is not an agent's state directory", agent_state_dir);
		return FALSE;
	}

	sessions = clawt_beneath_open_dir(agent_state_dir, "sessions", FALSE,
	                                  error);
	if (sessions < 0)
		return FALSE;

	top = g_path_get_dirname(agents);
	launch = clawt_agent_launch_root(top);
	dir = g_build_filename(launch, FORGET_PREFIX "XXXXXX", NULL);
	if (!clawt_ensure_dir(launch, 0700, error)) {
		close(sessions);
		return FALSE;
	}
	if (g_mkdtemp_full(dir, 0700) == NULL) {
		g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_FAILED,
		            "no directory for matrix-forget's config in %s: %s",
		            launch, g_strerror(errno));
		close(sessions);
		return FALSE;
	}
	config = g_build_filename(dir, "config.yaml", NULL);

	/* One deadline for them all: how many there are is the agent's word. */
	until = g_get_monotonic_time() +
	        (gint64)timeout_seconds * G_USEC_PER_SEC;
	names = state_names(sessions);
	for (i = 0; i < names->len; i++) {
		gint64 left = until - g_get_monotonic_time();
		GError **into = first == NULL ? &first : NULL;

		if (left <= 0) {
			g_set_error(into, CLAWT_ERROR, CLAWT_ERROR_TIMEOUT,
			            "%s matrix-forget took more than %u s", libreclaw,
			            timeout_seconds);
			break;
		}

		if (write_forget_config(config, sessions,
		                        g_ptr_array_index(names, i), into))
			run_forget(libreclaw, config,
			           (guint)((left + G_USEC_PER_SEC - 1) / G_USEC_PER_SEC),
			           into);
	}

	g_unlink(config);
	g_rmdir(dir);
	close(sessions);

	if (first != NULL) {
		g_propagate_error(error, g_steal_pointer(&first));
		return FALSE;
	}

	return TRUE;
}

gboolean
clawt_libreclaw_has_matrix_glib(const gchar  *libreclaw,
                                gboolean     *out_has,
                                GError      **error)
{
	g_return_val_if_fail(libreclaw != NULL, FALSE);
	g_return_val_if_fail(out_has != NULL, FALSE);

	return clawt_libreclaw_contains(libreclaw, MATRIX_GLIB_MARKER,
	                                "the matrix-glib channel", out_has, error);
}
