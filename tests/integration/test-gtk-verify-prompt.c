/*
 * test-gtk-verify-prompt.c - The Matrix verification dialog, on a display
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * An integration target (make test-gtk-verify-prompt), not part of the
 * hermetic suite: GTK needs a display.  Run it under Xvfb; it needs no
 * daemon -- a fake one answers decision.list with a card at `sas` and
 * decision.answer three seconds late.
 *
 * VENTURE #716.  A `decision.asked` about a verification card opens a
 * dialog over the window: the seven emoji with their names, the numbers,
 * the card's own answers and no others, every peer string as text.
 * Match is sent as `match` without holding the window: a timer keeps
 * firing through the three seconds the daemon takes to answer.  A
 * `decision.settled` saying `verified` closes the dialog.
 */

#include "../../clients/gtk/gtk-verify-prompt.c"

#include "clawt-gtk-fake.h"

#define HOSTILE_USER "@x <span size=\\\"1\\\">evil</span> &amp;:example.org"

#define CARD \
	"{\"decisions\":[{\"id\":\"mxv-716\",\"agent\":\"chief\"," \
	"\"kind\":\"matrix_verification\",\"question\":\"q\"," \
	"\"options\":[\"Match\",\"Does not match\",\"Cancel\"]," \
	"\"verification\":{\"id\":\"flow-716\",\"state\":\"sas\"," \
	"\"other_user\":\"" HOSTILE_USER "\",\"other_device\":\"DEV1\"," \
	"\"we_started\":true,\"decimals\":[1234,5678,9012],\"emoji\":[" \
	"{\"symbol\":\"\xf0\x9f\x90\xb6\",\"name\":\"Dog\"}," \
	"{\"symbol\":\"\xf0\x9f\x9a\x80\",\"name\":\"Rocket\"}," \
	"{\"symbol\":\"\xf0\x9f\x8e\xb8\",\"name\":\"Guitar\"}," \
	"{\"symbol\":\"\xf0\x9f\x8c\xb5\",\"name\":\"Cactus\"}," \
	"{\"symbol\":\"\xf0\x9f\x94\x91\",\"name\":\"Key\"}," \
	"{\"symbol\":\"\xf0\x9f\x90\xa7\",\"name\":\"Penguin\"}," \
	"{\"symbol\":\"\xf0\x9f\x8c\x88\",\"name\":\"Rainbow\"}]}}]," \
	"\"open\":1}"

static const FakeAnswer ANSWERS[] = {
	{ "decision.list", CARD, 0 },
	{ "decision.answer", "{}", 3000 },
	{ NULL, NULL, 0 }
};

static gboolean
run_until(gboolean (*done)(gpointer), gpointer data)
{
	gint64 deadline = g_get_monotonic_time() + 20 * G_USEC_PER_SEC;

	while (!done(data)) {
		if (g_get_monotonic_time() > deadline)
			return FALSE;
		g_main_context_iteration(NULL, FALSE);
		g_usleep(2000);
	}

	return TRUE;
}

static gboolean
dialog_open(gpointer data)
{
	return g_hash_table_lookup(((ClawtWindow *)data)->verify_dialogs,
	                           "mxv-716") != NULL;
}

static gboolean
dialog_gone(gpointer data)
{
	return !dialog_open(data);
}

typedef struct {
	FakeDaemon *fake;
	guint       ticks;
} Watch;

static gboolean
answer_seen(gpointer data)
{
	g_autoptr(JsonNode) frame = fake_last(((Watch *)data)->fake,
	                                      "decision.answer");

	return frame != NULL;
}

static gboolean
on_tick(gpointer data)
{
	((Watch *)data)->ticks++;

	return G_SOURCE_CONTINUE;
}

/* Every label under @widget, text joined; each must have markup off. */
static void
collect_labels(GtkWidget *widget, GString *text, GPtrArray *buttons)
{
	GtkWidget *child;

	if (GTK_IS_LABEL(widget)) {
		g_assert_false(gtk_label_get_use_markup(GTK_LABEL(widget)));
		g_string_append(text, gtk_label_get_text(GTK_LABEL(widget)));
		g_string_append_c(text, '\n');
	}

	if (GTK_IS_BUTTON(widget) && buttons != NULL)
		g_ptr_array_add(buttons, widget);

	for (child = gtk_widget_get_first_child(widget); child != NULL;
	     child = gtk_widget_get_next_sibling(child))
		collect_labels(child, text, buttons);
}

