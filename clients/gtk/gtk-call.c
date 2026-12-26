/*
 * gtk-call.c - Talking to an agent from clawtilla-gtk
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * The telephone in the header calls the agent whose conversation is open
 * (docs/calls.org).  The call then has a card of its own over the pages,
 * which stays while the person reads something else: the agent's face, what
 * is said, and the microphone, camera, screen and hang-up buttons.
 *
 * ClawtCallPhone carries the sound and ClawtCallSource the pictures; this
 * file only draws them.  Nothing here waits for the daemon, because a
 * picture that waits freezes a face in the middle of a word.  The camera
 * and the screen are off at the start of every call, and the desktop asks
 * which screen each time.
 */

#include "clawt-gtk-face.h"
#include "clawt-gtk.h"
#include "clawt-window-private.h"

#include <ai-glib.h>
#ifdef GDK_WINDOWING_WAYLAND
#include <gdk/wayland/gdkwayland.h>
#endif

#define CALL_FACE_SIZE      (88)
#define CALL_CAPTIONS       (40)    /* lines kept on the card */
#define CALL_CAPTION_HEIGHT (132)
#define CALL_PREVIEW_WIDTH  (150)
#define CALL_SCREEN_WIDTH   (640)
#define CALL_SCREEN_HEIGHT  (360)

/* Below this a mouth is shut, and the ring round a picture is off. */
#define CALL_SPEAKING       (0.05)

/* Its own name: letting go of it must not end the Screen page's watch. */
#define CALL_WATCHER        "clawtilla-gtk-call"

/*
 * What is opened.  The desktop's own microphone, speaker and camera, which
 * its settings choose; the tests put GStreamer's test sources here.
 */
static const gchar *call_microphone = "autoaudiosrc";
static const gchar *call_speaker = "autoaudiosink";
static const gchar *call_camera = NULL;
static gboolean call_echo_cancel = TRUE;

struct _ClawtGtkCall {
    ClawtWindow     *window;        /* it owns this */

    /* the card, for as long as the window */
    GtkWidget       *button;
    GtkWidget       *card;          /* a revealer */
    GtkWidget       *title;
    GtkWidget       *status;
    GtkWidget       *leaves;
    GtkWidget       *stage;         /* holds the face */
    GtkWidget       *face;
    GtkWidget       *screen;        /* what the agent is looking at */
    GtkWidget       *screen_line;
    GtkWidget       *captions;
    GtkWidget       *caption_scroll;
    GtkWidget       *pending;       /* the words still being said */
    GtkWidget       *mute;
    GtkWidget       *show[3];       /* by ClawtCallPicture */
    GtkWidget       *preview[3];
    GtkWidget       *watch;
    GtkWidget       *others;        /* who is calling, and calls held
                                     * somewhere else */
    gchar           *rang;          /* the ring that was last heard */

    /* one call */
    guint            serial;        /* which: an answer to an older is late */
    gboolean         on;
    ClawtClient     *client;
    ClawtCallPhone  *phone;
    ClawtCallSource *source[3];
    gchar           *agent;
    gchar           *id;
    gchar           *activity;
    gchar           *trouble;
    gint64           connected_at;  /* monotonic; 0 until it is */
    guint            clock;
    guint            mouth_tick;
    guint            frame_timer;
    gboolean         frame_asked;
    gboolean         from_browser;  /* it has a browser and no screen */
};

/* What an answer is about: it may come when the window has gone. */
typedef struct {
    GWeakRef         window;
    guint            serial;
    ClawtCallSource *source;
    gchar           *handle;
} CallAsk;

static CallAsk *
call_ask_new(ClawtGtkCall *call, ClawtCallSource *source)
{
    CallAsk *ask = g_new0(CallAsk, 1);

    g_weak_ref_init(&ask->window, call->window);
    ask->serial = call->serial;
    if (source != NULL)
        ask->source = g_object_ref(source);
    return ask;
}

static void
call_ask_free(CallAsk *ask)
{
    g_weak_ref_clear(&ask->window);
    g_clear_object(&ask->source);
    g_free(ask->handle);
    g_free(ask);
}

G_DEFINE_AUTOPTR_CLEANUP_FUNC(CallAsk, call_ask_free)

/* The call it was about, if that is still the one that is on. */
static ClawtGtkCall *
call_ask_holds(CallAsk *ask, ClawtWindow **window)
{
    *window = g_weak_ref_get(&ask->window);
    if (*window == NULL || (*window)->call == NULL ||
        !(*window)->call->on || (*window)->call->serial != ask->serial)
        return NULL;
    return (*window)->call;
}

static void
on_told(GObject *source, GAsyncResult *result, gpointer user_data)
{
    g_autoptr(JsonNode) reply = clawt_client_request_finish(
        CLAWT_CLIENT(source), result, NULL);

    (void)user_data;
}

/* Says something to the daemon whose answer changes nothing here. */
static void
tell(ClawtClient *client, const gchar *kind, JsonNode *payload)
{
    clawt_client_request_async(client, kind, payload, NULL, on_told, NULL);
}

/* ── What is said ────────────────────────────────────────────────── */

static void
captions_clear(ClawtGtkCall *call)
{
    GtkWidget *child;

    call->pending = NULL;
    while ((child = gtk_widget_get_first_child(call->captions)) != NULL)
        gtk_box_remove(GTK_BOX(call->captions), child);
}

static void
caption_text(ClawtGtkCall *call, GtkWidget *line, gboolean mine,
             const gchar *text)
{
    /* Speech is somebody's words: never markup. */
    g_autofree gchar *said = g_strdup_printf("%s: %s",
                                             mine ? "You" : call->agent, text);

    gtk_label_set_text(GTK_LABEL(line), said);
}

/*
 * What the caller is saying is written over until it is settled; what the
 * agent says is settled when it is said.
 */
