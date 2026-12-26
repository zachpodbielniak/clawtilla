/*
 * test-call-check.c - `clawtilla call check --matrix`: what is missing
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * The homeserver and the service that hands out seats in a call are one
 * mock on loopback, on a thread's own context: the command line asks the
 * daemon, and the daemon asks the mock.
 */

#include <libsoup/soup.h>

#include "clawt-test-call-daemon.h"

typedef struct {
	SoupServer  *server;
	gchar       *url;
	const gchar *stable;       /* the three answers; NULL is a 404 */
	const gchar *unstable;
	const gchar *well_known;
	guint        health;       /* what /healthz answers */
	guint        with_token;   /* asked with the agent's token */
	guint        leaked;       /* and where it has no business */
} Mock;

static void
on_request(SoupServer *server, SoupServerMessage *message, const char *path,
           GHashTable *query, gpointer user_data)
{
	Mock *mock = user_data;
	const gchar *token = soup_message_headers_get_one(
		soup_server_message_get_request_headers(message), "Authorization");
	const gchar *answer = NULL;
	guint status = SOUP_STATUS_NOT_FOUND;
	g_autofree gchar *body = NULL;

	(void)server;
	(void)query;
	if (g_str_equal(path, "/_matrix/client/v1/rtc/transports") ||
	    g_str_has_suffix(path, "/org.matrix.msc4143/rtc/transports")) {
		answer = strstr(path, "unstable") != NULL ? mock->unstable
		                                          : mock->stable;
		if (g_strcmp0(token, "Bearer sesame") == 0)
			mock->with_token++;
	} else {
		mock->leaked += token != NULL;
		if (g_str_equal(path, "/.well-known/matrix/client"))
			answer = mock->well_known;
		else if (g_str_equal(path, "/jwt/healthz"))
			status = mock->health;
	}
	if (answer != NULL) {
		g_auto(GStrv) parts = g_strsplit(answer, "@", -1);

		status = SOUP_STATUS_OK;
		body = g_strjoinv(mock->url, parts);
	}
	soup_server_message_set_status(message, status, NULL);
	soup_server_message_set_response(message, "application/json",
		SOUP_MEMORY_COPY, body != NULL ? body : "{}",
		body != NULL ? strlen(body) : 2);
}

static void
mock_start(Mock *mock)
{
	g_autoptr(GError) error = NULL;
	GSList *uris;

	mock->server = soup_server_new(NULL, NULL);
	soup_server_add_handler(mock->server, NULL, on_request, mock, NULL);
	g_assert_true(soup_server_listen_local(mock->server, 0,
		SOUP_SERVER_LISTEN_IPV4_ONLY, &error));
	g_assert_no_error(error);
	uris = soup_server_get_uris(mock->server);
	mock->url = g_strdup_printf("http://127.0.0.1:%d",
	                            g_uri_get_port(uris->data));
	g_slist_free_full(uris, (GDestroyNotify)g_uri_unref);
	mock->health = SOUP_STATUS_OK;
}

static void
mock_stop(Mock *mock)
{
	soup_server_disconnect(mock->server);
	g_clear_object(&mock->server);
	g_free(mock->url);
	clawt_test_call_settle(10);
}

#define TRANSPORT "{\"type\":\"livekit\"," \
	"\"livekit_service_url\":\"@/jwt/\"}"
#define SFU "{\"type\":\"m.livekit\",\"url\":\"wss://calls.example\"}"
#define WELL_KNOWN "{\"m.homeserver\":{\"base_url\":\"@\"}," \
	"\"org.matrix.msc4143.rtc_foci\":"

static void
on_checked(GObject *source, GAsyncResult *result, gpointer user_data)
{
	JsonObject **report = user_data;

	(void)source;
	*report = clawt_matrix_rtc_check_finish(result, NULL);
	g_assert_nonnull(*report);
}

