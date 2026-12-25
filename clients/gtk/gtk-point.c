/*
 * gtk-point.c - Point and Chat in clawtilla-gtk
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * The bubble, the `app.point` action that opens it, the key that
 * activates it, and the settings group (docs/point.org).  Everything
 * that decides anything is in libclawt: the capture
 * (clawt_point_capture_async()), the conversation (ClawtPointSession),
 * the settings table and the key (ClawtPointShortcut).  This file only
 * draws them.
 *
 * The main loop does no I/O and no heavy work here: the settings file is
 * read, the screen captured, the picture cropped, encoded and decoded
 * for the thumbnail, all on worker threads; the uploads and messages are
 * asynchronous requests.  The loop dispatches results.
 *
 * The capture runs *before* the bubble maps, so the window under the
 * pointer, or the focused one on GNOME, is still the person's window
 * and not ours.
 */

#include "clawt-gtk.h"
#include "clawt-window-private.h"
#include "clawt-gtk-face.h"

#include <gio/gdesktopappinfo.h>
#include <math.h>
#include <string.h>

/* ── The application's half ──────────────────────────────────────────── */

typedef struct {
    GtkApplication     *app;        /* not a ref: this lives on it */
    ClawtClient        *client;
    ClawtPointShortcut *shortcut;
    gchar              *trigger;    /* the key the desktop gave, if bound */
    gchar              *problem;    /* why it is not, when it is not */
    gboolean            capturing;
} PointApp;

static void
point_app_free(gpointer p)
{
    PointApp *pa = p;

    g_clear_object(&pa->client);
    g_clear_object(&pa->shortcut);
    g_free(pa->trigger);
    g_free(pa->problem);
    g_free(pa);
}

static PointApp *
point_app(GApplication *app)
{
    return g_object_get_data(G_OBJECT(app), "clawt-point");
}

/* ── The bubble ──────────────────────────────────────────────────────── */

/* The bubble's title and size: gowl finds the window by the first and
   floats it at the second (clawt_point_gowl_keep_on_top_async()). */
#define BUBBLE_TITLE  "Point and Chat"
#define BUBBLE_WIDTH  520
#define BUBBLE_HEIGHT 600

typedef struct {
    PointApp           *pa;
    GtkWindow          *window;
    /* the daemon it was opened on, whichever one a window goes to next */
    ClawtClient        *client;
    ClawtPointSession  *session;
    ClawtPointMode      enter_mode;     /* what Enter sends */
    gchar              *requested;      /* --agent / the action's agent */
    gulong              event_handler;
    guint               scroll_idle;
    guint               draws;          /* which on_session_changed() draws */
    gboolean            closed;         /* its widgets are gone */
    GCancellable       *cancel;
    gboolean            filling_picker;

    GtkWidget          *picker;
    GtkWidget          *picker_face;    /* the recipient's face, beside the picker */
    GPtrArray          *picker_ids;
    GtkWidget          *chip_icon;
    GtkWidget          *chip_title;
    GtkWidget          *chip_detail;
    GtkWidget          *picture;
    GtkWidget          *picture_row;    /* the hint and "Mark up…" */
    GtkWidget          *picture_hint;
    GtkWidget          *refusal;
    ClawtPointContext  *context;        /* nullable; its markup is edited */
    ClawtPointMarkup   *captured;       /* the capture's marks, for Reset */
    GBytes             *base_rgba;      /* the picture as captured */
    gint                base_w;
    gint                base_h;
    GtkWindow          *editor;         /* the mark-up window, while open */
    GtkWidget          *conversation;
    GtkWidget          *scroller;
    GtkWidget          *spinner;
    GtkWidget          *status;
    GtkWidget          *entry;
    GtkWidget          *ask_button;
    GtkWidget          *work_button;
} Bubble;

/*
 * The bubble has been closed.  Nothing may draw into it from here on: a
 * message still being sent holds the session, whose last "changed" --
 * the cancelled send saying so -- used to arrive after all of this was
 * freed.
 */
static void
on_bubble_destroy(GtkWidget *widget, gpointer user_data)
{
    Bubble *b = user_data;

    (void)widget;

    if (b->closed)
        return;

    b->closed = TRUE;
    g_cancellable_cancel(b->cancel);
    g_clear_handle_id(&b->scroll_idle, g_source_remove);
    g_clear_signal_handler(&b->event_handler, b->client);
    if (b->session != NULL)
        g_signal_handlers_disconnect_by_data(b->session, b);
    if (b->client != NULL)
        clawt_gtk_client_release(b->pa->app, b->client);
}

static void
bubble_free(gpointer p)
{
    Bubble *b = p;

    on_bubble_destroy(NULL, b);
    g_clear_object(&b->cancel);
    g_clear_object(&b->session);
    g_clear_object(&b->client);
    g_clear_pointer(&b->picker_ids, g_ptr_array_unref);
    if (b->editor != NULL)
        gtk_window_destroy(b->editor);
    g_clear_pointer(&b->context, clawt_point_context_unref);
    g_clear_pointer(&b->captured, clawt_point_markup_unref);
    g_clear_pointer(&b->base_rgba, g_bytes_unref);
    g_free(b->requested);
    g_free(b);
}

/* An answer is the agent's markdown; drawn through the one converter
   every client uses, and as plain text when Pango will not take it
   (AGENTS.md: model output never reaches a markup parser unchecked). */
static GtkWidget *
turn_label(const gchar *text, gboolean from_user)
{
    GtkWidget *label = gtk_label_new(NULL);

    gtk_label_set_wrap(GTK_LABEL(label), TRUE);
    gtk_label_set_wrap_mode(GTK_LABEL(label), PANGO_WRAP_WORD_CHAR);
    gtk_label_set_xalign(GTK_LABEL(label), 0.0f);
    gtk_label_set_selectable(GTK_LABEL(label), TRUE);
    gtk_widget_add_css_class(label, from_user ? "clawt-point-question"
                                              : "clawt-point-answer");
    if (from_user) {
        gtk_label_set_text(GTK_LABEL(label), text);
        gtk_widget_add_css_class(label, "dim-label");
    } else {
        g_autofree gchar *markup = clawt_markdown_to_pango(text);

        if (markup != NULL &&
            pango_parse_markup(markup, -1, 0, NULL, NULL, NULL, NULL))
            gtk_label_set_markup(GTK_LABEL(label), markup);
        else
            gtk_label_set_text(GTK_LABEL(label), text);
    }
    return label;
}

static void
scroll_to_end(gpointer user_data)
{
    Bubble *b = user_data;
    GtkAdjustment *adj = gtk_scrolled_window_get_vadjustment(
        GTK_SCROLLED_WINDOW(b->scroller));

    b->scroll_idle = 0;
    gtk_adjustment_set_value(adj, gtk_adjustment_get_upper(adj));
}

/* The recipient's face at @size: its picture, else its generated face,
   else its initials -- through the one builder the sidebar and the
   transcript use, so the bubble draws the agent exactly as the chat
   does.  The face the daemon resolved is noted first, because a bubble
   opened by `clawtilla-gtk --point` has no sidebar that would have. */
static GtkWidget *
recipient_face(Bubble *b, gint size)
{
    ClawtPointSession *s = b->session;
    const gchar *agent = clawt_point_session_get_agent(s);
    const gchar *name = clawt_point_session_get_agent_name(s);

    if (agent == NULL || b->client == NULL)
        return NULL;
    clawt_gtk_face_note(agent, clawt_point_session_get_agent_face(s));
    return clawt_gtk_build_avatar(b->client, name, agent,
                                  clawt_point_session_get_agent_has_avatar(s),
                                  clawt_point_session_get_agent_color(s),
                                  size);
}

/* Before anything is said: the recipient's face and an invitation, so
   the bubble opens on somebody rather than on an empty box. */
static GtkWidget *
greeting(Bubble *b)
{
    GtkWidget *row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 12);
    GtkWidget *text = gtk_box_new(GTK_ORIENTATION_VERTICAL, 2);
    GtkWidget *title = gtk_label_new(NULL);
    GtkWidget *hint = gtk_label_new(
        b->enter_mode == CLAWT_POINT_MODE_ASK
            ? "Ask a question, or log it as a work item."
            : "Describe the work item, or ask a question.");
    GtkWidget *face = recipient_face(b, 48);
    g_autofree gchar *line = g_strdup_printf(
        "Hi! What would you like %s to look at?",
        clawt_point_session_get_agent_name(b->session) != NULL
            ? clawt_point_session_get_agent_name(b->session) : "the agent");

    gtk_widget_add_css_class(row, "clawt-point-greeting");
    gtk_widget_set_margin_top(row, 6);
    gtk_label_set_text(GTK_LABEL(title), line);
    gtk_label_set_wrap(GTK_LABEL(title), TRUE);
    gtk_label_set_xalign(GTK_LABEL(title), 0.0f);
    gtk_widget_add_css_class(title, "heading");
    gtk_label_set_wrap(GTK_LABEL(hint), TRUE);
    gtk_label_set_xalign(GTK_LABEL(hint), 0.0f);
    gtk_widget_add_css_class(hint, "dim-label");
    gtk_widget_set_valign(text, GTK_ALIGN_CENTER);
    gtk_widget_set_hexpand(text, TRUE);
    gtk_box_append(GTK_BOX(text), title);
    gtk_box_append(GTK_BOX(text), hint);
    if (face != NULL) {
        gtk_widget_set_valign(face, GTK_ALIGN_CENTER);
        gtk_box_append(GTK_BOX(row), face);
    }
    gtk_box_append(GTK_BOX(row), text);
    return row;
}

/* One of the agent's answers, with its face beside it as in the chat. */
static GtkWidget *
answer_row(Bubble *b, const gchar *text)
{
    GtkWidget *row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 10);
    GtkWidget *face = recipient_face(b, 32);
    GtkWidget *label = turn_label(text, FALSE);

    if (face != NULL) {
        gtk_widget_set_valign(face, GTK_ALIGN_START);
        gtk_box_append(GTK_BOX(row), face);
    }
    gtk_widget_set_hexpand(label, TRUE);
    gtk_box_append(GTK_BOX(row), label);
    return row;
}

/*
 * Puts @child into @box, unless the drawing it was built for is over.
 *
 * The first look at a face asks the daemon for the picture and waits
 * with the bubble alive, so it may have been closed by then, or drawn
 * again for something newer.  Then @child is dropped.
 *
 * Returns: %TRUE while drawing @draw is still the one to finish
 */
