/*
 * test-call-cli.c - `clawtilla call`, the program, against a daemon
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * Its microphone is a tone and its speaker is a sink that throws away, so
 * what runs is the pipeline a person's call runs through.
 */

#include "clawt-test-call-daemon.h"
#include "core/daemon-call.h"

typedef struct {
	GSubprocess *process;
	gchar       *out;
	gchar       *complaint;
	gint         status;
	guint        open;      /* of its exit and two pipes, those still to end */
	gboolean     done;
} Run;

/* Nothing more is coming: the program is over and both pipes are empty. */
static void
run_part_over(Run *run)
{
	if (--run->open == 0)
		run->done = TRUE;
}

static void
on_program_over(GObject *source, GAsyncResult *result, gpointer user_data)
{
	Run *run = user_data;

	g_assert_true(g_subprocess_wait_finish(G_SUBPROCESS(source), result,
	                                       NULL));
	run->status = g_subprocess_get_if_exited(G_SUBPROCESS(source))
		? g_subprocess_get_exit_status(G_SUBPROCESS(source)) : -1;
	run_part_over(run);
}

/*
 * What it prints is kept as it comes, so a test can wait for a line while
 * the program is still running.
 */
static void
on_printed(GObject *source, GAsyncResult *result, gpointer user_data)
{
	Run *run = user_data;
	GInputStream *pipe = G_INPUT_STREAM(source);
	gchar **kept = pipe == g_subprocess_get_stdout_pipe(run->process)
		? &run->out : &run->complaint;
	g_autoptr(GBytes) piece = g_input_stream_read_bytes_finish(pipe, result,
	                                                           NULL);
	g_autofree gchar *before = *kept;
	g_autofree gchar *more = NULL;
	gsize size = 0;
	const gchar *data = piece != NULL ? g_bytes_get_data(piece, &size) : NULL;

	more = g_strndup(data != NULL ? data : "", size);
	*kept = g_strconcat(before != NULL ? before : "", more, NULL);
	if (size == 0) {
		run_part_over(run);
		return;
	}
	g_input_stream_read_bytes_async(pipe, 4096, G_PRIORITY_DEFAULT, NULL,
	                                on_printed, run);
}

static void
run_clear(Run *run)
{
	g_clear_object(&run->process);
	g_free(run->out);
	g_free(run->complaint);
	memset(run, 0, sizeof(*run));
}

/* `clawtilla call @words`, or `clawtilla session ...`, begun. */
static void
begin(TestDaemon *test, Run *run, const gchar *const *words)
{
	g_autofree gchar *self = g_file_read_link("/proc/self/exe", NULL);
	g_autofree gchar *tests = g_path_get_dirname(self);
	g_autofree gchar *build = g_path_get_dirname(tests);
	g_autofree gchar *cli = g_build_filename(build, "clawtilla", NULL);
	g_autofree gchar *socket = g_build_filename(test->dir, "d.sock", NULL);
	g_autoptr(GPtrArray) argv = g_ptr_array_new();
	g_autoptr(GError) error = NULL;

	run_clear(run);
	g_ptr_array_add(argv, cli);
	g_ptr_array_add(argv, (gpointer)"--config");
	g_ptr_array_add(argv, test->config_path);
	g_ptr_array_add(argv, (gpointer)"--socket");
	g_ptr_array_add(argv, socket);
	if (!g_str_equal(*words, "session"))
		g_ptr_array_add(argv, (gpointer)"call");
	while (*words != NULL)
		g_ptr_array_add(argv, (gpointer)*words++);
	g_ptr_array_add(argv, NULL);
	run->process = g_subprocess_newv((const gchar * const *)argv->pdata,
		G_SUBPROCESS_FLAGS_STDOUT_PIPE | G_SUBPROCESS_FLAGS_STDERR_PIPE,
		&error);
	g_assert_no_error(error);
	run->open = 3;
	g_subprocess_wait_async(run->process, NULL, on_program_over, run);
	g_input_stream_read_bytes_async(g_subprocess_get_stdout_pipe(run->process),
	                                4096, G_PRIORITY_DEFAULT, NULL, on_printed,
	                                run);
	g_input_stream_read_bytes_async(g_subprocess_get_stderr_pipe(run->process),
	                                4096, G_PRIORITY_DEFAULT, NULL, on_printed,
	                                run);
}

