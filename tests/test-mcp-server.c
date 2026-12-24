/*
 * test-mcp-server.c - clawtilla-mcp-server, run against a stand-in daemon
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * The real program on pipes, as an AI CLI starts it, with a daemon that
 * answers a "slow" tool only when the test says so.  A call may wait on a
 * person for ten minutes; what is asserted here is what the CLI can still
 * do meanwhile.
 */

#include <clawtilla.h>

#include <string.h>

#include "clawt-test-util.h"

typedef struct {
	gchar            *dir;
	ClawtIpcServer   *server;
	GSubprocess      *child;
	GDataInputStream *out;
	ClawtIpcPending  *slow;       /* the call nobody has answered */
	JsonNode         *slow_reply;
	GPtrArray        *lines;      /* what the CLI read, in order */
	gboolean          closed;     /* its stdout reached the end */
	gboolean          late;       /* the watchdog fired */
} Fixture;

static JsonNode *
reply_to(
	JsonNode    *frame,
	JsonObject  *rpc,
	const gchar *text
){
	g_autoptr(JsonBuilder) builder = json_builder_new();

	json_builder_begin_object(builder);
	json_builder_set_member_name(builder, "response");
	json_builder_begin_object(builder);
	json_builder_set_member_name(builder, "jsonrpc");
	json_builder_add_string_value(builder, "2.0");
	json_builder_set_member_name(builder, "id");
	json_builder_add_value(builder,
		json_node_copy(json_object_get_member(rpc, "id")));
	json_builder_set_member_name(builder, "result");
	json_builder_begin_object(builder);
	json_builder_set_member_name(builder, "said");
	json_builder_add_string_value(builder, text);
	json_builder_end_object(builder);
	json_builder_end_object(builder);
	json_builder_end_object(builder);

	return clawt_ipc_response_new(frame, json_builder_get_root(builder));
}

/* The daemon: "slow" is held, everything else is answered at once. */
static JsonNode *
on_frame(
	JsonNode *frame,
	gpointer  user_data
){
	Fixture *fixture = user_data;
	JsonObject *payload = clawt_ipc_frame_get_payload(frame);
	JsonObject *rpc;
	JsonObject *params;

	if (g_strcmp0(clawt_ipc_frame_get_kind(frame), "tool.rpc") != 0)
		return clawt_ipc_response_new(frame, NULL);

	rpc = json_object_get_object_member(payload, "request");
	params = json_object_has_member(rpc, "params")
		? json_object_get_object_member(rpc, "params") : NULL;

	if (params != NULL &&
	    g_strcmp0(json_object_get_string_member_with_default(
	                  params, "name", NULL), "slow") == 0) {
		g_assert_null(fixture->slow);
		fixture->slow_reply = reply_to(frame, rpc, "slow");
		fixture->slow = clawt_ipc_server_defer(fixture->server, frame);
		g_assert_nonnull(fixture->slow);
		return NULL;
	}

	return reply_to(frame, rpc, "fast");
}

static void
on_read(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	Fixture *fixture = user_data;
	gchar *line = g_data_input_stream_read_line_finish(
		G_DATA_INPUT_STREAM(source), result, NULL, NULL);

	if (line == NULL) {
		fixture->closed = TRUE;
		return;
	}

	g_ptr_array_add(fixture->lines, line);
	g_data_input_stream_read_line_async(fixture->out, G_PRIORITY_DEFAULT,
	                                    NULL, on_read, fixture);
}

static void
setup(Fixture *fixture)
{
	g_autofree gchar *self = g_file_read_link("/proc/self/exe", NULL);
	g_autofree gchar *tests = g_path_get_dirname(self);
	g_autofree gchar *build = g_path_get_dirname(tests);
	g_autofree gchar *binary = g_build_filename(build,
	                                            "clawtilla-mcp-server", NULL);
	g_autofree gchar *socket = NULL;
	g_autoptr(GError) error = NULL;

	fixture->dir = g_dir_make_tmp("clawt-mcpsrv-XXXXXX", NULL);
	socket = g_build_filename(fixture->dir, "d.sock", NULL);
	fixture->server = clawt_ipc_server_new(socket);
	clawt_ipc_server_set_handler(fixture->server, on_frame, fixture, NULL);
	g_assert_true(clawt_ipc_server_start(fixture->server, &error));
	g_assert_no_error(error);

	fixture->child = g_subprocess_new(
		G_SUBPROCESS_FLAGS_STDIN_PIPE | G_SUBPROCESS_FLAGS_STDOUT_PIPE,
		&error, binary, "--socket", socket, "--agent", "worker", NULL);
	g_assert_no_error(error);

	fixture->lines = g_ptr_array_new_with_free_func(g_free);
	fixture->out = g_data_input_stream_new(
		g_subprocess_get_stdout_pipe(fixture->child));
	g_data_input_stream_read_line_async(fixture->out, G_PRIORITY_DEFAULT,
	                                    NULL, on_read, fixture);
}

