/*
 * test-state-git-init.c - state.git_init runs git off the daemon's loop
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * VENTURE #419.  state.git_init writes the state directory's .gitignore
 * and runs git (rev-parse, then init), and it used to do both inside the
 * IPC dispatch: every other client, timer and agent stream waited for
 * git.  A `git` on PATH that sleeps before running the real one makes the
 * wait long enough to see; a tick on the daemon's own context must keep
 * firing while it runs, over a socket and in-process alike, and the
 * reply must still say what was made.
 */

#include <clawtilla.h>

#include <glib/gstdio.h>
#include <string.h>

#include "clawt-test-util.h"

#include "core/clawt-daemon-private.h"

/* Each git call sleeps this long; there are two of them. */
#define SLOW_GIT_SECONDS "1"

typedef struct {
	gchar        *dir;
	gchar        *old_path;
	gchar        *old_ceiling;
	GMainContext *context;
	ClawtDaemon  *daemon;
} Fixture;

/*
 * A git that sleeps, then runs the real one: the work is unchanged, and
 * only its duration is.  Put first on PATH, which g_subprocess_new()
 * searches at spawn time.
 */
static void
install_slow_git(Fixture *fixture)
{
	g_autofree gchar *real = g_find_program_in_path("git");
	g_autofree gchar *bin = g_build_filename(fixture->dir, "bin", NULL);
	g_autofree gchar *shim = g_build_filename(bin, "git", NULL);
	g_autofree gchar *script = NULL;
	g_autofree gchar *path = NULL;

	g_assert_nonnull(real);
	g_assert_cmpint(g_mkdir_with_parents(bin, 0700), ==, 0);

	script = g_strdup_printf("#!/bin/sh\nsleep %s\nexec '%s' \"$@\"\n",
	                         SLOW_GIT_SECONDS, real);
	g_assert_true(g_file_set_contents(shim, script, -1, NULL));
	g_assert_cmpint(g_chmod(shim, 0700), ==, 0);

	fixture->old_path = g_strdup(g_getenv("PATH"));
	path = g_strdup_printf("%s:%s", bin,
	                       fixture->old_path != NULL ? fixture->old_path : "");
	g_setenv("PATH", path, TRUE);
}

static void
fixture_setup(Fixture *fixture)
{
	g_autofree gchar *config_path = NULL;
	g_autofree gchar *yaml = NULL;
	g_autoptr(GError) error = NULL;

	memset(fixture, 0, sizeof(*fixture));
	fixture->dir = g_dir_make_tmp("clawt-state-git-XXXXXX", &error);
	g_assert_no_error(error);

	/*
	 * Never inside somebody else's repository, so `created` is the
	 * same answer wherever the suite runs.
	 */
	fixture->old_ceiling = g_strdup(g_getenv("GIT_CEILING_DIRECTORIES"));
	g_setenv("GIT_CEILING_DIRECTORIES", fixture->dir, TRUE);

	config_path = g_build_filename(fixture->dir, "config.yaml", NULL);
	yaml = g_strdup_printf(
		"daemon:\n"
		"  tailscale: false\n"
		"  git: false\n"
		"  state_dir: \"%s/state\"\n"
		"  socket: \"%s/daemon.sock\"\n"
		"  automation_dir: \"%s/pods\"\n"
		"skills:\n  dir: \"%s/skills\"\n"
		"defaults:\n  workspace_root: \"%s/agents\"\n",
		fixture->dir, fixture->dir, fixture->dir, fixture->dir,
		fixture->dir);
	g_assert_true(g_file_set_contents(config_path, yaml, -1, &error));
	g_assert_no_error(error);

	fixture->context = g_main_context_new();
	g_main_context_push_thread_default(fixture->context);
	fixture->daemon = clawt_daemon_new(config_path, fixture->context);
	g_assert_true(clawt_daemon_start(fixture->daemon, &error));
	g_assert_no_error(error);

	/* After the start, which ran no git: daemon.git is off. */
	install_slow_git(fixture);
}