static void
caption(ClawtGtkCall *call, gboolean mine, const gchar *text, gboolean final)
{
    GtkWidget *line = mine ? call->pending : NULL;
    guint count = 0;
    GtkWidget *child;

    if (text == NULL || *text == '\0') {
        /* a cough: heard, and nothing came of it */
        if (mine && final && line != NULL) {
            gtk_box_remove(GTK_BOX(call->captions), line);
            call->pending = NULL;
        }
        return;
    }
    if (line == NULL) {
        line = gtk_label_new(NULL);
        gtk_label_set_wrap(GTK_LABEL(line), TRUE);
        gtk_label_set_wrap_mode(GTK_LABEL(line), PANGO_WRAP_WORD_CHAR);
        gtk_label_set_xalign(GTK_LABEL(line), 0.0f);
        gtk_label_set_selectable(GTK_LABEL(line), TRUE);
        gtk_widget_set_focusable(line, FALSE);
        /* under what is still being said, the agent's line comes first */
        gtk_box_append(GTK_BOX(call->captions), line);
        if (call->pending != NULL)
            gtk_box_reorder_child_after(GTK_BOX(call->captions),
                                        call->pending, line);
    }
    caption_text(call, line, mine, text);
    if (final)
        gtk_widget_remove_css_class(line, "dim-label");
    else
        gtk_widget_add_css_class(line, "dim-label");
    if (mine)
        call->pending = final ? NULL : line;

    for (child = gtk_widget_get_first_child(call->captions); child != NULL;
         child = gtk_widget_get_next_sibling(child))
        count++;
    if (count > CALL_CAPTIONS) {
        child = gtk_widget_get_first_child(call->captions);
        if (child == call->pending)
            call->pending = NULL;
        gtk_box_remove(GTK_BOX(call->captions), child);
    }
}

/* Laid out from the frame clock, so the newest line is followed there. */
static void
on_captions_grew(GtkAdjustment *adjustment, GParamSpec *pspec, gpointer data)
{
    (void)pspec;
    (void)data;
    gtk_adjustment_set_value(adjustment,
                             gtk_adjustment_get_upper(adjustment) -
                             gtk_adjustment_get_page_size(adjustment));
}

/* ── Its face ────────────────────────────────────────────────────── */

static gboolean
on_mouth_tick(GtkWidget *widget, GdkFrameClock *clock, gpointer user_data)
{
    ClawtGtkCall *call = user_data;
    gdouble open = clawt_call_phone_get_mouth(call->phone);

    (void)widget;
    (void)clock;

    /* A generated face speaks with its mouth, a picture with its ring. */
    if (CLAWT_GTK_IS_FACE(call->face))
        clawt_gtk_face_set_mouth(CLAWT_GTK_FACE(call->face), open);
    else if (open > CALL_SPEAKING)
        gtk_widget_add_css_class(call->stage, "clawt-call-speaking");
    else
        gtk_widget_remove_css_class(call->stage, "clawt-call-speaking");
    return G_SOURCE_CONTINUE;
}

/* ── The line under the name ─────────────────────────────────────── */

static void
status_draw(ClawtGtkCall *call)
{
    g_autofree gchar *text = NULL;
    const gchar *doing;
    gint64 seconds;

    if (!call->on)
        return;
    if (call->connected_at == 0) {
        gtk_label_set_text(GTK_LABEL(call->status), "Calling…");
        return;
    }
    seconds = (g_get_monotonic_time() - call->connected_at) / G_USEC_PER_SEC;
    if (g_strcmp0(call->activity, "speaking") == 0)
        doing = "Speaking";
    else if (g_strcmp0(call->activity, "thinking") == 0)
        doing = "Thinking";
    else if (clawt_call_phone_get_muted(call->phone))
        doing = "Your microphone is muted";
    else
        doing = "Listening";
    text = g_strdup_printf("%s · %" G_GINT64_FORMAT ":%02" G_GINT64_FORMAT
                           "%s%s", doing, seconds / 60, seconds % 60,
                           call->trouble != NULL ? " · " : "",
                           call->trouble != NULL ? call->trouble : "");
    gtk_label_set_text(GTK_LABEL(call->status), text);
}

static gboolean
on_clock(gpointer user_data)
{
    status_draw(user_data);
    return G_SOURCE_CONTINUE;
}

/* ── The camera and the screen ───────────────────────────────────── */

/*
 * @bytes in @picture, no larger than @width by @height: GTK has no maximum
 * size, and a picture asks for as much room as it has pixels.
 */
static void
picture_show(GtkWidget *picture, GBytes *bytes, gint width, gint height)
{
    g_autoptr(GdkTexture) texture = NULL;

    if (bytes != NULL) {
        g_autoptr(GInputStream) stream = g_memory_input_stream_new_from_bytes(
            bytes);
        g_autoptr(GdkPixbuf) small = gdk_pixbuf_new_from_stream_at_scale(
            stream, width, height, TRUE, NULL, NULL);

        if (small != NULL) {
            g_autoptr(GBytes) pixels = gdk_pixbuf_read_pixel_bytes(small);

            texture = gdk_memory_texture_new(
                gdk_pixbuf_get_width(small), gdk_pixbuf_get_height(small),
                gdk_pixbuf_get_has_alpha(small) ? GDK_MEMORY_R8G8B8A8
                                                : GDK_MEMORY_R8G8B8,
                pixels, (gsize)gdk_pixbuf_get_rowstride(small));
        }
    }

    gtk_picture_set_paintable(GTK_PICTURE(picture), GDK_PAINTABLE(texture));
    gtk_widget_set_visible(picture, texture != NULL);
}

/* Off, and the agent no longer has what it last saw. */
static void
source_stop(ClawtGtkCall *call, ClawtCallPicture from)
{
    if (call->source[from] == NULL)
        return;
    g_signal_handlers_disconnect_by_data(call->source[from], call);
    clawt_call_source_stop(call->source[from]);
    g_clear_object(&call->source[from]);
    if (call->phone != NULL)
        clawt_call_phone_send_picture(call->phone, from, NULL);
    picture_show(call->preview[from], NULL, 0, 0);
    gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(call->show[from]), FALSE);
}

static const gchar *
source_name(ClawtCallPicture from)
{
    return from == CLAWT_CALL_PICTURE_SCREEN ? "screen" : "camera";
}

static void
on_picture(ClawtCallSource *source, GBytes *jpeg, gpointer user_data)
{
    ClawtGtkCall *call = user_data;
    ClawtCallPicture from = clawt_call_source_get_from(source);

    clawt_call_phone_send_picture(call->phone, from, jpeg);
    /* What the agent is shown, and not merely that it is shown something. */
    picture_show(call->preview[from], jpeg, CALL_PREVIEW_WIDTH,
                 CALL_PREVIEW_WIDTH);
}

