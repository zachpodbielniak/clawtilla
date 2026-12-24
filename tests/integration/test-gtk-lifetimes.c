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
 * VENTURE #998, #1001, #1002.  A synchronous request iterates the main
 * loop, so anything a person can do is done inside it: choose another
 * agent, close the window, the dialog or the bubble, switch daemon.
 * Each test here holds one request, does one of those things, and then
 * answers.  What was wrong was either a write to freed memory, which
 * ASan reports, or a write to the wrong agent, which the fake daemon's
 * record of what it was sent shows.
 */

#include "../../clients/gtk/clawt-window.c"
#include "../../clients/gtk/gtk-point.c"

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
	clawt_gtk_avatar_invalidate("scout");
	clawt_gtk_avatar_invalidate("rover");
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
	GtkWidget *save;

	fixture_start(&f, NULL);
	clawt_gtk_edit_routine(f.window, "nightly");
	settle(100);
	editor = adw_application_window_get_visible_dialog(
		ADW_APPLICATION_WINDOW(f.window));
	g_assert_nonnull(editor);
	save = find(GTK_WIDGET(editor), GTK_TYPE_BUTTON, "Save");
	g_assert_nonnull(save);
	g_signal_emit_by_name(save, "clicked");

	update = fake_last(f.fake, "routine.update");
	g_assert_nonnull(update);
	g_assert_cmpstr(sent(update, "agent"), ==, "retired");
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
	status = g_test_run();
	clawt_test_remove_tree(home);

	return status;
}