static gboolean
append_drawn(Bubble *b, guint draw, GtkWidget *box, GtkWidget *child)
{
    if (b->closed || draw != b->draws) {
        if (child != NULL)
            g_object_unref(g_object_ref_sink(child));
        return FALSE;
    }

    if (child != NULL)
        gtk_box_append(GTK_BOX(box), child);
    return TRUE;
}

/* Everything the session draws, from the session. */
static void
on_session_changed(ClawtPointSession *session, gpointer user_data)
{
    Bubble *b = user_data;
    ClawtPointSessionState state = clawt_point_session_get_state(session);
    const gchar *status = clawt_point_session_get_status(session);
    g_autoptr(GtkWindow) window = g_object_ref(b->window);
    GtkWidget *child;
    guint draw = ++b->draws;
    guint i;
    gboolean busy;

    /* The face beside the picker follows the recipient. */
    while ((child = gtk_widget_get_first_child(b->picker_face)) != NULL)
        gtk_box_remove(GTK_BOX(b->picker_face), child);
    if (!append_drawn(b, draw, b->picker_face, recipient_face(b, 24)))
        return;
    while ((child = gtk_widget_get_first_child(b->conversation)) != NULL)
        gtk_box_remove(GTK_BOX(b->conversation), child);
    if (clawt_point_session_get_turn_count(session) == 0 &&
        !append_drawn(b, draw, b->conversation, greeting(b)))
        return;
    for (i = 0; i < clawt_point_session_get_turn_count(session); i++) {
        gboolean from_user = FALSE;
        const gchar *text = clawt_point_session_get_turn(session, i,
                                                         &from_user);

        if (!append_drawn(b, draw, b->conversation,
                          from_user ? turn_label(text, TRUE)
                                    : answer_row(b, text)))
            return;
    }

    /* read again: a wait above may have seen it move on */
    state = clawt_point_session_get_state(session);
    status = clawt_point_session_get_status(session);

    busy = state == CLAWT_POINT_SESSION_SENDING ||
           state == CLAWT_POINT_SESSION_WAITING;
    gtk_widget_set_visible(b->spinner, busy);
    gtk_spinner_set_spinning(GTK_SPINNER(b->spinner), busy);
    gtk_label_set_text(GTK_LABEL(b->status), status != NULL ? status : "");
    gtk_widget_set_visible(b->status, status != NULL);
    if (state == CLAWT_POINT_SESSION_FAILED)
        gtk_widget_add_css_class(b->status, "error");
    else
        gtk_widget_remove_css_class(b->status, "error");
    gtk_widget_set_sensitive(b->ask_button,
                             state != CLAWT_POINT_SESSION_SENDING);
    gtk_widget_set_sensitive(b->work_button,
                             state != CLAWT_POINT_SESSION_SENDING);
    if (b->scroll_idle == 0)
        b->scroll_idle = g_idle_add_once(scroll_to_end, b);
}

static void
on_client_event(ClawtClient *client, ClawtEvent *event, gpointer user_data)
{
    Bubble *b = user_data;

    (void)client;
    clawt_point_session_handle_event(b->session, event);
}

/* ── Sending ─────────────────────────────────────────────────────────── */

/* What one send took out of the entry it was typed in. */
typedef struct {
    Bubble *bubble;     /* gone once the send reports it was cancelled */
    gchar  *text;
} BubbleSend;

static void
on_sent(GObject *source, GAsyncResult *res, gpointer user_data)
{
    BubbleSend *sent = user_data;
    g_autoptr(GError) error = NULL;

    /*
     * The session puts a failure in its status line, and the words go
     * back in the entry to be sent again -- unless something has been
     * typed there since.  Cancelled is the bubble closing.
     */
    if (!clawt_point_session_send_finish(CLAWT_POINT_SESSION(source), res,
                                         &error) &&
        !g_error_matches(error, G_IO_ERROR, G_IO_ERROR_CANCELLED) &&
        *gtk_editable_get_text(GTK_EDITABLE(sent->bubble->entry)) == '\0')
        gtk_editable_set_text(GTK_EDITABLE(sent->bubble->entry), sent->text);
    g_free(sent->text);
    g_free(sent);
}

static void
bubble_send(Bubble *b, ClawtPointMode mode)
{
    g_autoptr(GtkWindow) window = g_object_ref(b->window);
    const gchar *text = gtk_editable_get_text(GTK_EDITABLE(b->entry));
    BubbleSend *sent = g_new0(BubbleSend, 1);

    sent->bubble = b;
    sent->text = g_strdup(text);
    clawt_point_session_send_async(b->session, mode, text, b->cancel,
                                   on_sent, sent);
    if (!b->closed)
        gtk_editable_set_text(GTK_EDITABLE(b->entry), "");
}

static void
on_ask_clicked(GtkButton *button, gpointer user_data)
{
    (void)button;
    bubble_send(user_data, CLAWT_POINT_MODE_ASK);
}

static void
on_work_clicked(GtkButton *button, gpointer user_data)
{
    (void)button;
    bubble_send(user_data, CLAWT_POINT_MODE_WORK);
}

/* Enter sends with the bubble's mode, Ctrl+Enter with the other: Enter
   asks and Ctrl+Enter logs a work item, unless `clawtilla point --work`
   opened it the other way round. */
static gboolean
on_entry_key(GtkEventControllerKey *controller, guint keyval, guint keycode,
             GdkModifierType state, gpointer user_data)
{
    Bubble *b = user_data;
    gboolean ctrl = (state & GDK_CONTROL_MASK) != 0;

    (void)controller; (void)keycode;
    if (keyval != GDK_KEY_Return && keyval != GDK_KEY_KP_Enter &&
        keyval != GDK_KEY_ISO_Enter)
        return FALSE;
    if (ctrl)
        bubble_send(b, b->enter_mode == CLAWT_POINT_MODE_ASK
                       ? CLAWT_POINT_MODE_WORK : CLAWT_POINT_MODE_ASK);
    else
        bubble_send(b, b->enter_mode);
    return TRUE;
}

/* ── The picker ──────────────────────────────────────────────────────── */

static void
on_picker_selected(GObject *object, GParamSpec *pspec, gpointer user_data)
{
    Bubble *b = user_data;
    guint i = gtk_drop_down_get_selected(GTK_DROP_DOWN(object));

    (void)pspec;
    if (b->filling_picker || i >= b->picker_ids->len)
        return;
    clawt_point_session_set_agent(b->session,
                                  g_ptr_array_index(b->picker_ids, i));
}

/* The fleet into the picker: the agents a message can reach, in the
   sidebar's order, with the chosen one selected. */
static void
fill_picker(Bubble *b)
{
    JsonArray *agents = clawt_point_session_get_agents(b->session);
    const gchar *current = clawt_point_session_get_agent(b->session);
    g_autoptr(GtkStringList) names = gtk_string_list_new(NULL);
    guint selected = GTK_INVALID_LIST_POSITION;
    guint i;

    g_ptr_array_set_size(b->picker_ids, 0);
    for (i = 0; agents != NULL && i < json_array_get_length(agents); i++) {
        JsonObject *o = json_array_get_object_element(agents, i);
        const gchar *id;

        if (o == NULL)
            continue;
        id = clawt_json_string(o, "id", NULL);
        /* exactly the resolver's rule for "can be messaged" */
        {
            g_autoptr(JsonArray) single = json_array_new();
            g_autofree gchar *ok = NULL;

            json_array_add_element(single,
                                   json_node_copy(json_array_get_element(
                                       agents, i)));
            ok = clawt_point_resolve_target(single, NULL, NULL);
            if (ok == NULL)
                continue;
        }
        if (g_strcmp0(id, current) == 0)
            selected = b->picker_ids->len;
        g_ptr_array_add(b->picker_ids, g_strdup(id));
        gtk_string_list_append(names, clawt_json_string(o, "name", id));
    }
    b->filling_picker = TRUE;
    gtk_drop_down_set_model(GTK_DROP_DOWN(b->picker), G_LIST_MODEL(names));
    if (selected != GTK_INVALID_LIST_POSITION)
        gtk_drop_down_set_selected(GTK_DROP_DOWN(b->picker), selected);
    b->filling_picker = FALSE;
}

static void
on_agents(GObject *source, GAsyncResult *res, gpointer user_data)
{
    Bubble *b = user_data;
    g_autoptr(GtkWindow) window = NULL;
    g_autoptr(JsonNode) reply = NULL;
    g_autoptr(GError) error = NULL;
    JsonObject *o;

    reply = clawt_client_request_finish(CLAWT_CLIENT(source), res, &error);
    /* the client says CLAWT_ERROR_CANCELLED; the bubble went with it */
    if (g_error_matches(error, CLAWT_ERROR, CLAWT_ERROR_CANCELLED) ||
        g_error_matches(error, G_IO_ERROR, G_IO_ERROR_CANCELLED))
        return;
    if (reply == NULL) {
        gtk_label_set_text(GTK_LABEL(b->status), error != NULL
                           ? error->message : "the daemon did not answer");
        gtk_widget_set_visible(b->status, TRUE);
        return;
    }
    o = json_node_get_object(reply);
    /* each of these draws, and the first drawing waits for a face */
    window = g_object_ref(b->window);
    clawt_point_session_set_agents(
        b->session,
        json_object_has_member(o, "agents")
            ? json_object_get_array_member(o, "agents") : NULL,
        clawt_json_string(o, "chief_of_staff", NULL));
    if (!b->closed && b->requested != NULL)
        clawt_point_session_set_agent(b->session, b->requested);
    if (!b->closed)
        fill_picker(b);
}

/* ── Opening the full chat ───────────────────────────────────────────── */

static void
on_open_full(GtkButton *button, gpointer user_data)
{
    Bubble *b = user_data;
    GtkApplication *app = b->pa->app;
    /* opening the chat waits for it, and the bubble may be closed then */
    g_autoptr(GtkWindow) bubble = g_object_ref(b->window);
    g_autofree gchar *agent =
        g_strdup(clawt_point_session_get_agent(b->session));
    ClawtWindow *window = clawt_window_get_active(app);

    (void)button;
    if (window == NULL) {
        g_application_activate(G_APPLICATION(app));
        window = clawt_window_get_active(app);
    }
    if (window != NULL && agent != NULL) {
        clawt_window_open_target(window, agent);
        if (!clawt_window_is_closing(window))
            gtk_window_present(GTK_WINDOW(window));
    }
    if (!b->closed)
        gtk_window_close(bubble);
}

