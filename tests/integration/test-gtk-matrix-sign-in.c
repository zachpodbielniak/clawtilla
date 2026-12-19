/*
 * test-gtk-matrix-sign-in.c - Closing the editor while a Matrix sign-in waits
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * An integration target (make test-gtk-matrix-sign-in), not part of the
 * hermetic suite: GTK needs a display.  Run it under Xvfb, built with
 * ASAN=1; it needs no daemon -- a fake one on a unix socket answers the
 * three Matrix sign-in requests and refuses everything else.  The target
 * runs it with leak detection off: GTK, Pango and Mesa keep caches for
 * the life of the process, and what this test is for is a write into
 * freed memory, which ASan reports either way.
 *
 * VENTURE #628.  A browser sign-in waited up to ten minutes for
 * integration.matrix_login_await by iterating the window's context
 * inside the click handler.  The person could close the integration
 * editor and the sign-in dialog during that wait, which freed both, and
 * when the answer came the handler wrote the password row and
 * editor->matrix_busy into freed memory.  Here the dialogs are closed
 * while the await is held, then the await is answered: ASan reports a
 * use-after-free if anything still touches them.
 */

#include "../../clients/gtk/gtk-prefs-integrations.c"

#include "clawt-test-util.h"

#include <gio/gunixsocketaddress.h>
#include <unistd.h>

typedef struct {
	gchar            *dir;
	gchar            *path;
	GSocket          *listener;
	GThread          *thread;
	GMutex            lock;
	GOutputStream    *out;          /* the client's connection, once open */
	GSocketConnection *connection;
	JsonNode         *await;        /* the held matrix_login_await */
	gboolean          stop;
} FakeDaemon;

static void
fake_send(FakeDaemon *fake, JsonNode *frame)
{
	g_autofree gchar *line = clawt_ipc_frame_to_line(frame);

	g_mutex_lock(&fake->lock);
	if (fake->out != NULL)
		g_output_stream_write_all(fake->out, line, strlen(line), NULL, NULL,
		                          NULL);
	g_mutex_unlock(&fake->lock);
}

static JsonNode *
flows_payload(void)
{
	g_autoptr(JsonParser) parser = json_parser_new();

	g_assert_true(json_parser_load_from_data(parser,
		"{\"flows\":[{\"type\":\"oidc\",\"id\":\"https://id.example.org\","
		"\"name\":\"Sign in with the browser\"}]}", -1, NULL));

	return json_node_copy(json_parser_get_root(parser));
}

/* One request: the three sign-in kinds by name, a refusal otherwise. */
static void
fake_answer(FakeDaemon *fake, JsonNode *request)
{
	const gchar *kind = json_object_get_string_member_with_default(
		json_node_get_object(request), "kind", "");
	g_autoptr(JsonNode) reply = NULL;

	if (g_strcmp0(kind, "control.hello") == 0)
		reply = clawt_ipc_response_new(request,
		                               clawt_ipc_payload_new(NULL, NULL));
	else if (g_strcmp0(kind, "integration.matrix_flows") == 0)
		reply = clawt_ipc_response_new(request, flows_payload());
	else if (g_strcmp0(kind, "integration.matrix_login") == 0)
		reply = clawt_ipc_response_new(request,
		                               clawt_ipc_payload_new("flow", "f-628",
		                                                     NULL));
	else if (g_strcmp0(kind, "integration.matrix_login_await") == 0) {
		g_mutex_lock(&fake->lock);
		fake->await = json_node_ref(request);
		g_mutex_unlock(&fake->lock);
		return;
	} else
		reply = clawt_ipc_error_new(request, CLAWT_ERROR_NOT_FOUND,
		                            "the fake daemon does not do that");

	fake_send(fake, reply);
}

static gpointer
fake_thread(gpointer data)
{
	FakeDaemon *fake = data;
	g_autoptr(GSocket) socket = NULL;
	g_autoptr(GDataInputStream) in = NULL;

	while (socket == NULL) {
		g_mutex_lock(&fake->lock);
		if (fake->stop) {
			g_mutex_unlock(&fake->lock);
			return NULL;
		}
		g_mutex_unlock(&fake->lock);

		if (g_socket_condition_timed_wait(fake->listener, G_IO_IN,
		                                  100 * G_TIME_SPAN_MILLISECOND,
		                                  NULL, NULL))
			socket = g_socket_accept(fake->listener, NULL, NULL);
	}

	g_socket_set_blocking(socket, TRUE);
	g_mutex_lock(&fake->lock);
	fake->connection = g_socket_connection_factory_create_connection(socket);
	fake->out = g_io_stream_get_output_stream(G_IO_STREAM(fake->connection));
	g_mutex_unlock(&fake->lock);
	in = g_data_input_stream_new(
		g_io_stream_get_input_stream(G_IO_STREAM(fake->connection)));

	for (;;) {
		g_autofree gchar *line = g_data_input_stream_read_line(in, NULL, NULL,
		                                                       NULL);
		g_autoptr(JsonNode) request = NULL;

		if (line == NULL)
			break;

		request = clawt_ipc_frame_from_line(line, NULL);

		if (request != NULL)
			fake_answer(fake, request);
	}

	return NULL;
}