#define RUN(test, run, ...) G_STMT_START { \
	const gchar *words[] = { __VA_ARGS__, NULL }; \
	begin(test, run, words); \
	clawt_test_call_wait((run)->done); \
} G_STMT_END

#define says(text, piece) \
	(strstr((text) != NULL ? (text) : "", piece) != NULL)

/*
 * A call is on in the daemon before this end's microphone is open, and one
 * ended in between never connected, which the program reports as a failure.
 */
#define wait_connected(run) \
	clawt_test_call_wait(says((run)->out, "Connected."))

#define assert_says(text, piece) \
	g_assert_nonnull(strstr((text) != NULL ? (text) : "", piece))

static void
test_a_call(void)
{
	static const gchar *talk[] = {
		"chief", "--echo", "--input",
		"audiotestsrc is-live=true wave=silence", "--output",
		"fakesink sync=true", NULL
	};
	TestDaemon test = { 0 };
	g_autoptr(JsonObject) asked = NULL;
	Run run = { 0 };
	Run other = { 0 };

	test.by_hand = TRUE;
	test_daemon_start(&test, "calls:\n  summary: false\n" TEST_CALLS_SPEECH
	                         TEST_CALLS_AGENTS);
	RUN(&test, &other, "chief");
	g_assert_cmpint(other.status, ==, EXIT_FAILURE);
	assert_says(other.complaint, "not running");
	RUN(&test, &other, "status");
	assert_says(other.out, "Nobody is on a call");
	RUN(&test, &other, "hangup");
	g_assert_cmpint(other.status, ==, EXIT_FAILURE);
	assert_says(other.complaint, "nobody is on a call");

	test_agent_open(&test, &test.chief, "chief", TEST_ALL_FEATURES);
	begin(&test, &run, talk);
	clawt_test_call_wait(test.helper != NULL);
	test_helper_says(&test, "{\"kind\":\"ready\"}");
	clawt_test_call_wait(test_event(&test, "call.changed", "state", "live"));
	wait_connected(&run);

	/* What each said is written, once it has been said. */
	test_helper_says(&test, "{\"kind\":\"caption\",\"who\":\"caller\","
	                 "\"text\":\"are you\","
	                 "\"final\":false}");
	test_helper_says(&test, "{\"kind\":\"caption\",\"who\":\"caller\","
	                 "\"text\":\"are you there\",\"final\":true}");
	test_helper_says(&test, "{\"kind\":\"caption\",\"who\":\"agent\","
	                 "\"text\":\"I am here\",\"final\":true}");
	RUN(&test, &other, "status");
	assert_says(other.out, "chief");
	assert_says(other.out, "live");
	clawt_test_call_settle(100);

	RUN(&test, &other, "hangup");
	g_assert_cmpint(other.status, ==, EXIT_SUCCESS);
	clawt_test_call_wait(run.done);
	g_assert_cmpint(run.status, ==, EXIT_SUCCESS);
	assert_says(run.out, "Connected.");
	assert_says(run.out, "you: are you there");
	g_assert_null(strstr(run.out, "you: are you\n"));
	assert_says(run.out, "chief: I am here");
	assert_says(run.out, "The call is over");

	/* It is put away, and can still be found. */
	RUN(&test, &other, "session", "list", "chief");
	g_assert_null(strstr(other.out, "call-"));
	RUN(&test, &other, "session", "list", "chief", "--archived");
	assert_says(other.out, "\tCall ");

	/* Ctrl-C hangs up, and the daemon hears it. */
	g_ptr_array_set_size(test.events, 0);
	begin(&test, &run, talk);
	clawt_test_call_wait(test_event(&test, "call.changed", "state", "starting"));
	test_helper_says(&test, "{\"kind\":\"ready\"}");
	clawt_test_call_wait(test_event(&test, "call.changed", "state", "live"));
	wait_connected(&run);
	g_subprocess_send_signal(run.process, SIGINT);
	clawt_test_call_wait(run.done);
	assert_says(run.out, "you hung up");
	clawt_test_call_wait(test_event(&test, "call.changed", "state", "ended"));
	run_clear(&run);
	run_clear(&other);
	test_daemon_stop(&test);
}

