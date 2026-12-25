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
#include <unistd.h>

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

/* git in @dir, quietly; its standard output. */
static gchar *
git_in(const gchar *dir, const gchar *arguments)
{
	g_autofree gchar *line = g_strdup_printf("git -C '%s' %s", dir, arguments);
	g_autoptr(GError) error = NULL;
	gchar *out = NULL;
	gint status = -1;

	g_assert_true(g_spawn_command_line_sync(line, &out, NULL, &status, &error));
	g_assert_no_error(error);
	g_assert_cmpint(status, ==, 0);
	return out;
}

static void
write_under(const gchar *dir, const gchar *name)
{
	g_autofree gchar *path = g_build_filename(dir, name, NULL);
	g_autofree gchar *parent = g_path_get_dirname(path);

	g_assert_cmpint(g_mkdir_with_parents(parent, 0700), ==, 0);
	g_assert_true(g_file_set_contents(path, "x\n", -1, NULL));
}

/*
 * What a daemon and its services write that holds a credential is not
 * offered to `git add` (#1031), in a state directory whose .gitignore was
 * written by an older clawtilla and added to by its operator: the block is
 * brought up to date in place, and every line of theirs is still there.
 */
static void
test_no_credential_is_staged(void)
{
	static const gchar *const secrets[] = {
		"logins/a/0-.claude/.credentials.json", "logins/a/1-.claude.json",
		"broker/encryption-key", "broker/keys/agent-a.json",
		"broker/db/store", "mailserver/admin-password",
		"browsers/agent.a/data/cookies.sqlite", "displays/a/vnc-password",
		"agents/a/login/.claude/.credentials.json",
		"grok/chief.routine-key", "grok/chief.mcp-key",
		"agents/a/credentials/key", "agents/a/token", "tcp-token",
		/* what a backup leaves out by name, and copies of settings (#1031) */
		"agents/a/.mcp.json", "agents/a/project/.env",
		"agents/a/.ssh/id_ed25519", "agents/a/config.yaml",
		"secrets/connectors/x/token.json", "devices.yaml",
		"ephemeral.yaml", "rehearsals/r1/a/SOUL.org",
		"launch/a/mcp.json", NULL
	};
	static const gchar *const kept[] = {
		"agents/a/SOUL.org", "agents/a/workspace/browsers/list.org",
		"agents/a/broker/notes.org", "agents/a/project/config.yaml", NULL
	};
	static const gchar old[] =
		"# mine, before\n"
		"*.iso\n"
		"# >>> clawtilla >>>\n"
		"# its end was deleted once\n"
		"mine-between/\n"
		"# >>> clawtilla >>>\n"
		"credentials/\n"
		"grok/*.routine-key\n"
		"# <<< clawtilla <<<\n"
		"# mine, after\n"
		"scratch/\n";
	g_autofree gchar *dir = g_dir_make_tmp("clawt-state-git-XXXXXX", NULL);
	g_autofree gchar *ignore = g_build_filename(dir, ".gitignore", NULL);
	g_autofree gchar *listed = NULL;
	g_autofree gchar *text = NULL;
	g_autofree gchar *again = NULL;
	g_autofree gchar *said = NULL;
	g_autofree gchar *head = NULL;
	g_autofree gchar *head_after = NULL;
	g_autoptr(GError) error = NULL;
	guint i;

	for (i = 0; secrets[i] != NULL; i++)
		write_under(dir, secrets[i]);
	for (i = 0; kept[i] != NULL; i++)
		write_under(dir, kept[i]);
	g_assert_true(g_file_set_contents(ignore, old, -1, NULL));
	g_free(git_in(dir, "init -q"));

	g_assert_true(clawt_daemon_prepare_state_git(dir, TRUE, NULL, NULL, &error));
	g_assert_no_error(error);

	listed = git_in(dir, "add -A -n .");
	for (i = 0; secrets[i] != NULL; i++) {
		if (strstr(listed, secrets[i]) != NULL)
			g_error("git add would stage %s", secrets[i]);
	}
	for (i = 0; kept[i] != NULL; i++)
		g_assert_nonnull(strstr(listed, kept[i]));

	g_assert_true(g_file_get_contents(ignore, &text, NULL, NULL));
	g_assert_true(g_str_has_prefix(text, "# mine, before\n*.iso\n"));
	g_assert_nonnull(strstr(text, "mine-between/\n"));
	g_assert_true(g_str_has_suffix(text, "# mine, after\nscratch/\n"));

	/* And a second start changes nothing. */
	g_assert_true(clawt_daemon_prepare_state_git(dir, TRUE, NULL, NULL, &error));
	g_assert_true(g_file_get_contents(ignore, &again, NULL, NULL));
	g_assert_cmpstr(again, ==, text);

	/*
	 * An ignore rule does nothing for what git already has, so that is
	 * said -- and neither the index nor the history is touched.
	 */
	g_assert_null(clawt_daemon_state_git_tracked(dir));
	g_free(git_in(dir, "add -f agents/a/SOUL.org broker/encryption-key "
	              "logins/a/1-.claude.json agents/a/.mcp.json "
	              "agents/a/project/.env ephemeral.yaml"));
	g_free(git_in(dir, "-c user.name=t -c user.email=t@example.invalid "
	              "-c commit.gpgsign=false commit -q --no-verify -m x"));
	head = git_in(dir, "rev-parse HEAD");
	said = clawt_daemon_state_git_tracked(dir);
	g_assert_nonnull(said);
	g_assert_nonnull(strstr(said, "5 file(s)"));
	g_assert_nonnull(strstr(said, "broker/encryption-key"));
	g_assert_nonnull(strstr(said, "logins/a/1-.claude.json"));
	g_assert_nonnull(strstr(said, "agents/a/.mcp.json"));
	g_assert_nonnull(strstr(said, "agents/a/project/.env"));
	g_assert_nonnull(strstr(said, "ephemeral.yaml"));
	g_assert_null(strstr(said, "SOUL"));
	head_after = git_in(dir, "rev-parse HEAD");
	g_assert_cmpstr(head, ==, head_after);

	/* One that cannot be read is not written over. */
	g_assert_cmpint(g_unlink(ignore), ==, 0);
	g_assert_cmpint(g_mkdir(ignore, 0700), ==, 0);
	g_assert_false(clawt_daemon_prepare_state_git(dir, TRUE, NULL, NULL, &error));
	g_assert_nonnull(error);

	clawt_test_remove_tree(dir);
}