static void
on_source_stopped(ClawtCallSource *source, const gchar *reason,
                  gpointer user_data)
{
    ClawtGtkCall *call = user_data;
    ClawtCallPicture from = clawt_call_source_get_from(source);
    g_autofree gchar *text = g_strdup_printf("Your %s is off: %s.",
                                             source_name(from), reason);

    source_stop(call, from);
    clawt_window_toast(call->window, text);
}

static void
on_source_started(GObject *object, GAsyncResult *result, gpointer user_data)
{
    g_autoptr(CallAsk) ask = user_data;
    g_autoptr(ClawtWindow) window = NULL;
    g_autoptr(GError) error = NULL;
    ClawtCallSource *source = CLAWT_CALL_SOURCE(object);
    ClawtCallPicture from = clawt_call_source_get_from(source);
    gboolean on = clawt_call_source_start_finish(source, result, &error);
    ClawtGtkCall *call = call_ask_holds(ask, &window);

#ifdef GDK_WINDOWING_WAYLAND
    if (ask->handle != NULL && window != NULL) {
        GdkSurface *surface = gtk_native_get_surface(GTK_NATIVE(window));

        if (GDK_IS_WAYLAND_TOPLEVEL(surface))
            gdk_wayland_toplevel_drop_exported_handle(
                GDK_TOPLEVEL(surface), ask->handle + strlen("wayland:"));
    }
#endif
    if (on || call == NULL || call->source[from] != source)
        return;

    source_stop(call, from);
    /* Nothing picked is an answer, not a fault. */
    if (!g_error_matches(error, G_IO_ERROR, G_IO_ERROR_CANCELLED)) {
        g_autofree gchar *text = g_strdup_printf(
            "Your %s did not turn on: %s", source_name(from), error->message);

        clawt_window_toast(window, text);
    }
}

static void
source_open(CallAsk *ask)
{
    ClawtCallSource *source = ask->source;

    clawt_call_source_start_async(source, ask->handle, NULL,
                                  on_source_started, ask);
}

#ifdef GDK_WINDOWING_WAYLAND
static void
on_handle(GdkToplevel *toplevel, const gchar *handle, gpointer user_data)
{
    CallAsk *ask = user_data;
    g_autoptr(ClawtWindow) window = NULL;
    ClawtGtkCall *call = call_ask_holds(ask, &window);

    (void)toplevel;
    /* Switched off, or hung up, before the desktop was asked. */
    if (call == NULL ||
        call->source[CLAWT_CALL_PICTURE_SCREEN] != ask->source) {
        call_ask_free(ask);
        return;
    }
    if (handle != NULL)
        ask->handle = g_strconcat("wayland:", handle, NULL);
    source_open(ask);
}
#endif

static void
source_start(ClawtGtkCall *call, ClawtCallPicture from)
{
    CallAsk *ask;

    call->source[from] = clawt_call_source_new(
        from, from == CLAWT_CALL_PICTURE_CAMERA ? call_camera : NULL);
    g_signal_connect(call->source[from], "picture", G_CALLBACK(on_picture),
                     call);
    g_signal_connect(call->source[from], "stopped",
                     G_CALLBACK(on_source_stopped), call);
    ask = call_ask_new(call, call->source[from]);

#ifdef GDK_WINDOWING_WAYLAND
    /* So that the desktop's picker opens over this window. */
    if (from == CLAWT_CALL_PICTURE_SCREEN) {
        GdkSurface *surface = gtk_native_get_surface(
            GTK_NATIVE(call->window));

        if (GDK_IS_WAYLAND_TOPLEVEL(surface) &&
            gdk_wayland_toplevel_export_handle(GDK_TOPLEVEL(surface),
                                               on_handle, ask, NULL))
            return;
    }
#endif
    source_open(ask);
}

static void
on_show_toggled(GtkToggleButton *button, gpointer user_data)
{
    ClawtGtkCall *call = user_data;
    ClawtCallPicture from = GTK_WIDGET(button) ==
        call->show[CLAWT_CALL_PICTURE_SCREEN] ? CLAWT_CALL_PICTURE_SCREEN
                                              : CLAWT_CALL_PICTURE_CAMERA;
    gboolean active = gtk_toggle_button_get_active(button);

    if (active == (call->source[from] != NULL))
        return;
    if (active)
        source_start(call, from);
    else
        source_stop(call, from);
}

/* ── What the agent sees on its own screen ───────────────────────── */

static void frame_ask(ClawtGtkCall *call);

static void
on_frame(GObject *source, GAsyncResult *result, gpointer user_data)
{
    g_autoptr(CallAsk) ask = user_data;
    g_autoptr(ClawtWindow) window = NULL;
    g_autoptr(GError) error = NULL;
    g_autoptr(JsonNode) reply = clawt_client_request_finish(
        CLAWT_CLIENT(source), result, &error);
    ClawtGtkCall *call = call_ask_holds(ask, &window);
    JsonObject *payload = clawt_payload_of(reply);
    const gchar *encoded;
    g_autoptr(GBytes) bytes = NULL;

    if (call == NULL)
        return;
    call->frame_asked = FALSE;
    if (call->frame_timer == 0)
        return;

    /* No screen of its own: it may still have a browser. */
    if (reply == NULL && !call->from_browser) {
        call->from_browser = TRUE;
        frame_ask(call);
        return;
    }
    encoded = clawt_json_string(payload, call->from_browser ? "png_base64"
                                                            : "base64", NULL);
    if (encoded != NULL && *encoded != '\0') {
        gsize length = 0;
        guchar *raw = g_base64_decode(encoded, &length);

        bytes = g_bytes_new_take(raw, length);
    }
    picture_show(call->screen, bytes, CALL_SCREEN_WIDTH, CALL_SCREEN_HEIGHT);
    gtk_label_set_text(GTK_LABEL(call->screen_line),
                       reply == NULL
                           ? "It has no screen or browser to show."
                           : "Nothing on its screen yet.");
    gtk_widget_set_visible(call->screen_line,
                           !gtk_widget_get_visible(call->screen));
}

static void
frame_ask(ClawtGtkCall *call)
{
    /* One at a time: a slow daemon is not sent a queue of them. */
    if (call->frame_asked)
        return;
    call->frame_asked = TRUE;
    clawt_client_request_async(
        call->client, call->from_browser ? "browser.frame" : "computer.frame",
        clawt_build_payload("agent", call->agent, NULL), NULL, on_frame,
        call_ask_new(call, NULL));
}