/* ── Building it ─────────────────────────────────────────────────────── */

/* The application's icon, from its desktop file when there is one. */
static GIcon *
icon_for(const gchar *app_id)
{
    g_autofree gchar *desktop = NULL;
    g_autoptr(GDesktopAppInfo) info = NULL;
    GIcon *icon;

    if (app_id == NULL)
        return NULL;
    desktop = g_str_has_suffix(app_id, ".desktop") ? g_strdup(app_id)
                                                   : g_strconcat(app_id,
                                                                 ".desktop",
                                                                 NULL);
    info = g_desktop_app_info_new(desktop);
    if (info == NULL)
        return NULL;
    icon = g_app_info_get_icon(G_APP_INFO(info));
    return icon != NULL ? g_object_ref(icon) : NULL;
}

/* The chip: what was pointed at, in a line and a picture. */
static void bubble_show_picture(Bubble *b);

static void
fill_chip(Bubble *b, ClawtPointContext *ctx, const GError *refused)
{
    g_autoptr(GIcon) icon = NULL;
    g_autofree gchar *detail = NULL;
    const gchar *app = ctx != NULL ? clawt_point_context_get_app_id(ctx)
                                   : NULL;
    const gchar *title = ctx != NULL
        ? clawt_point_context_get_window_title(ctx) : NULL;

    if (refused != NULL) {
        gtk_label_set_text(GTK_LABEL(b->chip_title), "Nothing was captured");
        gtk_label_set_text(GTK_LABEL(b->refusal), refused->message);
        gtk_widget_set_visible(b->refusal, TRUE);
        gtk_image_set_from_icon_name(GTK_IMAGE(b->chip_icon),
                                     "action-unavailable-symbolic");
        gtk_widget_set_visible(b->chip_detail, FALSE);
        return;
    }

    icon = icon_for(app);
    if (icon != NULL)
        gtk_image_set_from_gicon(GTK_IMAGE(b->chip_icon), icon);
    else
        gtk_image_set_from_icon_name(GTK_IMAGE(b->chip_icon),
                                     "applications-system-symbolic");

    gtk_label_set_text(GTK_LABEL(b->chip_title),
                       title != NULL ? title
                       : app != NULL ? app : "What you pointed at");
    /* The selection quoted, and on GNOME which app was focused too:
       one rule for both clients (clawt_point_context_chip_detail()). */
    detail = clawt_point_context_chip_detail(ctx);
    gtk_label_set_text(GTK_LABEL(b->chip_detail),
                       detail != NULL ? detail : "");
    gtk_widget_set_visible(b->chip_detail, detail != NULL);

    bubble_show_picture(b);
}

/* ── The picture and its marks ───────────────────────────────────────── */

/* The marked picture as a texture: drawn by the library's renderer, the
   one the sent picture is made with, so the preview cannot disagree
   with what the agent gets. */
static GdkTexture *
marked_texture(GBytes *rgba, gint width, gint height,
               ClawtPointMarkup *markup)
{
    g_autoptr(GBytes) marked = NULL;

    if (rgba == NULL)
        return NULL;
    marked = markup != NULL
        ? clawt_point_markup_render(markup, rgba, width, height)
        : g_bytes_ref(rgba);
    return gdk_memory_texture_new(width, height, GDK_MEMORY_R8G8B8A8,
                                  marked, (gsize)width * 4);
}

/* The bubble's picture, with the context's marks on it. */
static void
bubble_show_picture(Bubble *b)
{
    g_autoptr(GdkTexture) texture = NULL;

    texture = marked_texture(b->base_rgba, b->base_w, b->base_h,
                             b->context != NULL
                             ? clawt_point_context_get_markup(b->context)
                             : NULL);
    gtk_widget_set_visible(b->picture, texture != NULL);
    gtk_widget_set_visible(b->picture_row, texture != NULL);
    if (texture != NULL) {
        g_autofree gchar *hint = clawt_point_markup_hint(
            b->context != NULL ? clawt_point_context_get_markup(b->context)
                               : NULL);

        gtk_picture_set_paintable(GTK_PICTURE(b->picture),
                                  GDK_PAINTABLE(texture));
        gtk_label_set_text(GTK_LABEL(b->picture_hint), hint);
        gtk_widget_set_tooltip_text(b->picture_hint, hint);
    }
}

#define EDITOR_TITLE "Mark up the picture"

/* The mark-up window: a copy of the marks, edited, and given back to
   the context only on Done. */
typedef struct {
    Bubble             *b;
    GtkWindow          *window;
    GtkWidget          *canvas;
    ClawtPointMarkup   *work;
    ClawtPointMarkKind  tool;
    guint32             color;
    gint                active;         /* the mark being drawn or moved */
    gboolean            moving;
    gdouble             start_x;        /* the drag's start, picture pixels */
    gdouble             start_y;
    gdouble             last_x;
    gdouble             last_y;
    GtkWidget          *tool_buttons[4];  /* by ClawtPointMarkKind */
    GPtrArray          *color_buttons;    /* in the library's order */
    GCancellable       *cancel;
} Editor;

static void
editor_free(gpointer p)
{
    Editor *e = p;

    g_cancellable_cancel(e->cancel);
    g_clear_object(&e->cancel);
    if (e->b->editor == e->window)
        e->b->editor = NULL;
    g_ptr_array_unref(e->color_buttons);
    clawt_point_markup_unref(e->work);
    g_free(e);
}

static void
editor_redraw(Editor *e)
{
    g_autoptr(GdkTexture) texture = marked_texture(
        e->b->base_rgba, e->b->base_w, e->b->base_h, e->work);

    gtk_picture_set_paintable(GTK_PICTURE(e->canvas),
                              GDK_PAINTABLE(texture));
}

/*
 * A point on the canvas in the picture's own pixels.  The picture is
 * drawn contained -- scaled to fit, centred -- so the scale and the
 * margins come from the canvas's size; *scale is how many canvas pixels
 * one picture pixel is, for turning a few screen pixels of slop into
 * picture pixels.
 */
static void
editor_to_picture(Editor *e, gdouble wx, gdouble wy,
                  gdouble *px, gdouble *py, gdouble *scale)
{
    gdouble ww = (gdouble)gtk_widget_get_width(e->canvas);
    gdouble wh = (gdouble)gtk_widget_get_height(e->canvas);
    gdouble s = MIN(ww / (gdouble)e->b->base_w, wh / (gdouble)e->b->base_h);

    if (s <= 0.0)
        s = 1.0;
    *px = (wx - (ww - e->b->base_w * s) / 2.0) / s;
    *py = (wy - (wh - e->b->base_h * s) / 2.0) / s;
    if (scale != NULL)
        *scale = s;
}

static void
on_canvas_drag_begin(GtkGestureDrag *gesture, gdouble wx, gdouble wy,
                     gpointer user_data)
{
    Editor *e = user_data;
    gdouble x;
    gdouble y;
    gdouble s;
    gint hit;

    (void)gesture;
    editor_to_picture(e, wx, wy, &x, &y, &s);
    e->start_x = e->last_x = x;
    e->start_y = e->last_y = y;
    e->active = -1;
    e->moving = FALSE;

    /*
     * The ring tool moves things: a press on a mark picks it up, and a
     * press anywhere else puts the ring there -- "this is what I meant"
     * is one click.  The drawing tools always start a new mark.
     */
    if (e->tool == CLAWT_POINT_MARK_POINTER) {
        hit = clawt_point_markup_hit(e->work, x, y, 6.0 / s);
        if (hit < 0) {
            gint ring = clawt_point_markup_find(e->work,
                                                CLAWT_POINT_MARK_POINTER);

            if (ring >= 0) {
                gdouble cx;
                gdouble cy;

                clawt_point_markup_get_point(e->work, (guint)ring, 0,
                                             &cx, &cy);
                clawt_point_markup_move(e->work, (guint)ring, x - cx,
                                        y - cy);
                hit = ring;
            } else {
                hit = clawt_point_markup_add(e->work,
                                             CLAWT_POINT_MARK_POINTER,
                                             clawt_point_markup_color_nth(
                                                 0, NULL), x, y);
            }
        }
        e->active = hit;
        e->moving = hit >= 0;
    } else {
        e->active = clawt_point_markup_add(e->work, e->tool, e->color, x, y);
    }
    editor_redraw(e);
}

static void
on_canvas_drag_update(GtkGestureDrag *gesture, gdouble dx, gdouble dy,
                      gpointer user_data)
{
    Editor *e = user_data;
    gdouble sx;
    gdouble sy;
    gdouble x;
    gdouble y;

    if (e->active < 0)
        return;
    gtk_gesture_drag_get_start_point(gesture, &sx, &sy);
    editor_to_picture(e, sx + dx, sy + dy, &x, &y, NULL);
    if (e->moving)
        clawt_point_markup_move(e->work, (guint)e->active, x - e->last_x,
                                y - e->last_y);
    else
        clawt_point_markup_extend(e->work, (guint)e->active, x, y);
    e->last_x = x;
    e->last_y = y;
    editor_redraw(e);
}

static void
on_canvas_drag_end(GtkGestureDrag *gesture, gdouble dx, gdouble dy,
                   gpointer user_data)
{
    Editor *e = user_data;
    ClawtPointMarkKind kind;

    (void)gesture; (void)dx; (void)dy;
    if (e->active < 0 || e->moving) {
        e->active = -1;
        return;
    }
    /* An arrow or a box that is a click, not a drag, is a slip: it
       would draw as a blot nobody meant. */
    kind = clawt_point_markup_get_kind(e->work, (guint)e->active);
    if ((kind == CLAWT_POINT_MARK_ARROW || kind == CLAWT_POINT_MARK_BOX) &&
        fabs(e->last_x - e->start_x) < 3.0 &&
        fabs(e->last_y - e->start_y) < 3.0) {
        clawt_point_markup_remove(e->work, (guint)e->active);
        editor_redraw(e);
    }
    e->active = -1;
}

