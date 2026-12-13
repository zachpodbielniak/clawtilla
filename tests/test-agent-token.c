/*
 * test-agent-token.c - An agent's link token is checked from memory
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * VENTURE #421.  clawt_daemon_authenticate_agent() runs on the daemon's
 * main context for every link handshake and every tool.rpc -- every tool
 * call an agent makes -- and it used to read the agent's token file each
 * time.  The render worker now reads or mints the token and the daemon
 * keeps it; these tests take the file away once the daemon has been told
 * and check that authentication does not notice, that the loop keeps
 * turning across a hundred calls, and that a token re-minted on disk and
 * found by a render replaces the old one.
 */

#include <clawtilla.h>

#include <glib/gstdio.h>
#include <string.h>

#include "clawt-test-util.h"

#include "core/clawt-daemon-private.h"

#define CALLS (100)

typedef struct {
	gchar        *dir;
	GMainContext *context;
	ClawtDaemon  *daemon;
} Fixture;

static void
fixture_setup(Fixture *fixture)
{
	g_autofree gchar *config_path = NULL;
	g_autofree gchar *yaml = NULL;
	g_autoptr(GError) error = NULL;

	memset(fixture, 0, sizeof(*fixture));
	fixture->dir = g_dir_make_tmp("clawt-agent-token-XXXXXX", &error);
	g_assert_no_error(error);

	config_path = g_build_filename(fixture->dir, "config.yaml", NULL);
	yaml = g_strdup_printf(
		"daemon:\n"
		"  tailscale: false\n"
		"  state_dir: \"%s/state\"\n"
		"  socket: \"%s/daemon.sock\"\n"
		"  automation_dir: \"%s/pods\"\n"
		"skills:\n  dir: \"%s/skills\"\n"
		"defaults:\n  workspace_root: \"%s/agents\"\n"
		"agents:\n"
		"  - id: worker\n"
		"    computer:\n"
		"      type: none\n",
		fixture->dir, fixture->dir, fixture->dir, fixture->dir,
		fixture->dir);
	g_assert_true(g_file_set_contents(config_path, yaml, -1, &error));
	g_assert_no_error(error);

	fixture->context = g_main_context_new();
	g_main_context_push_thread_default(fixture->context);
	fixture->daemon = clawt_daemon_new(config_path, fixture->context);
	g_assert_true(clawt_daemon_start(fixture->daemon, &error));
	g_assert_no_error(error);

	/* The token is minted by the render worker (VENTURE #358). */
	clawt_daemon_render_flush(fixture->daemon);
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
	clawt_test_remove_tree(fixture->dir);
	g_free(fixture->dir);
}

static gchar *
token_path(Fixture *fixture)
{
	g_autofree gchar *state_dir = clawt_config_agent_state_dir(
		clawt_daemon_get_config(fixture->daemon), "worker");

	return g_build_filename(state_dir, "token", NULL);
}

static gchar *
read_token(Fixture *fixture)
{
	g_autofree gchar *path = token_path(fixture);
	gchar *token = NULL;

	g_assert_true(g_file_get_contents(path, &token, NULL, NULL));
	g_strstrip(token);
	g_assert_cmpuint(strlen(token), >=, 32);

	return token;
}

/* ── tool.rpc over the real socket, from another thread ─────────── */

typedef struct {
	gchar    *socket_path;
	gchar    *token;
	guint     calls;
	guint     answered;   /* atomic: replies with no error */
	guint     refused;    /* atomic: replies refused as AUTH */
	gint      finished;   /* atomic */
} Caller;

/*
 * A hundred tool.rpc frames, one at a time, each read back before the
 * next is sent -- as clawtilla-mcp-server sends them.  Blocking I/O,
 * which is fine on this thread: the daemon's loop is the main thread's.
 */
