/*
 * test-routine-set-when.c - routine set/add --when must not double-unref
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * `clawtilla routine set <id> --when` used to print
 * `Json-CRITICAL **: json_node_unref: assertion 'JSON_NODE_IS_VALID
 * (node)' failed` after the daemon had already stored the tree. The
 * payload is (transfer full) into clawt_client_request(), and the CLI
 * also kept it in a g_autoptr, so the node was unref'd twice on the way
 * out. These tests run the real CLI against a fake daemon that answers
 * the hello and the one request, with G_DEBUG=fatal-criticals on the
 * child, so that second unref aborts the process instead of printing
 * and exiting 0.
 */

#include "clawtilla.h"
#include "clawt-test-util.h"

#include <gio/gio.h>
#include <gio/gunixsocketaddress.h>
#include <string.h>

/* ── A daemon that says hello and records one request ────────────── */

typedef struct {
	gchar   *dir;
	gchar   *path;
	GSocket *listener;
	GThread *thread;
	GMutex   lock;
	gboolean stop;
	gboolean saw_request;
	gchar   *method;
	gchar   *id;
	gchar   *when_kind;
	gchar   *when_path;
	gint64   expect_exit;
	gboolean saw_when;
} FakeDaemon;

static void
fake_send(GOutputStream *out, JsonNode *frame)
{
	g_autofree gchar *line = clawt_ipc_frame_to_line(frame);

	g_output_stream_write_all(out, line, strlen(line), NULL, NULL, NULL);
}

static GSocket *
fake_accept(FakeDaemon *fake)
{
	for (;;) {
		gboolean stop;
		GSocket *client;

		g_mutex_lock(&fake->lock);
		stop = fake->stop;
		g_mutex_unlock(&fake->lock);

		if (stop)
			return NULL;

		if (!g_socket_condition_timed_wait(fake->listener, G_IO_IN,
		                                   100 * G_TIME_SPAN_MILLISECOND,
		                                   NULL, NULL))
			continue;

		client = g_socket_accept(fake->listener, NULL, NULL);

		if (client != NULL) {
			g_socket_set_blocking(client, TRUE);
			return client;
		}
	}
}

/* Copies the request the CLI sent, then answers it. */
static void
fake_take_request(FakeDaemon *fake, JsonNode *request)
{
	JsonObject *payload = clawt_ipc_frame_get_payload(request);
	JsonObject *when = NULL;
	const gchar *method = clawt_ipc_frame_get_kind(request);

	if (payload != NULL && json_object_has_member(payload, "when") &&
	    JSON_NODE_HOLDS_OBJECT(json_object_get_member(payload, "when")))
		when = json_object_get_object_member(payload, "when");

	g_mutex_lock(&fake->lock);
	fake->saw_request = TRUE;
	fake->method = g_strdup(method);
	fake->id = (payload != NULL && json_object_has_member(payload, "id"))
		? g_strdup(json_object_get_string_member(payload, "id")) : NULL;
	fake->saw_when = when != NULL;

	if (when != NULL && json_object_has_member(when, "kind"))
		fake->when_kind = g_strdup(json_object_get_string_member(when,
		                                                          "kind"));

	if (when != NULL && json_object_has_member(when, "path"))
		fake->when_path = g_strdup(json_object_get_string_member(when,
		                                                          "path"));

	if (when != NULL && json_object_has_member(when, "expect_exit"))
		fake->expect_exit = json_object_get_int_member(when, "expect_exit");

	g_mutex_unlock(&fake->lock);
}