/* A right click takes the mark under it away. */
static void
on_canvas_right_click(GtkGestureClick *gesture, gint n_press, gdouble wx,
                      gdouble wy, gpointer user_data)
{
    Editor *e = user_data;
    gdouble x;
    gdouble y;
    gdouble s;
    gint hit;

    (void)gesture; (void)n_press;
    editor_to_picture(e, wx, wy, &x, &y, &s);
    hit = clawt_point_markup_hit(e->work, x, y, 6.0 / s);
    if (hit >= 0) {
        clawt_point_markup_remove(e->work, (guint)hit);
        editor_redraw(e);
    }
}

static void
on_tool_toggled(GtkToggleButton *button, gpointer user_data)
{
    Editor *e = user_data;

    if (gtk_toggle_button_get_active(button))
        e->tool = (ClawtPointMarkKind)GPOINTER_TO_INT(
            g_object_get_data(G_OBJECT(button), "clawt-mark-kind"));
}

static void
on_color_toggled(GtkToggleButton *button, gpointer user_data)
{
    Editor *e = user_data;

    if (gtk_toggle_button_get_active(button))
        e->color = GPOINTER_TO_UINT(
            g_object_get_data(G_OBJECT(button), "clawt-mark-color"));
}

/* A colour button's face: a filled circle in its colour, edged so white
   shows on a light theme. */
static void
draw_swatch(GtkDrawingArea *area, cairo_t *cr, gint width, gint height,
            gpointer user_data)
{
    guint32 rgba = GPOINTER_TO_UINT(user_data);
    gdouble r = MIN(width, height) / 2.0 - 1.5;

    (void)area;
    cairo_arc(cr, width / 2.0, height / 2.0, r, 0.0, 2.0 * G_PI);
    cairo_set_source_rgba(cr, ((rgba >> 24) & 0xff) / 255.0,
                          ((rgba >> 16) & 0xff) / 255.0,
                          ((rgba >> 8) & 0xff) / 255.0, 1.0);
    cairo_fill_preserve(cr);
    cairo_set_source_rgba(cr, 0.0, 0.0, 0.0, 0.45);
    cairo_set_line_width(cr, 1.0);
    cairo_stroke(cr);
}

static void
on_editor_undo(GtkButton *button, gpointer user_data)
{
    Editor *e = user_data;

    (void)button;
    if (clawt_point_markup_undo(e->work))
        editor_redraw(e);
}

static void
on_editor_clear(GtkButton *button, gpointer user_data)
{
    Editor *e = user_data;

    (void)button;
    clawt_point_markup_clear(e->work);
    editor_redraw(e);
}

/* Back to the capture's own ring, as the picture first came. */
static void
on_editor_reset(GtkButton *button, gpointer user_data)
{
    Editor *e = user_data;

    (void)button;
    clawt_point_markup_unref(e->work);
    e->work = e->b->captured != NULL
        ? clawt_point_markup_copy(e->b->captured)
        : clawt_point_markup_new();
    editor_redraw(e);
}

static void
on_editor_done(GtkButton *button, gpointer user_data)
{
    Editor *e = user_data;
    Bubble *b = e->b;

    (void)button;
    if (b->context != NULL)
        clawt_point_context_set_markup(b->context, e->work);
    bubble_show_picture(b);
    gtk_window_destroy(e->window);
    if (b->window != NULL)
        gtk_widget_grab_focus(b->entry);
}

static void
on_editor_cancel(GtkButton *button, gpointer user_data)
{
    Editor *e = user_data;

    (void)button;
    gtk_window_destroy(e->window);
}

static gboolean
on_editor_key(GtkEventControllerKey *controller, guint keyval, guint keycode,
              GdkModifierType state, gpointer user_data)
{
    Editor *e = user_data;

    (void)controller; (void)keycode;
    if ((state & GDK_CONTROL_MASK) != 0 && (keyval == GDK_KEY_z ||
                                            keyval == GDK_KEY_Z)) {
        on_editor_undo(NULL, e);
        return TRUE;
    }
    if (keyval == GDK_KEY_Escape) {
        gtk_window_destroy(e->window);
        return TRUE;
    }
    if (keyval == GDK_KEY_Return || keyval == GDK_KEY_KP_Enter) {
        on_editor_done(NULL, e);
        return TRUE;
    }
    if ((state & (GDK_CONTROL_MASK | GDK_ALT_MASK | GDK_SUPER_MASK)) != 0)
        return FALSE;

    /* A letter for each tool and a digit for each colour, as the
       buttons' tooltips say: marking up with the hand on the pointer. */
    {
        gint tool = -1;
        guint digit;

        switch (gdk_keyval_to_lower(keyval)) {
        case GDK_KEY_r: tool = CLAWT_POINT_MARK_POINTER; break;
        case GDK_KEY_p: tool = CLAWT_POINT_MARK_PEN; break;
        case GDK_KEY_a: tool = CLAWT_POINT_MARK_ARROW; break;
        case GDK_KEY_b: tool = CLAWT_POINT_MARK_BOX; break;
        default: break;
        }
        if (tool >= 0) {
            gtk_toggle_button_set_active(
                GTK_TOGGLE_BUTTON(e->tool_buttons[tool]), TRUE);
            return TRUE;
        }
        digit = gdk_keyval_to_unicode(keyval);
        if (digit >= '1' && digit <= '9' &&
            digit - '1' < e->color_buttons->len) {
            gtk_toggle_button_set_active(
                GTK_TOGGLE_BUTTON(g_ptr_array_index(e->color_buttons,
                                                    digit - '1')), TRUE);
            return TRUE;
        }
    }
    return FALSE;
}

static GtkWidget *
tool_button(Editor *e, GtkWidget *group, const gchar *label,
            const gchar *tooltip, ClawtPointMarkKind kind)
{
    GtkWidget *button = gtk_toggle_button_new_with_label(label);

    gtk_widget_set_tooltip_text(button, tooltip);
    g_object_set_data(G_OBJECT(button), "clawt-mark-kind",
                      GINT_TO_POINTER((gint)kind));
    if (group != NULL)
        gtk_toggle_button_set_group(GTK_TOGGLE_BUTTON(button),
                                    GTK_TOGGLE_BUTTON(group));
    g_signal_connect(button, "toggled", G_CALLBACK(on_tool_toggled), e);
    return button;
}

/* The answer from gowl about the editor; as for the bubble, no gowl is
   the ordinary case. */
static void
on_editor_kept_on_top(GObject *source, GAsyncResult *res, gpointer data)
{
    g_autoptr(GError) error = NULL;

    (void)source; (void)data;
    if (!clawt_point_gowl_keep_on_top_finish(res, &error) &&
        !g_error_matches(error, CLAWT_ERROR, CLAWT_ERROR_NOT_CONNECTED) &&
        !g_error_matches(error, G_IO_ERROR, G_IO_ERROR_CANCELLED))
        g_warning("Point and Chat: could not keep the mark-up window on "
                  "top: %s", error->message);
}

/**
 * clawt_gtk_point_markup_open:
 * @b: the bubble whose picture is marked up
 *
 * Opens the mark-up window over the bubble: the picture large, the ring
 * to drag onto what was meant, a pen, an arrow and a box in the
 * library's colours, undo, clear and reset.  Done gives the marks to
 * the context, which the sent picture is drawn from.
 */