static JsonObject *
checked(const gchar *homeserver, const gchar *token)
{
	JsonObject *report = NULL;

	clawt_matrix_rtc_check_async(homeserver, token, NULL, on_checked, &report);
	clawt_test_call_wait(report != NULL);
	return report;
}

/* Each place a server is named in, and each way that comes to nothing. */
static void
test_places(void)
{
	static const struct {
		const gchar *stable;
		const gchar *unstable;
		const gchar *well_known;
		const gchar *token;
		guint        health;
		const gchar *found;      /* the end of where it was named */
		const gchar *problem;    /* NULL when calls can be held */
	} rows[] = {
		{ "{\"transports\":[" TRANSPORT "]}", NULL, NULL, "sesame", 200,
		  "/v1/rtc/transports", NULL },
		{ NULL, "{\"rtc_transports\":[" TRANSPORT "]}", NULL, "sesame", 200,
		  "msc4143/rtc/transports", NULL },
		{ "{\"transports\":[]}", "[1]", WELL_KNOWN "[{\"type\":\"other\"},7,"
		  TRANSPORT "]}", "sesame", 200, "/matrix/client", NULL },
		{ NULL, NULL, WELL_KNOWN TRANSPORT "}", "sesame", 200,
		  "/matrix/client", NULL },
		/* What an agent cannot join through is not "ready". */
		{ "{\"transports\":[" SFU "]}", NULL, WELL_KNOWN "[" TRANSPORT
		  "]}", "sesame", 200, "/v1/rtc/transports",
		  "names only an m.livekit call server (wss://calls.example)" },
		{ "{\"transports\":[" SFU "," TRANSPORT "]}", NULL, NULL, "sesame",
		  200, "/v1/rtc/transports", NULL },
		/* Without a token only what anybody may read is asked. */
		{ "{\"transports\":[" TRANSPORT "]}", NULL, WELL_KNOWN "[" TRANSPORT
		  "]}", NULL, 200, "/matrix/client", NULL },
		{ NULL, NULL, NULL, "sesame", 200, NULL, "names no call server" },
		{ NULL, NULL, WELL_KNOWN "[]}", "sesame", 200, NULL,
		  "names no call server" },
		{ NULL, NULL, WELL_KNOWN "\"yes\"}", "sesame", 200, NULL,
		  "names no call server" },
		{ NULL, NULL, WELL_KNOWN "[" TRANSPORT "]}", "sesame", 404,
		  "/matrix/client", "answers 404 to /healthz" },
		{ NULL, NULL, WELL_KNOWN "[" TRANSPORT "]}", "sesame", 302,
		  "/matrix/client", "answers 302 to /healthz" },
		{ NULL, NULL, WELL_KNOWN "[{\"type\":\"livekit\",\"livekit_service_url\":"
		  "\"http://127.0.0.1:9\"}]}", "sesame", 200, "/matrix/client",
		  "does not answer" },
		{ NULL, NULL, WELL_KNOWN "[{\"type\":\"livekit\",\"livekit_service_url\":"
		  "\"http://calls.example\"}]}", "sesame", 200, "/matrix/client",
		  "has to be https" }
	};
	guint i;

	for (i = 0; i < G_N_ELEMENTS(rows); i++) {
		Mock mock = { 0 };
		g_autoptr(JsonObject) report = NULL;

		g_test_message("row %u", i);
		mock_start(&mock);
		mock.stable = rows[i].stable;
		mock.unstable = rows[i].unstable;
		mock.well_known = rows[i].well_known;
		mock.health = rows[i].health;
		report = checked(mock.url, rows[i].token);
		g_assert_true(json_object_get_boolean_member(report, "ok") ==
		              (rows[i].problem == NULL));
		if (rows[i].problem != NULL)
			g_assert_nonnull(strstr(json_object_get_string_member(report,
				"problem"), rows[i].problem));
		else
			g_assert_false(json_object_has_member(report, "problem"));
		if (rows[i].found != NULL)
			g_assert_true(g_str_has_suffix(json_object_get_string_member(
				report, "found"), rows[i].found));
		else
			g_assert_false(json_object_has_member(report, "service"));
		g_assert_true((mock.with_token > 0) == (rows[i].token != NULL));
		g_assert_cmpuint(mock.leaked, ==, 0);
		mock_stop(&mock);
	}
}