static FakeDaemon *
fake_start(void)
{
	FakeDaemon *fake = g_new0(FakeDaemon, 1);
	g_autoptr(GError) error = NULL;
	g_autoptr(GSocketAddress) address = NULL;

	fake->dir = g_dir_make_tmp("clawt-628-XXXXXX", &error);
	g_assert_no_error(error);
	fake->path = g_build_filename(fake->dir, "daemon.sock", NULL);
	g_mutex_init(&fake->lock);
	fake->listener = g_socket_new(G_SOCKET_FAMILY_UNIX, G_SOCKET_TYPE_STREAM,
	                              G_SOCKET_PROTOCOL_DEFAULT, &error);
	g_assert_no_error(error);
	address = g_unix_socket_address_new(fake->path);
	g_assert_true(g_socket_bind(fake->listener, address, TRUE, &error));
	g_assert_true(g_socket_listen(fake->listener, &error));
	g_socket_set_blocking(fake->listener, FALSE);
	fake->thread = g_thread_new("fake-daemon", fake_thread, fake);

	return fake;
}

/* Called once the client has gone, so the reader sees its hang-up. */
static void
fake_stop(FakeDaemon *fake)
{
	g_mutex_lock(&fake->lock);
	fake->stop = TRUE;
	g_mutex_unlock(&fake->lock);
	g_thread_join(fake->thread);
	g_clear_object(&fake->connection);
	g_clear_pointer(&fake->await, json_node_unref);
	g_socket_close(fake->listener, NULL);
	g_object_unref(fake->listener);
	g_mutex_clear(&fake->lock);
	clawt_test_remove_tree(fake->dir);
	g_free(fake->path);
	g_free(fake->dir);
	g_free(fake);
}

static gboolean
fake_holds_await(FakeDaemon *fake)
{
	gboolean held;

	g_mutex_lock(&fake->lock);
	held = fake->await != NULL;
	g_mutex_unlock(&fake->lock);

	return held;
}

/*
 * Runs the default context until @done says so, with a watchdog: a test
 * that can hang is worse than one that fails.
 */
static void
run_until(gboolean (*done)(gpointer), gpointer data)
{
	gint64 deadline = g_get_monotonic_time() + 20 * G_USEC_PER_SEC;

	while (!done(data)) {
		g_assert_cmpint(g_get_monotonic_time(), <, deadline);
		g_main_context_iteration(NULL, FALSE);
		g_usleep(2000);
	}
}

typedef struct {
	ClawtWindow *window;
	AdwDialog   *editor;
} Shown;

static gboolean
sign_in_shown(gpointer data)
{
	Shown *shown = data;
	AdwDialog *now = adw_application_window_get_visible_dialog(
		ADW_APPLICATION_WINDOW(shown->window));

	return now != NULL && now != shown->editor &&
	       g_object_get_data(G_OBJECT(now), "sign-in") != NULL;
}

typedef struct {
	FakeDaemon  *fake;
	ClawtWindow *window;
	AdwDialog   *sign_in;
	AdwDialog   *editor;
	GSource     *source;
	gint         state;    /* 0 waiting, 1 closed, 2 answered */
} Closer;

/*
 * Once the daemon holds the await: close the sign-in dialog and the
 * editor.  Once both are gone: answer the await.  Nothing may then write
 * into what was freed.
 */
static gboolean
close_then_answer(gpointer data)
{
	Closer *closer = data;

	if (closer->state == 0 && fake_holds_await(closer->fake)) {
		adw_dialog_force_close(closer->sign_in);
		adw_dialog_force_close(closer->editor);
		closer->state = 1;
	} else if (closer->state == 1 &&
	           adw_application_window_get_visible_dialog(
	               ADW_APPLICATION_WINDOW(closer->window)) == NULL) {
		g_autoptr(JsonNode) reply = NULL;

		g_mutex_lock(&closer->fake->lock);
		reply = clawt_ipc_response_new(closer->fake->await,
			clawt_ipc_payload_new("user_id", "@bot:example.org", NULL));
		g_mutex_unlock(&closer->fake->lock);
		fake_send(closer->fake, reply);
		closer->state = 2;
	}

	return G_SOURCE_CONTINUE;
}