/* What clawtilla_call_user was told. */
static void
on_ring_told(const gchar *text, GBytes *image, gboolean is_error,
             gpointer user_data)
{
	gchar **told = user_data;

	(void)image;
	(void)is_error;
	g_free(*told);
	*told = g_strdup(text);
}

/* chief calls the operator. */
static void
chief_rings(ClawtDaemon *daemon, gchar **told)
{
	g_clear_pointer(told, g_free);
	clawt_daemon_rings_ring("chief", "the shed is on fire", NULL, NULL,
	                        on_ring_told, told, daemon);
}

/* An agent calls: it is listed, turned down, and the next is taken. */
static void
test_answer(void)
{
	static const gchar *talk[] = {
		"answer", "--echo", "--input",
		"audiotestsrc is-live=true wave=silence", "--output",
		"fakesink sync=true", NULL
	};
	TestDaemon test = { 0 };
	g_autofree gchar *told = NULL;
	Run run = { 0 };
	Run other = { 0 };

	test.by_hand = TRUE;
	test_daemon_start(&test, "calls:\n  summary: false\n" TEST_CALLS_SPEECH
	                  "agents:\n  - id: chief\n    calls:\n"
	                  "      may_call_me: true\n");
	test_agent_open(&test, &test.chief, "chief", TEST_ALL_FEATURES);
	RUN(&test, &other, "answer");
	g_assert_cmpint(other.status, ==, EXIT_FAILURE);
	assert_says(other.complaint, "nobody is calling you");

	chief_rings(test.daemon, &told);
	RUN(&test, &other, "status");
	assert_says(other.out, "chief is calling you: the shed is on fire");
	assert_says(other.out, "clawtilla call answer");
	RUN(&test, &other, "decline");
	g_assert_cmpint(other.status, ==, EXIT_SUCCESS);
	assert_says(other.out, "Declined.");
	assert_says(told, "They declined");
	RUN(&test, &other, "decline", "r9");
	g_assert_cmpint(other.status, ==, EXIT_FAILURE);
	assert_says(other.complaint, "not ringing any more");

	chief_rings(test.daemon, &told);
	begin(&test, &run, talk);
	clawt_test_call_wait(test.helper != NULL);
	assert_says(told, "They answered");
	test_helper_says(&test, "{\"kind\":\"ready\"}");
	clawt_test_call_wait(test_event(&test, "call.changed", "state", "live"));
	wait_connected(&run);
	clawt_test_call_settle(100);
	RUN(&test, &other, "hangup");
	clawt_test_call_wait(run.done);
	g_assert_cmpint(run.status, ==, EXIT_SUCCESS);
	assert_says(run.out, "Answering chief...");
	assert_says(run.out, "Connected.");
	run_clear(&run);
	run_clear(&other);
	test_daemon_stop(&test);
}

