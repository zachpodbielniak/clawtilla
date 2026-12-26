/*
 * test-gtk-call.c - Talking to an agent from the window, on a display
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * An integration target (make test-gtk-call), not part of the hermetic
 * suite: GTK needs a display.  Run it under Xvfb.  The daemon is a real
 * one in this process, the test is its speech helper, and the microphone,
 * speaker and camera are GStreamer's test sources: nothing is heard, said
 * or seen.  CLAWT_TEST_SHOTS=DIR keeps pictures of the card for the docs.
 */

#include "../../clients/gtk/gtk-call.c"
#include "core/daemon-call.h"

#include <gst/gst.h>

#include "clawt-test-call-daemon.h"

typedef struct {
	TestDaemon      daemon;
	AdwApplication *app;
	ClawtWindow    *window;
	ClawtClient    *client;
	ClawtCallLine  *media;       /* the helper's end */
	guint           sounds;
	guint           pictures[3]; /* with something in them, by source */
	guint           taken[3];    /* taken away again */
	guint32         number;
} Fixture;

static void
on_media_frame(ClawtCallLine *line, guint kind, GBytes *payload,
               gpointer user_data)
{
	Fixture *f = user_data;
	ClawtCallPicture from;
	GBytes *jpeg = NULL;

	(void)line;
	if (kind == CLAWT_CALL_MEDIA_SOUND)
		f->sounds++;
	if (kind != CLAWT_CALL_MEDIA_PICTURE)
		return;
	g_assert_true(clawt_call_media_parse_picture(payload, &from, &jpeg));
	if (jpeg != NULL)
		f->pictures[from]++;
	else
		f->taken[from]++;
	g_clear_pointer(&jpeg, g_bytes_unref);
}

static void
setup(Fixture *f, gconstpointer data)
{
	g_autofree gchar *socket = NULL;
	g_autoptr(ClawtConnection) connection = NULL;
	g_autoptr(GError) error = NULL;

	(void)data;
	call_microphone = "audiotestsrc is-live=true wave=silence";
	call_speaker = "fakesink sync=true";
	call_camera = "videotestsrc is-live=true ! "
	              "video/x-raw,width=640,height=360,framerate=10/1";
	call_echo_cancel = FALSE;

	f->daemon.by_hand = TRUE;
	test_daemon_start(&f->daemon, "calls:\n  summary: false\n"
	                  TEST_CALLS_SPEECH
	                  "agents:\n"
	                  "  - id: chief\n    name: Chief\n    calls:\n"
	                  "      may_call_me: true\n"
	                  "  - id: kudu\n    name: Kudu\n"
	                  "    calls:\n      enabled: false\n");
	test_agent_open(&f->daemon, &f->daemon.chief, "chief",
	                TEST_ALL_FEATURES);
	test_agent_open(&f->daemon, &f->daemon.kudu, "kudu", TEST_ALL_FEATURES);

	f->app = adw_application_new("org.clawtilla.CallTest",
	                             G_APPLICATION_NON_UNIQUE);
	g_assert_true(g_application_register(G_APPLICATION(f->app), NULL,
	                                     &error));
	socket = g_build_filename(f->daemon.dir, "d.sock", NULL);
	connection = clawt_connection_new_local("UI test", socket);
	f->client = clawt_connection_create_client(connection);
	g_assert_true(clawt_client_connect(f->client, &error));
	g_assert_no_error(error);
	/* As main() does. */
	g_assert_true(clawt_client_subscribe(f->client, 0, NULL, &error));
	f->window = clawt_window_new(f->app, f->client, connection);
	gtk_window_set_default_size(GTK_WINDOW(f->window), 1100, 800);
	gtk_window_present(GTK_WINDOW(f->window));
	clawt_gtk_select_agent(f->window, "chief");
	clawt_test_call_settle(200);
}