static gboolean
on_late(gpointer user_data)
{
	((Fixture *)user_data)->late = TRUE;
	return G_SOURCE_REMOVE;
}

/* Runs the loop until @lines were read, or the end when it is G_MAXUINT. */
static void
wait_for(
	Fixture *fixture,
	guint    lines
){
	guint watchdog = g_timeout_add_seconds(20, on_late, fixture);

	while (!fixture->late && !fixture->closed && fixture->lines->len < lines)
		g_main_context_iteration(NULL, TRUE);

	g_assert_false(fixture->late);
	g_source_remove(watchdog);
}

static void
say(
	Fixture     *fixture,
	const gchar *line
){
	GOutputStream *in = g_subprocess_get_stdin_pipe(fixture->child);

	g_assert_true(g_output_stream_write_all(in, line, strlen(line), NULL,
	                                        NULL, NULL));
	g_assert_true(g_output_stream_write_all(in, "\n", 1, NULL, NULL, NULL));
	g_assert_true(g_output_stream_flush(in, NULL, NULL));
}

/* Waits for the slow call to be with the daemon. */
static void
wait_for_slow(Fixture *fixture)
{
	guint watchdog = g_timeout_add_seconds(20, on_late, fixture);

	while (!fixture->late && fixture->slow == NULL)
		g_main_context_iteration(NULL, TRUE);

	g_assert_false(fixture->late);
	g_source_remove(watchdog);
}

static void
answer_slow(Fixture *fixture)
{
	clawt_ipc_pending_respond(g_steal_pointer(&fixture->slow),
	                          g_steal_pointer(&fixture->slow_reply));
}

static const gchar *
line_at(
	Fixture *fixture,
	guint    i
){
	g_assert_cmpuint(fixture->lines->len, >, i);
	return g_ptr_array_index(fixture->lines, i);
}

/* Closes the CLI's end, and expects a clean exit once all is answered. */
static void
finish(Fixture *fixture)
{
	g_assert_true(g_output_stream_close(
		g_subprocess_get_stdin_pipe(fixture->child), NULL, NULL));

	if (fixture->slow != NULL)
		answer_slow(fixture);

	wait_for(fixture, G_MAXUINT);
	g_assert_true(g_subprocess_wait(fixture->child, NULL, NULL));
	g_assert_true(g_subprocess_get_if_exited(fixture->child));
	g_assert_cmpint(g_subprocess_get_exit_status(fixture->child), ==, 0);

	clawt_ipc_server_stop(fixture->server);
	while (g_main_context_iteration(NULL, FALSE))
		;
	g_clear_object(&fixture->out);
	g_clear_object(&fixture->child);
	g_clear_object(&fixture->server);
	g_clear_pointer(&fixture->lines, g_ptr_array_unref);
	clawt_test_remove_tree(fixture->dir);
	g_free(fixture->dir);
}

#define SLOW_CALL \
	"{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"tools/call\"," \
	"\"params\":{\"name\":\"slow\",\"arguments\":{}}}"
#define FAST_CALL \
	"{\"jsonrpc\":\"2.0\",\"id\":2,\"method\":\"tools/call\"," \
	"\"params\":{\"name\":\"fast\",\"arguments\":{}}}"
#define PING "{\"jsonrpc\":\"2.0\",\"id\":3,\"method\":\"ping\"}"

/* A second call and a ping are answered while the first one waits. */
static void
test_a_waiting_call_holds_nothing_up(void)
{
	Fixture fixture = { 0 };

	setup(&fixture);
	say(&fixture, SLOW_CALL);
	wait_for_slow(&fixture);
	say(&fixture, FAST_CALL);
	say(&fixture, PING);
	wait_for(&fixture, 2);
	g_assert_nonnull(fixture.slow);
	g_assert_true(
		(strstr(line_at(&fixture, 0), "\"id\":2") != NULL &&
		 strstr(line_at(&fixture, 1), "\"id\":3") != NULL) ||
		(strstr(line_at(&fixture, 0), "\"id\":3") != NULL &&
		 strstr(line_at(&fixture, 1), "\"id\":2") != NULL));

	/* The CLI closing its end does not lose the answer still to come. */
	finish(&fixture);
}