static void
clawt_gtk_point_markup_open(Bubble *b)
{
    Editor *e;
    GtkWidget *window;
    GtkWidget *view;
    GtkWidget *header;
    GtkWidget *cancel;
    GtkWidget *done;
    GtkWidget *box;
    GtkWidget *tools;
    GtkWidget *ring;
    GtkWidget *first_color = NULL;
    GtkWidget *undo;
    GtkWidget *clear;
    GtkWidget *reset;
    GtkWidget *hint;
    GtkGesture *drag;
    GtkGesture *right;
    GtkEventController *keys;
    ClawtPointMarkup *current;
    gint width;
    gint height;
    guint i;

    if (b->base_rgba == NULL || b->context == NULL)
        return;
    if (b->editor != NULL) {
        gtk_window_present(b->editor);
        return;
    }

    e = g_new0(Editor, 1);
    e->b = b;
    e->cancel = g_cancellable_new();
    e->active = -1;
    e->tool = CLAWT_POINT_MARK_POINTER;
    e->color = clawt_point_markup_color_nth(0, NULL);
    current = clawt_point_context_get_markup(b->context);
    e->work = current != NULL ? clawt_point_markup_copy(current)
                              : clawt_point_markup_new();

    window = adw_window_new();
    e->window = GTK_WINDOW(window);
    b->editor = e->window;
    gtk_window_set_title(e->window, EDITOR_TITLE);
    gtk_window_set_transient_for(e->window, b->window);
    gtk_window_set_modal(e->window, TRUE);
    gtk_window_set_application(e->window, b->pa->app);
    g_object_set_data_full(G_OBJECT(window), "clawt-point-editor", e,
                           editor_free);

    /* The picture at its own size where it fits, scaled down where it
       does not: room for the tools and the header around it. */
    width = MIN(MAX(b->base_w, 480), 1100) + 32;
    height = MIN(b->base_h, 760) + 170;
    gtk_window_set_default_size(e->window, width, height);

    view = adw_toolbar_view_new();
    header = adw_header_bar_new();
    adw_header_bar_set_show_end_title_buttons(ADW_HEADER_BAR(header), FALSE);
    adw_header_bar_set_show_start_title_buttons(ADW_HEADER_BAR(header),
                                                FALSE);
    cancel = gtk_button_new_with_label("Cancel");
    g_signal_connect(cancel, "clicked", G_CALLBACK(on_editor_cancel), e);
    done = gtk_button_new_with_label("Done");
    gtk_widget_add_css_class(done, "suggested-action");
    g_signal_connect(done, "clicked", G_CALLBACK(on_editor_done), e);
    adw_header_bar_pack_start(ADW_HEADER_BAR(header), cancel);
    adw_header_bar_pack_end(ADW_HEADER_BAR(header), done);
    adw_toolbar_view_add_top_bar(ADW_TOOLBAR_VIEW(view), header);

    box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 8);
    gtk_widget_set_margin_start(box, 12);
    gtk_widget_set_margin_end(box, 12);
    gtk_widget_set_margin_bottom(box, 12);

    /* The tools: what a press does, then the colour, then the undoing. */
    tools = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);
    e->color_buttons = g_ptr_array_new();
    ring = tool_button(e, NULL, "Ring",
                       "Click what you mean to put the ring there, or drag "
                       "any mark to move it (R)", CLAWT_POINT_MARK_POINTER);
    gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(ring), TRUE);
    e->tool_buttons[CLAWT_POINT_MARK_POINTER] = ring;
    e->tool_buttons[CLAWT_POINT_MARK_PEN] =
        tool_button(e, ring, "Pen", "Draw freehand (P)",
                    CLAWT_POINT_MARK_PEN);
    e->tool_buttons[CLAWT_POINT_MARK_ARROW] =
        tool_button(e, ring, "Arrow", "Drag from the tail to the point (A)",
                    CLAWT_POINT_MARK_ARROW);
    e->tool_buttons[CLAWT_POINT_MARK_BOX] =
        tool_button(e, ring, "Box", "Drag a rectangle (B)",
                    CLAWT_POINT_MARK_BOX);
    for (i = 0; i < G_N_ELEMENTS(e->tool_buttons); i++)
        gtk_box_append(GTK_BOX(tools), e->tool_buttons[i]);
    gtk_box_append(GTK_BOX(tools),
                   gtk_separator_new(GTK_ORIENTATION_VERTICAL));
    for (i = 0; i < clawt_point_markup_color_count(); i++) {
        const gchar *name = NULL;
        guint32 rgba = clawt_point_markup_color_nth(i, &name);
        GtkWidget *button = gtk_toggle_button_new();
        GtkWidget *swatch = gtk_drawing_area_new();
        g_autofree gchar *tip = g_strdup_printf("%s (%u)", name, i + 1);

        gtk_drawing_area_set_content_width(GTK_DRAWING_AREA(swatch), 18);
        gtk_drawing_area_set_content_height(GTK_DRAWING_AREA(swatch), 18);
        gtk_drawing_area_set_draw_func(GTK_DRAWING_AREA(swatch), draw_swatch,
                                       GUINT_TO_POINTER(rgba), NULL);
        gtk_button_set_child(GTK_BUTTON(button), swatch);
        gtk_widget_set_tooltip_text(button, tip);
        g_ptr_array_add(e->color_buttons, button);
        gtk_widget_add_css_class(button, "flat");
        g_object_set_data(G_OBJECT(button), "clawt-mark-color",
                          GUINT_TO_POINTER(rgba));
        if (first_color == NULL) {
            first_color = button;
            gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(button), TRUE);
        } else {
            gtk_toggle_button_set_group(GTK_TOGGLE_BUTTON(button),
                                        GTK_TOGGLE_BUTTON(first_color));
        }
        g_signal_connect(button, "toggled", G_CALLBACK(on_color_toggled), e);
        gtk_box_append(GTK_BOX(tools), button);
    }
    hint = gtk_label_new(NULL);
    gtk_widget_set_hexpand(hint, TRUE);
    gtk_box_append(GTK_BOX(tools), hint);
    undo = gtk_button_new_from_icon_name("edit-undo-symbolic");
    gtk_widget_set_tooltip_text(undo, "Undo the last mark (Ctrl+Z)");
    g_signal_connect(undo, "clicked", G_CALLBACK(on_editor_undo), e);
    reset = gtk_button_new_with_label("Reset");
    gtk_widget_set_tooltip_text(reset, "Back to the ring where the pointer "
                                       "was, and nothing else");
    g_signal_connect(reset, "clicked", G_CALLBACK(on_editor_reset), e);
    clear = gtk_button_new_with_label("Clear");
    gtk_widget_set_tooltip_text(clear, "Take every mark away, the ring "
                                       "too");
    g_signal_connect(clear, "clicked", G_CALLBACK(on_editor_clear), e);
    gtk_box_append(GTK_BOX(tools), undo);
    gtk_box_append(GTK_BOX(tools), reset);
    gtk_box_append(GTK_BOX(tools), clear);
    gtk_box_append(GTK_BOX(box), tools);

    /* The canvas: the picture, contained, taking every press. */
    e->canvas = gtk_picture_new();
    gtk_picture_set_content_fit(GTK_PICTURE(e->canvas),
                                GTK_CONTENT_FIT_CONTAIN);
    gtk_picture_set_can_shrink(GTK_PICTURE(e->canvas), TRUE);
    gtk_widget_set_vexpand(e->canvas, TRUE);
    gtk_widget_set_hexpand(e->canvas, TRUE);
    gtk_widget_set_cursor_from_name(e->canvas, "crosshair");
    gtk_widget_add_css_class(e->canvas, "clawt-point-canvas");
    drag = gtk_gesture_drag_new();
    gtk_gesture_single_set_button(GTK_GESTURE_SINGLE(drag), GDK_BUTTON_PRIMARY);
    g_signal_connect(drag, "drag-begin", G_CALLBACK(on_canvas_drag_begin), e);
    g_signal_connect(drag, "drag-update", G_CALLBACK(on_canvas_drag_update),
                     e);
    g_signal_connect(drag, "drag-end", G_CALLBACK(on_canvas_drag_end), e);
    gtk_widget_add_controller(e->canvas, GTK_EVENT_CONTROLLER(drag));
    right = gtk_gesture_click_new();
    gtk_gesture_single_set_button(GTK_GESTURE_SINGLE(right),
                                  GDK_BUTTON_SECONDARY);
    g_signal_connect(right, "pressed", G_CALLBACK(on_canvas_right_click), e);
    gtk_widget_add_controller(e->canvas, GTK_EVENT_CONTROLLER(right));
    gtk_box_append(GTK_BOX(box), e->canvas);

    hint = gtk_label_new("Click or drag the ring onto what you mean, or "
                         "draw your own marks.  Right-click a mark to "
                         "remove it.  Enter is Done, Escape cancels.");
    gtk_widget_add_css_class(hint, "dim-label");
    gtk_widget_add_css_class(hint, "caption");
    gtk_label_set_wrap(GTK_LABEL(hint), TRUE);
    gtk_label_set_xalign(GTK_LABEL(hint), 0.0f);
    gtk_box_append(GTK_BOX(box), hint);

    /* Before any button: with the focus on Reset, Enter activated Reset
       again instead of Done.  Nothing here takes text, so the window's
       keys are all the editor's. */
    keys = gtk_event_controller_key_new();
    gtk_event_controller_set_propagation_phase(keys, GTK_PHASE_CAPTURE);
    g_signal_connect(keys, "key-pressed", G_CALLBACK(on_editor_key), e);
    gtk_widget_add_controller(window, keys);

    adw_toolbar_view_set_content(ADW_TOOLBAR_VIEW(view), box);
    adw_window_set_content(ADW_WINDOW(window), view);
    editor_redraw(e);
    gtk_window_present(e->window);
    /* Over everything under gowl, as the bubble is: a mark-up window
       that sank behind the window it is about could not be used. */
    clawt_point_gowl_keep_on_top_async(NULL, EDITOR_TITLE, width, height,
                                       e->cancel, on_editor_kept_on_top,
                                       NULL);
}

static void
on_markup_clicked(GtkButton *button, gpointer user_data)
{
    (void)button;
    clawt_gtk_point_markup_open(user_data);
}

/* A double click on the bubble's picture opens the mark-up window. */
static void
on_picture_pressed(GtkGestureClick *gesture, gint n_press, gdouble x,
                   gdouble y, gpointer user_data)
{
    (void)gesture; (void)x; (void)y;
    if (n_press == 2)
        clawt_gtk_point_markup_open(user_data);
}