static void
teardown(Fixture *f, gconstpointer data)
{
	(void)data;
	if (f->window != NULL)
		gtk_window_destroy(GTK_WINDOW(f->window));
	clawt_test_call_settle(100);
	if (f->media != NULL) {
		g_signal_handlers_disconnect_by_data(f->media, f);
		clawt_call_line_close(f->media, "done");
	}
	g_clear_object(&f->media);
	clawt_client_disconnect(f->client);
	g_clear_object(&f->client);
	g_clear_object(&f->app);
	test_daemon_stop(&f->daemon);
}

static void
click(GtkWidget *button)
{
	g_assert_true(gtk_widget_get_sensitive(button));
	g_signal_emit_by_name(button, "clicked");
}

static gboolean
card_shown(Fixture *f)
{
	return gtk_revealer_get_reveal_child(GTK_REVEALER(f->window->call->card));
}

/* The card as it is drawn now. */
static void
shot(Fixture *f, const gchar *name)
{
	const gchar *dir = g_getenv("CLAWT_TEST_SHOTS");
	g_autoptr(GdkPaintable) paintable = NULL;
	g_autoptr(GtkSnapshot) snapshot = NULL;
	g_autoptr(GskRenderNode) node = NULL;
	g_autoptr(GdkTexture) texture = NULL;
	g_autofree gchar *file = NULL;
	gint width = gtk_widget_get_width(GTK_WIDGET(f->window));
	gint height = gtk_widget_get_height(GTK_WIDGET(f->window));

	if (dir == NULL)
		return;
	paintable = gtk_widget_paintable_new(GTK_WIDGET(f->window));
	clawt_test_call_settle(400);
	snapshot = gtk_snapshot_new();
	gdk_paintable_snapshot(paintable, snapshot, width, height);
	node = gtk_snapshot_to_node(snapshot);
	texture = gsk_renderer_render_texture(gtk_native_get_renderer(
		GTK_NATIVE(f->window)), node, NULL);
	file = g_strdup_printf("%s/%s.png", dir, name);
	g_assert_true(gdk_texture_save_to_png(texture, file));
}

/* From the telephone to the first word. */
static void
connect_call(Fixture *f)
{
	ClawtGtkCall *call = f->window->call;

	/* Not an earlier call's. */
	g_clear_object(&f->daemon.helper_media);
	click(call->button);
	clawt_test_call_wait(f->daemon.helper_media != NULL);
	f->media = clawt_call_line_new(f->daemon.helper_media);
	g_signal_connect(f->media, "frame", G_CALLBACK(on_media_frame), f);
	clawt_call_line_start(f->media, NULL);
	test_helper_says(&f->daemon, "{\"kind\":\"ready\"}");
	clawt_test_call_wait(call->connected_at != 0);
	clawt_test_call_wait(f->sounds > 0);
}

static guint
caption_count(ClawtGtkCall *call)
{
	GtkWidget *child;
	guint count = 0;

	for (child = gtk_widget_get_first_child(call->captions); child != NULL;
	     child = gtk_widget_get_next_sibling(child))
		count++;
	return count;
}

static const gchar *
caption_last(ClawtGtkCall *call)
{
	GtkWidget *child = gtk_widget_get_last_child(call->captions);

	return child != NULL ? gtk_label_get_text(GTK_LABEL(child)) : NULL;
}

static gboolean
status_says(ClawtGtkCall *call, const gchar *words)
{
	return strstr(gtk_label_get_text(GTK_LABEL(call->status)), words) != NULL;
}

/* A word somebody can hear: a second of a loud tone, as the helper's. */
static void
play(Fixture *f)
{
	const guint count = 24000;
	gint16 *pcm = g_new(gint16, count);
	g_autoptr(GBytes) sound = NULL;
	guint i;

	for (i = 0; i < count; i++)
		pcm[i] = GINT16_TO_LE((i / 40) % 2 == 0 ? 12000 : -12000);
	sound = g_bytes_new_take(pcm, count * sizeof(gint16));
	clawt_call_line_send(f->media,
	                     clawt_call_media_sound(++f->number, 24000, sound));
}