/* What was owed at end of input is written before the exit. */
static void
test_the_last_answer_is_written(void)
{
	Fixture fixture = { 0 };
	g_autofree gchar *last = NULL;

	setup(&fixture);
	say(&fixture, SLOW_CALL);
	wait_for_slow(&fixture);
	g_assert_true(g_output_stream_close(
		g_subprocess_get_stdin_pipe(fixture.child), NULL, NULL));
	answer_slow(&fixture);
	wait_for(&fixture, 1);
	last = g_strdup(line_at(&fixture, 0));
	finish(&fixture);
	g_assert_nonnull(strstr(last, "\"said\":\"slow\""));
}

/* notifications/cancelled: no answer, and nothing left waiting for one. */
static void
test_a_cancelled_call_is_not_answered(void)
{
	Fixture fixture = { 0 };
	g_autofree gchar *first = NULL;

	setup(&fixture);
	say(&fixture, SLOW_CALL);
	wait_for_slow(&fixture);
	say(&fixture, "{\"jsonrpc\":\"2.0\",\"method\":\"notifications/cancelled\","
	              "\"params\":{\"requestId\":1,\"reason\":\"no longer\"}}");
	say(&fixture, PING);
	wait_for(&fixture, 1);
	answer_slow(&fixture);
	say(&fixture, FAST_CALL);
	wait_for(&fixture, 2);
	g_assert_cmpuint(fixture.lines->len, ==, 2);
	first = g_strdup(line_at(&fixture, 0));
	g_assert_nonnull(strstr(first, "\"id\":3"));
	g_assert_nonnull(strstr(line_at(&fixture, 1), "\"id\":2"));
	finish(&fixture);
}

/* Each list is empty under its own name; the fetches are errors. */
static void
test_what_is_not_served_has_its_own_shape(void)
{
	static const struct {
		const gchar *method;
		const gchar *member;   /* the empty list, or NULL */
		gint         code;     /* the error, or 0 */
	} rows[] = {
		{ "resources/list",           "resources",         0 },
		{ "resources/templates/list", "resourceTemplates", 0 },
		{ "prompts/list",             "prompts",           0 },
		{ "resources/read",           NULL,                -32002 },
		{ "prompts/get",              NULL,                -32602 },
		{ "nothing/such",             NULL,                -32601 }
	};
	Fixture fixture = { 0 };
	guint i;

	setup(&fixture);

	for (i = 0; i < G_N_ELEMENTS(rows); i++) {
		g_autofree gchar *line = g_strdup_printf(
			"{\"jsonrpc\":\"2.0\",\"id\":%u,\"method\":\"%s\","
			"\"params\":{}}", i, rows[i].method);
		g_autoptr(JsonNode) node = NULL;
		JsonObject *answer;

		say(&fixture, line);
		wait_for(&fixture, i + 1);
		node = json_from_string(line_at(&fixture, i), NULL);
		g_assert_nonnull(node);
		answer = json_node_get_object(node);
		g_assert_cmpint(json_object_get_int_member(answer, "id"), ==, i);

		if (rows[i].member != NULL) {
			JsonObject *result = json_object_get_object_member(answer,
			                                                   "result");

			g_assert_cmpuint(json_object_get_size(result), ==, 1);
			g_assert_true(json_object_has_member(result, rows[i].member));
		} else {
			g_assert_false(json_object_has_member(answer, "result"));
			g_assert_cmpint(json_object_get_int_member(
				json_object_get_object_member(answer, "error"), "code"),
				==, rows[i].code);
		}
	}

	finish(&fixture);
}

int
main(int argc, char *argv[])
{
	g_test_init(&argc, &argv, NULL);

	g_test_add_func("/mcp-server/a-waiting-call-holds-nothing-up",
	                test_a_waiting_call_holds_nothing_up);
	g_test_add_func("/mcp-server/the-last-answer-is-written",
	                test_the_last_answer_is_written);
	g_test_add_func("/mcp-server/a-cancelled-call-is-not-answered",
	                test_a_cancelled_call_is_not_answered);
	g_test_add_func("/mcp-server/what-is-not-served-has-its-own-shape",
	                test_what_is_not_served_has_its_own_shape);

	return g_test_run();
}