static GtkWidget *
build_bubble(Bubble *b, const gchar *agent_hint)
{
    GtkWidget *window = adw_window_new();
    GtkWidget *view = adw_toolbar_view_new();
    GtkWidget *header = adw_header_bar_new();
    GtkWidget *box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 10);
    GtkWidget *chip = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 10);
    GtkWidget *chip_text = gtk_box_new(GTK_ORIENTATION_VERTICAL, 2);
    GtkWidget *status_row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);
    GtkWidget *buttons = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);
    GtkWidget *open_full = gtk_button_new_with_label("Open in full chat");
    GtkWidget *hint = gtk_label_new(NULL);
    GtkEventController *keys = gtk_event_controller_key_new();
    GtkEventController *shortcuts = gtk_shortcut_controller_new();
    GtkWidget *picker_box = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);

    (void)agent_hint;
    gtk_window_set_title(GTK_WINDOW(window), BUBBLE_TITLE);
    gtk_window_set_default_size(GTK_WINDOW(window), BUBBLE_WIDTH,
                                BUBBLE_HEIGHT);
    gtk_widget_add_css_class(window, "clawt-point-bubble");

    /* Who: the picker in the header */
    b->picker = gtk_drop_down_new(NULL, NULL);
    gtk_widget_set_tooltip_text(b->picker, "Who answers");
    gtk_box_append(GTK_BOX(picker_box), gtk_label_new("Ask"));
    b->picker_face = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 0);
    gtk_widget_set_valign(b->picker_face, GTK_ALIGN_CENTER);
    gtk_box_append(GTK_BOX(picker_box), b->picker_face);
    gtk_box_append(GTK_BOX(picker_box), b->picker);
    adw_header_bar_pack_end(ADW_HEADER_BAR(header), picker_box);
    g_signal_connect(b->picker, "notify::selected",
                     G_CALLBACK(on_picker_selected), b);
    adw_toolbar_view_add_top_bar(ADW_TOOLBAR_VIEW(view), header);

    /* What: the chip */
    gtk_widget_set_margin_start(box, 14);
    gtk_widget_set_margin_end(box, 14);
    gtk_widget_set_margin_top(box, 6);
    gtk_widget_set_margin_bottom(box, 14);
    gtk_widget_add_css_class(chip, "card");
    gtk_widget_add_css_class(chip, "clawt-point-chip");
    b->chip_icon = gtk_image_new_from_icon_name("applications-system-symbolic");
    gtk_image_set_pixel_size(GTK_IMAGE(b->chip_icon), 32);
    gtk_widget_set_margin_start(b->chip_icon, 10);
    gtk_widget_set_valign(b->chip_icon, GTK_ALIGN_CENTER);
    b->chip_title = gtk_label_new(NULL);
    gtk_widget_add_css_class(b->chip_title, "heading");
    gtk_label_set_xalign(GTK_LABEL(b->chip_title), 0.0f);
    gtk_label_set_ellipsize(GTK_LABEL(b->chip_title), PANGO_ELLIPSIZE_END);
    b->chip_detail = gtk_label_new(NULL);
    gtk_widget_add_css_class(b->chip_detail, "dim-label");
    gtk_label_set_xalign(GTK_LABEL(b->chip_detail), 0.0f);
    gtk_label_set_ellipsize(GTK_LABEL(b->chip_detail), PANGO_ELLIPSIZE_END);
    gtk_widget_set_margin_top(chip_text, 8);
    gtk_widget_set_margin_bottom(chip_text, 8);
    gtk_widget_set_hexpand(chip_text, TRUE);
    gtk_box_append(GTK_BOX(chip_text), b->chip_title);
    gtk_box_append(GTK_BOX(chip_text), b->chip_detail);
    gtk_box_append(GTK_BOX(chip), b->chip_icon);
    gtk_box_append(GTK_BOX(chip), chip_text);
    gtk_box_append(GTK_BOX(box), chip);

    b->refusal = gtk_label_new(NULL);
    gtk_label_set_wrap(GTK_LABEL(b->refusal), TRUE);
    gtk_label_set_xalign(GTK_LABEL(b->refusal), 0.0f);
    gtk_widget_add_css_class(b->refusal, "warning");
    gtk_widget_set_visible(b->refusal, FALSE);
    gtk_box_append(GTK_BOX(box), b->refusal);

    /* the cropped picture: a thumbnail, never wider than the bubble */
    b->picture = gtk_picture_new();
    gtk_picture_set_content_fit(GTK_PICTURE(b->picture),
                                GTK_CONTENT_FIT_SCALE_DOWN);
    gtk_widget_set_size_request(b->picture, -1, 160);
    gtk_widget_add_css_class(b->picture, "clawt-point-picture");
    gtk_widget_set_visible(b->picture, FALSE);
    gtk_widget_set_tooltip_text(b->picture, "Double-click to mark up");
    {
        GtkGesture *click = gtk_gesture_click_new();

        g_signal_connect(click, "pressed", G_CALLBACK(on_picture_pressed),
                         b);
        gtk_widget_add_controller(b->picture, GTK_EVENT_CONTROLLER(click));
    }
    gtk_box_append(GTK_BOX(box), b->picture);

    /* What the ring means, and the way to change it */
    {
        GtkWidget *label = gtk_label_new(NULL);
        GtkWidget *markup = gtk_button_new_with_label("Mark up…");

        b->picture_row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);
        gtk_widget_add_css_class(label, "caption");
        gtk_widget_add_css_class(label, "dim-label");
        gtk_label_set_xalign(GTK_LABEL(label), 0.0f);
        gtk_label_set_ellipsize(GTK_LABEL(label), PANGO_ELLIPSIZE_END);
        gtk_widget_set_hexpand(label, TRUE);
        gtk_widget_add_css_class(markup, "flat");
        gtk_widget_set_tooltip_text(markup, "Move the ring onto what you "
                                            "mean, or draw on the picture "
                                            "(double-click it too)");
        g_signal_connect(markup, "clicked", G_CALLBACK(on_markup_clicked),
                         b);
        b->picture_hint = label;
        gtk_box_append(GTK_BOX(b->picture_row), label);
        gtk_box_append(GTK_BOX(b->picture_row), markup);
        gtk_widget_set_visible(b->picture_row, FALSE);
        gtk_box_append(GTK_BOX(box), b->picture_row);
    }

    /* The conversation */
    b->conversation = gtk_box_new(GTK_ORIENTATION_VERTICAL, 10);
    b->scroller = gtk_scrolled_window_new();
    gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(b->scroller),
                                   GTK_POLICY_NEVER, GTK_POLICY_AUTOMATIC);
    gtk_scrolled_window_set_child(GTK_SCROLLED_WINDOW(b->scroller),
                                  b->conversation);
    gtk_widget_set_vexpand(b->scroller, TRUE);
    gtk_box_append(GTK_BOX(box), b->scroller);

    b->spinner = gtk_spinner_new();
    gtk_widget_set_visible(b->spinner, FALSE);
    b->status = gtk_label_new(NULL);
    gtk_widget_add_css_class(b->status, "dim-label");
    gtk_label_set_xalign(GTK_LABEL(b->status), 0.0f);
    gtk_label_set_ellipsize(GTK_LABEL(b->status), PANGO_ELLIPSIZE_END);
    gtk_widget_set_hexpand(b->status, TRUE);
    gtk_box_append(GTK_BOX(status_row), b->spinner);
    gtk_box_append(GTK_BOX(status_row), b->status);
    gtk_box_append(GTK_BOX(box), status_row);

    /* What the person says */
    b->entry = gtk_entry_new();
    gtk_entry_set_placeholder_text(GTK_ENTRY(b->entry),
                                   b->enter_mode == CLAWT_POINT_MODE_ASK
                                   ? "Ask about this…"
                                   : "Describe the work item…");
    gtk_event_controller_set_propagation_phase(keys, GTK_PHASE_CAPTURE);
    g_signal_connect(keys, "key-pressed", G_CALLBACK(on_entry_key), b);
    gtk_widget_add_controller(b->entry, keys);
    gtk_box_append(GTK_BOX(box), b->entry);

    gtk_label_set_text(GTK_LABEL(hint),
                       b->enter_mode == CLAWT_POINT_MODE_ASK
                       ? "Enter asks · Ctrl+Enter logs a work item"
                       : "Enter logs a work item · Ctrl+Enter asks");
    gtk_widget_add_css_class(hint, "caption");
    gtk_widget_add_css_class(hint, "dim-label");
    gtk_label_set_xalign(GTK_LABEL(hint), 0.0f);
    gtk_widget_set_hexpand(hint, TRUE);
    /* The hint gives way to the buttons: a label that will not shrink
       makes the row's minimum the whole sentence plus three buttons,
       wider than the bubble gowl floats, and the right edge -- the Ask
       button -- is clipped off. */
    gtk_label_set_ellipsize(GTK_LABEL(hint), PANGO_ELLIPSIZE_END);
    gtk_widget_set_tooltip_text(hint, gtk_label_get_text(GTK_LABEL(hint)));

    b->ask_button = gtk_button_new_with_label("Ask");
    gtk_widget_add_css_class(b->ask_button, "suggested-action");
    g_signal_connect(b->ask_button, "clicked", G_CALLBACK(on_ask_clicked), b);
    b->work_button = gtk_button_new_with_label("Log work item");
    g_signal_connect(b->work_button, "clicked", G_CALLBACK(on_work_clicked),
                     b);
    gtk_widget_add_css_class(open_full, "flat");
    g_signal_connect(open_full, "clicked", G_CALLBACK(on_open_full), b);
    gtk_box_append(GTK_BOX(buttons), hint);
    gtk_box_append(GTK_BOX(buttons), open_full);
    gtk_box_append(GTK_BOX(buttons), b->work_button);
    gtk_box_append(GTK_BOX(buttons), b->ask_button);
    gtk_box_append(GTK_BOX(box), buttons);

    /* Escape closes it, as a popup should */
    gtk_shortcut_controller_add_shortcut(
        GTK_SHORTCUT_CONTROLLER(shortcuts),
        gtk_shortcut_new(gtk_shortcut_trigger_parse_string("Escape"),
                         gtk_named_action_new("window.close")));
    gtk_widget_add_controller(window, shortcuts);

    adw_toolbar_view_set_content(ADW_TOOLBAR_VIEW(view), box);
    adw_window_set_content(ADW_WINDOW(window), view);
    return window;
}

/* ── From the key to the bubble ──────────────────────────────────────── */

typedef struct {
    PointApp           *pa;
    gchar              *agent;
    ClawtPointMode      mode;
    ClawtPointSettings *settings;
    ClawtPointContext  *context;
    GError             *refused;
    GBytes             *thumb_rgba;
    gint                thumb_w;
    gint                thumb_h;
} Opening;

static void
opening_free(Opening *o)
{
    g_free(o->agent);
    clawt_point_settings_free(o->settings);
    g_clear_pointer(&o->context, clawt_point_context_unref);
    g_clear_error(&o->refused);
    g_clear_pointer(&o->thumb_rgba, g_bytes_unref);
    g_free(o);
}

/* The answer from gowl.  No gowl is the ordinary case on every other
   desktop, so only a real failure is logged. */
static void
on_kept_on_top(GObject *source, GAsyncResult *res, gpointer user_data)
{
    g_autoptr(GError) error = NULL;

    (void)source; (void)user_data;
    if (!clawt_point_gowl_keep_on_top_finish(res, &error) &&
        !g_error_matches(error, CLAWT_ERROR, CLAWT_ERROR_NOT_CONNECTED) &&
        !g_error_matches(error, G_IO_ERROR, G_IO_ERROR_CANCELLED))
        g_warning("Point and Chat: could not keep the bubble on top: %s",
                  error->message);
}

