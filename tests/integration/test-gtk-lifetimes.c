/*
 * test-gtk-lifetimes.c - What else happens while a window waits
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * An integration target (make test-gtk-lifetimes), not part of the
 * hermetic suite: GTK needs a display.  Run it under Xvfb, built with
 * ASAN=1; it needs no daemon -- fake ones on unix sockets answer it.
 *
 * VENTURE #998, #1001, #1002, #1034, #1035.  A synchronous request iterates the main
 * loop, so anything a person can do is done inside it: choose another
 * agent, close the window, the dialog or the bubble, switch daemon.
 * Each test here holds one request, does one of those things, and then
 * answers.  What was wrong was either a write to freed memory, which
 * ASan reports, or a write to the wrong agent, which the fake daemon's
 * record of what it was sent shows.
 */

#include "../../clients/gtk/clawt-window.c"
#include "../../clients/gtk/gtk-chat.c"
#include "../../clients/gtk/gtk-prefs-federation.c"

/* gtk-chat.c has one of its own */
#define on_entry_key on_point_entry_key
#include "../../clients/gtk/gtk-point.c"
#undef on_entry_key

/* the application's own activate handler, without its main() */
#define main clawt_gtk_client_main
#include "../../clients/gtk/main.c"
#undef main

#include "clawt-gtk-fake.h"

#define FLEET \
	"{\"agents\":[" \
	"{\"id\":\"scout\",\"name\":\"Scout\",\"state\":\"running\",\"busy\":false," \
	"\"mailbox_depth\":0,\"has_avatar\":true," \
	"\"computer_machine\":false,\"computer_stop_removes\":false}," \
	"{\"id\":\"rover\",\"name\":\"Rover\",\"state\":\"running\",\"busy\":false," \
	"\"mailbox_depth\":0,\"has_avatar\":true," \
	"\"computer_machine\":false,\"computer_stop_removes\":false}]}"

#define SHOWN \
	"{\"agent\":{\"id\":\"scout\",\"name\":\"Scout\"," \
	"\"description\":\"Looks around\",\"state\":\"stopped\"," \
	"\"computer\":\"none\",\"provider\":\"claude-code\"," \
	"\"model\":\"sonnet\",\"restart\":\"on-failure\"," \
	"\"autostart\":false,\"busy\":false,\"chief_of_staff\":false," \
	"\"manage_fleet\":false,\"desktop_enabled\":false," \
	"\"desktop_input\":false,\"mailbox_depth\":0," \
	"\"computer_machine\":false,\"computer_stop_removes\":false}," \
	"\"integrations\":[],\"bindings\":[],\"identity\":{}}"

static const FakeAnswer ANSWERS[] = {
	{ "task.board", "{\"agent\":\"scout\",\"now\":1000,"
	  "\"header\":{\"agent\":\"scout\",\"name\":\"Scout\"},\"columns\":[]}", 0 },
	{ "agent.list", FLEET, 0 },
	{ "agent.show", SHOWN, 0 },
	{ "agent.set", "{\"restart_required\":false}", 0 },
	{ "room.history", "{\"room\":\"dm:scout:user\",\"messages\":[]}", 0 },
	{ "attachment.put",
	  "{\"id\":\"a1\",\"name\":\"notes.txt\",\"path\":\"/x/notes.txt\"}", 0 },
	{ "model.list", "{\"providers\":[]}", 0 },
	{ "design.commit", "{\"id\":\"scout\"}", 0 },
	{ "routine.upcoming", "{\"occurrences\":[]}", 0 },
	{ "routine.occurrences", "{\"occurrences\":[]}", 0 },
	{ "routine.list",
	  "{\"routines\":[{\"id\":\"nightly\",\"agent\":\"retired\","
	  "\"instructions\":\"Tidy up\",\"schedule\":\"daily\","
	  "\"worktree\":false,\"enabled\":true,\"catch_up\":false,"
	  "\"read_only\":false,\"proactive\":false,\"locked\":false,"
	  "\"jitter_seconds\":0,\"max_start_failures\":0}]}", 0 },
	{ "routine.update", "{}", 0 },
	{ NULL, NULL, 0 }
};

/* another fleet altogether, for the daemon switched to */
static const FakeAnswer ELSEWHERE[] = {
	{ "agent.list", "{\"agents\":[]}", 0 },
	{ NULL, NULL, 0 }
};

typedef struct Fixture Fixture;

struct Fixture {
	AdwApplication  *app;
	ClawtConnection *connection;
	ClawtClient     *client;
	ClawtWindow     *window;
	FakeDaemon      *fake;
	const gchar     *answer;    /* what each held request gets */
	void           (*step)(Fixture *f);   /* once, inside the first wait */
	guint            steps;
	guint            timer;
};

/* One for the process, as in the client: GTK registers it only once. */
static AdwApplication *application = NULL;

static void
settle(guint ms)
{
	gint64 until = g_get_monotonic_time() + ms * G_TIME_SPAN_MILLISECOND;

	while (g_get_monotonic_time() < until) {
		g_main_context_iteration(NULL, FALSE);
		g_usleep(1000);
	}
}

/*
 * Inside the wait: does what the test came to do.  The answer is sent
 * first, because the step may wait for a request of its own; the outer
 * wait cannot see it until this returns.
 */
static gboolean
on_held(gpointer data)
{
	Fixture *f = data;

	if (!fake_holds(f->fake))
		return G_SOURCE_CONTINUE;

	fake_answer_held(f->fake, f->answer != NULL ? f->answer : "{}");
	f->steps++;
	if (f->steps == 1 && f->step != NULL)
		f->step(f);

	return G_SOURCE_CONTINUE;
}

static ClawtWindow *
open_window(AdwApplication *app, ClawtClient *client,
            ClawtConnection *connection)
{
	ClawtWindow *window = clawt_window_new(app, client, connection);

	gtk_window_present(GTK_WINDOW(window));

	return window;
}

static void
fixture_start(Fixture *f, const gchar *hold_kind)
{
	g_autoptr(GError) error = NULL;

	memset(f, 0, sizeof(*f));
	f->fake = fake_start(ANSWERS, hold_kind);
	f->app = application;
	g_object_set_data(G_OBJECT(f->app), "connection", NULL);
	g_object_set_data(G_OBJECT(f->app), "clawt-point", NULL);
	f->connection = clawt_connection_new_local("first", f->fake->path);
	f->client = clawt_connection_create_client(f->connection);
	g_assert_true(clawt_client_connect(f->client, &error));
	g_assert_no_error(error);
	f->timer = g_timeout_add(5, on_held, f);
	g_source_set_can_recurse(g_main_context_find_source_by_id(NULL, f->timer),
	                         TRUE);
	f->window = open_window(f->app, f->client, f->connection);
	settle(200);
	f->steps = 0;
}

static void
fixture_stop(Fixture *f)
{
	if (f->window != NULL)
		gtk_window_destroy(GTK_WINDOW(f->window));
	settle(50);
	g_source_remove(f->timer);
	clawt_client_disconnect(f->client);
	settle(20);
	g_clear_object(&f->client);
	g_clear_pointer(&f->connection, clawt_connection_free);
	fake_stop(f->fake);
}

/* The widget under @root that is a @type and says @text. */
static GtkWidget *
find(GtkWidget *root, GType type, const gchar *text)
{
	GtkWidget *child;

	if (root == NULL)
		return NULL;

	if (g_type_is_a(G_OBJECT_TYPE(root), type)) {
		const gchar *says = GTK_IS_BUTTON(root)
			? gtk_button_get_label(GTK_BUTTON(root))
			: ADW_IS_PREFERENCES_ROW(root)
			? adw_preferences_row_get_title(ADW_PREFERENCES_ROW(root))
			: NULL;

		if (g_strcmp0(says, text) == 0)
			return root;
	}

	for (child = gtk_widget_get_first_child(root); child != NULL;
	     child = gtk_widget_get_next_sibling(child)) {
		GtkWidget *found = find(child, type, text);

		if (found != NULL)
			return found;
	}

	return NULL;
}

static void
press(GtkWidget *root, const gchar *label)
{
	GtkWidget *button = find(root, GTK_TYPE_BUTTON, label);

	g_assert_nonnull(button);
	g_signal_emit_by_name(button, "clicked");
}

static GtkWidget *
named(GtkWidget *root, const gchar *name)
{
	GtkWidget *child;

	if (g_strcmp0(gtk_widget_get_name(root), name) == 0)
		return root;

	for (child = gtk_widget_get_first_child(root); child != NULL;
	     child = gtk_widget_get_next_sibling(child)) {
		GtkWidget *found = named(child, name);

		if (found != NULL)
			return found;
	}

	return NULL;
}

/* The Send button, which is also Return's. */
static void
send_message(Fixture *f)
{
	GtkWidget *button = named(GTK_WIDGET(f->window), "clawt-send");

	g_assert_nonnull(button);
	g_signal_emit_by_name(button, "clicked");
}

static const gchar *
sent(JsonNode *frame, const gchar *member)
{
	return json_object_get_string_member_with_default(
		json_object_get_object_member(json_node_get_object(frame),
		                              "payload"), member, "");
}

/* "agent key=value;" for each agent.set the daemon was sent. */
static gchar *
settings_sent(FakeDaemon *fake)
{
	GString *out = g_string_new(NULL);
	guint i;

	g_mutex_lock(&fake->lock);
	for (i = 0; i < fake->seen->len; i++) {
		JsonNode *frame = g_ptr_array_index(fake->seen, i);

		if (g_strcmp0(json_object_get_string_member(
		                  json_node_get_object(frame), "kind"),
		              "agent.set") == 0)
			g_string_append_printf(out, "%s %s=%s;",
			                       sent(frame, "agent"),
			                       sent(frame, "key"),
			                       sent(frame, "value"));
	}
	g_mutex_unlock(&fake->lock);

	return g_string_free(out, FALSE);
}

static void
choose_rover(Fixture *f)
{
	clawt_gtk_select_agent(f->window, "rover");
}

/*
 * Two settings changed on Scout's page, and Rover chosen while the first
 * is being written: both go to Scout, and nothing else is written at all
 * -- not the settings that were only being shown.
 */
static void
test_save_goes_to_the_agent_on_the_page(void)
{
	Fixture f;
	g_autofree gchar *written = NULL;

	fixture_start(&f, "agent.set");
	clawt_gtk_select_agent(f.window, "scout");
	f.steps = 0;
	f.step = choose_rover;

	gtk_editable_set_text(GTK_EDITABLE(f.window->description_row), "Listens");
	adw_switch_row_set_active(ADW_SWITCH_ROW(f.window->manage_fleet_row),
	                          TRUE);
	press(GTK_WIDGET(f.window->inspector), "Save changes");

	written = settings_sent(f.fake);
	g_assert_cmpstr(written, ==,
	                "scout description=Listens;"
	                "scout tools.manage_fleet=true;");
	g_assert_cmpstr(f.window->selected_agent, ==, "rover");
	fixture_stop(&f);
}

/*
 * A switch saved and then put back, on the same page: the second Save
 * writes it too.  It used to be compared with what the page was drawn
 * with, found equal, and dropped while the client said "saved".
 */