static void
hang_up(Fixture *f)
{
	ClawtGtkCall *call = f->window->call;

	click(gtk_widget_get_last_child(gtk_widget_get_parent(call->mute)));
}

/* ── The card ────────────────────────────────────────────────────── */

static void
test_talking(Fixture *f, gconstpointer data)
{
	ClawtGtkCall *call = f->window->call;
	ClawtGtkFace *face;

	(void)data;
	g_assert_false(card_shown(f));
	g_assert_cmpstr(gtk_widget_get_tooltip_text(call->button), ==,
	                "Call chief");
	connect_call(f);
	g_assert_true(card_shown(f));
	g_assert_cmpstr(gtk_label_get_text(GTK_LABEL(call->title)), ==,
	                "On a call with chief");
	/* One call at a time. */
	g_assert_false(gtk_widget_get_sensitive(call->button));

	/* What is being said is one line, written over until it is settled. */
	test_helper_says(&f->daemon, "{\"kind\":\"caption\",\"who\":\"caller\","
	                 "\"text\":\"is the\",\"final\":false}");
	clawt_test_call_wait(caption_count(call) == 1);
	test_helper_says(&f->daemon, "{\"kind\":\"caption\",\"who\":\"caller\","
	                 "\"text\":\"is the <b>build\",\"final\":false}");
	clawt_test_call_wait(g_strcmp0(caption_last(call),
	                               "You: is the <b>build") == 0);
	g_assert_cmpuint(caption_count(call), ==, 1);
	g_assert_true(gtk_widget_has_css_class(call->pending, "dim-label"));
	test_helper_says(&f->daemon, "{\"kind\":\"caption\",\"who\":\"caller\","
	                 "\"text\":\"Is the build green?\",\"final\":true}");
	test_helper_says(&f->daemon, "{\"kind\":\"state\",\"state\":"
	                 "\"thinking\",\"muted\":false}");
	clawt_test_call_wait(status_says(call, "Thinking"));
	test_helper_says(&f->daemon, "{\"kind\":\"caption\",\"who\":\"agent\","
	                 "\"text\":\"Yes, all of it passed an hour ago.\","
	                 "\"final\":true}");
	test_helper_says(&f->daemon, "{\"kind\":\"state\",\"state\":"
	                 "\"speaking\",\"muted\":false}");
	clawt_test_call_wait(caption_count(call) == 2);
	g_assert_null(call->pending);
	g_assert_cmpstr(caption_last(call), ==,
	                "chief: Yes, all of it passed an hour ago.");
	clawt_test_call_wait(status_says(call, "Speaking"));

	/* Its face says it, and shuts its mouth afterwards. */
	g_assert_true(CLAWT_GTK_IS_FACE(call->face));
	face = CLAWT_GTK_FACE(call->face);
	clawt_test_call_wait(clawt_gtk_face_get_mouth(face) == 0.0);
	play(f);
	clawt_test_call_wait(clawt_gtk_face_get_mouth(face) > 0.3);
	shot(f, "call-speaking");
	clawt_test_call_wait(clawt_gtk_face_get_mouth(face) == 0.0);

	/* The person reads something else; the call is still with chief. */
	clawt_gtk_select_agent(f->window, "kudu");
	clawt_test_call_settle(100);
	g_assert_true(card_shown(f));
	g_assert_cmpstr(gtk_label_get_text(GTK_LABEL(call->title)), ==,
	                "On a call with chief");
	g_assert_false(gtk_widget_get_sensitive(call->button));
	g_assert_cmpstr(gtk_widget_get_tooltip_text(call->button), ==,
	                "You are on a call with chief");

	hang_up(f);
	g_assert_false(card_shown(f));
	clawt_test_call_wait(test_count_ended(&f->daemon) == 1);
	g_assert_cmpstr(gtk_widget_get_tooltip_text(call->button), ==,
	                "Call kudu");
}

