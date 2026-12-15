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
    ClawtPointSession  *session;
    ClawtPointMode      enter_mode;     /* what Enter sends */
    gchar              *requested;      /* --agent / the action's agent */
    gulong              event_handler;
    GCancellable       *cancel;
    gboolean            filling_picker;

    GtkWidget          *picker;
    GtkWidget          *picker_face;    /* the recipient's face, beside the picker */
    GPtrArray          *picker_ids;
    GtkWidget          *chip_icon;
    GtkWidget          *chip_title;
    GtkWidget          *chip_detail;
    GtkWidget          *picture;
    GtkWidget          *refusal;
    GtkWidget          *conversation;
    GtkWidget          *scroller;
    GtkWidget          *spinner;
    GtkWidget          *status;
    GtkWidget          *entry;
    GtkWidget          *ask_button;
    GtkWidget          *work_button;
} Bubble;

static void
bubble_free(gpointer p)
{
    Bubble *b = p;

    g_cancellable_cancel(b->cancel);
    g_clear_object(&b->cancel);
    if (b->event_handler != 0 && b->pa->client != NULL)
        g_signal_handler_disconnect(b->pa->client, b->event_handler);
    g_clear_object(&b->session);
    g_clear_pointer(&b->picker_ids, g_ptr_array_unref);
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
scroll_to_end(Bubble *b)
{
    GtkAdjustment *adj = gtk_scrolled_window_get_vadjustment(
        GTK_SCROLLED_WINDOW(b->scroller));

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

    if (agent == NULL || b->pa->client == NULL)
        return NULL;
    clawt_gtk_face_note(agent, clawt_point_session_get_agent_face(s));
    return clawt_gtk_build_avatar(b->pa->client, name, agent,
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

/* The face beside the picker follows the recipient. */
static void
update_picker_face(Bubble *b)
{
    GtkWidget *child;
    GtkWidget *face;

    while ((child = gtk_widget_get_first_child(b->picker_face)) != NULL)
        gtk_box_remove(GTK_BOX(b->picker_face), child);
    face = recipient_face(b, 24);
    if (face != NULL)
        gtk_box_append(GTK_BOX(b->picker_face), face);
}

/* Everything the session draws, from the session. */
static void
on_session_changed(ClawtPointSession *session, gpointer user_data)
{
    Bubble *b = user_data;
    ClawtPointSessionState state = clawt_point_session_get_state(session);
    const gchar *status = clawt_point_session_get_status(session);
    GtkWidget *child;
    guint i;
    gboolean busy;

    update_picker_face(b);
    while ((child = gtk_widget_get_first_child(b->conversation)) != NULL)
        gtk_box_remove(GTK_BOX(b->conversation), child);
    if (clawt_point_session_get_turn_count(session) == 0)
        gtk_box_append(GTK_BOX(b->conversation), greeting(b));
    for (i = 0; i < clawt_point_session_get_turn_count(session); i++) {
        gboolean from_user = FALSE;
        const gchar *text = clawt_point_session_get_turn(session, i,
                                                         &from_user);

        gtk_box_append(GTK_BOX(b->conversation),
                       from_user ? turn_label(text, TRUE)
                                 : answer_row(b, text));
    }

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
    g_idle_add_once((GSourceOnceFunc)scroll_to_end, b);
}

static void
on_client_event(ClawtClient *client, ClawtEvent *event, gpointer user_data)
{
    Bubble *b = user_data;

    (void)client;
    clawt_point_session_handle_event(b->session, event);
}

/* ── Sending ─────────────────────────────────────────────────────────── */

static void
on_sent(GObject *source, GAsyncResult *res, gpointer user_data)
{
    g_autoptr(GError) error = NULL;

    (void)user_data;
    /* The session puts a failure in its status line; nothing else to
       say here. */
    clawt_point_session_send_finish(CLAWT_POINT_SESSION(source), res, &error);
}

static void
bubble_send(Bubble *b, ClawtPointMode mode)
{
    const gchar *text = gtk_editable_get_text(GTK_EDITABLE(b->entry));

    clawt_point_session_send_async(b->session, mode, text, b->cancel,
                                   on_sent, NULL);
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
    g_autoptr(JsonNode) reply = NULL;
    g_autoptr(GError) error = NULL;
    JsonObject *o;

    reply = clawt_client_request_finish(CLAWT_CLIENT(source), res, &error);
    if (g_error_matches(error, G_IO_ERROR, G_IO_ERROR_CANCELLED))
        return;
    if (reply == NULL) {
        gtk_label_set_text(GTK_LABEL(b->status), error != NULL
                           ? error->message : "the daemon did not answer");
        gtk_widget_set_visible(b->status, TRUE);
        return;
    }
    o = json_node_get_object(reply);
    clawt_point_session_set_agents(
        b->session,
        json_object_has_member(o, "agents")
            ? json_object_get_array_member(o, "agents") : NULL,
        clawt_json_string(o, "chief_of_staff", NULL));
    if (b->requested != NULL)
        clawt_point_session_set_agent(b->session, b->requested);
    fill_picker(b);
}

/* ── Opening the full chat ───────────────────────────────────────────── */

static void
on_open_full(GtkButton *button, gpointer user_data)
{
    Bubble *b = user_data;
    GtkApplication *app = b->pa->app;
    ClawtWindow *window = NULL;
    GList *l;
    const gchar *agent = clawt_point_session_get_agent(b->session);

    (void)button;
    for (l = gtk_application_get_windows(app); l != NULL; l = l->next)
        if (CLAWT_IS_WINDOW(l->data)) {
            window = l->data;
            break;
        }
    if (window == NULL) {
        g_application_activate(G_APPLICATION(app));
        for (l = gtk_application_get_windows(app); l != NULL; l = l->next)
            if (CLAWT_IS_WINDOW(l->data)) {
                window = l->data;
                break;
            }
    }
    if (window != NULL && agent != NULL) {
        clawt_window_open_target(window, agent);
        gtk_window_present(GTK_WINDOW(window));
    }
    gtk_window_close(b->window);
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
static void
fill_chip(Bubble *b, ClawtPointContext *ctx, GdkTexture *thumbnail,
          const GError *refused)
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

    if (thumbnail != NULL) {
        gtk_picture_set_paintable(GTK_PICTURE(b->picture),
                                  GDK_PAINTABLE(thumbnail));
        gtk_widget_set_visible(b->picture, TRUE);
    }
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
    gtk_box_append(GTK_BOX(box), b->picture);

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
    g_autoptr(GdkTexture) thumbnail = NULL;
    GtkWidget *window;

    b->pa = o->pa;
    b->enter_mode = o->mode;
    b->requested = g_strdup(o->agent);
    b->cancel = g_cancellable_new();
    b->picker_ids = g_ptr_array_new_with_free_func(g_free);
    b->session = clawt_point_session_new(o->pa->client, o->settings);
    if (o->context != NULL)
        clawt_point_session_set_context(b->session, o->context);

    window = build_bubble(b, o->agent);
    b->window = GTK_WINDOW(window);
    gtk_window_set_application(b->window, o->pa->app);
    g_object_set_data_full(G_OBJECT(window), "clawt-point-bubble", b,
                           bubble_free);

    /* The decoded thumbnail into a texture: a copy into GPU-ready
       memory, the decoding itself having been done on the worker. */
    if (o->thumb_rgba != NULL)
        thumbnail = gdk_memory_texture_new(o->thumb_w, o->thumb_h,
                                           GDK_MEMORY_R8G8B8A8, o->thumb_rgba,
                                           (gsize)o->thumb_w * 4);
    fill_chip(b, o->context, thumbnail, o->refused);

    g_signal_connect(b->session, "changed", G_CALLBACK(on_session_changed),
                     b);
    b->event_handler = g_signal_connect(o->pa->client, "event",
                                        G_CALLBACK(on_client_event), b);
    clawt_client_request_async(o->pa->client, "agent.list", NULL, b->cancel,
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
save_thread(GTask *task, gpointer source, gpointer data,
            GCancellable *cancellable)
{
    g_autoptr(GError) error = NULL;

    (void)source; (void)cancellable;
    if (!clawt_point_settings_save(data, NULL, &error))
        g_task_return_error(task, g_steal_pointer(&error));
    else
        g_task_return_boolean(task, TRUE);
}

static void
on_saved(GObject *source, GAsyncResult *res, gpointer user_data)
{
    g_autoptr(GError) error = NULL;

    (void)source; (void)user_data;
    if (!g_task_propagate_boolean(G_TASK(res), &error))
        g_warning("point.yaml: %s", error->message);
}

/* One key changed: set through the table's one text path, then written
   on a worker. */
static void
prefs_set(PrefsState *s, const gchar *key, const gchar *text)
{
    g_autoptr(GError) error = NULL;
    GTask *task;

    if (!clawt_point_settings_set_text(s->settings, key, text, &error)) {
        g_warning("Point and Chat: %s", error->message);
        return;
    }
    task = g_task_new(NULL, NULL, on_saved, NULL);
    g_task_set_task_data(task, clawt_point_settings_copy(s->settings),
                         (GDestroyNotify)clawt_point_settings_free);
    g_task_run_in_thread(task, save_thread);
    g_object_unref(task);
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
    adw_dialog_present(dialog, GTK_WIDGET(button));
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