static void
test_save_writes_a_setting_put_back(void)
{
	Fixture f;
	g_autofree gchar *written = NULL;

	fixture_start(&f, NULL);
	clawt_gtk_select_agent(f.window, "scout");
	adw_switch_row_set_active(ADW_SWITCH_ROW(f.window->confine_row), TRUE);
	press(GTK_WIDGET(f.window->inspector), "Save changes");
	g_assert_true(adw_switch_row_get_active(
		ADW_SWITCH_ROW(f.window->confine_row)));
	adw_switch_row_set_active(ADW_SWITCH_ROW(f.window->confine_row), FALSE);
	press(GTK_WIDGET(f.window->inspector), "Save changes");

	written = settings_sent(f.fake);
	g_assert_cmpstr(written, ==,
	                "scout runtime.confine=bwrap;scout runtime.confine=none;");
	fixture_stop(&f);
}

/* Nothing touched, nothing written. */
static void
test_save_writes_nothing_unchanged(void)
{
	Fixture f;
	g_autofree gchar *written = NULL;

	fixture_start(&f, "agent.set");
	clawt_gtk_select_agent(f.window, "scout");
	press(GTK_WIDGET(f.window->inspector), "Save changes");

	written = settings_sent(f.fake);
	g_assert_cmpstr(written, ==, "");
	fixture_stop(&f);
}

static void
close_window(Fixture *f)
{
	gtk_window_close(GTK_WINDOW(f->window));
	/* gone from the screen, and still there for whoever is waiting */
	g_assert_false(gtk_widget_get_visible(GTK_WIDGET(f->window)));
	g_assert_true(clawt_window_is_closing(f->window));
	g_assert_null(clawt_window_get_active(GTK_APPLICATION(f->app)));
}

static void
test_window_closed_during_a_wait(void)
{
	Fixture f;
	gpointer window;

	fixture_start(&f, "turn.rescue");
	window = f.window;
	g_object_add_weak_pointer(G_OBJECT(f.window), &window);
	f.step = close_window;

	clawt_gtk_select_agent(f.window, "rover");
	g_assert_cmpuint(f.steps, >, 0);
	settle(100);
	g_assert_null(window);

	f.window = NULL;
	fixture_stop(&f);
}

/*
 * Rover chosen while Scout is still being opened: the title, the
 * composer and the selection are all Rover's when it is over.
 */
static void
test_a_second_choice_during_the_first(void)
{
	Fixture f;
	g_autofree gchar *text = NULL;

	fixture_start(&f, "turn.rescue");
	g_hash_table_insert(f.window->drafts, g_strdup("scout"),
	                    g_strdup("for scout only"));
	clawt_gtk_select_agent(f.window, "rover");
	f.steps = 0;
	f.step = choose_rover;
	clawt_gtk_select_agent(f.window, "scout");
	g_assert_cmpuint(f.steps, >, 0);

	g_assert_cmpstr(f.window->selected_agent, ==, "rover");
	text = clawt_gtk_entry_text(f.window);
	g_assert_cmpstr(text, ==, "");
	g_assert_cmpstr(adw_window_title_get_title(ADW_WINDOW_TITLE(
	                    g_object_get_data(G_OBJECT(f.window), "title"))),
	                ==, "rover");
	fixture_stop(&f);
}

static void
close_form(Fixture *f)
{
	AdwDialog *form = adw_application_window_get_visible_dialog(
		ADW_APPLICATION_WINDOW(f->window));

	g_assert_nonnull(form);
	adw_dialog_force_close(form);
	settle(600);
	g_assert_null(adw_application_window_get_visible_dialog(
		ADW_APPLICATION_WINDOW(f->window)));
}

/* The New agent form closed while the model designs, then accepted. */
static void
test_form_closed_during_a_design(void)
{
	Fixture f;
	AdwDialog *form;
	AdwDialog *preview;
	gpointer alive;
	g_autoptr(JsonNode) commit = NULL;

	fixture_start(&f, "design.agent");
	clawt_gtk_on_new_agent(NULL, f.window);
	form = adw_application_window_get_visible_dialog(
		ADW_APPLICATION_WINDOW(f.window));
	alive = form;
	g_object_add_weak_pointer(G_OBJECT(form), &alive);
	gtk_editable_set_text(GTK_EDITABLE(((NewAgentDialog *)g_object_get_data(
		G_OBJECT(form), "dialog"))->describe_entry), "Watch the logs");
	f.step = close_form;
	f.answer = "{\"id\":\"scout\",\"yaml\":\"id: scout\",\"draft\":\"d1\"}";
	press(GTK_WIDGET(form), "Design it");
	g_assert_cmpuint(f.steps, ==, 1);
	settle(300);

	preview = adw_application_window_get_visible_dialog(
		ADW_APPLICATION_WINDOW(f.window));
	g_assert_true(ADW_IS_ALERT_DIALOG(preview));
	/* the wait's own hold on the form is dropped from an idle */
	settle(1500);
	/* closed, and kept for as long as the preview can answer it */
	g_assert_nonnull(alive);
	press(GTK_WIDGET(preview), "Create");
	settle(300);
	commit = fake_last(f.fake, "design.commit");
	g_assert_nonnull(commit);
	g_assert_null(alive);
	fixture_stop(&f);
}

static Bubble *
open_point(Fixture *f)
{
	Opening *o = g_new0(Opening, 1);
	GList *l;

	o->pa = point_app(G_APPLICATION(f->app));
	g_assert_nonnull(o->pa);
	o->settings = clawt_point_settings_new();
	open_bubble(o);
	opening_free(o);

	for (l = gtk_application_get_windows(GTK_APPLICATION(f->app)); l != NULL;
	     l = l->next) {
		Bubble *b = g_object_get_data(G_OBJECT(l->data),
		                              "clawt-point-bubble");

		if (b != NULL)
			return b;
	}
	g_assert_not_reached();
}

/* A bubble closed while its message is on the way. */
static void
test_bubble_closed_while_sending(void)
{
	Fixture f;
	Bubble *bubble;

	fixture_start(&f, "msg.send");
	clawt_gtk_point_install(GTK_APPLICATION(f.app), f.client);
	bubble = open_point(&f);
	settle(200);
	gtk_editable_set_text(GTK_EDITABLE(bubble->entry), "what is this");
	bubble_send(bubble, CLAWT_POINT_MODE_ASK);
	gtk_window_destroy(bubble->window);
	settle(300);
	fixture_stop(&f);
}

static void
close_bubble(Fixture *f)
{
	GList *l;

	for (l = gtk_application_get_windows(GTK_APPLICATION(f->app)); l != NULL;
	     l = l->next)
		if (!CLAWT_IS_WINDOW(l->data)) {
			gtk_window_destroy(GTK_WINDOW(l->data));
			return;
		}
}

/* A bubble closed while it is fetching the face it was about to draw. */
static void
test_bubble_closed_while_drawing(void)
{
	Fixture f;

	fixture_start(&f, "agent.avatar");
	clawt_gtk_point_install(GTK_APPLICATION(f.app), f.client);
	clawt_gtk_avatar_invalidate(f.client, "scout");
	clawt_gtk_avatar_invalidate(f.client, "rover");
	open_point(&f);
	f.step = close_bubble;
	settle(400);
	fixture_stop(&f);
}

/*
 * Another daemon chosen with a message half written and a group open:
 * the text is kept for the first daemon, and none of the first daemon's
 * conversation is still selected on the second.  Point and Chat, and
 * the next window, go where this one went.
 */
static void
test_switching_daemon_leaves_nothing_behind(void)
{
	Fixture f;
	FakeDaemon *other = fake_start(ELSEWHERE, NULL);
	g_autoptr(ClawtConnection) second =
		clawt_connection_new_local("second", other->path);
	g_autoptr(GHashTable) kept = NULL;
	g_autofree gchar *key = clawt_draft_key("first", "scout");
	g_autofree gchar *text = NULL;
	Attachment *file = g_new0(Attachment, 1);
	PointApp *point;

	fixture_start(&f, NULL);
	clawt_gtk_point_install(GTK_APPLICATION(f.app), f.client);
	clawt_gtk_select_agent(f.window, "scout");
	clawt_gtk_entry_set_text(f.window, "half a thought");
	file->name = g_strdup("notes.txt");
	file->bytes = g_bytes_new_static("x", 1);
	g_ptr_array_add(f.window->pending, file);

	switch_connection(f.window, second);

	text = clawt_gtk_entry_text(f.window);
	g_assert_cmpstr(text, ==, "");
	g_assert_null(f.window->selected_agent);
	g_assert_null(f.window->selected_room_entry);
	g_assert_cmpstr(adw_window_title_get_title(ADW_WINDOW_TITLE(
		g_object_get_data(G_OBJECT(f.window), "title"))), ==, "clawtilla");
	g_assert_cmpuint(f.window->pending->len, ==, 0);
	kept = clawt_draft_store_load(NULL, NULL);
	g_assert_cmpstr(g_hash_table_lookup(kept, key), ==, "half a thought");

	point = point_app(G_APPLICATION(f.app));
	g_assert_true(point->client == f.window->client);
	g_assert_cmpstr(clawt_connection_get_name(g_object_get_data(
	                    G_OBJECT(f.app), "connection")), ==, "second");
	g_assert_false(clawt_client_is_connected(f.client));

	/* the key still needs it, window or no window */
	gtk_window_destroy(GTK_WINDOW(f.window));
	f.window = NULL;
	g_assert_true(clawt_client_is_connected(point->client));
	clawt_client_disconnect(point->client);
	fixture_stop(&f);
	fake_stop(other);
}

/*
 * A second window has a connection of its own: the first one leaving
 * its daemon does not take it away, and closing it ends it.
 */
static void
test_each_window_has_its_connection(void)
{
	Fixture f;
	FakeDaemon *other = fake_start(ANSWERS, NULL);
	g_autoptr(ClawtConnection) second =
		clawt_connection_new_local("second", other->path);
	g_autoptr(ClawtClient) theirs = NULL;
	ClawtWindow *next;

	fixture_start(&f, NULL);
	g_object_set_data_full(G_OBJECT(f.app), "connection",
	                       clawt_connection_copy(f.connection),
	                       (GDestroyNotify)clawt_connection_free);

	/* what the application's first activation made */
	on_activate(f.app, f.client);
	next = clawt_window_get_active(GTK_APPLICATION(f.app));
	if (next == f.window)
		next = CLAWT_WINDOW(gtk_application_get_windows(
			GTK_APPLICATION(f.app))->next->data);
	g_assert_true(next->client == f.client);
	gtk_window_destroy(GTK_WINDOW(next));
	settle(50);
	g_assert_true(clawt_client_is_connected(f.client));

	/* and the second */
	g_object_set_data_full(G_OBJECT(f.app), "connection",
	                       clawt_connection_copy(second),
	                       (GDestroyNotify)clawt_connection_free);
	on_activate(f.app, f.client);
	{
		GList *l = gtk_application_get_windows(GTK_APPLICATION(f.app));

		next = l->data == f.window ? CLAWT_WINDOW(l->next->data)
		                           : CLAWT_WINDOW(l->data);
	}
	g_assert_true(next->client != f.client);
	g_assert_true(clawt_client_is_connected(next->client));
	theirs = g_object_ref(next->client);

	gtk_window_destroy(GTK_WINDOW(f.window));
	f.window = NULL;
	settle(50);
	g_assert_true(clawt_client_is_connected(theirs));
	g_assert_false(clawt_client_is_connected(f.client));

	gtk_window_destroy(GTK_WINDOW(next));
	settle(50);
	g_assert_false(clawt_client_is_connected(theirs));

	fixture_stop(&f);
	fake_stop(other);
}