static gboolean
on_frame_timer(gpointer user_data)
{
    ClawtGtkCall *call = user_data;

    /* A watch is a lease: said again while it is wanted. */
    if (!call->from_browser)
        tell(call->client, "computer.observe",
             clawt_build_payload("agent", call->agent, "watcher",
                                 CALL_WATCHER, NULL));
    frame_ask(call);
    return G_SOURCE_CONTINUE;
}

static void
watch_set(ClawtGtkCall *call, gboolean on)
{
    if (on == (call->frame_timer != 0))
        return;
    if (on) {
        call->from_browser = FALSE;
        call->frame_timer = g_timeout_add_seconds(1, on_frame_timer, call);
        on_frame_timer(call);
    } else {
        g_clear_handle_id(&call->frame_timer, g_source_remove);
        tell(call->client, "computer.observe_stop",
             clawt_build_payload("agent", call->agent, "watcher",
                                 CALL_WATCHER, NULL));
        picture_show(call->screen, NULL, 0, 0);
        gtk_widget_set_visible(call->screen_line, FALSE);
    }
    gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(call->watch), on);
}

static void
on_watch_toggled(GtkToggleButton *button, gpointer user_data)
{
    watch_set(user_data, gtk_toggle_button_get_active(button));
}

/* ── One call ────────────────────────────────────────────────────── */

/*
 * Everything the call held is let go of, once.  @say: tell the person, who
 * did not end it.
 */
static void
call_over(ClawtGtkCall *call, const gchar *reason, gboolean say)
{
    ClawtWindow *window = call->window;
    g_autofree gchar *text = NULL;
    g_autoptr(ClawtCallPhone) phone = NULL;

    if (!call->on)
        return;

    source_stop(call, CLAWT_CALL_PICTURE_CAMERA);
    source_stop(call, CLAWT_CALL_PICTURE_SCREEN);
    watch_set(call, FALSE);
    call->on = FALSE;
    call->serial++;
    g_clear_handle_id(&call->clock, g_source_remove);
    if (call->mouth_tick != 0)
        gtk_widget_remove_tick_callback(call->stage, call->mouth_tick);
    call->mouth_tick = 0;

    phone = g_steal_pointer(&call->phone);
    if (phone != NULL) {
        g_signal_handlers_disconnect_by_data(phone, call);
        clawt_call_phone_hang_up(phone, reason);
    }
    /* The connection may live on for another window, so it is said too. */
    if (call->id != NULL)
        tell(call->client, "call.hangup",
             clawt_build_payload("call", call->id, NULL));
    g_signal_handlers_disconnect_by_data(call->client, call);
    g_clear_object(&call->client);

    gtk_revealer_set_reveal_child(GTK_REVEALER(call->card), FALSE);
    if (say && reason != NULL) {
        text = g_strdup_printf("The call with %s is over: %s.", call->agent,
                               reason);
        clawt_window_toast(window, text);
    }
    g_clear_pointer(&call->agent, g_free);
    g_clear_pointer(&call->id, g_free);
    g_clear_pointer(&call->activity, g_free);
    g_clear_pointer(&call->trouble, g_free);
    call->connected_at = 0;
    call->frame_asked = FALSE;
    clawt_gtk_call_sync(window);
}

static void
on_phone_ended(ClawtCallPhone *phone, const gchar *reason, gpointer user_data)
{
    (void)phone;
    call_over(user_data, reason, TRUE);
}

static void
on_phone_connected(ClawtCallPhone *phone, gpointer user_data)
{
    ClawtGtkCall *call = user_data;

    (void)phone;
    call->connected_at = g_get_monotonic_time();
    gtk_widget_set_sensitive(call->mute, TRUE);
    gtk_widget_set_sensitive(call->show[CLAWT_CALL_PICTURE_CAMERA], TRUE);
    gtk_widget_set_sensitive(call->show[CLAWT_CALL_PICTURE_SCREEN], TRUE);
    call->mouth_tick = gtk_widget_add_tick_callback(call->stage,
                                                    on_mouth_tick, call, NULL);
    status_draw(call);
}

static void
on_lost(ClawtClient *client, gpointer user_data)
{
    (void)client;
    call_over(user_data, "the daemon went away", TRUE);
}

static void
on_answered(GObject *source, GAsyncResult *result, gpointer user_data)
{
    g_autoptr(CallAsk) ask = user_data;
    g_autoptr(ClawtWindow) window = NULL;
    g_autoptr(GError) error = NULL;
    g_autoptr(JsonNode) reply = clawt_client_request_finish(
        CLAWT_CLIENT(source), result, &error);
    g_autoptr(AiLocalAudioTransport) devices = NULL;
    JsonObject *payload = clawt_payload_of(reply);
    ClawtGtkCall *call = call_ask_holds(ask, &window);
    const gchar *id = clawt_json_string(payload, "call", NULL);
    const gchar *leaves = clawt_json_string(payload, "leaves", NULL);

    if (call == NULL) {
        /* Hung up while it was being set up: nobody is coming. */
        if (id != NULL)
            tell(CLAWT_CLIENT(source), "call.hangup",
                 clawt_build_payload("call", id, NULL));
        return;
    }
    if (reply == NULL || id == NULL) {
        call_over(call, error != NULL ? error->message
                                      : "the daemon did not say which it is",
                  TRUE);
        return;
    }

    call->id = g_strdup(id);
    if (leaves != NULL && *leaves != '\0') {
        g_autofree gchar *text = g_strdup_printf(
            "The sound of this call is sent to %s.", leaves);

        gtk_label_set_text(GTK_LABEL(call->leaves), text);
        gtk_widget_set_visible(call->leaves, TRUE);
    }
    devices = g_object_new(AI_TYPE_LOCAL_AUDIO_TRANSPORT,
                           "input", call_microphone, "output", call_speaker,
                           "echo-cancel", call_echo_cancel, NULL);
    call->phone = clawt_call_phone_new(call->client, G_OBJECT(devices));
    g_signal_connect(call->phone, "connected", G_CALLBACK(on_phone_connected),
                     call);
    g_signal_connect(call->phone, "ended", G_CALLBACK(on_phone_ended), call);
    clawt_call_phone_pick_up(call->phone, call->id,
                             clawt_json_string(payload, "token", ""));
}