/*
 * A second call from the same window, with the echo canceller on as it is
 * for a person.  Every other case turns it off, which is how a canceller
 * that worked for the first call of a program and never again was shipped.
 */
static void
test_again(Fixture *f, gconstpointer data)
{
	guint i;

	(void)data;
	/* Asked before a call has started GStreamer, it knows no plugin. */
	gst_init(NULL, NULL);
	if (gst_element_factory_find("webrtcdsp") == NULL) {
		g_test_skip("webrtcdsp is not installed");
		return;
	}
	call_echo_cancel = TRUE;
	for (i = 1; i <= 2; i++) {
		connect_call(f);
		clawt_test_call_settle(500);
		g_assert_true(card_shown(f));
		hang_up(f);
		clawt_test_call_wait(test_count_ended(&f->daemon) == i);
		g_signal_handlers_disconnect_by_data(f->media, f);
		clawt_call_line_close(f->media, "done");
		g_clear_object(&f->media);
		f->sounds = 0;
	}
}

/* What is said under what is still being said, and a cough that is none. */
static void
test_captions(Fixture *f, gconstpointer data)
{
	ClawtGtkCall *call = f->window->call;
	guint i;

	(void)data;
	connect_call(f);
	caption(call, TRUE, "wait", FALSE);
	caption(call, FALSE, "Let me check.", TRUE);
	g_assert_cmpstr(caption_last(call), ==, "You: wait");
	caption(call, TRUE, "", TRUE);
	g_assert_cmpuint(caption_count(call), ==, 1);
	g_assert_null(call->pending);

	caption(call, TRUE, "still talking", FALSE);
	for (i = 0; i < 2 * CALL_CAPTIONS; i++)
		caption(call, FALSE, "On.", TRUE);
	g_assert_cmpuint(caption_count(call), ==, CALL_CAPTIONS);
	g_assert_cmpstr(caption_last(call), ==, "You: still talking");
	caption(call, TRUE, "Still talking.", TRUE);
	g_assert_cmpstr(caption_last(call), ==, "You: Still talking.");
}

static void
test_mute(Fixture *f, gconstpointer data)
{
	ClawtGtkCall *call = f->window->call;
	g_autoptr(JsonObject) note = NULL;
	guint before;

	(void)data;
	connect_call(f);
	gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(call->mute), TRUE);
	/* What had left already arrives; then nothing does. */
	clawt_test_call_settle(100);
	before = f->sounds;
	clawt_test_call_settle(300);
	g_assert_cmpuint(f->sounds, ==, before);
	clawt_test_call_wait((note = test_told(&f->daemon, "mute")) != NULL);
	g_assert_true(json_object_get_boolean_member(note, "on"));
	g_assert_true(status_says(call, "muted"));

	gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(call->mute), FALSE);
	clawt_test_call_wait(f->sounds > before);
}

/* ── The camera and the screen ───────────────────────────────────── */