static void
test_nobody(void)
{
	g_autoptr(JsonObject) report = checked("http://127.0.0.1:9", "sesame");

	g_assert_false(json_object_get_boolean_member(report, "ok"));
	g_assert_nonnull(strstr(json_object_get_string_member(report, "problem"),
	                        "the homeserver does not answer"));
}

/* What cannot work is said without asking it anything. */
static void
test_service(void)
{
	static const struct {
		const gchar *homeserver;
		const gchar *service;
		const gchar *why;
	} rows[] = {
		{ "https://burrow.example", "https://calls.example", NULL },
		{ "https://burrow.example", "https://calls.example/jwt", NULL },
		{ "http://127.0.0.1:8008", "http://127.0.0.1:8080", NULL },
		{ "http://localhost:8008", "http://[::1]:8080", NULL },
		{ "https://burrow.example", "http://localhost:8080",
		  "own machine" },
		{ "https://burrow.example", "https://127.0.0.1", "own machine" },
		{ "https://burrow.example", "http://calls.example", "https" },
		{ "https://burrow.example", "calls.example", "no web address" },
		{ "https://burrow.example", "wss://calls.example",
		  "no web address" }
	};
	guint i;

	for (i = 0; i < G_N_ELEMENTS(rows); i++) {
		g_autofree gchar *why = clawt_matrix_rtc_service_refusal(
			rows[i].homeserver, rows[i].service);

		g_test_message("%s for %s", rows[i].service, rows[i].homeserver);
		if (rows[i].why == NULL)
			g_assert_null(why);
		else
			g_assert_nonnull(strstr(why, rows[i].why));
	}
}

/* ── From the command line ───────────────────────────────────────── */

typedef struct {
	GSubprocess *process;
	gchar       *out;
	gint         status;
	gboolean     done;
} Run;

static void
on_run(GObject *source, GAsyncResult *result, gpointer user_data)
{
	Run *run = user_data;

	g_assert_true(g_subprocess_communicate_utf8_finish(
		G_SUBPROCESS(source), result, &run->out, NULL, NULL));
	run->status = g_subprocess_get_exit_status(G_SUBPROCESS(source));
	run->done = TRUE;
}

static gint
check(TestDaemon *test, const gchar *agent, gchar **out)
{
	g_autofree gchar *self = g_file_read_link("/proc/self/exe", NULL);
	g_autofree gchar *tests = g_path_get_dirname(self);
	g_autofree gchar *build = g_path_get_dirname(tests);
	g_autofree gchar *cli = g_build_filename(build, "clawtilla", NULL);
	g_autofree gchar *socket = g_build_filename(test->dir, "d.sock", NULL);
	g_autoptr(GError) error = NULL;
	Run run = { 0 };

	run.process = g_subprocess_new(G_SUBPROCESS_FLAGS_STDOUT_PIPE |
		G_SUBPROCESS_FLAGS_STDERR_MERGE, &error, cli, "--config",
		test->config_path, "--socket", socket, "call", "check", "--matrix",
		agent, NULL);
	g_assert_no_error(error);
	g_subprocess_communicate_utf8_async(run.process, NULL, NULL, on_run,
	                                    &run);
	clawt_test_call_wait(run.done);
	g_test_message("%s", run.out);
	g_clear_object(&run.process);
	g_free(*out);
	*out = run.out;
	return run.status;
}

#define assert_says(text, piece) g_assert_nonnull(strstr(text, piece))