static gpointer
caller_thread(gpointer data)
{
	Caller *caller = data;
	g_autoptr(GSocketClient) client = g_socket_client_new();
	g_autoptr(GSocketAddress) address = NULL;
	g_autoptr(GSocketConnection) connection = NULL;
	g_autoptr(GDataInputStream) in = NULL;
	g_autoptr(GError) error = NULL;
	GOutputStream *out;
	guint i;

	address = g_unix_socket_address_new(caller->socket_path);
	connection = g_socket_client_connect(client,
										 G_SOCKET_CONNECTABLE(address),
										 NULL, &error);
	if (connection == NULL)
		goto done;

	out = g_io_stream_get_output_stream(G_IO_STREAM(connection));
	in = g_data_input_stream_new(
		g_io_stream_get_input_stream(G_IO_STREAM(connection)));

	for (i = 0; i < caller->calls; i++) {
		g_autofree gchar *id = g_strdup_printf("rpc-%u", i);
		g_autofree gchar *payload = NULL;
		g_autofree gchar *line = NULL;
		g_autofree gchar *wire = NULL;
		g_autofree gchar *reply = NULL;
		g_autoptr(JsonNode) frame = NULL;
		g_autoptr(JsonParser) parser = json_parser_new();
		JsonObject *object;

		payload = g_strdup_printf(
			"{\"agent\": \"worker\", \"token\": \"%s\","
			" \"request\": {\"jsonrpc\": \"2.0\", \"id\": %u,"
			" \"method\": \"tools/list\"}}", caller->token, i);
		frame = clawt_ipc_request_new("tool.rpc", id);
		if (!json_parser_load_from_data(parser, payload, -1, NULL))
			break;
		clawt_ipc_frame_set_payload(
			frame, json_node_copy(json_parser_get_root(parser)));
		line = clawt_ipc_frame_to_line(frame);
		wire = g_strconcat(line, "\n", NULL);

		if (!g_output_stream_write_all(out, wire, strlen(wire), NULL, NULL,
									   NULL))
			break;

		/* Events may come first on a connection; read to the reply. */
		for (;;) {
			g_clear_pointer(&reply, g_free);
			reply = g_data_input_stream_read_line(in, NULL, NULL, NULL);
			if (reply == NULL || strstr(reply, id) != NULL)
				break;
		}
		if (reply == NULL)
			break;

		if (!json_parser_load_from_data(parser, reply, -1, NULL))
			break;
		object = json_node_get_object(json_parser_get_root(parser));

		if (json_object_has_member(object, "error"))
			g_atomic_int_inc(&caller->refused);
		else
			g_atomic_int_inc(&caller->answered);
	}

done:
	g_atomic_int_set(&caller->finished, 1);
	return NULL;
}

static gboolean
on_tick(gpointer data)
{
	guint *ticks = data;

	(*ticks)++;
	return G_SOURCE_CONTINUE;
}

/*
 * Runs @calls tool.rpc frames with @token while the daemon's context
 * turns, and a 10 ms tick on that context counts.  Returns the ticks.
 */
static guint
run_calls(Fixture *fixture, const gchar *token, guint calls,
		  guint *answered, guint *refused)
{
	Caller caller = { 0 };
	GThread *thread;
	GSource *ticker;
	guint ticks = 0;
	gint64 deadline = g_get_monotonic_time() + 60 * G_USEC_PER_SEC;

	caller.socket_path = g_build_filename(fixture->dir, "daemon.sock", NULL);
	caller.token = g_strdup(token);
	caller.calls = calls;

	ticker = g_timeout_source_new(10);
	g_source_set_callback(ticker, on_tick, &ticks, NULL);
	g_source_attach(ticker, fixture->context);

	thread = g_thread_new("tool-rpc", caller_thread, &caller);

	/* A watchdog, not a wait: a test that can hang is worse than one that fails. */
	while (!g_atomic_int_get(&caller.finished) &&
		   g_get_monotonic_time() < deadline)
		g_main_context_iteration(fixture->context, TRUE);

	g_assert_true(g_atomic_int_get(&caller.finished));
	g_thread_join(thread);

	g_source_destroy(ticker);
	g_source_unref(ticker);

	*answered = g_atomic_int_get(&caller.answered);
	*refused = g_atomic_int_get(&caller.refused);

	g_free(caller.socket_path);
	g_free(caller.token);

	return ticks;
}

/*
 * The token the daemon was told by the render, with the file gone: a
 * hundred calls are let in, and the loop turned while they were made.
 * A daemon that reads the file refuses every one of them.
 */