/* A refused message gives back its text and its file. */
static void
test_refused_message_keeps_its_file(void)
{
	Fixture f;
	Attachment *file = g_new0(Attachment, 1);
	g_autofree gchar *text = NULL;
	g_autoptr(JsonNode) asked = NULL;

	fixture_start(&f, NULL);
	clawt_gtk_select_agent(f.window, "scout");
	clawt_gtk_entry_set_text(f.window, "read this");
	file->name = g_strdup("notes.txt");
	file->bytes = g_bytes_new_static("hello", 5);
	g_ptr_array_add(f.window->pending, file);

	send_message(&f);

	asked = fake_last(f.fake, "msg.send");
	g_assert_nonnull(asked);
	text = clawt_gtk_entry_text(f.window);
	g_assert_cmpstr(text, ==, "read this");
	g_assert_cmpuint(f.window->pending->len, ==, 1);
	g_assert_cmpstr(((Attachment *)g_ptr_array_index(
	                    f.window->pending, 0))->name, ==, "notes.txt");
	fixture_stop(&f);
}

/* The transcript copied is the one on screen: a session, a peer's. */
static void
test_export_is_what_is_on_screen(void)
{
	Fixture f;
	g_autoptr(JsonNode) session = NULL;
	g_autoptr(JsonNode) peer = NULL;

	fixture_start(&f, NULL);
	clawt_gtk_select_agent(f.window, "scout");

	f.window->selected_session = g_strdup("session:scout:1");
	clawt_gtk_entry_set_text(f.window, "/copy");
	send_message(&f);
	session = fake_last(f.fake, "room.history");
	g_assert_cmpstr(sent(session, "room"), ==, "session:scout:1");
	g_assert_cmpstr(sent(session, "as"), ==, "user");

	g_clear_pointer(&f.window->selected_session, g_free);
	f.window->selected_conversation = g_strdup("rover");
	clawt_gtk_entry_set_text(f.window, "/copy");
	send_message(&f);
	peer = fake_last(f.fake, "room.history");
	g_assert_cmpstr(sent(peer, "room"), ==, "rover");
	g_assert_cmpstr(sent(peer, "as"), ==, "scout");
	fixture_stop(&f);
}

/* Attach is offered in a room with one agent, not in one with two. */
static void
test_attach_needs_one_agent(void)
{
	Fixture f;
	g_autoptr(JsonNode) one = fake_parse(
		"[\"user\",\"scout\"]");
	g_autoptr(JsonNode) two = fake_parse(
		"[\"user\",\"scout\",\"rover\"]");

	fixture_start(&f, NULL);
	clawt_gtk_note_room_members(f.window, "solo", one);
	clawt_gtk_note_room_members(f.window, "pair", two);

	clawt_gtk_select_room(f.window, "pair");
	g_assert_false(gtk_widget_get_visible(f.window->attach_button));
	clawt_gtk_select_room(f.window, "solo");
	g_assert_true(gtk_widget_get_visible(f.window->attach_button));
	clawt_gtk_select_room(f.window, "pair");
	clawt_gtk_select_agent(f.window, "scout");
	g_assert_true(gtk_widget_get_visible(f.window->attach_button));
	fixture_stop(&f);
}

/* Saving a routine whose agent has left the fleet leaves it with them. */
static void
test_routine_keeps_an_agent_that_left(void)
{
	Fixture f;
	g_autoptr(JsonNode) update = NULL;
	AdwDialog *editor;
	GtkWidget *description;
	GtkWidget *save;

	fixture_start(&f, NULL);
	clawt_gtk_edit_routine(f.window, "nightly");
	settle(100);
	editor = adw_application_window_get_visible_dialog(
		ADW_APPLICATION_WINDOW(f.window));
	g_assert_nonnull(editor);
	description = find(GTK_WIDGET(editor), ADW_TYPE_ENTRY_ROW,
	                   "Description");
	g_assert_nonnull(description);
	gtk_editable_set_text(GTK_EDITABLE(description), "Every night");
	save = find(GTK_WIDGET(editor), GTK_TYPE_BUTTON, "Save");
	g_assert_nonnull(save);
	g_signal_emit_by_name(save, "clicked");

	/* only what was changed is sent, and the agent was not */
	update = fake_last(f.fake, "routine.update");
	g_assert_nonnull(update);
	g_assert_cmpstr(sent(update, "description"), ==, "Every night");
	g_assert_false(json_object_has_member(json_object_get_object_member(
		json_node_get_object(update), "payload"), "agent"));
	fixture_stop(&f);
}

/* How many requests of @kind the daemon has been sent. */
static guint
count_sent(FakeDaemon *fake, const gchar *kind)
{
	guint count = 0;
	guint i;

	g_mutex_lock(&fake->lock);
	for (i = 0; i < fake->seen->len; i++)
		if (g_strcmp0(json_object_get_string_member(json_node_get_object(
		                  g_ptr_array_index(fake->seen, i)), "kind"),
		              kind) == 0)
			count++;
	g_mutex_unlock(&fake->lock);

	return count;
}

/*
 * Pages that kept one state for the process: with a second window opened
 * and closed, the first one's still ask the daemon and still draw, on
 * widgets that are still there.
 */
static void
test_a_second_window_leaves_the_first_its_pages(void)
{
	Fixture f;
	ClawtWindow *second;
	guint asked;
	guint i;

	fixture_start(&f, NULL);
	second = open_window(f.app, f.client, f.connection);
	settle(100);
	clawt_gtk_refresh_schedule(second);
	clawt_gtk_refresh_spend(second);
	clawt_gtk_refresh_rehearsals(second);
	gtk_window_destroy(GTK_WINDOW(second));
	settle(100);

	asked = count_sent(f.fake, "routine.list");
	clawt_gtk_refresh_schedule(f.window);
	g_assert_cmpuint(count_sent(f.fake, "routine.list"), >, asked);
	asked = count_sent(f.fake, "task.board");
	clawt_gtk_show_agent_board(f.window, "scout");
	/* the board is asked for from an idle, behind the page's own drawing */
	for (i = 0; i < 50 && count_sent(f.fake, "task.board") == asked; i++)
		settle(100);
	g_assert_cmpuint(count_sent(f.fake, "task.board"), >, asked);
	asked = count_sent(f.fake, "usage.ledger");
	clawt_gtk_refresh_spend(f.window);
	g_assert_cmpuint(count_sent(f.fake, "usage.ledger"), >, asked);
	asked = count_sent(f.fake, "rehearsal.list");
	clawt_gtk_refresh_rehearsals(f.window);
	g_assert_cmpuint(count_sent(f.fake, "rehearsal.list"), >, asked);
	settle(100);
	fixture_stop(&f);
}

/* Answers a test gives in place of ANSWERS; what it leaves out is refused. */
#define FLEET_ANSWERS \
	{ "agent.list", FLEET, 0 }, \
	{ "agent.show", SHOWN, 0 }

static ClawtEvent *
typing_event(const gchar *room, const gchar *typing, const gchar *peer)
{
	ClawtEvent *event = clawt_event_new("agent.typing", "scout");

	clawt_event_set_detail(event, "typing", typing);
	clawt_event_set_detail(event, "room", room);
	clawt_event_set_detail(event, "peer", peer);

	return event;
}

static void
arrive(Fixture *f, ClawtEvent *event)
{
	on_daemon_event(f->client, event, f->window);
	clawt_event_free(event);
}

/*
 * A group open when the daemon is changed: it is not open on the other
 * one, so nothing typed next goes to that room's id there, and what was
 * half written is kept for the first.
 */
static void
test_switching_daemon_from_a_room(void)
{
	Fixture f;
	FakeDaemon *other = fake_start(ELSEWHERE, NULL);
	g_autoptr(ClawtConnection) second =
		clawt_connection_new_local("second", other->path);
	g_autofree gchar *key = clawt_draft_key("first", "standup");
	g_autofree gchar *kept = NULL;

	fixture_start(&f, NULL);
	clawt_gtk_select_room(f.window, "standup");
	clawt_gtk_entry_set_text(f.window, "for the first fleet");
	switch_connection(f.window, second);

	g_assert_null(f.window->selected_room_entry);
	g_assert_cmpstr(adw_window_title_get_title(ADW_WINDOW_TITLE(
		g_object_get_data(G_OBJECT(f.window), "title"))), ==, "clawtilla");
	clawt_gtk_entry_set_text(f.window, "hello");
	send_message(&f);
	g_assert_null(fake_last(other, "msg.send"));
	kept = clawt_draft_store_get(NULL, key);
	g_assert_cmpstr(kept, ==, "for the first fleet");

	gtk_window_destroy(GTK_WINDOW(f.window));
	f.window = NULL;
	fixture_stop(&f);
	fake_stop(other);
}

/* A group's half-written message is there on the next start, too. */
static void
test_closing_on_a_room_keeps_its_draft(void)
{
	Fixture f;
	g_autofree gchar *key = clawt_draft_key("first", "retro");
	g_autofree gchar *kept = NULL;

	fixture_start(&f, NULL);
	clawt_gtk_select_room(f.window, "retro");
	clawt_gtk_entry_set_text(f.window, "what went well");
	gtk_window_destroy(GTK_WINDOW(f.window));
	f.window = NULL;
	settle(50);
	kept = clawt_draft_store_get(NULL, key);
	g_assert_cmpstr(kept, ==, "what went well");
	fixture_stop(&f);
}

/* One pixel, which is all a face needs here. */
#define A_FACE \
	"{\"base64\":\"iVBORw0KGgoAAAANSUhEUgAAAAEAAAABCAYAAAAfFcSJAAAADUlEQVR4" \
	"2mNk+M9QDwADhgGAWjR9awAAAABJRU5ErkJggg==\"}"

/*
 * A face belongs to the fleet it came from, and a request nobody
 * answered is not an agent without one.
 */