static gpointer
fake_daemon_thread(gpointer data)
{
	FakeDaemon *fake = data;
	g_autoptr(GSocket) socket = fake_accept(fake);
	g_autoptr(GSocketConnection) connection = NULL;
	g_autoptr(GDataInputStream) in = NULL;
	GOutputStream *out;
	g_autofree gchar *hello_line = NULL;
	g_autofree gchar *request_line = NULL;
	g_autoptr(JsonNode) hello = NULL;
	g_autoptr(JsonNode) request = NULL;

	if (socket == NULL)
		return NULL;

	connection = g_socket_connection_factory_create_connection(socket);
	in = g_data_input_stream_new(
		g_io_stream_get_input_stream(G_IO_STREAM(connection)));
	out = g_io_stream_get_output_stream(G_IO_STREAM(connection));

	hello_line = g_data_input_stream_read_line(in, NULL, NULL, NULL);
	hello = (hello_line != NULL) ? clawt_ipc_frame_from_line(hello_line, NULL)
	                             : NULL;

	if (hello == NULL)
		return NULL;

	{
		g_autoptr(JsonNode) reply = clawt_ipc_response_new(
			hello, clawt_ipc_payload_new(NULL, NULL));

		fake_send(out, reply);
	}

	request_line = g_data_input_stream_read_line(in, NULL, NULL, NULL);
	request = (request_line != NULL)
		? clawt_ipc_frame_from_line(request_line, NULL) : NULL;

	if (request == NULL)
		return NULL;

	fake_take_request(fake, request);

	{
		g_autoptr(JsonNode) reply = clawt_ipc_response_new(
			request, clawt_ipc_payload_new(NULL, NULL));

		fake_send(out, reply);
	}

	/* Held open so the client's reader finishes the reply it was sent. */
	for (;;) {
		gboolean stop;

		g_mutex_lock(&fake->lock);
		stop = fake->stop;
		g_mutex_unlock(&fake->lock);

		if (stop)
			break;

		g_usleep(50 * G_TIME_SPAN_MILLISECOND);
	}

	return NULL;
}

static FakeDaemon *
fake_daemon_start(void)
{
	FakeDaemon *fake = g_new0(FakeDaemon, 1);
	g_autoptr(GError) error = NULL;
	g_autoptr(GSocketAddress) address = NULL;

	fake->expect_exit = -1;
	fake->dir = g_dir_make_tmp("clawt-when-XXXXXX", &error);
	g_assert_no_error(error);
	fake->path = g_build_filename(fake->dir, "daemon.sock", NULL);
	g_mutex_init(&fake->lock);

	fake->listener = g_socket_new(G_SOCKET_FAMILY_UNIX, G_SOCKET_TYPE_STREAM,
	                              G_SOCKET_PROTOCOL_DEFAULT, &error);
	g_assert_no_error(error);
	address = g_unix_socket_address_new(fake->path);
	g_assert_true(g_socket_bind(fake->listener, address, TRUE, &error));
	g_assert_true(g_socket_listen(fake->listener, &error));
	g_assert_no_error(error);
	g_socket_set_blocking(fake->listener, FALSE);

	fake->thread = g_thread_new("fake-daemon", fake_daemon_thread, fake);

	return fake;
}

static void
fake_daemon_stop(FakeDaemon *fake)
{
	g_mutex_lock(&fake->lock);
	fake->stop = TRUE;
	g_mutex_unlock(&fake->lock);

	g_thread_join(fake->thread);
	g_socket_close(fake->listener, NULL);
	g_object_unref(fake->listener);
	g_mutex_clear(&fake->lock);
	clawt_test_remove_tree(fake->dir);
	g_free(fake->method);
	g_free(fake->id);
	g_free(fake->when_kind);
	g_free(fake->when_path);
	g_free(fake->path);
	g_free(fake->dir);
	g_free(fake);
}

/* ── The real CLI ─────────────────────────────────────────────────── */

typedef struct {
	gint   status;
	gchar *err;
	gchar *out;
} CliResult;

static void
run_cli(FakeDaemon *fake, const gchar *const *args, CliResult *result)
{
	g_autoptr(GError) error = NULL;
	g_autoptr(GSubprocessLauncher) launcher = NULL;
	g_autoptr(GSubprocess) process = NULL;
	const gchar *argv[16];
	guint i;

	argv[0] = BUILD_OUTDIR "/clawtilla";
	argv[1] = "-s";
	argv[2] = fake->path;

	for (i = 0; args[i] != NULL && i < 12; i++)
		argv[3 + i] = args[i];

	argv[3 + i] = NULL;

	launcher = g_subprocess_launcher_new(G_SUBPROCESS_FLAGS_STDOUT_PIPE |
	                                     G_SUBPROCESS_FLAGS_STDERR_PIPE);
	g_subprocess_launcher_setenv(launcher, "HOME", fake->dir, TRUE);
	g_subprocess_launcher_setenv(launcher, "G_DEBUG", "fatal-criticals", TRUE);
	g_subprocess_launcher_setenv(launcher, "G_SLICE", "always-malloc", TRUE);
	process = g_subprocess_launcher_spawnv(launcher, argv, &error);
	g_assert_no_error(error);
	g_subprocess_communicate_utf8(process, NULL, NULL, &result->out,
	                              &result->err, &error);
	g_assert_no_error(error);
	result->status = g_subprocess_get_if_exited(process)
		? (gint)g_subprocess_get_exit_status(process) : -1;

	g_test_message("exit %d stderr: %s", result->status,
	               (result->err != NULL && result->err[0] != '\0')
	                   ? result->err : "(empty)");
}