static void
fixture_teardown(Fixture *fixture)
{
	clawt_daemon_stop(fixture->daemon);
	clawt_test_daemon_stopped();
	g_clear_object(&fixture->daemon);

	while (g_main_context_iteration(fixture->context, FALSE))
		;

	g_main_context_pop_thread_default(fixture->context);
	g_main_context_unref(fixture->context);

	if (fixture->old_path != NULL)
		g_setenv("PATH", fixture->old_path, TRUE);
	if (fixture->old_ceiling != NULL)
		g_setenv("GIT_CEILING_DIRECTORIES", fixture->old_ceiling, TRUE);
	else
		g_unsetenv("GIT_CEILING_DIRECTORIES");

	clawt_test_remove_tree(fixture->dir);
	g_free(fixture->dir);
	g_free(fixture->old_path);
	g_free(fixture->old_ceiling);
}

static gboolean
on_tick(gpointer data)
{
	guint *ticks = data;

	(*ticks)++;
	return G_SOURCE_CONTINUE;
}

/* What every reply must say, however it arrived. */
static void
assert_reply(Fixture *fixture, JsonObject *reply)
{
	JsonObject *payload;
	g_autofree gchar *state_dir = NULL;
	g_autofree gchar *ignore = NULL;
	g_autofree gchar *git_dir = NULL;

	g_assert_true(json_object_get_boolean_member(reply, "ok"));
	payload = json_object_get_object_member(reply, "payload");
	g_assert_nonnull(payload);

	state_dir = g_build_filename(fixture->dir, "state", NULL);
	ignore = g_build_filename(state_dir, ".gitignore", NULL);
	git_dir = g_build_filename(state_dir, ".git", NULL);

	g_assert_cmpstr(json_object_get_string_member(payload, "path"), ==,
	                state_dir);
	g_assert_true(json_object_get_boolean_member(payload, "created"));
	g_assert_cmpstr(json_object_get_string_member(payload, "gitignore"), ==,
	                ignore);
	g_assert_true(g_file_test(ignore, G_FILE_TEST_IS_REGULAR));
	g_assert_true(g_file_test(git_dir, G_FILE_TEST_IS_DIR));
}

/* ── Over the socket ────────────────────────────────────────────── */

typedef struct {
	gchar *socket_path;
	gchar *reply;     /* the reply line, once read */
	gint   finished;  /* atomic */
} Caller;

/* Blocking I/O on its own thread: the daemon's loop is the main thread's. */
static gpointer
caller_thread(gpointer data)
{
	Caller *caller = data;
	g_autoptr(GSocketClient) client = g_socket_client_new();
	g_autoptr(GSocketAddress) address = NULL;
	g_autoptr(GSocketConnection) connection = NULL;
	g_autoptr(GDataInputStream) in = NULL;
	g_autoptr(JsonNode) frame = NULL;
	g_autofree gchar *line = NULL;
	g_autofree gchar *wire = NULL;
	GOutputStream *out;

	address = g_unix_socket_address_new(caller->socket_path);
	connection = g_socket_client_connect(client,
	                                     G_SOCKET_CONNECTABLE(address),
	                                     NULL, NULL);
	if (connection == NULL)
		goto done;

	frame = clawt_ipc_request_new("state.git_init", "git-1");
	line = clawt_ipc_frame_to_line(frame);
	wire = g_strconcat(line, "\n", NULL);
	out = g_io_stream_get_output_stream(G_IO_STREAM(connection));
	if (!g_output_stream_write_all(out, wire, strlen(wire), NULL, NULL,
	                               NULL))
		goto done;

	in = g_data_input_stream_new(
		g_io_stream_get_input_stream(G_IO_STREAM(connection)));
	for (;;) {
		gchar *got = g_data_input_stream_read_line(in, NULL, NULL, NULL);

		if (got == NULL)
			break;
		if (strstr(got, "git-1") != NULL) {
			caller->reply = got;
			break;
		}
		g_free(got);
	}

done:
	g_atomic_int_set(&caller->finished, 1);
	return NULL;
}

