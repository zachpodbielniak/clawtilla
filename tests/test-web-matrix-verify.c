/*
 * test-web-matrix-verify.c - The web client's verification pages wait well
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * VENTURE #476, round 2.  Start and bootstrap wait for an agent and its
 * homeserver, up to the daemon's three minutes.  The web pages used to
 * ask with the synchronous call and its two-minute default: a slow
 * user-interactive auth showed "timed out" while the bootstrap went on
 * and succeeded, and an operator who retried with reset reset
 * cross-signing for everyone.
 *
 * A fake daemon on its own thread answers late.  The client's default
 * wait is shortened to one second (clawt_client_set_default_timeout())
 * to stand for the old limit, and the reply comes after it:
 *
 *   - the page is a deferred response, answered when the daemon answers,
 *     however much later than the old limit that is;
 *   - past the page's own wait (shortened here too) it says the work is
 *     still going, and tells the operator not to bootstrap again.
 *
 * The page's sources are included, as test-web-office includes its view.
 */

#include "clawtilla.h"

#include <gio/gio.h>
#include <gio/gunixsocketaddress.h>
#include <glib/gstdio.h>
#include <string.h>

#include "clawt-test-util.h"

#include "../clients/web/web-app.c"
#include "../clients/web/web-files.c"
#include "../clients/web/web-ui.c"
#include "../clients/web/web-style.c"
#include "../clients/web/web-matrix-verify.c"

/*
 * The page frame needs the fleet and the topbar, and the handlers the
 * form helpers web-fleet.c keeps; nothing here draws a frame or reads a
 * form, so they are stubs (as in test-web-schedule.c).
 */
HtmxElement *
clawt_web_sidebar(ClawtWebApp *app, const gchar *selected, ClawtPage view,
                  const ClawtWebLook *look)
{
	(void)app;
	(void)selected;
	(void)view;
	(void)look;
	return HTMX_ELEMENT(htmx_div_new());
}

HtmxElement *
clawt_web_topbar(ClawtWebApp *app, const gchar *agent_id, ClawtPage view)
{
	(void)app;
	(void)agent_id;
	(void)view;
	return HTMX_ELEMENT(htmx_div_new());
}

const gchar *
clawt_web_form_value(HtmxRequest *request, const gchar *name)
{
	(void)request;
	(void)name;
	return NULL;
}

gboolean
clawt_web_form_flag(HtmxRequest *request, const gchar *name)
{
	(void)request;
	(void)name;
	return FALSE;
}

gchar *
clawt_web_param(GHashTable *params, const gchar *name)
{
	return g_strdup(params != NULL ? g_hash_table_lookup(params, name)
	                               : NULL);
}

/* ── A daemon that answers late ──────────────────────────────────── */

typedef struct {
	GSocketListener *listener;
	guint            delay_ms;
	gchar           *payload_json;  /* the reply's payload */
	gchar           *seen_kind;     /* what was asked */
	GMutex           lock;
	gboolean         stop;
	gboolean         never;         /* take matrix.verify.* and say nothing */
} SlowDaemon;

/* Reads one line, or NULL at the end. */
static gchar *
read_line(GDataInputStream *input)
{
	return g_data_input_stream_read_line(input, NULL, NULL, NULL);
}

static void
write_reply(GSocketConnection *connection, const gchar *line,
            const gchar *payload_json)
{
	g_autoptr(JsonNode) request = clawt_ipc_frame_from_line(line, NULL);
	g_autoptr(JsonParser) parser = json_parser_new();
	g_autoptr(JsonNode) reply = NULL;
	g_autofree gchar *answer = NULL;

	g_assert_nonnull(request);
	g_assert_true(json_parser_load_from_data(parser, payload_json, -1, NULL));
	reply = clawt_ipc_response_new(request,
		json_node_copy(json_parser_get_root(parser)));
	answer = clawt_ipc_frame_to_line(reply);
	g_output_stream_write_all(
		g_io_stream_get_output_stream(G_IO_STREAM(connection)), answer,
		strlen(answer), NULL, NULL, NULL);
}