static void
test_a_face_is_one_fleets(void)
{
	static const FakeAnswer FACES[] = {
		{ "agent.avatar", A_FACE, 0 },
		{ NULL, NULL, 0 }
	};
	FakeDaemon *here = fake_start(FACES, NULL);
	FakeDaemon *there = fake_start(ELSEWHERE, NULL);
	g_autoptr(ClawtConnection) first =
		clawt_connection_new_local("first", here->path);
	g_autoptr(ClawtConnection) second =
		clawt_connection_new_local("second", there->path);
	g_autoptr(ClawtClient) client = clawt_connection_create_client(first);
	g_autoptr(ClawtClient) other = clawt_connection_create_client(second);
	g_autoptr(GdkTexture) face = NULL;

	/* not connected yet: nobody has said anything about a picture */
	g_assert_null(clawt_gtk_avatar_texture(client, "chief"));
	g_assert_true(clawt_client_connect(client, NULL));
	g_assert_true(clawt_client_connect(other, NULL));
	face = clawt_gtk_avatar_texture(client, "chief");
	g_assert_nonnull(face);

	/* the same id elsewhere is somebody else, who has none */
	g_assert_null(clawt_gtk_avatar_texture(other, "chief"));
	g_assert_null(clawt_gtk_avatar_texture(other, "chief"));
	g_assert_cmpuint(count_sent(there, "agent.avatar"), ==, 1);

	clawt_client_disconnect(client);
	clawt_client_disconnect(other);
	settle(20);
	fake_stop(here);
	fake_stop(there);
}

static JsonObject *
browser_agent(JsonNode *node)
{
	return json_node_get_object(node);
}

/*
 * Two windows on one connection, and the one that asked for a browser
 * closed before it has started.
 */
static void
test_browser_answer_for_a_closed_window(void)
{
	Fixture f;
	ClawtWindow *second;
	g_autoptr(JsonNode) agent = fake_parse(
		"{\"id\":\"scout\",\"browser\":\"own\"}");

	fixture_start(&f, "browser.open");
	second = open_window(f.app, f.client, f.connection);
	settle(100);
	clawt_gtk_browser_set_agent(second, browser_agent(agent));
	gtk_editable_set_text(GTK_EDITABLE(second->browser_entry),
	                      "https://example.org");
	g_signal_emit_by_name(second->browser_entry, "activate");
	gtk_window_destroy(GTK_WINDOW(second));
	settle(300);
	g_assert_cmpuint(f.steps, ==, 1);
	fixture_stop(&f);
}

/*
 * Two secrets ticked before the first has been answered: the second
 * grant carries both, and so does what is on screen afterwards.
 */
static void
test_two_secrets_ticked_at_once(void)
{
	static const FakeAnswer VAULT[] = {
		FLEET_ANSWERS,
		{ "vault.list", "{\"agent\":\"scout\",\"entries\":["
		  "{\"name\":\"mail\",\"kind\":\"password\",\"granted\":false},"
		  "{\"name\":\"forge\",\"kind\":\"password\",\"granted\":false}]}", 0 },
		{ NULL, NULL, 0 }
	};
	Fixture f;
	g_autofree gchar *written = NULL;
	g_autoptr(JsonNode) agent = fake_parse(
		"{\"id\":\"scout\",\"browser\":\"own\"}");
	GtkWidget *first;

	fixture_start(&f, "agent.set");
	f.fake->answers = VAULT;
	clawt_gtk_browser_set_agent(f.window, browser_agent(agent));
	clawt_gtk_browser_set_showing(f.window, TRUE);
	settle(200);

	first = gtk_widget_get_first_child(GTK_WIDGET(f.window->browser_secrets));
	g_assert_true(GTK_IS_CHECK_BUTTON(first));
	gtk_check_button_set_active(GTK_CHECK_BUTTON(first), TRUE);
	gtk_check_button_set_active(
		GTK_CHECK_BUTTON(gtk_widget_get_next_sibling(first)), TRUE);
	settle(200);

	written = settings_sent(f.fake);
	g_assert_cmpstr(written, ==,
	                "scout browser.secrets=mail;"
	                "scout browser.secrets=mail,forge;");

	/* and none of them can be thrown for whoever is chosen next */
	clawt_gtk_browser_forget(f.window);
	g_assert_null(gtk_widget_get_first_child(
		GTK_WIDGET(f.window->browser_secrets)));
	fixture_stop(&f);
}

static void
fill_sessions_again(Fixture *f)
{
	clawt_gtk_fill_session_menu(f->window);
}

static void
fill_conversations_again(Fixture *f)
{
	clawt_gtk_fill_conversation_menu(f->window);
}

/* A session event during the fill: every session is listed once. */
static void
test_menus_filled_during_their_own_wait(void)
{
	Fixture f;

	fixture_start(&f, NULL);
	clawt_gtk_select_agent(f.window, "scout");
	f.fake->hold_kind = "session.list";
	f.answer = "{\"sessions\":[{\"sid\":\"s1\",\"name\":\"one\"},"
	           "{\"sid\":\"s2\",\"name\":\"two\"}]}";
	f.steps = 0;
	f.step = fill_sessions_again;
	clawt_gtk_fill_session_menu(f.window);
	g_assert_cmpuint(f.steps, ==, 2);
	/* Main and New session, then the two */
	g_assert_cmpint(g_menu_model_get_n_items(
		G_MENU_MODEL(f.window->session_menu)), ==, 4);
	fixture_stop(&f);

	fixture_start(&f, NULL);
	clawt_gtk_select_agent(f.window, "scout");
	f.fake->hold_kind = "room.list";
	f.answer = "{\"rooms\":[{\"id\":\"dm:rover:scout\","
	           "\"members\":[\"rover\",\"scout\"]}]}";
	f.steps = 0;
	f.step = fill_conversations_again;
	clawt_gtk_fill_conversation_menu(f.window);
	g_assert_cmpuint(f.steps, ==, 2);
	g_assert_cmpint(g_menu_model_get_n_items(
		G_MENU_MODEL(f.window->conversation_menu)), ==, 2);
	fixture_stop(&f);
}

static guint cards_seen;

static guint
count_children(GtkWidget *box)
{
	GtkWidget *child;
	guint n = 0;

	for (child = gtk_widget_get_first_child(box); child != NULL;
	     child = gtk_widget_get_next_sibling(child))
		n++;

	return n;
}

static void
count_cards(Fixture *f)
{
	cards_seen = count_children(f->window->rescue_box);
}

/*
 * A "no reply yet" card goes with its conversation, at once, and its
 * buttons name the agent it was drawn for.
 */
static void
test_a_rescue_card_goes_with_its_agent(void)
{
	static const FakeAnswer SILENT[] = {
		FLEET_ANSWERS,
		{ "turn.rescue", "{\"offers\":[{\"room\":\"dm:scout:user\","
		  "\"seconds\":90,\"choices\":[\"opus\"]}]}", 0 },
		{ NULL, NULL, 0 }
	};
	Fixture f;
	g_autoptr(JsonNode) asked = NULL;
	GtkWidget *stop;

	fixture_start(&f, NULL);
	f.fake->answers = SILENT;
	f.fake->hold_kind = "room.history";
	f.answer = "{\"room\":\"dm:scout:user\",\"messages\":[]}";
	clawt_gtk_select_agent(f.window, "rover");
	clawt_gtk_select_agent(f.window, "scout");
	g_assert_cmpuint(count_children(f.window->rescue_box), ==, 1);

	f.steps = 0;
	f.step = count_cards;
	cards_seen = 99;
	clawt_gtk_select_agent(f.window, "rover");
	g_assert_cmpuint(cards_seen, ==, 0);

	/* pressed after the selection has moved under it */
	stop = find(f.window->rescue_box, GTK_TYPE_BUTTON, "Stop");
	g_assert_nonnull(stop);
	g_free(f.window->selected_agent);
	f.window->selected_agent = g_strdup("scout");
	g_signal_emit_by_name(stop, "clicked");
	{
		guint i;

		for (i = f.fake->seen->len; i > 0 && asked == NULL; i--) {
			JsonNode *frame = g_ptr_array_index(f.fake->seen, i - 1);

			if (g_strcmp0(sent(frame, "action"), "stop") == 0)
				asked = json_node_ref(frame);
		}
	}
	g_assert_nonnull(asked);
	g_assert_cmpstr(sent(asked, "agent"), ==, "rover");

	/* and a group has no such card */
	clawt_gtk_select_room(f.window, "standup");
	g_assert_cmpuint(count_children(f.window->rescue_box), ==, 0);
	fixture_stop(&f);
}

/*
 * An editor that writes @text over the message and exits @status, once
 * editor_done() lets it.
 */
static void
use_editor(const gchar *text, gint status)
{
	g_autofree gchar *path = g_build_filename(g_getenv("HOME"), "editor",
	                                          NULL);
	g_autofree gchar *script = g_strdup_printf(
		"#!/bin/sh\nuntil [ -e '%s.go' ]; do sleep 0.05; done\n"
		"printf '%s\\n' > \"$1\"\nexit %d\n",
		path, text, status);
	g_autofree gchar *go = g_strconcat(path, ".go", NULL);

	g_unlink(go);

	g_assert_true(g_file_set_contents(path, script, -1, NULL));
	g_assert_cmpint(g_chmod(path, 0700), ==, 0);
	g_setenv("CLAWT_EDITOR", path, TRUE);
}

static guint
messages_on_disk(void)
{
	g_autoptr(GDir) dir = g_dir_open(g_get_tmp_dir(), 0, NULL);
	const gchar *name;
	guint n = 0;

	while ((name = g_dir_read_name(dir)) != NULL)
		if (g_str_has_prefix(name, "clawtilla-message-"))
			n++;

	return n;
}

/* Lets the editor write, and waits until its file is gone. */
static void
editor_done(guint before)
{
	g_autofree gchar *go = g_build_filename(g_getenv("HOME"), "editor.go",
	                                        NULL);
	guint i;

	g_assert_true(g_file_set_contents(go, "", 0, NULL));
	for (i = 0; i < 100 && messages_on_disk() > before; i++)
		settle(100);
	settle(50);
	g_assert_cmpuint(messages_on_disk(), ==, before);
}

/* What an editor wrote goes to whoever it was opened for. */
static void
test_composed_text_goes_where_it_was_meant(void)
{
	Fixture f;
	g_autofree gchar *text = NULL;
	g_autofree gchar *back = NULL;
	g_autofree gchar *failed = NULL;
	guint before = messages_on_disk();

	fixture_start(&f, NULL);
	use_editor("a letter to scout", 0);
	clawt_gtk_select_agent(f.window, "scout");
	compose_in_editor(f.window);
	clawt_gtk_select_agent(f.window, "rover");
	clawt_gtk_entry_set_text(f.window, "to rover");
	editor_done(before);

	text = clawt_gtk_entry_text(f.window);
	g_assert_cmpstr(text, ==, "to rover");
	clawt_gtk_select_agent(f.window, "scout");
	back = clawt_gtk_entry_text(f.window);
	g_assert_cmpstr(back, ==, "a letter to scout");

	/* an editor that failed after saving: nothing lost, nothing left */
	use_editor("second thoughts", 1);
	compose_in_editor(f.window);
	editor_done(before);
	failed = clawt_gtk_entry_text(f.window);
	g_assert_cmpstr(failed, ==, "second thoughts");

	/* one that changed nothing does not undo what was typed meanwhile */
	g_setenv("CLAWT_EDITOR", "true", TRUE);
	compose_in_editor(f.window);
	clawt_gtk_entry_set_text(f.window, "typed since");
	editor_done(before);
	{
		g_autofree gchar *since = clawt_gtk_entry_text(f.window);

		g_assert_cmpstr(since, ==, "typed since");
	}

	/* and a window closed under it still keeps the draft */
	use_editor("from beyond", 0);
	compose_in_editor(f.window);
	gtk_window_destroy(GTK_WINDOW(f.window));
	f.window = NULL;
	editor_done(before);
	{
		g_autofree gchar *key = clawt_draft_key("first", "scout");
		g_autofree gchar *kept = clawt_draft_store_get(NULL, key);

		g_assert_cmpstr(kept, ==, "from beyond");
		clawt_draft_store_set(NULL, key, NULL, NULL);
	}
	fixture_stop(&f);
}