/* Calls @who; or, with @ring, takes the call that they are making. */
static void
call_open(ClawtGtkCall *call, const gchar *who, const gchar *ring)
{
    g_autoptr(ClawtWindow) window = g_object_ref(call->window);
    g_autofree gchar *agent = g_strdup(who);
    g_autofree gchar *color = NULL;
    g_autofree gchar *title = NULL;
    /* Of one that is not chosen it is not known: asking says. */
    gboolean has_picture = TRUE;

    if (call->on || agent == NULL || window->client == NULL)
        return;
    if (g_strcmp0(agent, window->selected_agent) == 0) {
        color = g_strdup(window->selected_color);
        has_picture = window->selected_has_avatar;
    }

    call->on = TRUE;
    call->serial++;
    call->client = g_object_ref(window->client);
    call->agent = g_strdup(agent);
    g_signal_connect(call->client, "disconnected", G_CALLBACK(on_lost), call);

    if (call->face != NULL)
        gtk_box_remove(GTK_BOX(call->stage), call->face);
    call->face = NULL;
    gtk_widget_remove_css_class(call->stage, "clawt-call-speaking");
    captions_clear(call);
    title = g_strdup_printf("On a call with %s", agent);
    gtk_label_set_text(GTK_LABEL(call->title), title);
    gtk_widget_set_visible(call->leaves, FALSE);
    gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(call->mute), FALSE);
    gtk_widget_set_sensitive(call->mute, FALSE);
    gtk_widget_set_sensitive(call->show[CLAWT_CALL_PICTURE_CAMERA], FALSE);
    gtk_widget_set_sensitive(call->show[CLAWT_CALL_PICTURE_SCREEN], FALSE);
    status_draw(call);
    call->clock = g_timeout_add_seconds(1, on_clock, call);
    gtk_revealer_set_reveal_child(GTK_REVEALER(call->card), TRUE);
    clawt_gtk_call_sync(window);
    if (ring != NULL)
        clawt_client_request_async(call->client, "call.answer",
                                   clawt_build_payload("ring", ring, NULL),
                                   NULL, on_answered,
                                   call_ask_new(call, NULL));
    else
        clawt_client_request_async(call->client, "call.start",
                                   clawt_build_payload("agent", agent, NULL),
                                   NULL, on_answered,
                                   call_ask_new(call, NULL));

    /*
     * Last, because a picture that is not here yet is waited for, and the
     * call may be answered, refused or hung up meanwhile.
     */
    {
        guint serial = call->serial;
        g_autoptr(ClawtClient) client = g_object_ref(call->client);
        GtkWidget *face = clawt_gtk_build_avatar(client, agent, agent,
                                                 has_picture, color,
                                                 CALL_FACE_SIZE);

        g_object_ref_sink(face);
        if (window->call != NULL && window->call->serial == serial) {
            call->face = face;
            gtk_box_append(GTK_BOX(call->stage), face);
        }
        g_object_unref(face);
    }
}

static void
on_call_clicked(GtkButton *button, gpointer user_data)
{
    ClawtGtkCall *call = user_data;

    (void)button;
    call_open(call, call->window->selected_agent, NULL);
}

static void
on_hang_up_clicked(GtkButton *button, gpointer user_data)
{
    (void)button;
    call_over(user_data, NULL, FALSE);
}

static void
on_mute_toggled(GtkToggleButton *button, gpointer user_data)
{
    ClawtGtkCall *call = user_data;
    gboolean muted = gtk_toggle_button_get_active(button);
    JsonNode *payload;

    gtk_button_set_icon_name(GTK_BUTTON(button),
                             muted ? "microphone-disabled-symbolic"
                                   : "audio-input-microphone-symbolic");
    gtk_widget_set_tooltip_text(GTK_WIDGET(button),
                                muted ? "Turn your microphone on"
                                      : "Mute your microphone");
    if (call->phone == NULL ||
        muted == clawt_call_phone_get_muted(call->phone))
        return;
    /* Here first: nothing leaves this machine from this moment. */
    clawt_call_phone_set_muted(call->phone, muted);
    payload = clawt_build_payload("call", call->id, NULL);
    json_object_set_boolean_member(json_node_get_object(payload), "on", muted);
    tell(call->client, "call.mute", payload);
    status_draw(call);
}

/* ── Calls held somewhere else ───────────────────────────────────── */

static void
on_other_hung_up(GObject *source, GAsyncResult *result, gpointer user_data)
{
    g_autoptr(CallAsk) ask = user_data;
    g_autoptr(ClawtWindow) window = g_weak_ref_get(&ask->window);
    g_autoptr(GError) error = NULL;
    g_autoptr(JsonNode) reply = clawt_client_request_finish(
        CLAWT_CLIENT(source), result, &error);
    g_autofree gchar *refusal = clawt_ipc_reply_toast_text(error, reply);

    /* The line goes when the daemon says the call has. */
    if (window != NULL && refusal != NULL)
        clawt_window_toast(window, refusal);
}

static void
on_other_hang_up(GtkButton *button, gpointer user_data)
{
    ClawtGtkCall *call = user_data;
    const gchar *id = g_object_get_data(G_OBJECT(button), "clawt-call");

    clawt_client_request_async(call->window->client, "call.hangup",
                               clawt_build_payload("call", id, NULL), NULL,
                               on_other_hung_up, call_ask_new(call, NULL));
}

/* Opens the session the call is held in, where every word is written. */
static void
on_other_read(GtkButton *button, gpointer user_data)
{
    ClawtGtkCall *call = user_data;
    g_autoptr(ClawtWindow) window = g_object_ref(call->window);
    g_autofree gchar *agent = g_strdup(
        g_object_get_data(G_OBJECT(button), "clawt-agent"));
    g_autofree gchar *sid = g_strdup(
        g_object_get_data(G_OBJECT(button), "clawt-session"));

    /* Both of these wait, and the line the button is on may go. */
    clawt_gtk_select_agent(window, agent);
    if (window->client == NULL ||
        g_strcmp0(window->selected_agent, agent) != 0)
        return;
    clawt_gtk_show_page(window, CLAWT_PAGE_CHAT);
    g_action_group_activate_action(G_ACTION_GROUP(window), "session",
                                   g_variant_new_string(sid));
}