static gpointer
slow_daemon_thread(gpointer data)
{
	SlowDaemon *daemon = data;
	g_autoptr(GSocketConnection) connection = NULL;
	g_autoptr(GDataInputStream) input = NULL;
	gchar *line;

	connection = g_socket_listener_accept(daemon->listener, NULL, NULL, NULL);
	if (connection == NULL)
		return NULL;

	input = g_data_input_stream_new(
		g_io_stream_get_input_stream(G_IO_STREAM(connection)));
	g_data_input_stream_set_newline_type(input,
		G_DATA_STREAM_NEWLINE_TYPE_LF);

	/*
	 * Every frame is answered -- the hello and whatever the web app asks
	 * on its own -- and a matrix.verify.* one late: longer than the
	 * client's (shortened) default wait.
	 */
	while ((line = read_line(input)) != NULL) {
		g_autoptr(JsonNode) frame = clawt_ipc_frame_from_line(line, NULL);
		const gchar *kind = (frame != NULL)
			? clawt_ipc_frame_get_kind(frame) : NULL;

		if (kind != NULL && g_str_has_prefix(kind, "matrix.verify.")) {
			gboolean never;

			g_mutex_lock(&daemon->lock);
			g_free(daemon->seen_kind);
			daemon->seen_kind = g_strdup(kind);
			never = daemon->never;
			g_mutex_unlock(&daemon->lock);

			if (never) {
				g_free(line);
				continue;
			}

			g_usleep((gulong)daemon->delay_ms * 1000);
			write_reply(connection, line, daemon->payload_json);
		} else {
			write_reply(connection, line, "{}");
		}

		g_free(line);
	}

	return NULL;
}

typedef struct {
	gchar         *dir;
	gchar         *path;
	SlowDaemon     daemon;
	GThread       *thread;
	GMainContext  *context;
	ClawtClient   *client;
	ClawtWebApp   *app;
} Fixture;

static void
fixture_setup(Fixture *fixture, guint delay_ms, const gchar *payload_json)
{
	g_autoptr(GSocketAddress) address = NULL;
	g_autoptr(GError) error = NULL;

	fixture->dir = g_dir_make_tmp("clawt-web-mxv-XXXXXX", NULL);
	fixture->path = g_build_filename(fixture->dir, "daemon.sock", NULL);

	g_mutex_init(&fixture->daemon.lock);
	fixture->daemon.delay_ms = delay_ms;
	fixture->daemon.payload_json = g_strdup(payload_json);
	fixture->daemon.listener = g_socket_listener_new();
	address = g_unix_socket_address_new(fixture->path);
	g_assert_true(g_socket_listener_add_address(fixture->daemon.listener,
		address, G_SOCKET_TYPE_STREAM, G_SOCKET_PROTOCOL_DEFAULT, NULL, NULL,
		&error));
	g_assert_no_error(error);
	fixture->thread = g_thread_new("slow-daemon", slow_daemon_thread,
	                               &fixture->daemon);

	fixture->context = g_main_context_new();
	g_main_context_push_thread_default(fixture->context);
	fixture->client = clawt_client_new(fixture->path);
	clawt_client_set_auto_reconnect(fixture->client, FALSE);
	g_assert_true(clawt_client_connect(fixture->client, &error));
	g_assert_no_error(error);
	fixture->app = clawt_web_app_new(fixture->client);

	/* the old limit, shortened: one second */
	clawt_client_set_default_timeout(1);
}

static void
fixture_teardown(Fixture *fixture)
{
	clawt_client_set_default_timeout(0);
	g_clear_object(&fixture->app);
	if (fixture->client != NULL)
		clawt_client_disconnect(fixture->client);
	g_clear_object(&fixture->client);
	while (g_main_context_iteration(fixture->context, FALSE))
		;
	g_main_context_pop_thread_default(fixture->context);
	g_clear_pointer(&fixture->context, g_main_context_unref);

	g_socket_listener_close(fixture->daemon.listener);
	g_thread_join(fixture->thread);
	g_clear_object(&fixture->daemon.listener);
	g_free(fixture->daemon.payload_json);
	g_free(fixture->daemon.seen_kind);
	g_mutex_clear(&fixture->daemon.lock);

	clawt_test_remove_tree(fixture->dir);
	g_free(fixture->dir);
	g_free(fixture->path);
}