/* Mounts open, and another agent chosen: its mounts are asked for. */
static void
test_mounts_follow_the_agent(void)
{
	Fixture f;
	g_autoptr(JsonNode) rover = fake_parse("{\"id\":\"rover\"}");
	g_autoptr(JsonNode) asked = NULL;

	fixture_start(&f, NULL);
	clawt_gtk_select_agent(f.window, "scout");
	adw_view_stack_set_visible_child_name(f.window->computer_stack,
		clawt_computer_view_nth_nick(CLAWT_COMPUTER_VIEW_MOUNTS));
	settle(50);
	g_free(f.window->selected_agent);
	f.window->selected_agent = g_strdup("rover");
	clawt_gtk_refresh_computer(f.window, json_node_get_object(rover));

	asked = fake_last(f.fake, "agent.mount.list");
	g_assert_nonnull(asked);
	g_assert_cmpstr(sent(asked, "agent"), ==, "rover");
	fixture_stop(&f);
}

/* Delete, on a file in a group: the question and the request name whose. */
static void
test_deleting_a_rooms_file(void)
{
	Fixture f;
	g_autoptr(JsonNode) members = fake_parse(
		"[\"user\",\"scout\",\"rover\"]");
	g_autoptr(JsonNode) asked = NULL;
	AdwDialog *ask;

	fixture_start(&f, NULL);
	clawt_gtk_note_room_members(f.window, "pair", members);
	clawt_gtk_select_room(f.window, "pair");

	/* two agents, and nothing to say which: said, and not asked */
	on_attachment_action(f.window, "delete", (gpointer)"/tmp/notes.txt");
	g_assert_null(adw_application_window_get_visible_dialog(
		ADW_APPLICATION_WINDOW(f.window)));

	on_attachment_action(f.window, "delete",
	                     (gpointer)"/x/exchange/rover/notes.txt");
	ask = adw_application_window_get_visible_dialog(
		ADW_APPLICATION_WINDOW(f.window));
	g_assert_true(ADW_IS_ALERT_DIALOG(ask));
	g_assert_nonnull(strstr(adw_alert_dialog_get_body(ADW_ALERT_DIALOG(ask)),
	                        "rover's exchange"));
	settle(300);
	press(GTK_WIDGET(ask), "Delete");
	settle(300);
	asked = fake_last(f.fake, "attachment.remove");
	g_assert_nonnull(asked);
	g_assert_cmpstr(sent(asked, "agent"), ==, "rover");
	g_assert_cmpstr(sent(asked, "name"), ==, "notes.txt");
	fixture_stop(&f);
}

/* A file on its own is a message. */
static void
test_a_file_needs_no_words(void)
{
	Fixture f;
	Attachment *file = g_new0(Attachment, 1);
	g_autoptr(JsonNode) asked = NULL;

	fixture_start(&f, NULL);
	clawt_gtk_select_agent(f.window, "scout");
	clawt_gtk_entry_set_text(f.window, "");
	send_message(&f);
	g_assert_null(fake_last(f.fake, "msg.send"));

	file->name = g_strdup("notes.txt");
	file->bytes = g_bytes_new_static("hello", 5);
	g_ptr_array_add(f.window->pending, file);
	send_message(&f);
	asked = fake_last(f.fake, "msg.send");
	g_assert_nonnull(asked);
	g_assert_nonnull(strstr(sent(asked, "body"), "notes.txt"));
	fixture_stop(&f);
}

/*
 * An agent in two rooms at once: the end of the turn in the other one
 * leaves this one's line and its steps alone.
 */
static void
test_a_turn_ending_in_another_room(void)
{
	/* the listing agrees that it is busy, as a daemon's would */
	static const FakeAnswer BUSY[] = {
		{ "agent.list", "{\"agents\":[{\"id\":\"scout\",\"name\":\"Scout\","
		  "\"state\":\"running\",\"busy\":true,\"mailbox_depth\":0,"
		  "\"computer_machine\":false,\"computer_stop_removes\":false}]}", 0 },
		{ "agent.show", SHOWN, 0 },
		{ NULL, NULL, 0 }
	};
	Fixture f;
	g_autoptr(ClawtTurnStep) step = clawt_turn_step_new(
		CLAWT_STEP_TOOL, "scout", "dm:scout:user", NULL, "bash", "ls", FALSE);
	GtkWidget *bar;

	fixture_start(&f, NULL);
	clawt_gtk_select_agent(f.window, "scout");
	bar = f.window->activity_bar;
	g_assert_cmpstr(f.window->selected_room, ==, "dm:scout:user");
	f.fake->answers = BUSY;

	arrive(&f, typing_event("dm:scout:user", "true", "user"));
	clawt_gtk_steps_add(f.window, step);
	arrive(&f, typing_event("dm:rover:scout", "true", "rover"));
	g_assert_cmpstr(gtk_label_get_text(f.window->streaming), ==, "thinking");
	arrive(&f, typing_event("dm:rover:scout", "false", NULL));
	g_assert_true(gtk_widget_get_visible(bar));
	g_assert_cmpstr(gtk_label_get_text(f.window->streaming), ==, "thinking");
	g_assert_nonnull(f.window->steps_block);

	arrive(&f, typing_event("dm:scout:user", "false", "user"));
	g_assert_false(gtk_widget_get_visible(bar));
	g_assert_null(f.window->steps_block);

	/* and one that is all the agent is doing comes and goes */
	arrive(&f, typing_event("dm:rover:scout", "true", "rover"));
	g_assert_cmpstr(gtk_label_get_text(f.window->streaming), ==,
	                "working for rover");
	arrive(&f, typing_event("dm:rover:scout", "false", NULL));
	g_assert_false(gtk_widget_get_visible(bar));
	fixture_stop(&f);
}

/*
 * A reconnect asks which daemon this is; one that missed events reads
 * again everything the first connect read.
 */
static void
test_a_reconnect_asks_again(void)
{
	Fixture f;
	guint status;
	guint tasks;

	fixture_start(&f, NULL);
	f.window->connected_once = TRUE;
	status = count_sent(f.fake, "control.status");
	g_signal_emit_by_name(f.client, "connected");
	settle(100);
	g_assert_cmpuint(count_sent(f.fake, "control.status"), >, status);

	/* a group: with an agent open its own refresh reads the tasks too */
	clawt_gtk_select_room(f.window, "standup");
	settle(100);
	tasks = count_sent(f.fake, "task.list");
	g_signal_emit_by_name(f.client, "resync");
	settle(300);
	g_assert_cmpuint(count_sent(f.fake, "task.list"), >, tasks);
	fixture_stop(&f);
}

/* A picture that cannot be read does not keep the window. */
static void
test_a_failed_paste_lets_the_window_go(void)
{
	Fixture f;
	gpointer window;
	g_autoptr(GBytes) garbage = g_bytes_new_static("not a picture", 13);
	g_autoptr(GdkContentProvider) offered =
		gdk_content_provider_new_for_bytes("image/png", garbage);
	GdkClipboard *clipboard;

	fixture_start(&f, NULL);
	window = f.window;
	g_object_add_weak_pointer(G_OBJECT(f.window), &window);
	clipboard = gtk_widget_get_clipboard(GTK_WIDGET(f.window));
	g_assert_true(gdk_clipboard_set_content(clipboard, offered));
	gdk_clipboard_read_texture_async(clipboard, NULL, on_texture_pasted,
	                                 g_object_ref(f.window));
	settle(300);
	g_assert_cmpuint(f.window->pending->len, ==, 0);
	gtk_window_destroy(GTK_WINDOW(f.window));
	f.window = NULL;
	settle(100);
	g_assert_null(window);
	fixture_stop(&f);
}

static GtkEditable *invite_field;

static void
finish_the_invite(Fixture *f)
{
	f->answer = "{\"name\":\"Second fleet\"}";
	gtk_editable_set_text(invite_field, "clawt-fed1-whole");
}

/* The preview is of what the field holds, not of what it held. */
static void
test_the_invite_preview_is_of_the_field(void)
{
	Fixture f;
	AdwDialog *dialog;
	GtkWidget *alias;
	GtkWidget *preview;

	fixture_start(&f, "federation.invite.inspect");
	on_accept_clicked(NULL, f.window);
	settle(100);
	dialog = adw_application_window_get_visible_dialog(
		ADW_APPLICATION_WINDOW(f.window));
	invite_field = GTK_EDITABLE(gtk_widget_get_first_child(
		adw_alert_dialog_get_extra_child(ADW_ALERT_DIALOG(dialog))));
	preview = gtk_widget_get_next_sibling(GTK_WIDGET(invite_field));
	alias = gtk_widget_get_last_child(gtk_widget_get_parent(preview));
	g_assert_true(GTK_IS_LABEL(preview) && GTK_IS_ENTRY(alias));

	f.answer = "{\"name\":\"First fleet\"}";
	f.step = finish_the_invite;
	gtk_editable_set_text(invite_field, "clawt-fed1-ha");
	g_assert_cmpuint(f.steps, ==, 2);
	g_assert_nonnull(strstr(gtk_label_get_text(GTK_LABEL(preview)),
	                        "Second fleet"));
	fixture_stop(&f);
}

static ClawtEvent *
message_event(const gchar *id, const gchar *body)
{
	ClawtEvent *event = clawt_event_new("message", "dm:scout:user");

	clawt_event_set_detail(event, "id", id);
	clawt_event_set_detail(event, "from", "scout");
	clawt_event_set_detail(event, "body", body);

	return event;
}

/* One the history already has, and one it does not. */
static void
two_messages_arrive(Fixture *f)
{
	arrive(f, message_event("m1", "the first of them"));
	arrive(f, message_event("m2", "the second of them"));
}

static void
gather_text(GtkWidget *root, GString *out)
{
	GtkWidget *child;

	if (GTK_IS_LABEL(root))
		g_string_append_printf(out, "%s|", gtk_label_get_text(GTK_LABEL(root)));

	for (child = gtk_widget_get_first_child(root); child != NULL;
	     child = gtk_widget_get_next_sibling(child))
		gather_text(child, out);
}