static void
assert_script_file(FakeDaemon *fake, const CliResult *result,
                   const gchar *method)
{
	g_assert_cmpint(result->status, ==, 0);
	g_assert_true(result->err == NULL ||
	              strstr(result->err, "Json-CRITICAL") == NULL);
	g_assert_true(result->err == NULL ||
	              strstr(result->err, "json_node_unref") == NULL);
	g_mutex_lock(&fake->lock);
	g_assert_true(fake->saw_request);
	g_assert_cmpstr(fake->method, ==, method);
	g_assert_cmpstr(fake->id, ==, "gate");
	g_assert_true(fake->saw_when);
	g_assert_cmpstr(fake->when_kind, ==, "script_file");
	g_assert_cmpstr(fake->when_path, ==, "x.sh");
	g_assert_cmpint(fake->expect_exit, ==, 0);
	g_mutex_unlock(&fake->lock);
}

static void
test_set_when_yaml(void)
{
	FakeDaemon *fake = fake_daemon_start();
	CliResult result = { 0 };
	const gchar *args[] = {
		"routine", "set", "gate", "--when",
		"kind: script_file\npath: x.sh\nexpect_exit: 0\n",
		NULL
	};

	run_cli(fake, args, &result);
	assert_script_file(fake, &result, "routine.update");
	g_free(result.err);
	g_free(result.out);
	fake_daemon_stop(fake);
}

static void
test_set_when_json(void)
{
	FakeDaemon *fake = fake_daemon_start();
	CliResult result = { 0 };
	const gchar *args[] = {
		"routine", "set", "gate", "--when",
		"{\"kind\":\"script_file\",\"path\":\"x.sh\",\"expect_exit\":0}",
		NULL
	};

	run_cli(fake, args, &result);
	assert_script_file(fake, &result, "routine.update");
	g_free(result.err);
	g_free(result.out);
	fake_daemon_stop(fake);
}

static void
test_add_conditional_when(void)
{
	FakeDaemon *fake = fake_daemon_start();
	CliResult result = { 0 };
	const gchar *args[] = {
		"routine", "add", "gate", "--agent", "researcher",
		"--conditional", "--when",
		"kind: script_file\npath: x.sh\nexpect_exit: 0\n",
		"--instructions", "Look",
		NULL
	};

	run_cli(fake, args, &result);
	assert_script_file(fake, &result, "routine.add");
	g_free(result.err);
	g_free(result.out);
	fake_daemon_stop(fake);
}

/*
 * history takes the same transfer-full path. An empty checks list is
 * enough: the bug is the unref, not the text.
 */
static void
test_history_does_not_unref_twice(void)
{
	FakeDaemon *fake = fake_daemon_start();
	CliResult result = { 0 };
	const gchar *args[] = {
		"routine", "history", "gate", NULL
	};

	run_cli(fake, args, &result);
	g_assert_cmpint(result.status, ==, 0);
	g_assert_true(result.err == NULL ||
	              strstr(result.err, "Json-CRITICAL") == NULL);
	g_mutex_lock(&fake->lock);
	g_assert_true(fake->saw_request);
	g_assert_cmpstr(fake->method, ==, "routine.history");
	g_assert_cmpstr(fake->id, ==, "gate");
	g_mutex_unlock(&fake->lock);
	g_assert_nonnull(result.out);
	g_assert_nonnull(strstr(result.out, "no checks"));
	g_free(result.err);
	g_free(result.out);
	fake_daemon_stop(fake);
}

int
main(int argc, char **argv)
{
	g_setenv("G_DEBUG", "fatal-criticals", TRUE);
	g_test_init(&argc, &argv, NULL);
	g_test_add_func("/cli/routine/set-when-yaml", test_set_when_yaml);
	g_test_add_func("/cli/routine/set-when-json", test_set_when_json);
	g_test_add_func("/cli/routine/add-when", test_add_conditional_when);
	g_test_add_func("/cli/routine/history-unref",
	                test_history_does_not_unref_twice);

	return g_test_run();
}