/* What the deferred page was answered with. */
typedef struct {
	gboolean  done;
	gchar    *content;
} Final;

static void
on_final(HtmxResponse *deferred, HtmxResponse *response, gpointer user_data)
{
	Final *final = user_data;

	(void)deferred;

	final->done = TRUE;
	final->content = g_strdup(htmx_response_get_content(response));
}

static void
wait_final(Fixture *fixture, Final *final, guint seconds)
{
	gint64 deadline = g_get_monotonic_time() +
	                  (gint64)seconds * G_USEC_PER_SEC;

	while (!final->done && g_get_monotonic_time() < deadline) {
		g_main_context_iteration(fixture->context, FALSE);
		g_usleep(1000);
	}
}

static HtmxResponse *
ask(Fixture *fixture, const gchar *kind, gboolean bootstrap, Final *final)
{
	g_autoptr(HtmxRequest) request = htmx_request_new_for_path(
		HTMX_METHOD_POST, "/settings/integrations/home/matrix-verify/start");
	g_autoptr(ClawtWebPayload) payload = clawt_web_payload_new();
	HtmxResponse *response;

	clawt_web_payload_set(payload, "agent", "chief");
	if (bootstrap)
		clawt_web_payload_set(payload, "password", "pw-web");
	else
		clawt_web_payload_set(payload, "user", "@zach:example.org");

	response = deferred_call(fixture->app, request, "home", kind,
		clawt_web_payload_take(g_steal_pointer(&payload)), bootstrap);

	if (htmx_response_is_deferred(response))
		htmx_response_on_complete(response, on_final, final, NULL);

	return response;
}

/*
 * A bootstrap answered after the old limit still reaches the page, key
 * and all: the handler returned at once, and the page was answered when
 * the daemon answered.
 */
static void
test_bootstrap_slower_than_the_old_limit(void)
{
	Fixture fixture = { 0 };
	Final final = { FALSE, NULL };
	g_autoptr(HtmxResponse) response = NULL;

	fixture_setup(&fixture, 2500,
		"{\"agent\":\"chief\",\"cross_signing\":true,"
		"\"recovery_key\":\"EsTc abcd EFGH 2345\","
		"\"recovery_key_file\":\"/s/matrix/chief/recovery-key\","
		"\"secret_shown_once\":true}");
	web_wait_ms = 20000;

	response = ask(&fixture, "matrix.verify.bootstrap", TRUE, &final);

	/* the handler did not wait */
	g_assert_true(htmx_response_is_deferred(response));
	g_assert_false(htmx_response_is_completed(response));

	wait_final(&fixture, &final, 15);
	g_assert_true(final.done);
	g_assert_nonnull(strstr(final.content, "EsTc abcd EFGH 2345"));
	g_assert_nonnull(strstr(final.content, "/s/matrix/chief/recovery-key"));
	g_assert_null(strstr(final.content, "timed out"));
	g_assert_cmpstr(fixture.daemon.seen_kind, ==, "matrix.verify.bootstrap");

	g_free(final.content);
	web_wait_ms = WEB_MATRIX_VERIFY_WAIT_MS;
	fixture_teardown(&fixture);
}

/* A start answered after the old limit: the page says it was asked. */
static void
test_start_slower_than_the_old_limit(void)
{
	Fixture fixture = { 0 };
	Final final = { FALSE, NULL };
	g_autoptr(HtmxResponse) response = NULL;

	fixture_setup(&fixture, 2500, "{\"agent\":\"chief\"}");
	web_wait_ms = 20000;

	response = ask(&fixture, "matrix.verify.start", FALSE, &final);
	g_assert_true(htmx_response_is_deferred(response));

	wait_final(&fixture, &final, 15);
	g_assert_true(final.done);
	g_assert_nonnull(strstr(final.content, "Asked."));

	g_free(final.content);
	web_wait_ms = WEB_MATRIX_VERIFY_WAIT_MS;
	fixture_teardown(&fixture);
}