/* What arrives while a conversation is being drawn is drawn after it. */
static void
test_messages_arriving_during_a_load(void)
{
	static const FakeAnswer HISTORY[] = {
		FLEET_ANSWERS,
		{ "room.history", "{\"room\":\"dm:scout:user\",\"messages\":["
		  "{\"id\":\"m1\",\"sender\":\"scout\",\"ts\":1000,"
		  "\"body\":\"the first of them\"}]}", 0 },
		{ NULL, NULL, 0 }
	};
	Fixture f;
	g_autoptr(GString) text = g_string_new(NULL);
	gchar *first;
	gchar *second;

	fixture_start(&f, "room.steps");
	f.fake->answers = HISTORY;
	f.answer = "{\"steps\":[]}";
	clawt_gtk_select_agent(f.window, "rover");
	f.steps = 0;
	f.step = two_messages_arrive;
	clawt_gtk_select_agent(f.window, "scout");
	g_assert_cmpuint(f.steps, >, 0);
	g_assert_false(f.window->events_held);

	gather_text(GTK_WIDGET(f.window->transcript), text);
	first = strstr(text->str, "the first of them");
	second = strstr(text->str, "the second of them");
	g_assert_nonnull(first);
	g_assert_nonnull(second);
	g_assert_true(first < second);
	g_assert_null(strstr(first + 1, "the first of them"));
	fixture_stop(&f);
}

static ClawtConnection *elsewhere;

static void
go_elsewhere(Fixture *f)
{
	switch_connection(f->window, elsewhere);
}

/*
 * Another daemon chosen during a Save: what is left of it is not written
 * to the agent of the same name there.
 */
static void
test_a_save_stays_with_its_daemon(void)
{
	Fixture f;
	FakeDaemon *other = fake_start(ANSWERS, NULL);
	g_autoptr(ClawtConnection) second =
		clawt_connection_new_local("second", other->path);
	g_autofree gchar *there = NULL;

	fixture_start(&f, "agent.set");
	clawt_gtk_select_agent(f.window, "scout");
	f.steps = 0;
	elsewhere = second;
	f.step = go_elsewhere;
	gtk_editable_set_text(GTK_EDITABLE(f.window->description_row), "Listens");
	adw_switch_row_set_active(ADW_SWITCH_ROW(f.window->manage_fleet_row),
	                          TRUE);
	press(GTK_WIDGET(f.window->inspector), "Save changes");

	there = settings_sent(other);
	g_assert_cmpstr(there, ==, "");
	g_assert_nonnull(strstr(f.window->last_toast, "not everything"));
	fixture_stop(&f);
	fake_stop(other);
}

static void
drop_client(Fixture *f)
{
	/* the answer is in, and nobody has looked at it yet */
	settle(50);
	clawt_client_disconnect(f->client);
	g_clear_object(&f->client);
	settle(50);
}

/* The last holder of a connection lets go while a picture is asked for. */
static void
test_a_face_whose_daemon_is_left(void)
{
	Fixture f;
	g_autoptr(ClawtConnection) first = NULL;
	g_autoptr(GdkTexture) face = NULL;
	guint timer;

	memset(&f, 0, sizeof(f));
	f.fake = fake_start(ELSEWHERE, "agent.avatar");
	first = clawt_connection_new_local("first", f.fake->path);
	f.client = clawt_connection_create_client(first);
	g_assert_true(clawt_client_connect(f.client, NULL));
	f.step = drop_client;
	f.answer = A_FACE;
	timer = g_timeout_add(5, on_held, &f);
	face = clawt_gtk_avatar_texture(f.client, "chief");
	g_assert_nonnull(face);
	g_assert_null(f.client);
	g_source_remove(timer);
	settle(20);
	fake_stop(f.fake);
}

/*
 * A message is drawn once its sender's picture is here.  Another
 * conversation, or another daemon, opened by then does not get it.
 */
static void
test_a_message_stays_in_its_conversation(void)
{
	Fixture f;
	FakeDaemon *other = fake_start(ELSEWHERE, NULL);
	g_autoptr(ClawtConnection) second =
		clawt_connection_new_local("second", other->path);
	g_autoptr(GString) text = g_string_new(NULL);

	fixture_start(&f, "agent.avatar");
	clawt_gtk_select_agent(f.window, "scout");
	settle(50);
	clawt_gtk_avatar_invalidate(f.client, "scout");
	f.steps = 0;
	f.step = choose_rover;
	arrive(&f, message_event("m1", "for the first one"));
	g_assert_cmpuint(f.steps, >, 0);
	g_assert_cmpstr(f.window->selected_agent, ==, "rover");
	gather_text(GTK_WIDGET(f.window->transcript), text);
	g_assert_null(strstr(text->str, "for the first one"));

	clawt_gtk_select_agent(f.window, "scout");
	settle(50);
	clawt_gtk_avatar_invalidate(f.client, "scout");
	f.steps = 0;
	elsewhere = second;
	f.step = go_elsewhere;
	arrive(&f, message_event("m2", "for the first daemon"));
	g_assert_cmpuint(f.steps, >, 0);
	g_string_truncate(text, 0);
	gather_text(GTK_WIDGET(f.window->transcript), text);
	g_assert_null(strstr(text->str, "for the first daemon"));
	fixture_stop(&f);
	fake_stop(other);
}

typedef struct {
	ClawtWindow *window;
	AdwDialog   *dialog;
	gchar       *name;
} Closer;

static void
closer_free(gpointer data)
{
	Closer *closer = data;

	g_free(closer->name);
	g_free(closer);
}

/* as adding a connector does: closes, then asks, then uses its own */
static void
on_close_and_ask(GtkButton *button, gpointer data)
{
	Closer *closer = data;
	g_autoptr(JsonNode) reply = NULL;

	(void)button;
	clawt_gtk_close_dialog(closer->dialog);
	reply = clawt_window_request(closer->window, "connector.discover", NULL);
	g_assert_cmpstr(closer->name, ==, "tickets");
}

static void
wait_out_the_animation(Fixture *f)
{
	(void)f;
	settle(800);
}

static void
test_a_dialog_that_closes_and_then_asks(void)
{
	Fixture f;
	AdwDialog *dialog = adw_dialog_new();
	GtkWidget *button = gtk_button_new_with_label("Add");
	Closer *closer = g_new0(Closer, 1);
	gpointer alive = dialog;

	fixture_start(&f, "connector.discover");
	g_object_add_weak_pointer(G_OBJECT(dialog), &alive);
	closer->window = f.window;
	closer->dialog = dialog;
	closer->name = g_strdup("tickets");
	g_object_set_data_full(G_OBJECT(dialog), "closer", closer, closer_free);
	g_signal_connect(button, "clicked", G_CALLBACK(on_close_and_ask), closer);
	adw_dialog_set_child(dialog, button);
	clawt_gtk_present_dialog(dialog, GTK_WIDGET(f.window));
	settle(500);
	f.step = wait_out_the_animation;
	g_signal_emit_by_name(button, "clicked");
	g_assert_cmpuint(f.steps, ==, 1);
	settle(300);
	g_assert_null(alive);
	fixture_stop(&f);
}

static const FakeAnswer SCOUT_BUSY[] = {
	{ "agent.list", "{\"agents\":[{\"id\":\"scout\",\"name\":\"Scout\","
	  "\"state\":\"running\",\"busy\":true,\"mailbox_depth\":0,"
	  "\"computer_machine\":false,\"computer_stop_removes\":false}]}", 0 },
	{ "agent.show", SHOWN, 0 },
	{ NULL, NULL, 0 }
};

static void
a_turn_begins(Fixture *f)
{
	f->fake->answers = SCOUT_BUSY;
	arrive(f, typing_event("dm:scout:user", "true", "user"));
}

/*
 * A turn whose last frame never came: the listing says the agent is idle,
 * and the line goes.  A listing from before the turn began does not.
 */
static void
test_a_missed_end_of_a_turn(void)
{
	Fixture f;
	GtkWidget *bar;

	fixture_start(&f, NULL);
	f.fake->hold_kind = "team.list";
	f.answer = "{\"teams\":[]}";
	clawt_gtk_select_agent(f.window, "scout");
	bar = f.window->activity_bar;
	f.fake->answers = SCOUT_BUSY;
	arrive(&f, typing_event("dm:rover:scout", "true", "rover"));
	g_assert_true(gtk_widget_get_visible(bar));
	f.fake->answers = ANSWERS;
	clawt_gtk_refresh_agents(f.window);
	g_assert_false(gtk_widget_get_visible(bar));

	/* "delivered" is about no turn, and stays */
	clawt_gtk_set_activity(f.window, "delivered -- waiting for a reply");
	clawt_gtk_refresh_agents(f.window);
	g_assert_true(gtk_widget_get_visible(bar));
	clawt_gtk_set_activity(f.window, NULL);

	f.steps = 0;
	f.step = a_turn_begins;
	clawt_gtk_refresh_agents(f.window);
	g_assert_cmpuint(f.steps, >, 0);
	g_assert_true(gtk_widget_get_visible(bar));
	g_assert_cmpstr(gtk_label_get_text(f.window->streaming), ==, "thinking");
	fixture_stop(&f);
}

/* Too long for one reply: read in several, and all of it is there. */
static void
test_export_of_a_very_long_conversation(void)
{
	static const FakeAnswer answers[] = {
		{ "room.history", "{\"room\":\"dm:scout:user\",\"next\":\"m2\","
		  "\"messages\":[{\"id\":\"m2\",\"sender\":\"scout\",\"ts\":2000,"
		  "\"body\":\"the end of it\"}]}", 0 },
		{ NULL, NULL, 0 }
	};
	Fixture f;
	g_autoptr(JsonNode) asked = NULL;
	g_autofree gchar *text = NULL;

	fixture_start(&f, NULL);
	clawt_gtk_select_agent(f.window, "scout");
	f.fake->answers = answers;
	f.fake->history_most = 300;
	f.fake->history_older =
		"{\"room\":\"dm:scout:user\",\"messages\":[{\"id\":\"m1\","
		"\"sender\":\"user\",\"ts\":1000,\"body\":\"how it began\"}]}";
	text = conversation_markdown(f.window, "scout");
	g_assert_nonnull(text);
	g_assert_nonnull(strstr(text, "how it began"));
	g_assert_nonnull(strstr(text, "the end of it"));
	asked = fake_last(f.fake, "room.history");
	g_assert_cmpstr(sent(asked, "before"), ==, "m2");
	g_assert_cmpstr(sent(asked, "limit"), ==, "250");
	fixture_stop(&f);
}

/* ── Pages that outlive what they were drawn from (#1034, #1035) ── */

#define ROVER_SHOWN \
	"{\"agent\":{\"id\":\"rover\",\"name\":\"Rover\",\"state\":\"stopped\"," \
	"\"computer\":\"none\",\"provider\":\"claude-code\"," \
	"\"model\":\"sonnet\"},\"integrations\":[],\"bindings\":[]," \
	"\"identity\":{}}"

static GtkWidget *
dialog_of(Fixture *f)
{
	return GTK_WIDGET(adw_application_window_get_visible_dialog(
		ADW_APPLICATION_WINDOW(f->window)));
}

static void
press_delete(Fixture *f)
{
	press(GTK_WIDGET(f->window->inspector), "Delete this agent");
}

/*
 * Rover is chosen and its page is on the way; the one still on screen is
 * Scout's, and Delete on it is about Scout.
 */