static GtkWidget *
other_button(ClawtGtkCall *call, JsonObject *one, const gchar *label,
             const gchar *name, GCallback clicked)
{
    GtkWidget *button = gtk_button_new_with_label(label);

    gtk_widget_set_name(button, name);
    gtk_widget_set_valign(button, GTK_ALIGN_CENTER);
    g_object_set_data_full(G_OBJECT(button), "clawt-call",
                           g_strdup(clawt_json_string(one, "call", "")),
                           g_free);
    g_object_set_data_full(G_OBJECT(button), "clawt-agent",
                           g_strdup(clawt_json_string(one, "agent", "")),
                           g_free);
    g_object_set_data_full(G_OBJECT(button), "clawt-session",
                           g_strdup(clawt_json_string(one, "sid", "")),
                           g_free);
    g_signal_connect(button, "clicked", clicked, call);
    return button;
}

/* ── An agent that is calling ── */

static void
on_ring_answer(GtkButton *button, gpointer user_data)
{
    /* Copied: the card it is on goes with the ring. */
    g_autofree gchar *agent = g_strdup(
        g_object_get_data(G_OBJECT(button), "clawt-agent"));
    g_autofree gchar *ring = g_strdup(
        g_object_get_data(G_OBJECT(button), "clawt-ring"));

    call_open(user_data, agent, ring);
}

static void
on_ring_decline(GtkButton *button, gpointer user_data)
{
    ClawtGtkCall *call = user_data;
    const gchar *ring = g_object_get_data(G_OBJECT(button), "clawt-ring");

    clawt_client_request_async(call->window->client, "call.decline",
                               clawt_build_payload("ring", ring, NULL), NULL,
                               on_other_hung_up, call_ask_new(call, NULL));
}

static void
ring_draw(ClawtGtkCall *call, JsonObject *ring)
{
    g_autofree gchar *title = NULL;
    const gchar *agent = clawt_json_string(ring, "agent", "");
    const gchar *id = clawt_json_string(ring, "ring", "");
    GtkWidget *card = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 12);
    GtkWidget *words = gtk_box_new(GTK_ORIENTATION_VERTICAL, 2);
    GtkWidget *label;
    GtkWidget *answer;
    GtkWidget *decline;

    title = g_strdup_printf("%s is calling you", agent);
    label = gtk_label_new(title);
    gtk_widget_add_css_class(label, "heading");
    gtk_label_set_xalign(GTK_LABEL(label), 0.0f);
    gtk_label_set_ellipsize(GTK_LABEL(label), PANGO_ELLIPSIZE_END);
    gtk_box_append(GTK_BOX(words), label);
    label = gtk_label_new(clawt_json_string(ring, "reason", ""));
    gtk_widget_set_name(label, "clawt-ring-reason");
    gtk_label_set_xalign(GTK_LABEL(label), 0.0f);
    gtk_label_set_wrap(GTK_LABEL(label), TRUE);
    gtk_label_set_wrap_mode(GTK_LABEL(label), PANGO_WRAP_WORD_CHAR);
    gtk_box_append(GTK_BOX(words), label);
    gtk_widget_set_hexpand(words, TRUE);

    answer = other_button(call, ring, "Answer", "clawt-ring-answer",
                          G_CALLBACK(on_ring_answer));
    gtk_widget_add_css_class(answer, "suggested-action");
    /* One microphone, one call. */
    gtk_widget_set_sensitive(answer, !call->on);
    decline = other_button(call, ring, "Decline", "clawt-ring-decline",
                           G_CALLBACK(on_ring_decline));
    gtk_widget_add_css_class(decline, "destructive-action");
    g_object_set_data_full(G_OBJECT(answer), "clawt-ring", g_strdup(id),
                           g_free);
    g_object_set_data_full(G_OBJECT(decline), "clawt-ring", g_strdup(id),
                           g_free);

    gtk_widget_set_name(card, "clawt-ring");
    gtk_widget_add_css_class(card, "card");
    gtk_widget_add_css_class(card, "clawt-call");
    gtk_box_append(GTK_BOX(card), words);
    gtk_box_append(GTK_BOX(card), decline);
    gtk_box_append(GTK_BOX(card), answer);
    gtk_box_append(GTK_BOX(call->others), card);

    /* Heard once for each ring, by whoever is looking elsewhere. */
    if (g_strcmp0(call->rang, id) != 0) {
        g_free(call->rang);
        call->rang = g_strdup(id);
        gdk_display_beep(gtk_widget_get_display(call->others));
    }
}

static void
others_draw(ClawtGtkCall *call, JsonArray *rings, JsonArray *calls)
{
    GtkWidget *child;
    guint i;

    while ((child = gtk_widget_get_first_child(call->others)) != NULL)
        gtk_box_remove(GTK_BOX(call->others), child);
    for (i = 0; rings != NULL && i < json_array_get_length(rings); i++)
        ring_draw(call, json_array_get_object_element(rings, i));
    for (i = 0; calls != NULL && i < json_array_get_length(calls); i++) {
        JsonObject *one = json_array_get_object_element(calls, i);
        g_autofree gchar *text = clawt_call_status_line(one);
        GtkWidget *line;
        GtkWidget *label;

        if (text == NULL || (call->on &&
            g_strcmp0(clawt_json_string(one, "agent", ""), call->agent) == 0 &&
            (call->id == NULL ||
             g_strcmp0(clawt_json_string(one, "call", ""), call->id) == 0)))
            continue;
        line = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
        label = gtk_label_new(text);
        gtk_label_set_xalign(GTK_LABEL(label), 0.0f);
        gtk_label_set_ellipsize(GTK_LABEL(label), PANGO_ELLIPSIZE_END);
        gtk_widget_set_hexpand(label, TRUE);
        gtk_widget_add_css_class(line, "card");
        gtk_widget_add_css_class(line, "clawt-call");
        gtk_box_append(GTK_BOX(line), label);
        gtk_box_append(GTK_BOX(line), other_button(
            call, one, "Read along", "clawt-call-read",
            G_CALLBACK(on_other_read)));
        gtk_box_append(GTK_BOX(line), other_button(
            call, one, "Hang up", "clawt-call-end",
            G_CALLBACK(on_other_hang_up)));
        gtk_box_append(GTK_BOX(call->others), line);
    }
}