static void
test_camera(Fixture *f, gconstpointer data)
{
	ClawtGtkCall *call = f->window->call;
	GtkWidget *camera = call->show[CLAWT_CALL_PICTURE_CAMERA];
	GtkWidget *screen = call->show[CLAWT_CALL_PICTURE_SCREEN];
	guint i;

	(void)data;
	click(call->button);
	/* Not before there is a call to show it to. */
	g_assert_false(gtk_widget_get_sensitive(camera));
	g_assert_false(gtk_widget_get_sensitive(screen));
	click(gtk_widget_get_last_child(gtk_widget_get_parent(call->mute)));
	clawt_test_call_wait(test_count_ended(&f->daemon) == 1);

	g_clear_object(&f->daemon.helper_media);
	connect_call(f);
	/* Off, and nothing seen, until the person says so. */
	g_assert_false(gtk_toggle_button_get_active(GTK_TOGGLE_BUTTON(camera)));
	g_assert_false(gtk_toggle_button_get_active(GTK_TOGGLE_BUTTON(screen)));
	clawt_test_call_settle(1300);
	for (i = 0; i < G_N_ELEMENTS(f->pictures); i++)
		g_assert_cmpuint(f->pictures[i], ==, 0);

	gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(camera), TRUE);
	clawt_test_call_wait(f->pictures[CLAWT_CALL_PICTURE_CAMERA] >= 1);
	g_assert_cmpuint(f->pictures[CLAWT_CALL_PICTURE_SCREEN], ==, 0);
	/* The person sees what it sees. */
	g_assert_true(gtk_widget_get_visible(
		call->preview[CLAWT_CALL_PICTURE_CAMERA]));
	shot(f, "call-camera");

	gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(camera), FALSE);
	clawt_test_call_wait(f->taken[CLAWT_CALL_PICTURE_CAMERA] == 1);
	g_assert_false(gtk_widget_get_visible(
		call->preview[CLAWT_CALL_PICTURE_CAMERA]));
	i = f->pictures[CLAWT_CALL_PICTURE_CAMERA];
	clawt_test_call_settle(1300);
	g_assert_cmpuint(f->pictures[CLAWT_CALL_PICTURE_CAMERA], ==, i);

	/* One call's camera is not the next one's. */
	gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(camera), TRUE);
	clawt_test_call_wait(f->pictures[CLAWT_CALL_PICTURE_CAMERA] > i);
	click(gtk_widget_get_last_child(gtk_widget_get_parent(call->mute)));
	g_assert_false(gtk_toggle_button_get_active(GTK_TOGGLE_BUTTON(camera)));
	g_assert_null(call->source[CLAWT_CALL_PICTURE_CAMERA]);
}

/* No such camera: the button goes back, and why is said. */
static void
test_no_camera(Fixture *f, gconstpointer data)
{
	ClawtGtkCall *call = f->window->call;
	GtkWidget *camera = call->show[CLAWT_CALL_PICTURE_CAMERA];

	(void)data;
	call_camera = "no-such-camera";
	connect_call(f);
	gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(camera), TRUE);
	clawt_test_call_wait(!gtk_toggle_button_get_active(
		GTK_TOGGLE_BUTTON(camera)));
	g_assert_nonnull(strstr(f->window->last_toast,
	                        "Your camera did not turn on"));
	g_assert_true(card_shown(f));
}

/* ── How it ends ─────────────────────────────────────────────────── */

/* The agent, a limit or a crash: the person is told which. */
static void
test_ended_there(Fixture *f, gconstpointer data)
{
	(void)data;
	connect_call(f);
	{
		g_autofree gchar *payload = g_strdup_printf("{\"call\":\"%s\"}",
		                                            f->window->call->id);
		g_autoptr(JsonObject) answer = test_request(f->daemon.client,
			"call.hangup", payload, NULL);

		g_assert_nonnull(answer);
	}
	clawt_test_call_wait(!card_shown(f));
	g_assert_nonnull(strstr(f->window->last_toast,
	                        "The call with chief is over: "));
	g_assert_true(gtk_widget_get_sensitive(f->window->call->button));
}

/* It may not be called: said, and the card goes. */
static void
test_refused(Fixture *f, gconstpointer data)
{
	(void)data;
	clawt_gtk_select_agent(f->window, "kudu");
	click(f->window->call->button);
	clawt_test_call_wait(!card_shown(f));
	g_assert_nonnull(strstr(f->window->last_toast, "kudu"));
	g_assert_true(gtk_widget_get_sensitive(f->window->call->button));
	g_assert_null(f->window->call->phone);
}