static void
test_delete_is_of_the_agent_on_the_page(void)
{
	Fixture f;
	GtkWidget *ask;

	fixture_start(&f, NULL);
	clawt_gtk_select_agent(f.window, "scout");
	f.fake->hold_kind = "agent.show";
	f.answer = ROVER_SHOWN;
	f.steps = 0;
	f.step = press_delete;
	clawt_gtk_select_agent(f.window, "rover");
	g_assert_cmpuint(f.steps, >, 0);

	ask = dialog_of(&f);
	g_assert_true(ADW_IS_ALERT_DIALOG(ask));
	g_assert_nonnull(strstr(adw_alert_dialog_get_body(ADW_ALERT_DIALOG(ask)),
	                        "scout"));
	fixture_stop(&f);
}

static const FakeAnswer SWITCHES[] = {
	{ "agent.list", FLEET, 0 },
	{ "agent.show", SHOWN, 0 },
	{ "integration.list", "{\"integrations\":[{\"name\":\"desk\","
	  "\"type\":\"notify\",\"scope\":\"selected\",\"agents\":[],"
	  "\"covers\":false},{\"name\":\"house\",\"type\":\"notify\","
	  "\"scope\":\"all\",\"agents\":[],\"covers\":true}],"
	  "\"bindings\":[]}", 0 },
	{ "integration.update", "{}", 0 },
	{ NULL, NULL, 0 }
};

/* An integration switched for Scout, and Rover chosen before it is sent. */
static void
test_an_integration_is_switched_for_the_page(void)
{
	Fixture f;
	GtkWidget *row;
	JsonArray *agents;
	g_autoptr(JsonNode) update = NULL;

	fixture_start(&f, NULL);
	f.fake->answers = SWITCHES;
	clawt_gtk_select_agent(f.window, "scout");
	clawt_gtk_refresh_selected(f.window);
	row = find(GTK_WIDGET(f.window->inspector), ADW_TYPE_SWITCH_ROW, "desk");
	g_assert_nonnull(row);
	f.fake->hold_kind = "integration.list";
	f.answer = SWITCHES[2].payload;
	f.steps = 0;
	f.step = choose_rover;
	adw_switch_row_set_active(ADW_SWITCH_ROW(row), TRUE);
	settle(300);
	g_assert_cmpuint(f.steps, >, 0);

	update = fake_last(f.fake, "integration.update");
	g_assert_nonnull(update);
	agents = json_object_get_array_member(json_object_get_object_member(
		json_node_get_object(update), "payload"), "agents");
	g_assert_cmpuint(json_array_get_length(agents), ==, 1);
	g_assert_cmpstr(json_array_get_string_element(agents, 0), ==, "scout");
	fixture_stop(&f);
}

/*
 * One set to every agent is not a switch to throw here, and one that
 * became so since is refused: it goes back to what is true.
 */
static void
test_an_integration_for_every_agent(void)
{
	Fixture f;
	GtkWidget *row;

	fixture_start(&f, NULL);
	f.fake->answers = SWITCHES;
	clawt_gtk_select_agent(f.window, "scout");
	clawt_gtk_refresh_selected(f.window);
	row = find(GTK_WIDGET(f.window->inspector), ADW_TYPE_SWITCH_ROW, "house");
	g_assert_nonnull(row);
	g_assert_true(adw_switch_row_get_active(ADW_SWITCH_ROW(row)));
	g_assert_false(gtk_widget_get_sensitive(row));

	/* as a client whose page is older than the change would do */
	adw_switch_row_set_active(ADW_SWITCH_ROW(row), FALSE);
	settle(300);
	g_assert_true(adw_switch_row_get_active(ADW_SWITCH_ROW(row)));
	g_assert_cmpuint(count_sent(f.fake, "integration.update"), ==, 0);
	fixture_stop(&f);
}

static void
ack_if_there(Fixture *f)
{
	GtkWidget *ack = find(GTK_WIDGET(f->window->mailbox_list),
	                      GTK_TYPE_BUTTON, "Ack");

	if (ack != NULL)
		g_signal_emit_by_name(ack, "clicked");
}

/*
 * Rover is chosen and its page is on the way.  An Ack still on screen is
 * of Scout's message, and is not sent to Rover's mailbox.
 */
static void
test_a_message_is_acknowledged_where_it_is(void)
{
	static const FakeAnswer WAITING[] = {
		FLEET_ANSWERS,
		{ "mailbox.list", "{\"depth\":1,\"items\":[{\"id\":\"m1\","
		  "\"from\":\"user\",\"body\":\"hello\",\"state\":\"pending\"}]}", 0 },
		{ "mailbox.dead", "{\"depth\":0,\"items\":[]}", 0 },
		{ "mailbox.ack", "{}", 0 },
		{ NULL, NULL, 0 }
	};
	Fixture f;
	g_autoptr(JsonNode) ack = NULL;

	fixture_start(&f, NULL);
	f.fake->answers = WAITING;
	clawt_gtk_select_agent(f.window, "scout");
	clawt_gtk_refresh_mailbox(f.window);
	g_assert_nonnull(find(GTK_WIDGET(f.window->mailbox_list),
	                      GTK_TYPE_BUTTON, "Ack"));
	f.fake->hold_kind = "agent.show";
	f.answer = ROVER_SHOWN;
	f.steps = 0;
	f.step = ack_if_there;
	clawt_gtk_select_agent(f.window, "rover");
	g_assert_cmpuint(f.steps, >, 0);
	ack = fake_last(f.fake, "mailbox.ack");

	if (ack != NULL)
		g_assert_cmpstr(sent(ack, "agent"), ==, "scout");

	fixture_stop(&f);
}

static GtkWidget *
description_row(Fixture *f)
{
	return f->window->description_row;
}

/*
 * The page drawn again, as an event, a saved picture or a reload has it
 * done: what was typed stays, a setting nobody touched is the daemon's,
 * and what has been saved is not an edit any more.
 */
static void
test_unsaved_settings_survive_a_redraw(void)
{
#define DESCRIBED(text, restart) \
	"{\"agent\":{\"id\":\"scout\",\"name\":\"Scout\"," \
	"\"description\":\"" text "\",\"state\":\"stopped\"," \
	"\"computer\":\"none\",\"provider\":\"claude-code\"," \
	"\"model\":\"sonnet\",\"restart\":\"on-failure\"," \
	"\"autostart\":" restart ",\"manage_fleet\":false}," \
	"\"integrations\":[],\"bindings\":[],\"identity\":{}}"
	static const FakeAnswer MOVED[] = {
		{ "agent.list", FLEET, 0 },
		{ "agent.show", DESCRIBED("Looks around", "true"), 0 },
		{ "agent.set", "{\"restart_required\":false}", 0 },
		{ NULL, NULL, 0 }
	};
	static const FakeAnswer SAVED[] = {
		{ "agent.list", FLEET, 0 },
		{ "agent.show", DESCRIBED("Listens, it says", "true"), 0 },
		{ NULL, NULL, 0 }
	};
	Fixture f;

	fixture_start(&f, NULL);
	clawt_gtk_select_agent(f.window, "scout");
	gtk_editable_set_text(GTK_EDITABLE(description_row(&f)), "Listens");
	adw_switch_row_set_active(ADW_SWITCH_ROW(f.window->manage_fleet_row),
	                          TRUE);

	f.fake->answers = MOVED;
	clawt_gtk_refresh_selected(f.window);
	g_assert_cmpstr(gtk_editable_get_text(GTK_EDITABLE(description_row(&f))),
	                ==, "Listens");
	g_assert_true(adw_switch_row_get_active(
		ADW_SWITCH_ROW(f.window->manage_fleet_row)));

	press(GTK_WIDGET(f.window->inspector), "Save changes");
	{
		g_autofree gchar *written = settings_sent(f.fake);

		g_assert_cmpstr(written, ==,
		                "scout description=Listens;"
		                "scout tools.manage_fleet=true;");
	}

	f.fake->answers = SAVED;
	clawt_gtk_refresh_selected(f.window);
	g_assert_cmpstr(gtk_editable_get_text(GTK_EDITABLE(description_row(&f))),
	                ==, "Listens, it says");

	/* and an edit is its agent's, not whoever is chosen next's */
	gtk_editable_set_text(GTK_EDITABLE(description_row(&f)), "Mine");
	f.fake->hold_kind = "agent.show";
	f.answer = ROVER_SHOWN;
	clawt_gtk_select_agent(f.window, "rover");
	g_assert_cmpstr(gtk_editable_get_text(GTK_EDITABLE(description_row(&f))),
	                !=, "Mine");
	fixture_stop(&f);
#undef DESCRIBED
}

/* A machine's size taken out of its box goes back to the default. */
static void
test_an_emptied_machine_setting_is_sent(void)
{
	static const FakeAnswer MACHINE[] = {
		{ "agent.list", FLEET, 0 },
		{ "agent.show", "{\"agent\":{\"id\":\"scout\",\"name\":\"Scout\","
		  "\"state\":\"stopped\",\"computer\":\"vm\","
		  "\"provider\":\"claude-code\",\"model\":\"sonnet\","
		  "\"vm_ssh_host\":\"box\",\"vm_cpus\":\"4\","
		  "\"vm_memory_mb\":\"8192\",\"vm_disk_gb\":\"40\"},\"integrations\":[],\"bindings\":[],"
		  "\"identity\":{}}", 0 },
		{ "agent.set", "{\"restart_required\":false}", 0 },
		{ NULL, NULL, 0 }
	};
	Fixture f;
	g_autofree gchar *written = NULL;

	fixture_start(&f, NULL);
	f.fake->answers = MACHINE;
	clawt_gtk_select_agent(f.window, "scout");
	clawt_gtk_refresh_selected(f.window);
	g_assert_nonnull(f.window->vm_cpus_row);
	g_assert_cmpstr(gtk_editable_get_text(
		GTK_EDITABLE(f.window->vm_cpus_row)), ==, "4");
	gtk_editable_set_text(GTK_EDITABLE(f.window->vm_cpus_row), "");
	press(GTK_WIDGET(f.window->inspector), "Save changes");
	written = settings_sent(f.fake);
	g_assert_cmpstr(written, ==, "scout computer.vm.cpus=;");
	fixture_stop(&f);
}

/*
 * The configuration read again: the fleet and the page in front are, too,
 * once for a burst of them.
 */
static void
test_a_reload_is_drawn(void)
{
	Fixture f;
	guint lists;
	guint shown;

	fixture_start(&f, NULL);
	clawt_gtk_select_agent(f.window, "scout");
	settle(400);
	lists = count_sent(f.fake, "agent.list");
	shown = count_sent(f.fake, "agent.show");
	gtk_editable_set_text(GTK_EDITABLE(description_row(&f)), "Listens");
	arrive(&f, clawt_event_new("daemon.reloaded", NULL));
	arrive(&f, clawt_event_new("daemon.reloaded", NULL));
	settle(800);
	g_assert_cmpuint(count_sent(f.fake, "agent.list"), >, lists);
	g_assert_cmpuint(count_sent(f.fake, "agent.list"), <=, lists + 2);
	g_assert_cmpuint(count_sent(f.fake, "agent.show"), >, shown);
	g_assert_cmpstr(gtk_editable_get_text(GTK_EDITABLE(description_row(&f))),
	                ==, "Listens");
	fixture_stop(&f);
}