static void
open_bubble(Opening *o)
{
    Bubble *b = g_new0(Bubble, 1);
    GtkWidget *window;

    b->pa = o->pa;
    b->enter_mode = o->mode;
    b->requested = g_strdup(o->agent);
    b->cancel = g_cancellable_new();
    b->picker_ids = g_ptr_array_new_with_free_func(g_free);
    b->client = g_object_ref(o->pa->client);
    b->session = clawt_point_session_new(b->client, o->settings);
    if (o->context != NULL)
        clawt_point_session_set_context(b->session, o->context);

    window = build_bubble(b, o->agent);
    b->window = GTK_WINDOW(window);
    gtk_window_set_application(b->window, o->pa->app);
    g_object_set_data_full(G_OBJECT(window), "clawt-point-bubble", b,
                           bubble_free);
    g_signal_connect(window, "destroy", G_CALLBACK(on_bubble_destroy), b);

    /* The picture as decoded on the worker, kept unmarked so the marks
       can change; the capture's own marks kept for Reset. */
    if (o->context != NULL) {
        ClawtPointMarkup *marks = clawt_point_context_get_markup(o->context);

        b->context = clawt_point_context_ref(o->context);
        if (marks != NULL)
            b->captured = clawt_point_markup_copy(marks);
    }
    if (o->thumb_rgba != NULL) {
        b->base_rgba = g_bytes_ref(o->thumb_rgba);
        b->base_w = o->thumb_w;
        b->base_h = o->thumb_h;
    }
    fill_chip(b, o->context, o->refused);

    g_signal_connect(b->session, "changed", G_CALLBACK(on_session_changed),
                     b);
    b->event_handler = g_signal_connect(b->client, "event",
                                        G_CALLBACK(on_client_event), b);
    clawt_client_request_async(b->client, "agent.list", NULL, b->cancel,
                               on_agents, b);
    on_session_changed(b->session, b);

    gtk_window_present(b->window);
    /* Under gowl or cmacs --gowl the bubble floats, stays above every
       other floating window and follows the person across tags, so
       going back to the window it is about does not bury it.  Anywhere
       else no gowl answers and nothing happens. */
    {
        /* Floated at its default size, or at its minimum when that is
           larger -- a larger font or a long agent name -- because a
           compositor that sets a size smaller than the minimum gets a
           surface wider than its frame, clipped. */
        gint min_w = 0;
        gint min_h = 0;

        gtk_widget_measure(GTK_WIDGET(b->window), GTK_ORIENTATION_HORIZONTAL,
                           -1, &min_w, NULL, NULL, NULL);
        gtk_widget_measure(GTK_WIDGET(b->window), GTK_ORIENTATION_VERTICAL,
                           MAX(min_w, BUBBLE_WIDTH), &min_h, NULL, NULL,
                           NULL);
        clawt_point_gowl_keep_on_top_async(NULL, BUBBLE_TITLE,
                                           MAX(min_w, BUBBLE_WIDTH),
                                           MAX(min_h, BUBBLE_HEIGHT),
                                           b->cancel, on_kept_on_top, NULL);
    }
    gtk_widget_grab_focus(b->entry);
}

/* On a worker: the thumbnail's pixels, decoded from the PNG the capture
   made. */
static void
decode_thumbnail(GTask *task, gpointer source, gpointer data,
                 GCancellable *cancellable)
{
    Opening *o = data;
    GBytes *png;

    (void)source; (void)cancellable;
    png = o->context != NULL ? clawt_point_context_get_image(o->context)
                             : NULL;
    if (png != NULL)
        o->thumb_rgba = clawt_point_image_decode_png(png, &o->thumb_w,
                                                     &o->thumb_h, NULL);
    g_task_return_boolean(task, TRUE);
}

static void
on_thumbnail(GObject *source, GAsyncResult *res, gpointer user_data)
{
    Opening *o = g_task_get_task_data(G_TASK(res));

    (void)source; (void)user_data;
    o->pa->capturing = FALSE;
    open_bubble(o);
    /* The bubble is a window of the application now and keeps it alive;
       the hold taken for the capture can go. */
    g_application_release(G_APPLICATION(o->pa->app));
}

static void
on_captured(GObject *source, GAsyncResult *res, gpointer user_data)
{
    Opening *o = user_data;
    GTask *task;

    (void)source;
    o->context = clawt_point_capture_finish(res, &o->refused);
    task = g_task_new(NULL, NULL, on_thumbnail, NULL);
    g_task_set_task_data(task, o, (GDestroyNotify)opening_free);
    g_task_run_in_thread(task, decode_thumbnail);
    g_object_unref(task);
}

/* On a worker: point.yaml, read before anything else. */
static void
load_settings(GTask *task, gpointer source, gpointer data,
              GCancellable *cancellable)
{
    Opening *o = data;
    g_autoptr(GError) error = NULL;

    (void)source; (void)cancellable;
    o->settings = clawt_point_settings_load(NULL, &error);
    if (o->settings == NULL) {
        /* A file that is not YAML costs the person their settings, not
           Point and Chat: the defaults, and the reason in the log. */
        g_warning("point.yaml: %s; using the defaults", error->message);
        o->settings = clawt_point_settings_new();
    }
    g_task_return_boolean(task, TRUE);
}

static void
on_settings_loaded(GObject *source, GAsyncResult *res, gpointer user_data)
{
    Opening *o = user_data;

    (void)source; (void)res;
    clawt_point_capture_async(o->settings, NULL, on_captured, o);
}

void
clawt_gtk_point_open(GApplication *app, const gchar *agent,
                     ClawtPointMode mode)
{
    PointApp *pa = point_app(app);
    Opening *o;
    GTask *task;

    if (pa == NULL || pa->capturing)
        return;
    pa->capturing = TRUE;
    /* Held for the capture: a client started only to answer the key has
       no window yet, and would otherwise quit while the screen is read. */
    g_application_hold(app);
    o = g_new0(Opening, 1);
    o->pa = pa;
    o->agent = (agent != NULL && *agent != '\0') ? g_strdup(agent) : NULL;
    o->mode = mode;
    /* the task data is not the task's to free: on_captured hands it on */
    task = g_task_new(NULL, NULL, on_settings_loaded, o);
    g_task_set_task_data(task, o, NULL);
    g_task_run_in_thread(task, load_settings);
    g_object_unref(task);
}

static void
on_point_action(GSimpleAction *action, GVariant *parameter,
                gpointer user_data)
{
    const gchar *agent = NULL;
    const gchar *mode = NULL;
    gint value = CLAWT_POINT_MODE_ASK;

    (void)action;
    g_variant_get(parameter, "(&s&s)", &agent, &mode);
    if (mode != NULL && *mode != '\0')
        clawt_enum_from_nick(CLAWT_TYPE_POINT_MODE, mode, &value);
    clawt_gtk_point_open(G_APPLICATION(user_data), agent,
                         (ClawtPointMode)value);
}

/* ── The key ─────────────────────────────────────────────────────────── */

static void
on_shortcut_activated(ClawtPointShortcut *shortcut, gpointer user_data)
{
    (void)shortcut;
    clawt_gtk_point_open(G_APPLICATION(user_data), NULL,
                         CLAWT_POINT_MODE_ASK);
}

static void
on_shortcut_bound(GObject *source, GAsyncResult *res, gpointer user_data)
{
    PointApp *pa = point_app(G_APPLICATION(user_data));
    g_autoptr(GError) error = NULL;
    g_autofree gchar *trigger = NULL;

    if (pa == NULL)
        return;
    if (clawt_point_shortcut_bind_finish(CLAWT_POINT_SHORTCUT(source), res,
                                         &trigger, &error)) {
        g_free(pa->trigger);
        pa->trigger = g_strdup(trigger != NULL ? trigger
                                               : "Super+Ctrl+period");
    } else {
        g_free(pa->problem);
        pa->problem = g_strdup(error->message);
        g_message("Point and Chat key: %s (a desktop shortcut running "
                  "`clawtilla point` works instead)", error->message);
    }
}

void
clawt_gtk_point_install(GtkApplication *app, ClawtClient *client)
{
    PointApp *pa = g_new0(PointApp, 1);
    g_autoptr(GSimpleAction) action = g_simple_action_new(
        "point", G_VARIANT_TYPE("(ss)"));

    pa->app = app;
    pa->client = g_object_ref(client);
    g_object_set_data_full(G_OBJECT(app), "clawt-point", pa, point_app_free);

    /* app.point: what `clawtilla point` activates over D-Bus, and the key */
    g_signal_connect(action, "activate", G_CALLBACK(on_point_action), app);
    g_action_map_add_action(G_ACTION_MAP(app), G_ACTION(action));
}

void
clawt_gtk_point_set_client(GtkApplication *app, ClawtClient *client)
{
    PointApp *pa = point_app(G_APPLICATION(app));

    g_autoptr(ClawtClient) old = NULL;

    if (pa == NULL || pa->client == client)
        return;

    old = pa->client;
    pa->client = g_object_ref(client);
    if (old != NULL)
        clawt_gtk_client_release(app, old);
}

gboolean
clawt_gtk_point_uses(GtkApplication *app, ClawtClient *client)
{
    PointApp *pa = point_app(G_APPLICATION(app));
    GList *l;

    if (pa == NULL)
        return FALSE;
    if (pa->client == client)
        return TRUE;

    for (l = gtk_application_get_windows(app); l != NULL; l = l->next) {
        Bubble *b = g_object_get_data(G_OBJECT(l->data), "clawt-point-bubble");

        if (b != NULL && !b->closed && b->client == client)
            return TRUE;
    }

    return FALSE;
}

void
clawt_gtk_point_bind_key(GtkApplication *app)
{
    PointApp *pa = point_app(G_APPLICATION(app));

    if (pa == NULL || pa->shortcut != NULL)
        return;
    pa->shortcut = clawt_point_shortcut_new();
    g_signal_connect(pa->shortcut, "activated",
                     G_CALLBACK(on_shortcut_activated), app);
    clawt_point_shortcut_bind_async(pa->shortcut, NULL,
                                    "Point and Chat: ask an agent about what "
                                    "the pointer is on",
                                    NULL, on_shortcut_bound, app);
}

/* ── Settings ────────────────────────────────────────────────────────── */

typedef struct {
    ClawtPointSettings *settings;
    GtkWidget          *page;
} PrefsState;

static void
prefs_state_free(gpointer p)
{
    PrefsState *s = p;

    clawt_point_settings_free(s->settings);
    g_free(s);
}

static void
on_saved(GObject *source, GAsyncResult *res, gpointer user_data)
{
    g_autoptr(GError) error = NULL;

    (void)source; (void)user_data;
    if (!clawt_point_settings_set_key_finish(res, &error))
        g_warning("point.yaml: %s", error->message);
}

/* One key changed: checked through the table's one text path, then that
   key alone written, on a worker. */
static void
prefs_set(PrefsState *s, const gchar *key, const gchar *text)
{
    g_autoptr(GError) error = NULL;

    if (!clawt_point_settings_set_text(s->settings, key, text, &error)) {
        g_warning("Point and Chat: %s", error->message);
        return;
    }
    clawt_point_settings_set_key_async(NULL, key, text, NULL, on_saved, NULL);
}

static void
on_switch_changed(GObject *row, GParamSpec *pspec, gpointer user_data)
{
    (void)pspec;
    prefs_set(user_data, g_object_get_data(row, "key"),
              adw_switch_row_get_active(ADW_SWITCH_ROW(row)) ? "true"
                                                              : "false");
}

static void
on_entry_applied(AdwEntryRow *row, gpointer user_data)
{
    prefs_set(user_data, g_object_get_data(G_OBJECT(row), "key"),
              gtk_editable_get_text(GTK_EDITABLE(row)));
}