/* Hung up before the daemon answered: the call it made is ended. */
static void
test_changed_mind(Fixture *f, gconstpointer data)
{
	ClawtGtkCall *call = f->window->call;

	(void)data;
	click(call->button);
	click(gtk_widget_get_last_child(gtk_widget_get_parent(call->mute)));
	g_assert_false(card_shown(f));
	clawt_test_call_wait(test_count_ended(&f->daemon) == 1);
	g_assert_null(call->phone);
	g_assert_false(card_shown(f));
}

/* The window closes in the middle of it, with the camera on. */
static void
test_window_closed(Fixture *f, gconstpointer data)
{
	ClawtGtkCall *call = f->window->call;
	guint before;

	(void)data;
	connect_call(f);
	gtk_toggle_button_set_active(
		GTK_TOGGLE_BUTTON(call->show[CLAWT_CALL_PICTURE_CAMERA]), TRUE);
	clawt_test_call_wait(f->pictures[CLAWT_CALL_PICTURE_CAMERA] >= 1);
	gtk_window_close(GTK_WINDOW(f->window));
	f->window = NULL;
	clawt_test_call_wait(test_count_ended(&f->daemon) == 1);
	before = f->sounds;
	clawt_test_call_settle(300);
	g_assert_cmpuint(f->sounds, ==, before);
}

/* What the agent looks at: none here, and that is said. */
static void
test_its_screen(Fixture *f, gconstpointer data)
{
	ClawtGtkCall *call = f->window->call;

	(void)data;
	connect_call(f);
	gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(call->watch), TRUE);
	clawt_test_call_wait(gtk_widget_get_visible(call->screen_line));
	g_assert_false(gtk_widget_get_visible(call->screen));
	/* Asking for what it has not got is no reason for a toast a second. */
	g_assert_null(f->window->last_toast);
	gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(call->watch), FALSE);
	g_assert_false(gtk_widget_get_visible(call->screen_line));
	g_assert_cmpuint(call->frame_timer, ==, 0);
}

static GtkWidget *
named(GtkWidget *widget, const gchar *name)
{
	GtkWidget *child;

	if (g_strcmp0(gtk_widget_get_name(widget), name) == 0)
		return widget;
	for (child = gtk_widget_get_first_child(widget); child != NULL;
	     child = gtk_widget_get_next_sibling(child)) {
		GtkWidget *found = named(child, name);

		if (found != NULL)
			return found;
	}
	return NULL;
}

/*
 * Somebody calls from their terminal: this window says so, opens what is
 * said, and can hang up.  Its own call is on the card and has no line.
 */