static gchar *
profile_text(Fixture *f)
{
	GtkTextBuffer *buffer = gtk_text_view_get_buffer(
		GTK_TEXT_VIEW(f->window->operator_view));
	GtkTextIter start;
	GtkTextIter end;

	gtk_text_buffer_get_bounds(buffer, &start, &end);

	return gtk_text_buffer_get_text(buffer, &start, &end, FALSE);
}

/*
 * A profile half edited for one fleet is not there to be saved to the
 * next, whether or not the next has answered.
 */
static void
test_one_fleets_operator_is_not_anothers(void)
{
	static const FakeAnswer FIRST[] = {
		FLEET_ANSWERS,
		{ "operator.get", "{\"text\":\"the first\",\"enabled\":true,"
		  "\"learned\":[]}", 0 },
		{ NULL, NULL, 0 }
	};
	Fixture f;
	FakeDaemon *other = fake_start(ELSEWHERE, NULL);
	g_autoptr(ClawtConnection) second =
		clawt_connection_new_local("second", other->path);
	g_autofree gchar *before = NULL;
	g_autofree gchar *after = NULL;
	GtkWidget *save;

	fixture_start(&f, NULL);
	f.fake->answers = FIRST;
	clawt_gtk_refresh_operator(f.window);
	before = profile_text(&f);
	g_assert_cmpstr(before, ==, "the first");
	gtk_text_buffer_set_text(gtk_text_view_get_buffer(
		GTK_TEXT_VIEW(f.window->operator_view)), "the first, edited", -1);

	/* the second refuses operator.get, which is not a profile either */
	switch_connection(f.window, second);
	after = profile_text(&f);
	g_assert_cmpstr(after, ==, "");
	save = find(GTK_WIDGET(f.window), GTK_TYPE_BUTTON, "Save profile");
	g_assert_nonnull(save);
	g_signal_emit_by_name(save, "clicked");
	g_assert_cmpuint(count_sent(other, "operator.set"), ==, 0);
	g_assert_cmpuint(count_sent(f.fake, "operator.set"), ==, 0);

	gtk_window_destroy(GTK_WINDOW(f.window));
	f.window = NULL;
	fixture_stop(&f);
	fake_stop(other);
}

/* No page of the last fleet's is left up with its buttons. */
static void
test_no_page_is_left_of_the_last_fleet(void)
{
	Fixture f;
	FakeDaemon *other = fake_start(ELSEWHERE, NULL);
	g_autoptr(ClawtConnection) second =
		clawt_connection_new_local("second", other->path);

	fixture_start(&f, NULL);
	clawt_gtk_select_agent(f.window, "scout");
	g_assert_nonnull(find(GTK_WIDGET(f.window->inspector), GTK_TYPE_BUTTON,
	                      "Delete this agent"));
	switch_connection(f.window, second);
	g_assert_null(find(GTK_WIDGET(f.window->inspector), GTK_TYPE_BUTTON,
	                   "Delete this agent"));
	g_assert_null(clawt_gtk_inspector_agent(f.window));

	gtk_window_destroy(GTK_WINDOW(f.window));
	f.window = NULL;
	fixture_stop(&f);
	fake_stop(other);
}

int
main(int argc, char **argv)
{
	g_autofree gchar *home = g_dir_make_tmp("clawt-lifetimes-XXXXXX", NULL);
	g_autofree gchar *config = g_build_filename(home, "config", NULL);
	g_autofree gchar *data = g_build_filename(home, "data", NULL);
	g_autofree gchar *runtime = g_build_filename(home, "run", NULL);
	gint status;

	/* drafts and connections are files: never the operator's own */
	g_assert_nonnull(home);
	g_assert_cmpint(g_mkdir_with_parents(runtime, 0700), ==, 0);
	g_setenv("HOME", home, TRUE);
	g_setenv("XDG_CONFIG_HOME", config, TRUE);
	g_setenv("XDG_DATA_HOME", data, TRUE);
	g_setenv("XDG_STATE_HOME", data, TRUE);
	g_setenv("XDG_RUNTIME_DIR", runtime, TRUE);

	g_test_init(&argc, &argv, NULL);
	adw_init();
	/* GTK warns about its own teardown; a critical is still fatal */
	g_log_set_always_fatal(G_LOG_FATAL_MASK | G_LOG_LEVEL_CRITICAL);
	application = adw_application_new("org.clawtilla.LifetimesTest",
	                                  G_APPLICATION_NON_UNIQUE);
	g_assert_true(g_application_register(G_APPLICATION(application), NULL,
	                                     NULL));

	g_test_add_func("/gtk/lifetimes/save-goes-to-the-agent-on-the-page",
	                test_save_goes_to_the_agent_on_the_page);
	g_test_add_func("/gtk/lifetimes/save-writes-nothing-unchanged",
	                test_save_writes_nothing_unchanged);
	g_test_add_func("/gtk/lifetimes/save-writes-a-setting-put-back",
	                test_save_writes_a_setting_put_back);
	g_test_add_func("/gtk/lifetimes/window-closed-during-a-wait",
	                test_window_closed_during_a_wait);
	g_test_add_func("/gtk/lifetimes/a-second-choice-during-the-first",
	                test_a_second_choice_during_the_first);
	g_test_add_func("/gtk/lifetimes/form-closed-during-a-design",
	                test_form_closed_during_a_design);
	g_test_add_func("/gtk/lifetimes/bubble-closed-while-sending",
	                test_bubble_closed_while_sending);
	g_test_add_func("/gtk/lifetimes/bubble-closed-while-drawing",
	                test_bubble_closed_while_drawing);
	g_test_add_func("/gtk/lifetimes/switching-daemon-leaves-nothing-behind",
	                test_switching_daemon_leaves_nothing_behind);
	g_test_add_func("/gtk/lifetimes/each-window-has-its-connection",
	                test_each_window_has_its_connection);
	g_test_add_func("/gtk/lifetimes/refused-message-keeps-its-file",
	                test_refused_message_keeps_its_file);
	g_test_add_func("/gtk/lifetimes/export-is-what-is-on-screen",
	                test_export_is_what_is_on_screen);
	g_test_add_func("/gtk/lifetimes/attach-needs-one-agent",
	                test_attach_needs_one_agent);
	g_test_add_func("/gtk/lifetimes/routine-keeps-an-agent-that-left",
	                test_routine_keeps_an_agent_that_left);
	g_test_add_func("/gtk/lifetimes/second-window-leaves-the-first-its-pages",
	                test_a_second_window_leaves_the_first_its_pages);
	g_test_add_func("/gtk/lifetimes/switching-daemon-from-a-room",
	                test_switching_daemon_from_a_room);
	g_test_add_func("/gtk/lifetimes/closing-on-a-room-keeps-its-draft",
	                test_closing_on_a_room_keeps_its_draft);
	g_test_add_func("/gtk/lifetimes/a-face-is-one-fleets",
	                test_a_face_is_one_fleets);
	g_test_add_func("/gtk/lifetimes/browser-answer-for-a-closed-window",
	                test_browser_answer_for_a_closed_window);
	g_test_add_func("/gtk/lifetimes/two-secrets-ticked-at-once",
	                test_two_secrets_ticked_at_once);
	g_test_add_func("/gtk/lifetimes/menus-filled-during-their-own-wait",
	                test_menus_filled_during_their_own_wait);
	g_test_add_func("/gtk/lifetimes/a-rescue-card-goes-with-its-agent",
	                test_a_rescue_card_goes_with_its_agent);
	g_test_add_func("/gtk/lifetimes/composed-text-goes-where-it-was-meant",
	                test_composed_text_goes_where_it_was_meant);
	g_test_add_func("/gtk/lifetimes/mounts-follow-the-agent",
	                test_mounts_follow_the_agent);
	g_test_add_func("/gtk/lifetimes/deleting-a-rooms-file",
	                test_deleting_a_rooms_file);
	g_test_add_func("/gtk/lifetimes/a-file-needs-no-words",
	                test_a_file_needs_no_words);
	g_test_add_func("/gtk/lifetimes/a-turn-ending-in-another-room",
	                test_a_turn_ending_in_another_room);
	g_test_add_func("/gtk/lifetimes/a-reconnect-asks-again",
	                test_a_reconnect_asks_again);
	g_test_add_func("/gtk/lifetimes/a-failed-paste-lets-the-window-go",
	                test_a_failed_paste_lets_the_window_go);
	g_test_add_func("/gtk/lifetimes/the-invite-preview-is-of-the-field",
	                test_the_invite_preview_is_of_the_field);
	g_test_add_func("/gtk/lifetimes/messages-arriving-during-a-load",
	                test_messages_arriving_during_a_load);
	g_test_add_func("/gtk/lifetimes/a-save-stays-with-its-daemon",
	                test_a_save_stays_with_its_daemon);
	g_test_add_func("/gtk/lifetimes/a-face-whose-daemon-is-left",
	                test_a_face_whose_daemon_is_left);
	g_test_add_func("/gtk/lifetimes/a-message-stays-in-its-conversation",
	                test_a_message_stays_in_its_conversation);
	g_test_add_func("/gtk/lifetimes/a-dialog-that-closes-and-then-asks",
	                test_a_dialog_that_closes_and_then_asks);
	g_test_add_func("/gtk/lifetimes/a-missed-end-of-a-turn",
	                test_a_missed_end_of_a_turn);
	g_test_add_func("/gtk/lifetimes/export-of-a-very-long-conversation",
	                test_export_of_a_very_long_conversation);
	g_test_add_func("/gtk/lifetimes/delete-is-of-the-agent-on-the-page",
	                test_delete_is_of_the_agent_on_the_page);
	g_test_add_func("/gtk/lifetimes/an-integration-is-switched-for-the-page",
	                test_an_integration_is_switched_for_the_page);
	g_test_add_func("/gtk/lifetimes/an-integration-for-every-agent",
	                test_an_integration_for_every_agent);
	g_test_add_func("/gtk/lifetimes/a-message-is-acknowledged-where-it-is",
	                test_a_message_is_acknowledged_where_it_is);
	g_test_add_func("/gtk/lifetimes/unsaved-settings-survive-a-redraw",
	                test_unsaved_settings_survive_a_redraw);
	g_test_add_func("/gtk/lifetimes/an-emptied-machine-setting-is-sent",
	                test_an_emptied_machine_setting_is_sent);
	g_test_add_func("/gtk/lifetimes/a-reload-is-drawn",
	                test_a_reload_is_drawn);
	g_test_add_func("/gtk/lifetimes/one-fleets-operator-is-not-anothers",
	                test_one_fleets_operator_is_not_anothers);
	g_test_add_func("/gtk/lifetimes/no-page-is-left-of-the-last-fleet",
	                test_no_page_is_left_of_the_last_fleet);
	status = g_test_run();
	clawt_test_remove_tree(home);

	return status;
}
