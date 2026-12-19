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

#include "clawt-gtk-fake.h"

#include <unistd.h>

static const FakeAnswer SIGN_IN_ANSWERS[] = {
	{ "integration.matrix_flows",
	  "{\"flows\":[{\"type\":\"oidc\",\"id\":\"https://id.example.org\","
	  "\"name\":\"Sign in with the browser\"}]}", 0 },
	{ "integration.matrix_login", "{\"flow\":\"f-628\"}", 0 },
	{ NULL, NULL, 0 }
};

static gboolean
fake_holds_await(FakeDaemon *fake)
{
	return fake_holds(fake);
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
		fake_answer_held(closer->fake, "{\"user_id\":\"@bot:example.org\"}");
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
	FakeDaemon *fake = fake_start(SIGN_IN_ANSWERS,
	                              "integration.matrix_login_await");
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