static void
test_tool_rpc_checks_memory(void)
{
	Fixture fixture;
	g_autofree gchar *token = NULL;
	g_autofree gchar *path = NULL;
	guint answered = 0;
	guint refused = 0;
	guint ticks;
	gint64 started;
	gint64 elapsed_ms;

	fixture_setup(&fixture);
	token = read_token(&fixture);
	path = token_path(&fixture);

	g_assert_cmpint(g_unlink(path), ==, 0);
	g_assert_false(g_file_test(path, G_FILE_TEST_EXISTS));

	started = g_get_monotonic_time();
	ticks = run_calls(&fixture, token, CALLS, &answered, &refused);
	elapsed_ms = (g_get_monotonic_time() - started) / 1000;

	g_assert_cmpuint(refused, ==, 0);
	g_assert_cmpuint(answered, ==, CALLS);

	/*
	 * The tick is a liveness probe, held loosely: a loaded machine
	 * delays timers, so a quarter of the ideal count is the floor.
	 */
	if (elapsed_ms >= 100)
		g_assert_cmpuint(ticks, >=, (guint)(elapsed_ms / 10 / 4));

	/* The link handshake asks the same question. */
	g_assert_true(clawt_daemon_authenticate_agent("worker", token,
												  fixture.daemon));
	g_assert_false(clawt_daemon_authenticate_agent("worker", "not-it",
												   fixture.daemon));
	g_assert_false(clawt_daemon_authenticate_agent("nobody", token,
												   fixture.daemon));

	fixture_teardown(&fixture);
}

/*
 * A token replaced on disk and found by a render: the new one is let
 * in, the old one is refused, over tool.rpc and the link alike.
 */
static void
test_reminted_token_replaces_the_old(void)
{
	Fixture fixture;
	g_autofree gchar *old_token = NULL;
	g_autofree gchar *new_token = NULL;
	g_autofree gchar *path = NULL;
	g_autoptr(GError) error = NULL;
	guint answered = 0;
	guint refused = 0;

	fixture_setup(&fixture);
	old_token = read_token(&fixture);
	path = token_path(&fixture);

	/* Gone, and a reload's render mints another. */
	g_assert_cmpint(g_unlink(path), ==, 0);
	g_assert_true(clawt_daemon_reload(fixture.daemon, &error));
	g_assert_no_error(error);
	clawt_daemon_render_flush(fixture.daemon);

	new_token = read_token(&fixture);
	g_assert_cmpstr(new_token, !=, old_token);

	run_calls(&fixture, new_token, 3, &answered, &refused);
	g_assert_cmpuint(answered, ==, 3);
	g_assert_cmpuint(refused, ==, 0);

	answered = refused = 0;
	run_calls(&fixture, old_token, 3, &answered, &refused);
	g_assert_cmpuint(answered, ==, 0);
	g_assert_cmpuint(refused, ==, 3);

	g_assert_true(clawt_daemon_authenticate_agent("worker", new_token,
												  fixture.daemon));
	g_assert_false(clawt_daemon_authenticate_agent("worker", old_token,
												   fixture.daemon));

	/* And one written by hand is believed at the next render, not before. */
	g_assert_true(g_file_set_contents(path, "by-hand-token\n", -1, NULL));
	g_assert_false(clawt_daemon_authenticate_agent("worker", "by-hand-token",
												   fixture.daemon));
	g_assert_true(clawt_daemon_reload(fixture.daemon, &error));
	g_assert_no_error(error);
	clawt_daemon_render_flush(fixture.daemon);
	g_assert_true(clawt_daemon_authenticate_agent("worker", "by-hand-token",
												  fixture.daemon));
	g_assert_false(clawt_daemon_authenticate_agent("worker", new_token,
												   fixture.daemon));

	fixture_teardown(&fixture);
}

int
main(int argc, char **argv)
{
	clawt_test_init(&argc, &argv);

	g_test_add_func("/agent-token/tool-rpc-checks-memory",
					test_tool_rpc_checks_memory);
	g_test_add_func("/agent-token/reminted-token-replaces-the-old",
					test_reminted_token_replaces_the_old);

	return g_test_run();
}