/*
 * Deferred over a connection: two seconds of git, and a 50 ms tick on
 * the daemon's context keeps firing throughout.  A handler that runs git
 * itself holds the loop for both seconds and the tick never fires.
 */
static void
test_socket_keeps_the_loop(void)
{
	Fixture fixture;
	Caller caller = { 0 };
	g_autoptr(JsonParser) parser = json_parser_new();
	GThread *thread;
	GSource *ticker;
	guint ticks = 0;
	gint64 started;
	gint64 elapsed_ms;
	gint64 deadline;

	fixture_setup(&fixture);
	caller.socket_path = g_build_filename(fixture.dir, "daemon.sock", NULL);

	ticker = g_timeout_source_new(50);
	g_source_set_callback(ticker, on_tick, &ticks, NULL);
	g_source_attach(ticker, fixture.context);

	started = g_get_monotonic_time();
	deadline = started + 60 * G_USEC_PER_SEC;
	thread = g_thread_new("git-init", caller_thread, &caller);

	/* A watchdog, so a regression fails rather than hangs. */
	while (!g_atomic_int_get(&caller.finished) &&
	       g_get_monotonic_time() < deadline)
		g_main_context_iteration(fixture.context, TRUE);

	elapsed_ms = (g_get_monotonic_time() - started) / 1000;
	g_assert_true(g_atomic_int_get(&caller.finished));
	g_thread_join(thread);
	g_source_destroy(ticker);
	g_source_unref(ticker);

	g_assert_nonnull(caller.reply);
	g_assert_true(json_parser_load_from_data(parser, caller.reply, -1, NULL));
	assert_reply(&fixture,
	             json_node_get_object(json_parser_get_root(parser)));

	/*
	 * The shim really ran -- two sleeps -- so the ticks were counted
	 * while git was outstanding, not after a reply that came at once.
	 * A loaded machine delays timers: a quarter of the ideal is enough.
	 */
	g_assert_cmpint(elapsed_ms, >=, 1900);
	g_assert_cmpuint(ticks, >=, (guint)(elapsed_ms / 50 / 4));

	g_free(caller.socket_path);
	g_free(caller.reply);
	fixture_teardown(&fixture);
}

/*
 * In-process, with no connection to answer later: the caller waits by
 * turning the daemon's context, so a timer on it still fires.
 */
static void
test_in_process_keeps_the_loop(void)
{
	Fixture fixture;
	g_autoptr(JsonNode) request = NULL;
	g_autoptr(JsonNode) reply = NULL;
	GSource *ticker;
	guint ticks = 0;
	gint64 started;
	gint64 elapsed_ms;

	fixture_setup(&fixture);

	ticker = g_timeout_source_new(50);
	g_source_set_callback(ticker, on_tick, &ticks, NULL);
	g_source_attach(ticker, fixture.context);

	request = clawt_ipc_request_new("state.git_init", "git-2");
	started = g_get_monotonic_time();
	reply = clawt_daemon_handle_request(fixture.daemon, request);
	elapsed_ms = (g_get_monotonic_time() - started) / 1000;

	g_source_destroy(ticker);
	g_source_unref(ticker);

	g_assert_nonnull(reply);
	assert_reply(&fixture, json_node_get_object(reply));
	g_assert_cmpint(elapsed_ms, >=, 1900);
	g_assert_cmpuint(ticks, >=, (guint)(elapsed_ms / 50 / 4));

	fixture_teardown(&fixture);
}

int
main(int argc, char **argv)
{
	clawt_test_init(&argc, &argv);

	g_test_add_func("/state-git-init/socket-keeps-the-loop",
	                test_socket_keeps_the_loop);
	g_test_add_func("/state-git-init/in-process-keeps-the-loop",
	                test_in_process_keeps_the_loop);

	return g_test_run();
}