/*
 * Past the page's own wait, the page says the bootstrap is still going
 * and not to bootstrap again -- and the answer arriving after that does
 * no harm.
 */
static void
test_page_says_it_is_still_going(void)
{
	Fixture fixture = { 0 };
	Final final = { FALSE, NULL };
	g_autoptr(HtmxResponse) response = NULL;
	gint64 until;

	fixture_setup(&fixture, 1500,
		"{\"agent\":\"chief\",\"cross_signing\":true,"
		"\"recovery_key\":\"EsTc late 2345\",\"secret_shown_once\":true}");
	web_wait_ms = 300;

	response = ask(&fixture, "matrix.verify.bootstrap", TRUE, &final);
	g_assert_true(htmx_response_is_deferred(response));

	wait_final(&fixture, &final, 10);
	g_assert_true(final.done);
	g_assert_nonnull(strstr(final.content, "Do not bootstrap again"));
	g_assert_null(strstr(final.content, "EsTc late"));

	/* the late answer comes and goes */
	until = g_get_monotonic_time() + 3 * G_USEC_PER_SEC;
	while (g_get_monotonic_time() < until) {
		g_main_context_iteration(fixture.context, FALSE);
		g_usleep(1000);
	}

	g_free(final.content);
	web_wait_ms = WEB_MATRIX_VERIFY_WAIT_MS;
	fixture_teardown(&fixture);
}

/*
 * A daemon that takes the bootstrap and never answers: at the page's
 * deadline the page is answered, the request is cancelled (not left
 * waiting on the connection for ever), and the POST holding the password
 * is let go of -- once.
 */
static void
test_never_answered_is_let_go(void)
{
	Fixture fixture = { 0 };
	Final final = { FALSE, NULL };
	g_autoptr(HtmxResponse) response = NULL;
	gint wiped_before = g_atomic_int_get(&web_wiped_requests);
	gint cancelled_before = g_atomic_int_get(&web_cancelled_requests);
	guint spun;

	fixture_setup(&fixture, 0, "{}");
	fixture.daemon.never = TRUE;
	web_wait_ms = 300;

	response = ask(&fixture, "matrix.verify.bootstrap", TRUE, &final);
	g_assert_true(htmx_response_is_deferred(response));

	wait_final(&fixture, &final, 10);
	g_assert_true(final.done);
	g_assert_nonnull(strstr(final.content, "Do not bootstrap again"));

	for (spun = 0; spun < 2000 &&
	     g_atomic_int_get(&web_cancelled_requests) == cancelled_before;
	     spun++) {
		g_main_context_iteration(fixture.context, FALSE);
		g_usleep(1000);
	}

	g_assert_cmpint(g_atomic_int_get(&web_cancelled_requests), ==,
	                cancelled_before + 1);
	g_assert_cmpint(g_atomic_int_get(&web_wiped_requests), ==,
	                wiped_before + 1);

	g_free(final.content);
	web_wait_ms = WEB_MATRIX_VERIFY_WAIT_MS;
	fixture_teardown(&fixture);
}

int
main(int argc, char *argv[])
{
	clawt_test_init(&argc, &argv);

	g_test_add_func("/web-matrix-verify/bootstrap-slower-than-the-old-limit",
		test_bootstrap_slower_than_the_old_limit);
	g_test_add_func("/web-matrix-verify/start-slower-than-the-old-limit",
		test_start_slower_than_the_old_limit);
	g_test_add_func("/web-matrix-verify/page-says-it-is-still-going",
		test_page_says_it_is_still_going);

	g_test_add_func("/web-matrix-verify/never-answered-is-let-go",
		test_never_answered_is_let_go);

	return g_test_run();
}