static void
on_others(GObject *source, GAsyncResult *result, gpointer user_data)
{
    g_autoptr(CallAsk) ask = user_data;
    g_autoptr(ClawtWindow) window = g_weak_ref_get(&ask->window);
    g_autoptr(JsonNode) reply = clawt_client_request_finish(
        CLAWT_CLIENT(source), result, NULL);
    JsonObject *root = clawt_ipc_reply_object(reply);

    /* An older daemon has no calls, which is the same as none. */
    if (window == NULL || window->call == NULL ||
        window->client != CLAWT_CLIENT(source))
        return;
    others_draw(window->call,
                root != NULL && json_object_has_member(root, "ringing")
                ? json_object_get_array_member(root, "ringing") : NULL,
                root != NULL && json_object_has_member(root, "calls")
                ? json_object_get_array_member(root, "calls") : NULL);
}

void
clawt_gtk_call_refresh(ClawtWindow *self)
{
    if (self->call != NULL && self->client != NULL)
        clawt_client_request_async(self->client, "call.status", NULL, NULL,
                                   on_others, call_ask_new(self->call, NULL));
}

/* ── The window's side ───────────────────────────────────────────── */

void
clawt_gtk_call_on_event(ClawtWindow *self, ClawtEvent *event)
{
    ClawtGtkCall *call = self->call;
    const gchar *kind = clawt_event_get_kind(event);

    if (call == NULL || !g_str_has_prefix(kind, "call."))
        return;
    if (!call->on || call->id == NULL ||
        g_strcmp0(clawt_event_get_detail(event, "call"), call->id) != 0) {
        clawt_gtk_call_refresh(self);
        return;
    }

    if (g_strcmp0(kind, "call.transcript") == 0) {
        caption(call,
                g_strcmp0(clawt_event_get_detail(event, "who"), "caller") == 0,
                clawt_event_get_detail(event, "text"),
                g_strcmp0(clawt_event_get_detail(event, "final"),
                          "true") == 0);
    } else if (g_strcmp0(kind, "call.changed") == 0) {
        const gchar *reason = clawt_event_get_detail(event, "reason");

        if (g_strcmp0(clawt_event_get_detail(event, "state"), "ended") == 0) {
            call_over(call, reason != NULL ? reason : "it ended", TRUE);
            return;
        }
        g_free(call->activity);
        call->activity = g_strdup(clawt_event_get_detail(event, "activity"));
        g_free(call->trouble);
        call->trouble = g_strdup(clawt_event_get_detail(event, "trouble"));
        status_draw(call);
    }
}

void
clawt_gtk_call_sync(ClawtWindow *self)
{
    ClawtGtkCall *call = self->call;
    g_autofree gchar *tip = NULL;

    if (call == NULL || call->button == NULL)
        return;
    if (call->on)
        tip = g_strdup_printf("You are on a call with %s", call->agent);
    else if (self->selected_agent != NULL)
        tip = g_strdup_printf("Call %s", self->selected_agent);
    gtk_widget_set_sensitive(call->button,
                             !call->on && self->selected_agent != NULL);
    gtk_widget_set_tooltip_text(call->button,
                                tip != NULL ? tip
                                            : "Choose an agent to call");
}

void
clawt_gtk_call_leave(ClawtWindow *self)
{
    if (self->call != NULL)
        call_over(self->call, "the caller left", FALSE);
}

void
clawt_gtk_call_free(ClawtWindow *self)
{
    clawt_gtk_call_leave(self);
    if (self->call != NULL)
        g_free(self->call->rang);
    g_clear_pointer(&self->call, g_free);
}

/* ── Building it ─────────────────────────────────────────────────── */

static GtkWidget *
call_toggle(ClawtGtkCall *call, const gchar *name, const gchar *icon,
            const gchar *tip, GCallback toggled)
{
    GtkWidget *button = gtk_toggle_button_new();

    gtk_widget_set_name(button, name);
    if (icon != NULL) {
        gtk_button_set_icon_name(GTK_BUTTON(button), icon);
        gtk_widget_add_css_class(button, "circular");
    }
    gtk_widget_set_tooltip_text(button, tip);
    gtk_accessible_update_property(GTK_ACCESSIBLE(button),
                                   GTK_ACCESSIBLE_PROPERTY_LABEL, tip, -1);
    g_signal_connect(button, "toggled", toggled, call);
    return button;
}

static GtkWidget *
call_picture(const gchar *name, const gchar *what)
{
    GtkWidget *picture = gtk_picture_new();

    gtk_widget_set_name(picture, name);
    gtk_picture_set_alternative_text(GTK_PICTURE(picture), what);
    /* Down only: a small screen blown up cannot be read either. */
    gtk_picture_set_content_fit(GTK_PICTURE(picture),
                                GTK_CONTENT_FIT_SCALE_DOWN);
    gtk_widget_set_valign(picture, GTK_ALIGN_START);
    gtk_widget_set_visible(picture, FALSE);
    return picture;
}