/*
 * A .gitignore that is a link into the operator's own files stays one, and
 * the block goes where it leads, there yet or not (#1031).
 */
static void
test_a_linked_ignore_is_written_through(void)
{
	guint there;

	for (there = 0; there < 2; there++) {
		g_autofree gchar *dir = g_dir_make_tmp("clawt-state-git-XXXXXX", NULL);
		g_autofree gchar *state = g_build_filename(dir, "state", NULL);
		g_autofree gchar *mine = g_build_filename(dir, "dots", NULL);
		g_autofree gchar *file = g_build_filename(mine, "ignore", NULL);
		g_autofree gchar *backup = g_strconcat(file, ".bak", NULL);
		g_autofree gchar *link = g_build_filename(state, ".gitignore", NULL);
		g_autofree gchar *text = NULL;
		g_autoptr(GError) error = NULL;
		GStatBuf st;

		g_assert_cmpint(g_mkdir(state, 0700), ==, 0);
		g_assert_cmpint(g_mkdir(mine, 0700), ==, 0);
		if (there) {
			g_assert_true(g_file_set_contents(file, "# mine\n", -1, NULL));
			g_assert_cmpint(g_chmod(file, 0644), ==, 0);
		}
		g_assert_cmpint(symlink("../dots/ignore", link), ==, 0);

		g_assert_true(clawt_daemon_prepare_state_git(state, FALSE, NULL, NULL,
		                                             &error));
		g_assert_no_error(error);
		g_assert_true(g_file_test(link, G_FILE_TEST_IS_SYMLINK));
		g_assert_true(g_file_get_contents(file, &text, NULL, NULL));
		g_assert_nonnull(strstr(text, "/logins\n"));
		g_assert_true(g_str_has_prefix(text, there ? "# mine\n" : "# >>>"));
		g_assert_false(g_file_test(backup, G_FILE_TEST_EXISTS));
		g_assert_cmpint(g_stat(file, &st), ==, 0);
		g_assert_cmpint(st.st_mode & 0777, ==, there ? 0644 : 0600);
		clawt_test_remove_tree(dir);
	}
}

/* No .bak of it lies untracked in the repository (#1031). */
static void
test_a_changed_ignore_leaves_no_backup(void)
{
	g_autofree gchar *dir = g_dir_make_tmp("clawt-state-git-XXXXXX", NULL);
	g_autofree gchar *path = g_build_filename(dir, ".gitignore", NULL);
	g_autofree gchar *backup = g_strconcat(path, ".bak", NULL);
	g_autofree gchar *text = NULL;
	g_autoptr(GError) error = NULL;

	g_assert_true(g_file_set_contents(path, "# mine\n", -1, NULL));
	g_assert_true(clawt_daemon_prepare_state_git(dir, FALSE, NULL, NULL,
	                                             &error));
	g_assert_no_error(error);
	g_assert_true(g_file_get_contents(path, &text, NULL, NULL));
	g_assert_true(g_str_has_prefix(text, "# mine\n"));
	g_assert_false(g_file_test(backup, G_FILE_TEST_EXISTS));

	/* One an older release left is ignored. */
	g_assert_nonnull(strstr(text, "\n/.gitignore.bak\n"));
	clawt_test_remove_tree(dir);
}

/*
 * A daemon stopped while git is still being asked is given nothing back:
 * its context is one nobody runs again, and an answer left on it was the
 * context, a source and a task that nothing freed.
 */
static void
test_a_stop_during_the_check_leaves_nothing(void)
{
	Fixture fixture;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *state = NULL;

	fixture_setup(&fixture);
	clawt_daemon_stop(fixture.daemon);
	clawt_test_daemon_stopped();

	state = g_build_filename(fixture.dir, "state", NULL);
	g_free(git_in(state, "init -q"));

	g_assert_true(clawt_daemon_start(fixture.daemon, &error));
	g_assert_no_error(error);
	/* The slow git is still asleep. */
	g_assert_false(clawt_daemon_state_git_wait_checked(0));
	clawt_daemon_stop(fixture.daemon);

	while (g_main_context_iteration(fixture.context, FALSE))
		;
	g_assert_false(clawt_daemon_state_git_wait_checked(0));

	g_assert_true(clawt_daemon_state_git_wait_checked(30 * G_USEC_PER_SEC));
	g_assert_false(g_main_context_pending(fixture.context));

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

	g_test_add_func("/state-git-init/no-credential-is-staged",
	                test_no_credential_is_staged);
	g_test_add_func("/state-git-init/a-stop-during-the-check-leaves-nothing",
	                test_a_stop_during_the_check_leaves_nothing);
	g_test_add_func("/state-git-init/a-linked-ignore-is-written-through",
	                test_a_linked_ignore_is_written_through);

	g_test_add_func("/state-git-init/a-changed-ignore-leaves-no-backup",
	                test_a_changed_ignore_leaves_no_backup);

	return g_test_run();
}