static void
on_spin_changed(GObject *row, GParamSpec *pspec, gpointer user_data)
{
    g_autofree gchar *text = g_strdup_printf(
        "%d", (gint)adw_spin_row_get_value(ADW_SPIN_ROW(row)));

    (void)pspec;
    prefs_set(user_data, g_object_get_data(row, "key"), text);
}

static void
on_combo_changed(GObject *row, GParamSpec *pspec, gpointer user_data)
{
    const ClawtPointSettingInfo *info = clawt_point_setting_lookup(
        g_object_get_data(row, "key"));
    guint i = adw_combo_row_get_selected(ADW_COMBO_ROW(row));

    (void)pspec;
    if (info != NULL && info->choices != NULL &&
        i < g_strv_length((gchar **)info->choices))
        prefs_set(user_data, info->key, info->choices[i]);
}

/* The command a desktop shortcut runs: this build's own `clawtilla`
   beside this binary when there is one, else the one on PATH. */
static gchar *
point_command(void)
{
    g_autofree gchar *self = g_file_read_link("/proc/self/exe", NULL);
    g_autofree gchar *dir = self != NULL ? g_path_get_dirname(self) : NULL;
    g_autofree gchar *beside = dir != NULL
        ? g_build_filename(dir, "clawtilla", NULL) : NULL;

    if (beside != NULL && g_file_test(beside, G_FILE_TEST_IS_EXECUTABLE))
        return g_strdup_printf("%s point", beside);
    return g_strdup("clawtilla point");
}

#define GNOME_KEYS        "org.gnome.settings-daemon.plugins.media-keys"
#define GNOME_CUSTOM_KEY  GNOME_KEYS ".custom-keybinding"
#define GNOME_POINT_PATH  "/org/gnome/settings-daemon/plugins/media-keys/" \
                          "custom-keybindings/clawtilla-point/"

/* Writes the GNOME custom keybinding: one entry of our own, added to
   the list rather than replacing it. */
static gboolean
add_gnome_shortcut(GError **error)
{
    GSettingsSchemaSource *source = g_settings_schema_source_get_default();
    g_autoptr(GSettingsSchema) schema = source != NULL
        ? g_settings_schema_source_lookup(source, GNOME_CUSTOM_KEY, TRUE)
        : NULL;
    g_autoptr(GSettings) keys = NULL;
    g_autoptr(GSettings) entry = NULL;
    g_auto(GStrv) list = NULL;
    g_autofree gchar *command = point_command();

    if (schema == NULL) {
        g_set_error_literal(error, CLAWT_ERROR, CLAWT_ERROR_NOT_SUPPORTED,
                            "GNOME's keyboard settings are not installed "
                            "here");
        return FALSE;
    }
    keys = g_settings_new(GNOME_KEYS);
    list = g_settings_get_strv(keys, "custom-keybindings");
    if (!g_strv_contains((const gchar * const *)list, GNOME_POINT_PATH)) {
        g_autoptr(GStrvBuilder) b = g_strv_builder_new();
        g_auto(GStrv) more = NULL;

        g_strv_builder_addv(b, (const gchar **)list);
        g_strv_builder_add(b, GNOME_POINT_PATH);
        more = g_strv_builder_end(b);
        g_settings_set_strv(keys, "custom-keybindings",
                            (const gchar * const *)more);
    }
    entry = g_settings_new_with_path(GNOME_CUSTOM_KEY, GNOME_POINT_PATH);
    g_settings_set_string(entry, "name", "clawtilla Point and Chat");
    g_settings_set_string(entry, "command", command);
    g_settings_set_string(entry, "binding", "<Super><Control>period");
    return TRUE;
}

static void
on_gnome_confirmed(AdwAlertDialog *dialog, const gchar *response,
                   gpointer user_data)
{
    GtkWidget *row = user_data;
    g_autoptr(GError) error = NULL;

    (void)dialog;
    if (g_strcmp0(response, "add") != 0)
        return;
    /* plain-row: row (see where it is built) */
    if (add_gnome_shortcut(&error))
        adw_action_row_set_subtitle(ADW_ACTION_ROW(row),
                                    "Added: Super+Ctrl+period runs "
                                    "`clawtilla point`");
    else
        adw_action_row_set_subtitle(ADW_ACTION_ROW(row), error->message);
}

/* Asks before it writes: it changes the person's desktop settings. */
static void
on_gnome_shortcut_clicked(GtkButton *button, gpointer user_data)
{
    GtkWidget *row = user_data;
    g_autofree gchar *command = point_command();
    g_autofree gchar *body = g_strdup_printf(
        "This adds a keyboard shortcut to GNOME's settings: "
        "Super+Ctrl+period will run “%s”. You can change or remove it in "
        "Settings → Keyboard → Custom Shortcuts.", command);
    AdwDialog *dialog = adw_alert_dialog_new("Add a GNOME shortcut?", body);

    adw_alert_dialog_add_responses(ADW_ALERT_DIALOG(dialog),
                                   "cancel", "Cancel", "add", "Add", NULL);
    adw_alert_dialog_set_response_appearance(ADW_ALERT_DIALOG(dialog), "add",
                                             ADW_RESPONSE_SUGGESTED);
    g_signal_connect(dialog, "response", G_CALLBACK(on_gnome_confirmed), row);
    clawt_gtk_present_dialog(dialog, GTK_WIDGET(button));
}

void
clawt_gtk_point_add_prefs(ClawtWindow *window, AdwPreferencesPage *page)
{
    GtkWidget *group = adw_preferences_group_new();
    GtkWidget *key_row = adw_action_row_new();
    GtkWidget *gnome_button;
    PointApp *pa = point_app(G_APPLICATION(
        gtk_window_get_application(GTK_WINDOW(window))));
    PrefsState *s = g_new0(PrefsState, 1);
    g_autoptr(GError) error = NULL;
    guint i;

    /* Read once for the page; small, and the page is opened by hand.
       The writes go to a worker. */
    s->settings = clawt_point_settings_load(NULL, &error);
    if (s->settings == NULL)
        s->settings = clawt_point_settings_new();
    g_object_set_data_full(G_OBJECT(group), "clawt-point-prefs", s,
                           prefs_state_free);

    adw_preferences_group_set_title(ADW_PREFERENCES_GROUP(group),
                                    "Point and Chat");
    adw_preferences_group_set_description(ADW_PREFERENCES_GROUP(group),
        "Point at anything on the screen and press the key to ask an agent "
        "about it. These settings are this machine's (point.yaml), not the "
        "fleet's.");

    /* The key: bound through the portal, or the desktop-shortcut way */
    adw_preferences_row_set_use_markup(ADW_PREFERENCES_ROW(key_row), FALSE);
    adw_preferences_row_set_title(ADW_PREFERENCES_ROW(key_row), "Key");
    if (pa != NULL && pa->trigger != NULL) {
        g_autofree gchar *sub = g_strdup_printf("%s, through the desktop's "
                                                "shortcuts portal",
                                                pa->trigger);

        adw_action_row_set_subtitle(ADW_ACTION_ROW(key_row), sub);
    } else {
        g_autofree gchar *sub = g_strdup_printf(
            "Not bound through the portal (%s). A desktop shortcut that "
            "runs `clawtilla point` works on any desktop.",
            pa != NULL && pa->problem != NULL ? pa->problem
                                              : "still asking");

        adw_action_row_set_subtitle(ADW_ACTION_ROW(key_row), sub);
    }
    gnome_button = gtk_button_new_with_label("Add as a GNOME shortcut");
    gtk_widget_set_valign(gnome_button, GTK_ALIGN_CENTER);
    g_signal_connect(gnome_button, "clicked",
                     G_CALLBACK(on_gnome_shortcut_clicked), key_row);
    adw_action_row_add_suffix(ADW_ACTION_ROW(key_row), gnome_button);
    adw_preferences_group_add(ADW_PREFERENCES_GROUP(group), key_row);

    /* Every key of the table, the row its type calls for */
    for (i = 0; i < clawt_point_setting_count(); i++) {
        const ClawtPointSettingInfo *info = clawt_point_setting_nth(i);
        g_autofree gchar *text = clawt_point_settings_get_text(s->settings,
                                                               info->key);
        GtkWidget *row = NULL;

        switch (info->type) {
        case CLAWT_POINT_SETTING_BOOLEAN:
            row = adw_switch_row_new();
            adw_switch_row_set_active(ADW_SWITCH_ROW(row),
                                      g_strcmp0(text, "true") == 0);
            g_signal_connect(row, "notify::active",
                             G_CALLBACK(on_switch_changed), s);
            break;
        case CLAWT_POINT_SETTING_STRING:
        case CLAWT_POINT_SETTING_STRINGS:
            row = adw_entry_row_new();
            gtk_editable_set_text(GTK_EDITABLE(row), text);
            adw_entry_row_set_show_apply_button(ADW_ENTRY_ROW(row), TRUE);
            g_signal_connect(row, "apply", G_CALLBACK(on_entry_applied), s);
            break;
        case CLAWT_POINT_SETTING_INTEGER:
            row = adw_spin_row_new_with_range(info->minimum, info->maximum,
                                              10);
            adw_spin_row_set_value(ADW_SPIN_ROW(row),
                                   g_ascii_strtod(text, NULL));
            g_signal_connect(row, "notify::value",
                             G_CALLBACK(on_spin_changed), s);
            break;
        case CLAWT_POINT_SETTING_CHOICE: {
            g_autoptr(GtkStringList) choices =
                gtk_string_list_new((const gchar * const *)info->choices);
            guint j;

            row = clawt_gtk_combo_row_new();
            adw_combo_row_set_model(ADW_COMBO_ROW(row),
                                    G_LIST_MODEL(choices));
            for (j = 0; info->choices[j] != NULL; j++)
                if (g_strcmp0(info->choices[j], text) == 0)
                    adw_combo_row_set_selected(ADW_COMBO_ROW(row), j);
            g_signal_connect(row, "notify::selected",
                             G_CALLBACK(on_combo_changed), s);
            break;
        }
        }
        g_object_set_data(G_OBJECT(row), "key", (gpointer)info->key);
        adw_preferences_row_set_title(ADW_PREFERENCES_ROW(row), info->title);
        clawt_gtk_set_row_hint(row, info->doc);
        adw_preferences_group_add(ADW_PREFERENCES_GROUP(group), row);
    }
    adw_preferences_page_add(page, ADW_PREFERENCES_GROUP(group));
}