static ClawtEvent *
decision_event(const gchar *kind, const gchar *answer)
{
	ClawtEvent *event = clawt_event_new(kind, "chief");

	clawt_event_set_detail(event, "decision", "mxv-716");
	if (answer != NULL)
		clawt_event_set_detail(event, "answer", answer);

	return event;
}

static void
test_the_dialog_follows_the_card(void)
{
	g_autoptr(AdwApplication) app = NULL;
	g_autoptr(ClawtConnection) connection = NULL;
	g_autoptr(ClawtClient) client = NULL;
	g_autoptr(GError) error = NULL;
	g_autoptr(ClawtEvent) asked = NULL;
	g_autoptr(ClawtEvent) settled = NULL;
	g_autoptr(GString) text = g_string_new(NULL);
	g_autoptr(GPtrArray) buttons = g_ptr_array_new();
	g_autoptr(JsonNode) answer = NULL;
	FakeDaemon *fake = fake_start(ANSWERS, NULL);
	ClawtWindow *window;
	AdwDialog *dialog;
	PromptDialog *state;
	GtkButton *match = NULL;
	GSource *ticker;
	Watch watch = { fake, 0 };
	guint i;

	app = adw_application_new("org.clawtilla.VerifyPromptTest",
	                          G_APPLICATION_NON_UNIQUE);
	g_assert_true(g_application_register(G_APPLICATION(app), NULL, &error));
	connection = clawt_connection_new_local("UI test", fake->path);
	client = clawt_connection_create_client(connection);
	g_assert_true(clawt_client_connect(client, &error));
	g_assert_no_error(error);
	window = clawt_window_new(app, client, connection);
	gtk_window_present(GTK_WINDOW(window));

	asked = decision_event("decision.asked", NULL);
	clawt_gtk_verify_prompt_on_event(window, asked);
	g_assert_true(run_until(dialog_open, window));

	dialog = g_hash_table_lookup(window->verify_dialogs, "mxv-716");
	state = g_object_get_data(G_OBJECT(dialog), "verify-prompt");
	collect_labels(state->body, text, buttons);

	/* the seven names, the numbers, the peer's id exactly as sent */
	g_assert_nonnull(strstr(text->str, "Dog"));
	g_assert_nonnull(strstr(text->str, "Rainbow"));
	g_assert_nonnull(strstr(text->str, "\xf0\x9f\x9a\x80"));
	g_assert_nonnull(strstr(text->str, "1234 5678 9012"));
	g_assert_nonnull(strstr(text->str,
		"@x <span size=\"1\">evil</span> &amp;:example.org"));

	/* the card's three answers, and no Accept */
	g_assert_cmpuint(buttons->len, ==, 3);
	for (i = 0; i < buttons->len; i++) {
		GtkButton *button = g_ptr_array_index(buttons, i);

		g_assert_cmpstr(gtk_button_get_label(button), !=, "Accept");
		if (g_strcmp0(gtk_button_get_label(button), "Match") == 0)
			match = button;
	}
	g_assert_nonnull(match);

	/* Match, with the daemon taking three seconds: the loop keeps going */
	ticker = g_timeout_source_new(50);
	g_source_set_callback(ticker, on_tick, &watch, NULL);
	g_source_attach(ticker, NULL);
	g_signal_emit_by_name(match, "clicked");
	g_assert_true(state->answering);
	g_assert_true(run_until(answer_seen, &watch));
	{
		gint64 until = g_get_monotonic_time() + G_USEC_PER_SEC;

		while (g_get_monotonic_time() < until) {
			g_main_context_iteration(NULL, FALSE);
			g_usleep(2000);
		}
	}
	g_assert_cmpuint(watch.ticks, >=, 10);
	g_source_destroy(ticker);
	g_source_unref(ticker);

	answer = fake_last(fake, "decision.answer");
	g_assert_cmpstr(json_object_get_string_member(json_object_get_object_member(
		json_node_get_object(answer), "payload"), "answer"), ==, "match");
	g_assert_cmpstr(json_object_get_string_member(json_object_get_object_member(
		json_node_get_object(answer), "payload"), "decision"), ==, "mxv-716");

	/* verified: the dialog closes by itself */
	settled = decision_event("decision.settled", "verified");
	clawt_gtk_verify_prompt_on_event(window, settled);
	g_assert_true(run_until(dialog_gone, window));
	g_assert_null(clawt_verify_prompts_get(window->verify_prompts, "mxv-716"));

	/*
	 * The window is left standing: its teardown warns about the
	 * sidebar's menu, which is not what this test is about.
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
	g_test_add_func("/gtk/verify-prompt/follows-the-card",
	                test_the_dialog_follows_the_card);
	return g_test_run();
}