static gboolean
answered(gpointer data)
{
	return ((Closer *)data)->state == 2;
}

/*
 * The browser sign-in is waiting for the daemon when the editor and the
 * sign-in dialog are both closed.  The answer then arrives and finds
 * nothing to write into; the window goes on working.
 */
static void
test_closed_during_the_await(void)
{
	g_autoptr(AdwApplication) app = NULL;
	g_autoptr(ClawtConnection) connection = NULL;
	g_autoptr(ClawtClient) client = NULL;
	g_autoptr(GError) error = NULL;
	FakeDaemon *fake = fake_start();
	ClawtWindow *window;
	AdwDialog *editor_dialog;
	AdwDialog *sign_in_dialog;
	IntegrationDialog *editor;
	MatrixSignIn *sign_in;
	GtkWidget *button;
	Shown shown;
	Closer closer;
	gint64 settle;

	app = adw_application_new("org.clawtilla.MatrixSignInTest",
	                          G_APPLICATION_NON_UNIQUE);
	g_assert_true(g_application_register(G_APPLICATION(app), NULL, &error));
	g_assert_no_error(error);
	connection = clawt_connection_new_local("UI test", fake->path);
	client = clawt_connection_create_client(connection);
	g_assert_true(clawt_client_connect(client, &error));
	g_assert_no_error(error);
	window = clawt_window_new(app, client, connection);
	gtk_window_present(GTK_WINDOW(window));
	g_object_set(gtk_settings_get_default(), "gtk-enable-animations", FALSE,
	             NULL);

	open_integration_editor(window, "home", "matrix");
	editor_dialog = adw_application_window_get_visible_dialog(
		ADW_APPLICATION_WINDOW(window));
	g_assert_nonnull(editor_dialog);
	editor = g_object_get_data(G_OBJECT(editor_dialog), "dialog");
	g_assert_nonnull(editor);

	/* Sign in: the flows are asked, and the dialog drawn from them. */
	on_matrix_sign_in(NULL, editor);
	shown.window = window;
	shown.editor = editor_dialog;
	run_until(sign_in_shown, &shown);
	sign_in_dialog = adw_application_window_get_visible_dialog(
		ADW_APPLICATION_WINDOW(window));
	sign_in = g_object_get_data(G_OBJECT(sign_in_dialog), "sign-in");
	g_assert_cmpuint(sign_in->flows->len, ==, 1);

	/*
	 * The browser flow, as its button would start it.  What closes the
	 * dialogs and then answers is a timer, not the code after this call:
	 * the old handler did not return until the answer came, waiting
	 * inside the click, and the close has to happen inside that wait.
	 */
	closer.fake = fake;
	closer.window = window;
	closer.sign_in = sign_in_dialog;
	closer.editor = editor_dialog;
	closer.state = 0;
	closer.source = g_timeout_source_new(10);
	g_source_set_callback(closer.source, close_then_answer, &closer, NULL);
	g_source_attach(closer.source, NULL);

	button = g_object_ref_sink(gtk_button_new());
	g_object_set_data(G_OBJECT(button), "flow",
	                  g_ptr_array_index(sign_in->flows, 0));
	on_matrix_browser(GTK_BUTTON(button), sign_in);
	g_object_unref(button);
	run_until(answered, &closer);
	g_source_destroy(closer.source);
	g_source_unref(closer.source);

	settle = g_get_monotonic_time() + 500 * G_TIME_SPAN_MILLISECOND;
	while (g_get_monotonic_time() < settle) {
		g_main_context_iteration(NULL, FALSE);
		g_usleep(2000);
	}

	/* The window is still there and still answers. */
	g_assert_true(gtk_widget_get_visible(GTK_WIDGET(window)));

	/*
	 * Not destroyed: the window's own teardown warns that the sidebar's
	 * scroller is finalized with its context menu still parented to it,
	 * which g_test makes fatal and which is not what this test is about.
	 */
	clawt_client_disconnect(client);
	while (g_main_context_iteration(NULL, FALSE))
		;
	fake_stop(fake);
}

int
main(int argc, char **argv)
{
	g_test_init(&argc, &argv, NULL);
	adw_init();
	g_test_add_func("/gtk/matrix-sign-in/closed-during-the-await",
	                test_closed_during_the_await);
	return g_test_run();
}