GtkWidget *
clawt_gtk_call_build(ClawtWindow *self)
{
    ClawtGtkCall *call = g_new0(ClawtGtkCall, 1);
    GtkWidget *box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 8);
    GtkWidget *top = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 14);
    GtkWidget *words = gtk_box_new(GTK_ORIENTATION_VERTICAL, 2);
    GtkWidget *controls = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
    GtkWidget *hang_up = gtk_button_new_from_icon_name("call-stop-symbolic");

    self->call = call;
    call->window = self;

    /* ── Who, and what they are doing ── */
    call->stage = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
    gtk_widget_add_css_class(call->stage, "clawt-call-stage");
    gtk_widget_set_valign(call->stage, GTK_ALIGN_START);
    call->title = gtk_label_new(NULL);
    gtk_widget_add_css_class(call->title, "heading");
    call->status = gtk_label_new(NULL);
    gtk_widget_set_name(call->status, "clawt-call-status");
    gtk_widget_add_css_class(call->status, "dim-label");
    call->leaves = gtk_label_new(NULL);
    gtk_widget_add_css_class(call->leaves, "caption");
    gtk_label_set_xalign(GTK_LABEL(call->title), 0.0f);
    gtk_label_set_xalign(GTK_LABEL(call->status), 0.0f);
    gtk_label_set_xalign(GTK_LABEL(call->leaves), 0.0f);
    gtk_label_set_ellipsize(GTK_LABEL(call->title), PANGO_ELLIPSIZE_END);
    gtk_label_set_wrap(GTK_LABEL(call->status), TRUE);
    gtk_label_set_wrap(GTK_LABEL(call->leaves), TRUE);

    /* ── What is said ── */
    call->captions = gtk_box_new(GTK_ORIENTATION_VERTICAL, 4);
    call->caption_scroll = gtk_scrolled_window_new();
    gtk_widget_set_name(call->caption_scroll, "clawt-call-captions");
    gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(call->caption_scroll),
                                   GTK_POLICY_NEVER, GTK_POLICY_AUTOMATIC);
    gtk_scrolled_window_set_max_content_height(
        GTK_SCROLLED_WINDOW(call->caption_scroll), CALL_CAPTION_HEIGHT);
    gtk_scrolled_window_set_propagate_natural_height(
        GTK_SCROLLED_WINDOW(call->caption_scroll), TRUE);
    gtk_scrolled_window_set_child(GTK_SCROLLED_WINDOW(call->caption_scroll),
                                  call->captions);
    g_signal_connect(gtk_scrolled_window_get_vadjustment(
                         GTK_SCROLLED_WINDOW(call->caption_scroll)),
                     "notify::upper", G_CALLBACK(on_captions_grew), NULL);

    gtk_widget_set_hexpand(words, TRUE);
    gtk_box_append(GTK_BOX(words), call->title);
    gtk_box_append(GTK_BOX(words), call->status);
    gtk_box_append(GTK_BOX(words), call->leaves);
    gtk_box_append(GTK_BOX(words), call->caption_scroll);

    call->preview[CLAWT_CALL_PICTURE_CAMERA] = call_picture(
        "clawt-call-my-camera", "Your camera, as the agent sees it");
    call->preview[CLAWT_CALL_PICTURE_SCREEN] = call_picture(
        "clawt-call-my-screen", "Your screen, as the agent sees it");

    gtk_box_append(GTK_BOX(top), call->stage);
    gtk_box_append(GTK_BOX(top), words);
    gtk_box_append(GTK_BOX(top), call->preview[CLAWT_CALL_PICTURE_CAMERA]);
    gtk_box_append(GTK_BOX(top), call->preview[CLAWT_CALL_PICTURE_SCREEN]);

    /* ── Its screen ── */
    call->screen = call_picture("clawt-call-its-screen",
                                "What the agent has on its screen");
    call->screen_line = gtk_label_new(NULL);
    gtk_widget_add_css_class(call->screen_line, "dim-label");
    gtk_widget_set_visible(call->screen_line, FALSE);

    /* ── The buttons ── */
    call->mute = call_toggle(call, "clawt-call-mute",
                             "audio-input-microphone-symbolic",
                             "Mute your microphone",
                             G_CALLBACK(on_mute_toggled));
    call->show[CLAWT_CALL_PICTURE_CAMERA] = call_toggle(
        call, "clawt-call-camera", "camera-web-symbolic",
        "Let it see your camera", G_CALLBACK(on_show_toggled));
    call->show[CLAWT_CALL_PICTURE_SCREEN] = call_toggle(
        call, "clawt-call-screen", "video-display-symbolic",
        "Let it see your screen", G_CALLBACK(on_show_toggled));
    call->watch = call_toggle(call, "clawt-call-watch",
                              NULL, "See what it has on its own screen",
                              G_CALLBACK(on_watch_toggled));
    /* Words: an eye means remote view here, which is the other way round. */
    gtk_button_set_label(GTK_BUTTON(call->watch), "Its screen");
    gtk_widget_set_name(hang_up, "clawt-call-hang-up");
    gtk_widget_set_tooltip_text(hang_up, "Hang up");
    gtk_widget_add_css_class(hang_up, "circular");
    gtk_widget_add_css_class(hang_up, "destructive-action");
    g_signal_connect(hang_up, "clicked", G_CALLBACK(on_hang_up_clicked), call);

    gtk_widget_set_halign(controls, GTK_ALIGN_CENTER);
    gtk_box_append(GTK_BOX(controls), call->mute);
    gtk_box_append(GTK_BOX(controls), call->show[CLAWT_CALL_PICTURE_CAMERA]);
    gtk_box_append(GTK_BOX(controls), call->show[CLAWT_CALL_PICTURE_SCREEN]);
    gtk_box_append(GTK_BOX(controls), call->watch);
    gtk_box_append(GTK_BOX(controls), hang_up);

    gtk_widget_add_css_class(box, "card");
    gtk_widget_add_css_class(box, "clawt-call");
    gtk_box_append(GTK_BOX(box), top);
    gtk_box_append(GTK_BOX(box), call->screen);
    gtk_box_append(GTK_BOX(box), call->screen_line);
    gtk_box_append(GTK_BOX(box), controls);

    call->card = gtk_revealer_new();
    gtk_widget_set_name(call->card, "clawt-call-card");
    gtk_revealer_set_child(GTK_REVEALER(call->card), box);
    gtk_revealer_set_reveal_child(GTK_REVEALER(call->card), FALSE);
    return call->card;
}

GtkWidget *
clawt_gtk_call_build_others(ClawtWindow *self)
{
    self->call->others = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
    gtk_widget_set_name(self->call->others, "clawt-call-others");
    return self->call->others;
}

GtkWidget *
clawt_gtk_call_build_button(ClawtWindow *self)
{
    ClawtGtkCall *call = self->call;

    call->button = gtk_button_new_from_icon_name("call-start-symbolic");
    gtk_widget_set_name(call->button, "clawt-call-button");
    gtk_accessible_update_property(GTK_ACCESSIBLE(call->button),
                                   GTK_ACCESSIBLE_PROPERTY_LABEL,
                                   "Call this agent", -1);
    g_signal_connect(call->button, "clicked", G_CALLBACK(on_call_clicked),
                     call);
    clawt_gtk_call_sync(self);
    return call->button;
}

const gchar *
clawt_gtk_call_css(void)
{
    return ".clawt-call { margin: 8px 12px; padding: 12px; }\n"
           ".clawt-call-stage { border-radius: 9999px; padding: 4px;"
           " border: 3px solid transparent; }\n"
           ".clawt-call-stage.clawt-call-speaking {"
           " border-color: @accent_color; }\n";
}