/* What is missing is named, by the key that would mend it. */
static void
test_check(void)
{
	TestDaemon test = { 0 };
	Run run = { 0 };

	test_daemon_start(&test, "calls:\n  speak:\n    service: none\n"
	                  "  hear:\n    service: none\n" TEST_CALLS_AGENTS);
	RUN(&test, &run, "check");
	g_assert_cmpint(run.status, ==, EXIT_FAILURE);
	assert_says(run.out, "Speaking  no: ");
	assert_says(run.out, "calls.speak.service");
	assert_says(run.out, "Hearing   no: ");
	RUN(&test, &run, "check", "nobody");
	g_assert_cmpint(run.status, ==, EXIT_FAILURE);
	assert_says(run.complaint, "no such agent");
	run_clear(&run);
	test_daemon_stop(&test);

	/* The voice model is tried for the agent that has one, and alone. */
	test_daemon_start(&test, "calls:\n  realtime:\n    service: openai\n"
	                  "    url: \"http://127.0.0.1:9/v1\"\n"
	                  "agents:\n  - id: chief\n    calls:\n"
	                  "      mode: realtime\n  - id: kudu\n");
	RUN(&test, &run, "check", "chief");
	g_assert_cmpint(run.status, ==, EXIT_FAILURE);
	assert_says(run.out, "Talking   no: ");
	assert_says(run.out, "calls.realtime.url");
	g_assert_null(strstr(run.out, "Hearing"));
	RUN(&test, &run, "check", "kudu");
	g_assert_null(strstr(run.out, "Talking"));
	assert_says(run.out, "Hearing   no: ");
	RUN(&test, &run, "check");
	assert_says(run.out, "Talking   no: ");
	g_assert_null(strstr(run.out, "Hearing"));
	run_clear(&run);
	test_daemon_stop(&test);

	/* A service nobody answers at, and a model that is not there. */
	test_daemon_start(&test, "calls:\n  speak:\n    service: openai\n"
	                  "    url: \"http://127.0.0.1:9/v1\"\n"
	                  "  hear:\n    service: local\n    model: nothing\n"
	                  TEST_CALLS_AGENTS);
	RUN(&test, &run, "check", "chief");
	g_assert_cmpint(run.status, ==, EXIT_FAILURE);
	assert_says(run.out, "Speaking  no: ");
	assert_says(run.out, "Hearing   no: ");
	run_clear(&run);
	test_daemon_stop(&test);
}

static void
test_words(void)
{
	TestDaemon test = { 0 };
	Run run = { 0 };
	g_autofree gchar *made = NULL;

	test_daemon_start(&test, TEST_CALLS_AGENTS);
	RUN(&test, &run, "models");
	g_assert_cmpint(run.status, ==, EXIT_SUCCESS);
	assert_says(run.out, "calls.hear.model");
	assert_says(run.out, "not fetched");
	g_assert_null(strstr(run.out, "is here"));
	made = g_build_filename(test.dir, "state", "speech-models",
	                        clawt_call_model_nth(0)->name, NULL);
	g_assert_cmpint(g_mkdir_with_parents(made, 0700), ==, 0);
	RUN(&test, &run, "models");
	assert_says(run.out, "is here");
	/* One that is there is not fetched again. */
	RUN(&test, &run, "models", "download", clawt_call_model_nth(0)->name);
	g_assert_cmpint(run.status, ==, EXIT_SUCCESS);
	assert_says(run.out, "is here already");
	RUN(&test, &run, "models", "download", "nothing");
	g_assert_cmpint(run.status, ==, EXIT_FAILURE);
	assert_says(run.complaint, "no model nothing");
	RUN(&test, &run, "models", "download");
	g_assert_cmpint(run.status, ==, EXIT_FAILURE);
	RUN(&test, &run, "check", "chief", "kudu");
	g_assert_cmpint(run.status, ==, EXIT_FAILURE);
	RUN(&test, &run, "chief", "--loud");
	assert_says(run.complaint, "--loud is not an option");
	RUN(&test, &run, "status", "--matrix");
	g_assert_cmpint(run.status, ==, EXIT_FAILURE);
	RUN(&test, &run, "--help");
	g_assert_cmpint(run.status, ==, EXIT_SUCCESS);
	assert_says(run.out, "clawtilla call chief");
	run_clear(&run);
	test_daemon_stop(&test);
}

gint
main(gint argc, gchar **argv)
{
	g_test_init(&argc, &argv, NULL);

	g_test_add_func("/call-cli/a-call", test_a_call);
	g_test_add_func("/call-cli/answer", test_answer);
	g_test_add_func("/call-cli/check", test_check);
	g_test_add_func("/call-cli/words", test_words);
	return g_test_run();
}