/* An agent on Matrix; @backend is a line of its own or nothing. */
#define ON_MATRIX(id, backend, more) \
	"  - id: " id "\n" more \
	"    integrations:\n      matrix:\n        enabled: true\n" \
	"        homeserver: \"%s\"\n        user_id: \"@" id ":burrow\"\n" \
	"        access_token: {file: \"%s\"}\n" backend

static void
test_command(void)
{
	TestDaemon test = { 0 };
	Mock mock = { 0 };
	g_autofree gchar *extra = NULL;
	g_autofree gchar *out = NULL;
	g_autofree gchar *dir = g_dir_make_tmp("clawt-callcheck-XXXXXX", NULL);
	g_autofree gchar *token = g_build_filename(dir, "token", NULL);

	g_assert_true(g_file_set_contents_full(token, "sesame\n", -1,
		G_FILE_SET_CONTENTS_NONE, 0600, NULL));
	mock_start(&mock);
	extra = g_strdup_printf("calls:\n" TEST_CALLS_SPEECH "agents:\n"
		ON_MATRIX("chief", "        backend: matrix-glib\n", "")
		ON_MATRIX("kudu", "",
		          "    runtime:\n      confine: bwrap\n"
		          "      network: gated\n")
		"  - id: oryx\n", mock.url, token, mock.url, token);
	test_daemon_start(&test, extra);

	/* Nothing is there yet, and all of it is said at once. */
	g_assert_cmpint(check(&test, NULL, &out), ==, EXIT_FAILURE);
	assert_says(out, "chief: not yet");
	assert_says(out, "it is not running");
	assert_says(out, "names no call server");
	assert_says(out, "org.matrix.msc4143.rtc_foci");
	assert_says(out, "kudu: not yet");
	assert_says(out, "backend: matrix-glib");
	assert_says(out, "runtime.network");
	g_assert_null(strstr(out, "oryx"));
	g_assert_null(strstr(out, "sesame"));
	g_assert_cmpuint(mock.with_token, >, 0);

	/* The server is mended; the agent is there and cannot. */
	mock.well_known = WELL_KNOWN "[" TRANSPORT "]}";
	test_agent_open(&test, &test.chief, "chief", TEST_ALL_FEATURES);
	g_assert_cmpint(check(&test, "chief", &out), ==, EXIT_FAILURE);
	assert_says(out, "it cannot carry a call");
	g_assert_null(strstr(out, "names no call server"));
	g_assert_null(strstr(out, "kudu"));
	test_agent_close(&test.chief);

	/* And with a libreclaw that can, it is ready. */
	test_agent_open(&test, &test.chief, "chief",
	                TEST_ALL_FEATURES ",\"calls\"");
	g_assert_cmpint(check(&test, "chief", &out), ==, EXIT_SUCCESS);
	assert_says(out, "chief: ready; calls go through http://127.0.0.1:");
	assert_says(out, "clawtilla matrix verify");

	g_assert_cmpint(check(&test, "oryx", &out), ==, EXIT_FAILURE);
	assert_says(out, "it has no Matrix integration");
	g_assert_cmpint(check(&test, "nobody", &out), ==, EXIT_FAILURE);
	assert_says(out, "no such agent");

	/* A token that is not there is said, and the server still tried. */
	g_assert_cmpint(g_unlink(token), ==, 0);
	g_assert_cmpint(check(&test, "chief", &out), ==, EXIT_FAILURE);
	assert_says(out, "access_token could not be read");
	g_assert_null(strstr(out, "names no call server"));

	g_ptr_array_set_size(test.events, 0);
	test_daemon_stop(&test);
	mock_stop(&mock);
	clawt_test_remove_tree(dir);
}

gint
main(gint argc, gchar **argv)
{
	g_test_init(&argc, &argv, NULL);

	g_test_add_func("/call-check/places", test_places);
	g_test_add_func("/call-check/nobody", test_nobody);
	g_test_add_func("/call-check/service", test_service);
	g_test_add_func("/call-check/command", test_command);
	return g_test_run();
}