static void
test_held_elsewhere(Fixture *f, gconstpointer data)
{
	ClawtGtkCall *call = f->window->call;

	(void)data;
	clawt_gtk_select_agent(f->window, "kudu");
	test_call(&f->daemon, "chief");
	clawt_test_call_wait(named(call->others, "clawt-call-read") != NULL);
	g_assert_false(card_shown(f));
	g_assert_true(gtk_widget_get_sensitive(call->button));

	click(named(call->others, "clawt-call-read"));
	clawt_test_call_wait(g_strcmp0(f->window->selected_session,
	                               f->daemon.room) == 0);
	g_assert_cmpstr(f->window->selected_agent, ==, "chief");
	shot(f, "call-elsewhere");

	click(named(call->others, "clawt-call-end"));
	clawt_test_call_wait(test_count_ended(&f->daemon) == 1);
	clawt_test_call_wait(gtk_widget_get_first_child(call->others) == NULL);

	connect_call(f);
	clawt_gtk_call_refresh(f->window);
	clawt_test_call_settle(200);
	g_assert_true(card_shown(f));
	g_assert_null(gtk_widget_get_first_child(call->others));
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

static GtkWidget *
ringing(Fixture *f, const gchar *name)
{
	return named(f->window->call->others, name);
}

/* Nothing of the card is left. */
static gboolean
quiet(Fixture *f)
{
	return gtk_widget_get_first_child(f->window->call->others) == NULL;
}

/*
 * chief calls while kudu is open: the card says who and why, and Answer is
 * a call with chief, of the kind any other is.
 */
static void
test_ring_answered(Fixture *f, gconstpointer data)
{
	ClawtGtkCall *call = f->window->call;
	g_autofree gchar *told = NULL;

	(void)data;
	clawt_gtk_select_agent(f->window, "kudu");
	chief_rings(f->daemon.daemon, &told);
	clawt_test_call_wait(ringing(f, "clawt-ring-answer") != NULL);
	g_assert_cmpstr(gtk_label_get_text(GTK_LABEL(ringing(f,
		"clawt-ring-reason"))), ==, "the shed is on fire");
	g_assert_false(card_shown(f));
	shot(f, "call-ringing");

	click(ringing(f, "clawt-ring-answer"));
	clawt_test_call_wait(f->daemon.helper_media != NULL);
	f->media = clawt_call_line_new(f->daemon.helper_media);
	g_signal_connect(f->media, "frame", G_CALLBACK(on_media_frame), f);
	clawt_call_line_start(f->media, NULL);
	test_helper_says(&f->daemon, "{\"kind\":\"ready\"}");
	clawt_test_call_wait(call->connected_at != 0);
	clawt_test_call_wait(f->sounds > 0);
	clawt_test_call_wait(quiet(f));
	g_assert_true(card_shown(f));
	g_assert_cmpstr(call->agent, ==, "chief");
	g_assert_nonnull(strstr(told, "They answered in clawtilla"));
	/* Off, as at the start of any call. */
	g_assert_false(gtk_toggle_button_get_active(GTK_TOGGLE_BUTTON(
		call->show[CLAWT_CALL_PICTURE_CAMERA])));
}

static void
test_ring_declined(Fixture *f, gconstpointer data)
{
	g_autofree gchar *told = NULL;

	(void)data;
	chief_rings(f->daemon.daemon, &told);
	clawt_test_call_wait(ringing(f, "clawt-ring-decline") != NULL);
	click(ringing(f, "clawt-ring-decline"));
	clawt_test_call_wait(quiet(f));
	g_assert_nonnull(strstr(told, "They declined"));
	g_assert_false(card_shown(f));
}

/* Answered at a terminal, or by nobody: the card goes by itself. */
static void
test_ring_over(Fixture *f, gconstpointer data)
{
	g_autofree gchar *told = NULL;

	(void)data;
	clawt_daemon_rings_set_ms(f->daemon.daemon, 1500);
	chief_rings(f->daemon.daemon, &told);
	clawt_test_call_wait(ringing(f, "clawt-ring") != NULL);
	clawt_test_call_wait(quiet(f));
	g_assert_nonnull(strstr(told, "Nobody answered"));
}

int
main(int argc, char **argv)
{
	g_test_init(&argc, &argv, NULL);
	adw_init();
#define CASE(path, func) g_test_add(path, Fixture, NULL, setup, func, teardown)
	CASE("/gtk/call/talking", test_talking);
	CASE("/gtk/call/again", test_again);
	CASE("/gtk/call/captions", test_captions);
	CASE("/gtk/call/mute", test_mute);
	CASE("/gtk/call/camera", test_camera);
	CASE("/gtk/call/no-camera", test_no_camera);
	CASE("/gtk/call/ended-there", test_ended_there);
	CASE("/gtk/call/refused", test_refused);
	CASE("/gtk/call/changed-mind", test_changed_mind);
	CASE("/gtk/call/window-closed", test_window_closed);
	CASE("/gtk/call/its-screen", test_its_screen);
	CASE("/gtk/call/held-elsewhere", test_held_elsewhere);
	CASE("/gtk/call/ring/answered", test_ring_answered);
	CASE("/gtk/call/ring/declined", test_ring_declined);
	CASE("/gtk/call/ring/over", test_ring_over);
	return g_test_run();
}
