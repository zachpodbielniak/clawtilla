/*
 * lrg-point.c - Point and Chat in clawtilla-lrg
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * The same Point and Chat as clients/gtk/gtk-point.c, drawn with
 * libregnum: the bubble is a dialog over the window, `clawtilla point`
 * reaches it through org.clawtilla.Lrg.Point on the session bus (lrg has
 * no GApplication to export an action for it), and the key comes from
 * the same ClawtPointShortcut.  The capture, the conversation and the
 * settings table are libclawt's; nothing here decides anything.
 *
 * lrg runs its own GLib context once a frame (clients/lrg/lrg-app.c), so
 * every asynchronous call here is started with that context pushed --
 * an async API takes the ambient context (AGENTS.md) -- and no reply is
 * ever waited for.
 */

#include "clawt-lrg.h"

#include <glib/gstdio.h>
#include <math.h>
#include <string.h>

#define POINT_BUS_NAME  "org.clawtilla.Lrg"
#define POINT_BUS_PATH  "/org/clawtilla/Lrg"

static const gchar point_xml[] =
    "<node><interface name='org.clawtilla.Lrg'>"
    " <method name='Point'>"
    "  <arg name='agent' type='s' direction='in'/>"
    "  <arg name='mode' type='s' direction='in'/>"
    " </method>"
    "</interface></node>";

/* The one bubble, and what the app keeps for Point and Chat. */
typedef struct {
    ClawtLrgApp        *app;
    ClawtPointSession  *session;
    LrgDialog          *dialog;         /* weak */
    LrgWidget          *conversation;
    LrgWidget          *status;
    LrgWidget          *entry;
    LrgWidget          *picker;
    LrgWidget          *picker_face;    /* holds the recipient's face */
    ClawtPointMode      enter_mode;
    gulong              event_handler;
    gchar              *requested;
    ClawtPointContext  *context;        /* nullable; its markup is edited */
    ClawtPointMarkup   *captured;       /* the capture's marks, for Reset */
    GBytes             *base;           /* the picture as captured, RGBA */
    gint                base_w;
    gint                base_h;
    struct _ClawtLrgMarkView *view;     /* the bubble's picture; weak */
    LrgWidget          *picture_hint;
    gpointer            editor;         /* the PointEditor while it is open */
} LrgBubble;

typedef struct {
    ClawtLrgApp        *app;
    guint               owner_id;
    guint               registration;
    GDBusNodeInfo      *info;
    ClawtPointShortcut *shortcut;
    gboolean            capturing;
    LrgBubble          *bubble;
    guint               generation;     /* bumped per bubble */
} LrgPoint;

static LrgPoint point_state;

/* ── The conversation ────────────────────────────────────────────────── */

/* The recipient's face at @size, through the avatar every page of this
   client draws (picture, else generated face, else initials), so the
   bubble shows the agent exactly as the chat does.  Its resolved face is
   noted first: a bubble opened before the sidebar loaded would otherwise
   fall back to initials. */
static LrgWidget *
recipient_face(LrgBubble *b, gfloat size)
{
    const gchar *agent = clawt_point_session_get_agent(b->session);

    if (agent == NULL)
        return NULL;
    clawt_lrg_face_note(agent, clawt_point_session_get_agent_face(b->session));
    return clawt_lrg_avatar(b->app,
                            clawt_point_session_get_agent_name(b->session),
                            agent,
                            clawt_point_session_get_agent_has_avatar(b->session),
                            clawt_point_session_get_agent_color(b->session),
                            size * (gfloat)b->app->scale, FALSE);
}

/* Before anything is said: the recipient's face and an invitation. */
static LrgWidget *
greeting(LrgBubble *b)
{
    LrgWidget *row = clawt_lrg_hbox(12.0f);
    LrgWidget *text = clawt_lrg_vbox(2.0f);
    LrgWidget *face = recipient_face(b, 48.0f);
    const gchar *name = clawt_point_session_get_agent_name(b->session);
    g_autofree gchar *line = g_strdup_printf(
        "Hi! What would you like %s to look at?",
        name != NULL ? name : "the agent");
    LrgWidget *title = clawt_lrg_paragraph(line, "heading");

    clawt_lrg_take(text, title);
    clawt_lrg_take(text, clawt_lrg_paragraph(
        b->enter_mode == CLAWT_POINT_MODE_ASK
            ? "Ask a question, or log it as a work item."
            : "Describe the work item, or ask a question.", "dim"));
    lrg_widget_set_fill_weight(text, 1.0f);
    if (face != NULL)
        clawt_lrg_take(row, face);
    clawt_lrg_take(row, text);
    return row;
}

/* One of the agent's answers, its face beside it as in the chat. */
static LrgWidget *
answer_row(LrgBubble *b, const gchar *text)
{
    LrgWidget *row = clawt_lrg_hbox(10.0f);
    LrgWidget *face = recipient_face(b, 32.0f);
    LrgWidget *body = clawt_lrg_markdown(b->app, text);

    lrg_widget_set_fill_weight(body, 1.0f);
    if (face != NULL) {
        lrg_widget_set_valign(face, LRG_ALIGN_START);
        clawt_lrg_take(row, face);
    }
    clawt_lrg_take(row, body);
    return row;
}

static void
redraw(LrgBubble *b)
{
    ClawtPointSessionState state = clawt_point_session_get_state(b->session);
    const gchar *status = clawt_point_session_get_status(b->session);
    guint i;

    if (b->conversation == NULL)
        return;
    if (b->picker_face != NULL) {
        LrgWidget *face = recipient_face(b, 24.0f);

        clawt_lrg_clear(b->picker_face);
        if (face != NULL)
            clawt_lrg_take(b->picker_face, face);
    }
    clawt_lrg_clear(b->conversation);
    if (clawt_point_session_get_turn_count(b->session) == 0)
        clawt_lrg_take(b->conversation, greeting(b));
    for (i = 0; i < clawt_point_session_get_turn_count(b->session); i++) {
        gboolean from_user = FALSE;
        const gchar *text = clawt_point_session_get_turn(b->session, i,
                                                         &from_user);

        /* An answer is the agent's markdown, through the one renderer
           whose links open http, https and file only; a question is the
           person's own words, escaped. */
        clawt_lrg_take(b->conversation,
                       from_user ? clawt_lrg_paragraph(text, "dim")
                                 : answer_row(b, text));
    }
    clawt_lrg_paragraph_set_text(b->status,
        status != NULL ? status
        : state == CLAWT_POINT_SESSION_COMPOSING ? "" : "…");
}

static void
on_session_changed(ClawtPointSession *session, gpointer user_data)
{
    (void)session;
    redraw(user_data);
}

static void
on_client_event(ClawtClient *client, ClawtEvent *event, gpointer user_data)
{
    LrgBubble *b = user_data;

    (void)client;
    clawt_point_session_handle_event(b->session, event);
}

/* What one send took out of the entry, and which bubble it was. */
typedef struct {
    guint  generation;
    gchar *text;
} BubbleSend;

static void
on_sent(GObject *source, GAsyncResult *res, gpointer user_data)
{
    BubbleSend *sent = user_data;
    LrgBubble *b = point_state.bubble;
    g_autoptr(GError) error = NULL;

    /*
     * A failure is the session's status line, and the words go back in
     * the entry to be sent again -- unless something has been typed there
     * since, or that bubble has closed.
     */
    if (!clawt_point_session_send_finish(CLAWT_POINT_SESSION(source), res,
                                         &error) &&
        b != NULL && sent->generation == point_state.generation &&
        *clawt_lrg_entry_text(b->entry) == '\0')
        lrg_text_input_set_text(LRG_TEXT_INPUT(b->entry), sent->text);
    g_free(sent->text);
    g_free(sent);
}

static void
bubble_send(LrgBubble *b, ClawtPointMode mode)
{
    const gchar *text = clawt_lrg_entry_text(b->entry);
    gboolean busy = clawt_point_session_get_state(b->session) ==
                    CLAWT_POINT_SESSION_SENDING;
    BubbleSend *sent = g_new0(BubbleSend, 1);

    sent->generation = point_state.generation;
    sent->text = g_strdup(text);
    g_main_context_push_thread_default(b->app->context);
    clawt_point_session_send_async(b->session, mode, text, NULL, on_sent,
                                   sent);
    g_main_context_pop_thread_default(b->app->context);

    /*
     * Cleared only when the session took it.  A second Enter while the
     * last message is still going out is refused, and clearing the box
     * then lost a sentence nobody had been sent.
     */
    if (!busy && clawt_point_session_get_state(b->session) ==
                 CLAWT_POINT_SESSION_SENDING)
        lrg_text_input_set_text(LRG_TEXT_INPUT(b->entry), "");
}

/* Enter: the bubble's mode; with Ctrl held, the other one. */
static void
on_submitted(LrgTextInput *input, gpointer user_data)
{
    LrgBubble *b = user_data;
    gboolean ctrl = grl_input_is_key_down(GRL_KEY_LEFT_CONTROL) ||
                    grl_input_is_key_down(GRL_KEY_RIGHT_CONTROL);

    (void)input;
    bubble_send(b, ctrl ? (b->enter_mode == CLAWT_POINT_MODE_ASK
                           ? CLAWT_POINT_MODE_WORK : CLAWT_POINT_MODE_ASK)
                        : b->enter_mode);
}

static void
on_work_clicked(LrgButton *button, gpointer user_data)
{
    (void)button;
    bubble_send(user_data, CLAWT_POINT_MODE_WORK);
}

static void
on_open_full(LrgButton *button, gpointer user_data)
{
    LrgBubble *b = user_data;
    const gchar *agent = clawt_point_session_get_agent(b->session);

    (void)button;
    if (agent != NULL) {
        clawt_lrg_select_agent(b->app, agent);
        clawt_lrg_show_page(b->app, CLAWT_PAGE_CHAT);
    }
    if (b->dialog != NULL)
        clawt_lrg_dialog_close(b->dialog);
}

/* ── The picker ──────────────────────────────────────────────────────── */

static void
on_picker_changed(LrgComboBox *combo, gpointer user_data)
{
    LrgBubble *b = user_data;

    clawt_point_session_set_agent(b->session,
                                  clawt_lrg_combo_id(LRG_WIDGET(combo)));
}

static void
on_agents(ClawtLrgApp *app, JsonNode *reply, const GError *error,
          gpointer user_data)
{
    LrgBubble *b = point_state.bubble;
    JsonObject *o = clawt_ipc_reply_object(reply);
    JsonArray *agents;
    g_autoptr(GPtrArray) ids = g_ptr_array_new_with_free_func(g_free);
    g_autoptr(GPtrArray) names = g_ptr_array_new_with_free_func(g_free);
    LrgWidget *parent;
    guint i;

    (void)app;
    /* A reply about a bubble that has since closed, or been replaced, is
       about nothing on screen: matched on the generation, never on a
       pointer that may have been freed and reused. */
    if (error != NULL || o == NULL || b == NULL ||
        GPOINTER_TO_UINT(user_data) != point_state.generation)
        return;
    agents = json_object_has_member(o, "agents")
             ? json_object_get_array_member(o, "agents") : NULL;
    clawt_point_session_set_agents(
        b->session, agents,
        json_object_get_string_member_with_default(o, "chief_of_staff", NULL));
    if (b->requested != NULL)
        clawt_point_session_set_agent(b->session, b->requested);

    /* the agents a message can reach, by the resolver's own rule */
    for (i = 0; agents != NULL && i < json_array_get_length(agents); i++) {
        g_autoptr(JsonArray) single = json_array_new();
        g_autofree gchar *ok = NULL;
        JsonObject *a = json_array_get_object_element(agents, i);

        json_array_add_element(single,
                               json_node_copy(json_array_get_element(agents,
                                                                     i)));
        ok = clawt_point_resolve_target(single, NULL, NULL);
        if (ok == NULL)
            continue;
        g_ptr_array_add(ids, g_strdup(ok));
        g_ptr_array_add(names, g_strdup(
            json_object_get_string_member_with_default(a, "name", ok)));
    }
    g_ptr_array_add(ids, NULL);
    g_ptr_array_add(names, NULL);

    parent = LRG_WIDGET(lrg_widget_get_parent(b->picker));
    if (parent != NULL) {
        LrgWidget *combo = clawt_lrg_combo(
            (const gchar * const *)ids->pdata,
            (const gchar * const *)names->pdata,
            clawt_point_session_get_agent(b->session));

        lrg_container_remove_child(LRG_CONTAINER(parent), b->picker);
        b->picker = combo;
        clawt_lrg_take(parent, combo);
        g_signal_connect(combo, "changed", G_CALLBACK(on_picker_changed), b);
    }
}

/* ── The dialog ──────────────────────────────────────────────────────── */

static void point_editor_detach(gpointer editor);

static void
bubble_free(gpointer p)
{
    LrgBubble *b = p;

    if (b->event_handler != 0)
        g_signal_handler_disconnect(b->app->client, b->event_handler);
    g_clear_weak_pointer(&b->dialog);
    g_clear_object(&b->session);
    g_free(b->requested);
    /* An editor still open outlives the bubble only as a dialog with
       nowhere to put its marks: it is told so. */
    if (b->editor != NULL)
        point_editor_detach(b->editor);
    g_clear_pointer(&b->context, clawt_point_context_unref);
    g_clear_pointer(&b->captured, clawt_point_markup_unref);
    g_clear_pointer(&b->base, g_bytes_unref);
    if (point_state.bubble == b)
        point_state.bubble = NULL;
    g_free(b);
}

static gboolean
on_dialog_response(ClawtLrgApp *app, LrgDialog *dialog, gint response,
                   gpointer user_data)
{
    LrgBubble *b = user_data;

    (void)app; (void)dialog;
    if (response != 1)
        return TRUE;        /* closed */
    /* the primary button is the bubble's own mode, as Enter is */
    bubble_send(b, b->enter_mode);
    return FALSE;           /* stays up for the answer */
}

/* ── The picture and its marks ───────────────────────────────────────── */

/*
 * One widget shows a Point and Chat picture with its marks on it: in the
 * bubble, where a double click opens the editor, and in the editor,
 * where it takes the drawing.  The pixels come from
 * clawt_point_markup_render(), the renderer the sent picture is made
 * with, so the preview and the picture cannot disagree -- and LrgImage
 * is a final type, which is why this is a widget of its own.
 */
#define CLAWT_LRG_TYPE_MARK_VIEW (clawt_lrg_mark_view_get_type())
G_DECLARE_FINAL_TYPE(ClawtLrgMarkView, clawt_lrg_mark_view, CLAWT_LRG,
                     MARK_VIEW, LrgWidget)

typedef gboolean (*MarkKeyFunc)(GrlKey key, LrgInputModifiers mods,
                                gpointer user_data);

struct _ClawtLrgMarkView {
    LrgWidget           parent_instance;
    ClawtLrgApp        *app;
    GBytes             *base;           /* the picture as captured */
    gint                width;
    gint                height;
    GrlTexture         *texture;
    ClawtPointMarkup   *markup;         /* drawn on it; nullable */
    gboolean            editable;
    ClawtPointMarkKind  tool;
    guint32             color;
    gint                active;         /* the mark being drawn or moved */
    gboolean            moving;
    gboolean            pressed;
    gdouble             start_x;
    gdouble             start_y;
    gdouble             last_x;
    gdouble             last_y;
    gint64              last_press;     /* for the bubble's double click */
    MarkKeyFunc         key_func;
    gpointer            key_data;
};

G_DEFINE_TYPE(ClawtLrgMarkView, clawt_lrg_mark_view, LRG_TYPE_WIDGET)

enum { MARK_VIEW_ACTIVATED, MARK_VIEW_N_SIGNALS };
static guint mark_view_signals[MARK_VIEW_N_SIGNALS];

/* The picture with its marks, uploaded into the texture. */
static void
mark_view_refresh(ClawtLrgMarkView *self)
{
    g_autoptr(GBytes) marked = NULL;
    g_autoptr(GrlImage) image = NULL;

    marked = self->markup != NULL
        ? clawt_point_markup_render(self->markup, self->base, self->width,
                                    self->height)
        : g_bytes_ref(self->base);
    image = grl_image_new_from_pixels(self->width, self->height,
                                      GRL_PIXELFORMAT_UNCOMPRESSED_R8G8B8A8,
                                      g_bytes_get_data(marked, NULL));
    if (image == NULL)
        return;
    if (self->texture == NULL)
        self->texture = grl_texture_new_from_image(image);
    else
        grl_texture_update(self->texture, image);
    if (self->app != NULL)
        clawt_lrg_app_wake(self->app);
}

/* Where the picture is drawn: scaled to fit the widget, centred. */
static void
mark_view_fit(ClawtLrgMarkView *self, gfloat *x, gfloat *y, gfloat *scale)
{
    LrgWidget *w = LRG_WIDGET(self);
    gfloat bw = lrg_widget_get_width(w);
    gfloat bh = lrg_widget_get_height(w);
    gfloat s = MIN(bw / (gfloat)self->width, bh / (gfloat)self->height);

    if (s <= 0.0f)
        s = 1.0f;
    *scale = s;
    *x = lrg_widget_get_world_x(w) + (bw - self->width * s) / 2.0f;
    *y = lrg_widget_get_world_y(w) + (bh - self->height * s) / 2.0f;
}

static void
mark_view_paint(LrgWidget *widget, LrgPaintList *list)
{
    ClawtLrgMarkView *self = CLAWT_LRG_MARK_VIEW(widget);
    GrlRectangle source = { 0.0f, 0.0f, 0.0f, 0.0f };
    GrlColor tint = { 255, 255, 255, 255 };
    gfloat x;
    gfloat y;
    gfloat s;

    if (self->texture == NULL || !grl_texture_is_valid(self->texture))
        return;
    source.width = (gfloat)self->width;
    source.height = (gfloat)self->height;
    mark_view_fit(self, &x, &y, &s);
    lrg_paint_list_image(list, self->texture, &source, x, y,
                         self->width * s, self->height * s, 0.0f, &tint);
}

static void
mark_view_measure(LrgWidget *widget, gfloat *width, gfloat *height)
{
    ClawtLrgMarkView *self = CLAWT_LRG_MARK_VIEW(widget);

    *width = (gfloat)self->width;
    *height = (gfloat)self->height;
}

/* A point in the widget's world coordinates in the picture's pixels. */
static void
mark_view_to_picture(ClawtLrgMarkView *self, gfloat wx, gfloat wy,
                     gdouble *px, gdouble *py, gdouble *scale)
{
    gfloat x;
    gfloat y;
    gfloat s;

    mark_view_fit(self, &x, &y, &s);
    *px = (wx - x) / s;
    *py = (wy - y) / s;
    if (scale != NULL)
        *scale = s;
}

/* A press in the editor: the ring tool moves things (a press off any
   mark puts the ring there), the drawing tools start a mark -- the same
   rules as the GTK editor. */
static void
mark_view_press(ClawtLrgMarkView *self, gdouble x, gdouble y, gdouble s)
{
    gint hit;

    self->start_x = self->last_x = x;
    self->start_y = self->last_y = y;
    self->active = -1;
    self->moving = FALSE;
    if (self->tool != CLAWT_POINT_MARK_POINTER) {
        self->active = clawt_point_markup_add(self->markup, self->tool,
                                              self->color, x, y);
        return;
    }
    hit = clawt_point_markup_hit(self->markup, x, y, 6.0 / s);
    if (hit < 0) {
        gint ring = clawt_point_markup_find(self->markup,
                                            CLAWT_POINT_MARK_POINTER);

        if (ring >= 0) {
            gdouble cx;
            gdouble cy;

            clawt_point_markup_get_point(self->markup, (guint)ring, 0, &cx,
                                         &cy);
            clawt_point_markup_move(self->markup, (guint)ring, x - cx,
                                    y - cy);
            hit = ring;
        } else {
            hit = clawt_point_markup_add(self->markup,
                                         CLAWT_POINT_MARK_POINTER,
                                         clawt_point_markup_color_nth(0, NULL),
                                         x, y);
        }
    }
    self->active = hit;
    self->moving = hit >= 0;
}

static void
mark_view_release(ClawtLrgMarkView *self)
{
    ClawtPointMarkKind kind;

    if (self->active >= 0 && !self->moving) {
        /* An arrow or a box that is a click, not a drag, is a slip. */
        kind = clawt_point_markup_get_kind(self->markup, (guint)self->active);
        if ((kind == CLAWT_POINT_MARK_ARROW || kind == CLAWT_POINT_MARK_BOX) &&
            fabs(self->last_x - self->start_x) < 3.0 &&
            fabs(self->last_y - self->start_y) < 3.0)
            clawt_point_markup_remove(self->markup, (guint)self->active);
    }
    self->active = -1;
    self->moving = FALSE;
    self->pressed = FALSE;
}

static gboolean
mark_view_handle_event(LrgWidget *widget, const LrgUIEvent *event)
{
    ClawtLrgMarkView *self = CLAWT_LRG_MARK_VIEW(widget);
    LrgUIEventType type = lrg_ui_event_get_event_type(event);
    gdouble x;
    gdouble y;
    gdouble s;

    if (type == LRG_UI_EVENT_KEY_DOWN) {
        return self->key_func != NULL &&
               self->key_func(lrg_ui_event_get_key(event),
                              lrg_ui_event_get_modifiers(event),
                              self->key_data);
    }
    if (type != LRG_UI_EVENT_MOUSE_BUTTON_DOWN &&
        type != LRG_UI_EVENT_MOUSE_BUTTON_UP &&
        type != LRG_UI_EVENT_MOUSE_MOVE)
        return FALSE;

    /* In the bubble: a double click opens the editor, nothing else. */
    if (!self->editable) {
        if (type == LRG_UI_EVENT_MOUSE_BUTTON_DOWN &&
            lrg_ui_event_get_button(event) == 0) {
            gint64 now = g_get_monotonic_time();

            if (now - self->last_press < 400 * 1000) {
                self->last_press = 0;
                g_signal_emit(self, mark_view_signals[MARK_VIEW_ACTIVATED], 0);
            } else {
                self->last_press = now;
            }
            return TRUE;
        }
        return FALSE;
    }

    mark_view_to_picture(self, lrg_ui_event_get_x(event),
                         lrg_ui_event_get_y(event), &x, &y, &s);
    switch (type) {
    case LRG_UI_EVENT_MOUSE_BUTTON_DOWN:
        if (lrg_ui_event_get_button(event) == 1) {
            /* A right click takes the mark under it away. */
            gint hit = clawt_point_markup_hit(self->markup, x, y, 6.0 / s);

            if (hit >= 0)
                clawt_point_markup_remove(self->markup, (guint)hit);
        } else if (lrg_ui_event_get_button(event) == 0) {
            self->pressed = TRUE;
            mark_view_press(self, x, y, s);
        }
        break;
    case LRG_UI_EVENT_MOUSE_MOVE:
        if (!self->pressed || self->active < 0)
            return FALSE;
        if (self->moving)
            clawt_point_markup_move(self->markup, (guint)self->active,
                                    x - self->last_x, y - self->last_y);
        else
            clawt_point_markup_extend(self->markup, (guint)self->active, x, y);
        self->last_x = x;
        self->last_y = y;
        break;
    case LRG_UI_EVENT_MOUSE_BUTTON_UP:
        if (!self->pressed)
            return FALSE;
        mark_view_release(self);
        break;
    default:
        return FALSE;
    }
    mark_view_refresh(self);
    return TRUE;
}

static void
mark_view_finalize(GObject *object)
{
    ClawtLrgMarkView *self = CLAWT_LRG_MARK_VIEW(object);

    g_clear_pointer(&self->base, g_bytes_unref);
    g_clear_object(&self->texture);
    g_clear_pointer(&self->markup, clawt_point_markup_unref);
    G_OBJECT_CLASS(clawt_lrg_mark_view_parent_class)->finalize(object);
}

static void
clawt_lrg_mark_view_class_init(ClawtLrgMarkViewClass *klass)
{
    GObjectClass *object_class = G_OBJECT_CLASS(klass);
    LrgWidgetClass *widget_class = LRG_WIDGET_CLASS(klass);

    object_class->finalize = mark_view_finalize;
    widget_class->paint = mark_view_paint;
    widget_class->measure = mark_view_measure;
    widget_class->handle_event = mark_view_handle_event;
    /**
     * ClawtLrgMarkView::activated:
     *
     * A double click on a picture that is not being edited.
     */
    mark_view_signals[MARK_VIEW_ACTIVATED] =
        g_signal_new("activated", G_TYPE_FROM_CLASS(klass), G_SIGNAL_RUN_LAST,
                     0, NULL, NULL, NULL, G_TYPE_NONE, 0);
}

static void
clawt_lrg_mark_view_init(ClawtLrgMarkView *self)
{
    self->active = -1;
    self->tool = CLAWT_POINT_MARK_POINTER;
    self->color = clawt_point_markup_color_nth(0, NULL);
}

/* A view of @base (@width x @height RGBA) with @markup (referenced, and
   edited in place when @editable). */
static ClawtLrgMarkView *
mark_view_new(ClawtLrgApp *app, GBytes *base, gint width, gint height,
              ClawtPointMarkup *markup, gboolean editable)
{
    ClawtLrgMarkView *self = g_object_new(CLAWT_LRG_TYPE_MARK_VIEW, NULL);

    self->app = app;
    self->base = g_bytes_ref(base);
    self->width = width;
    self->height = height;
    self->markup = markup != NULL ? clawt_point_markup_ref(markup) : NULL;
    self->editable = editable;
    lrg_widget_set_focusable(LRG_WIDGET(self), editable);
    mark_view_refresh(self);
    return self;
}

static void
mark_view_set_markup(ClawtLrgMarkView *self, ClawtPointMarkup *markup)
{
    if (markup != NULL)
        clawt_point_markup_ref(markup);
    g_clear_pointer(&self->markup, clawt_point_markup_unref);
    self->markup = markup;
    mark_view_refresh(self);
}

/* ── The mark-up dialog ──────────────────────────────────────────────── */

static void bubble_show_picture(LrgBubble *b);

typedef struct {
    LrgBubble          *b;
    ClawtLrgMarkView   *view;           /* weak: the dialog owns it */
    ClawtPointMarkup   *work;
    LrgWidget          *tool_buttons[4];
    GPtrArray          *color_buttons;
} PointEditor;

/* The bubble went first: Done has nowhere to put the marks. */
static void
point_editor_detach(gpointer editor)
{
    ((PointEditor *)editor)->b = NULL;
}

static void
point_editor_free(gpointer p)
{
    PointEditor *e = p;

    if (e->b != NULL && e->b->editor == e)
        e->b->editor = NULL;
    g_ptr_array_unref(e->color_buttons);
    clawt_point_markup_unref(e->work);
    g_free(e);
}

/* The active tool and colour carry the "primary" look. */
static void
point_editor_show_choice(PointEditor *e)
{
    guint i;

    for (i = 0; i < G_N_ELEMENTS(e->tool_buttons); i++) {
        lrg_widget_remove_class(e->tool_buttons[i], "primary");
        if ((guint)e->view->tool == i)
            lrg_widget_add_class(e->tool_buttons[i], "primary");
    }
    for (i = 0; i < e->color_buttons->len; i++) {
        LrgWidget *button = g_ptr_array_index(e->color_buttons, i);

        lrg_widget_remove_class(button, "primary");
        if (clawt_point_markup_color_nth(i, NULL) == e->view->color)
            lrg_widget_add_class(button, "primary");
    }
    clawt_lrg_app_wake(e->b->app);
}

static void
on_lrg_tool(LrgButton *button, gpointer user_data)
{
    PointEditor *e = user_data;

    e->view->tool = (ClawtPointMarkKind)GPOINTER_TO_INT(
        g_object_get_data(G_OBJECT(button), "clawt-mark-kind"));
    point_editor_show_choice(e);
}

static void
on_lrg_color(LrgButton *button, gpointer user_data)
{
    PointEditor *e = user_data;

    e->view->color = GPOINTER_TO_UINT(
        g_object_get_data(G_OBJECT(button), "clawt-mark-color"));
    point_editor_show_choice(e);
}

static void
on_lrg_undo(LrgButton *button, gpointer user_data)
{
    PointEditor *e = user_data;

    (void)button;
    clawt_point_markup_undo(e->work);
    mark_view_refresh(e->view);
}

static void
on_lrg_clear(LrgButton *button, gpointer user_data)
{
    PointEditor *e = user_data;

    (void)button;
    clawt_point_markup_clear(e->work);
    mark_view_refresh(e->view);
}

/* Back to the capture's own ring. */
static void
on_lrg_reset(LrgButton *button, gpointer user_data)
{
    PointEditor *e = user_data;

    (void)button;
    clawt_point_markup_unref(e->work);
    e->work = e->b->captured != NULL ? clawt_point_markup_copy(e->b->captured)
                                     : clawt_point_markup_new();
    mark_view_set_markup(e->view, e->work);
}

/* The same keys as the GTK editor: a letter a tool, a digit a colour,
   Ctrl+Z undo. */
static gboolean
point_editor_key(GrlKey key, LrgInputModifiers mods, gpointer user_data)
{
    PointEditor *e = user_data;

    if ((mods & LRG_INPUT_MODIFIER_CTRL) != 0) {
        if (key == GRL_KEY_Z) {
            on_lrg_undo(NULL, e);
            return TRUE;
        }
        return FALSE;
    }
    switch (key) {
    case GRL_KEY_R: e->view->tool = CLAWT_POINT_MARK_POINTER; break;
    case GRL_KEY_P: e->view->tool = CLAWT_POINT_MARK_PEN; break;
    case GRL_KEY_A: e->view->tool = CLAWT_POINT_MARK_ARROW; break;
    case GRL_KEY_B: e->view->tool = CLAWT_POINT_MARK_BOX; break;
    default:
        if (key >= GRL_KEY_ONE &&
            (guint)(key - GRL_KEY_ONE) < clawt_point_markup_color_count()) {
            e->view->color = clawt_point_markup_color_nth(
                (guint)(key - GRL_KEY_ONE), NULL);
            break;
        }
        return FALSE;
    }
    point_editor_show_choice(e);
    return TRUE;
}

static gboolean
on_point_editor_response(ClawtLrgApp *app, LrgDialog *dialog, gint response,
                       gpointer user_data)
{
    PointEditor *e = user_data;
    LrgBubble *b = e->b;

    (void)app; (void)dialog;
    if (response != 1 || b == NULL)
        return TRUE;
    if (b->context != NULL)
        clawt_point_context_set_markup(b->context, e->work);
    bubble_show_picture(b);
    return TRUE;
}

/**
 * clawt_lrg_point_markup_open:
 * @b: the bubble whose picture is marked up
 *
 * The mark-up dialog over the bubble: the picture large, the ring to
 * move onto what was meant, a pen, an arrow and a box in the library's
 * colours, undo, reset and clear.  Done gives the marks to the context
 * the sent picture is drawn from.
 */
static void
clawt_lrg_point_markup_open(LrgBubble *b)
{
    PointEditor *e;
    LrgWidget *content;
    LrgWidget *tools;
    LrgWidget *colors;
    ClawtPointMarkup *current;
    const gchar *names[] = { "Ring", "Pen", "Arrow", "Box" };
    guint i;

    if (b->base == NULL || b->context == NULL || b->editor != NULL)
        return;

    e = g_new0(PointEditor, 1);
    e->b = b;
    b->editor = e;
    e->color_buttons = g_ptr_array_new();
    current = clawt_point_context_get_markup(b->context);
    e->work = current != NULL ? clawt_point_markup_copy(current)
                              : clawt_point_markup_new();

    content = clawt_lrg_vbox(10.0f);
    tools = clawt_lrg_hbox(6.0f);
    for (i = 0; i < G_N_ELEMENTS(names); i++) {
        e->tool_buttons[i] = clawt_lrg_button(names[i], "flat",
                                              G_CALLBACK(on_lrg_tool), e);
        g_object_set_data(G_OBJECT(e->tool_buttons[i]), "clawt-mark-kind",
                          GINT_TO_POINTER((gint)i));
        clawt_lrg_take(tools, e->tool_buttons[i]);
    }
    clawt_lrg_take(tools, clawt_lrg_button("Undo", "flat",
                                           G_CALLBACK(on_lrg_undo), e));
    clawt_lrg_take(tools, clawt_lrg_button("Reset", "flat",
                                           G_CALLBACK(on_lrg_reset), e));
    clawt_lrg_take(tools, clawt_lrg_button("Clear", "flat",
                                           G_CALLBACK(on_lrg_clear), e));
    clawt_lrg_take(content, tools);

    colors = clawt_lrg_hbox(6.0f);
    for (i = 0; i < clawt_point_markup_color_count(); i++) {
        const gchar *name = NULL;
        guint32 rgba = clawt_point_markup_color_nth(i, &name);
        LrgWidget *button = clawt_lrg_button(name, "flat",
                                             G_CALLBACK(on_lrg_color), e);

        g_object_set_data(G_OBJECT(button), "clawt-mark-color",
                          GUINT_TO_POINTER(rgba));
        g_ptr_array_add(e->color_buttons, button);
        clawt_lrg_take(colors, button);
    }
    clawt_lrg_take(content, colors);

    e->view = mark_view_new(b->app, b->base, b->base_w, b->base_h, e->work,
                            TRUE);
    e->view->key_func = point_editor_key;
    e->view->key_data = e;
    lrg_widget_set_max_size(LRG_WIDGET(e->view), 960.0f, 540.0f);
    clawt_lrg_take(content, LRG_WIDGET(e->view));
    clawt_lrg_take(content, clawt_lrg_paragraph(
        "Click or drag the ring onto what you mean, or draw your own marks "
        "(R ring, P pen, A arrow, B box, 1-5 colours, Ctrl+Z undo).  "
        "Right-click a mark to remove it.", "dim"));
    point_editor_show_choice(e);

    clawt_lrg_dialog(b->app, "Mark up the picture", NULL, content, "Done",
                     FALSE, on_point_editor_response, e, point_editor_free);
    lrg_canvas_set_focused_widget(b->app->canvas, LRG_WIDGET(e->view));
}

static void
on_picture_activated(ClawtLrgMarkView *view, gpointer user_data)
{
    (void)view;
    clawt_lrg_point_markup_open(user_data);
}

static void
on_markup_clicked(LrgButton *button, gpointer user_data)
{
    (void)button;
    clawt_lrg_point_markup_open(user_data);
}

/* The bubble's picture and the line under it, from the context's marks. */
static void
bubble_show_picture(LrgBubble *b)
{
    g_autofree gchar *hint = NULL;

    if (b->view == NULL)
        return;
    mark_view_set_markup(b->view, clawt_point_context_get_markup(b->context));
    hint = clawt_point_markup_hint(clawt_point_context_get_markup(b->context));
    lrg_label_set_text(LRG_LABEL(b->picture_hint), hint);
    clawt_lrg_app_wake(b->app);
}

static void
open_bubble(ClawtLrgApp *app, ClawtPointContext *ctx,
            ClawtPointSettings *settings, const GError *refused,
            const gchar *agent, ClawtPointMode mode, GBytes *base,
            gint base_w, gint base_h)
{
    LrgBubble *b = g_new0(LrgBubble, 1);
    LrgWidget *content = clawt_lrg_vbox(10.0f);
    LrgWidget *chip = clawt_lrg_hbox(10.0f);
    LrgWidget *chip_text = clawt_lrg_vbox(2.0f);
    LrgWidget *who = clawt_lrg_hbox(8.0f);
    LrgWidget *actions = clawt_lrg_hbox(8.0f);
    const gchar *title = ctx != NULL
        ? clawt_point_context_get_window_title(ctx) : NULL;
    const gchar *app_id = ctx != NULL ? clawt_point_context_get_app_id(ctx)
                                      : NULL;
    g_autofree gchar *detail = NULL;
    LrgDialog *dialog;

    b->app = app;
    b->enter_mode = mode;
    b->requested = g_strdup(agent);
    b->session = clawt_point_session_new(app->client, settings);
    if (ctx != NULL)
        clawt_point_session_set_context(b->session, ctx);
    point_state.bubble = b;
    point_state.generation++;

    /* who answers */
    clawt_lrg_take(who, clawt_lrg_label("Ask", "dim"));
    b->picker_face = clawt_lrg_hbox(0.0f);
    clawt_lrg_add(who, b->picker_face);
    g_object_unref(b->picker_face);
    b->picker = clawt_lrg_label("…", NULL);
    clawt_lrg_add(who, b->picker);
    g_object_unref(b->picker);
    clawt_lrg_take(content, who);

    /* what was pointed at */
    if (refused != NULL) {
        clawt_lrg_take(chip_text, clawt_lrg_label("Nothing was captured",
                                                  "heading"));
        clawt_lrg_take(chip_text, clawt_lrg_paragraph(refused->message,
                                                      "warn"));
    } else {
        detail = clawt_point_context_chip_detail(ctx);
        clawt_lrg_take(chip_text, clawt_lrg_label(
            title != NULL ? title : app_id != NULL ? app_id
                                                   : "What you pointed at",
            "heading"));
        if (detail != NULL)
            clawt_lrg_take(chip_text, clawt_lrg_paragraph(detail, "dim"));
    }
    clawt_lrg_take(chip, chip_text);
    clawt_lrg_take(content, clawt_lrg_card(chip));
    /* The picture with its ring, what the ring means, and the way to
       change it: the GTK bubble's row, the same library line. */
    if (ctx != NULL) {
        ClawtPointMarkup *marks = clawt_point_context_get_markup(ctx);

        b->context = clawt_point_context_ref(ctx);
        if (marks != NULL)
            b->captured = clawt_point_markup_copy(marks);
    }
    if (base != NULL && b->context != NULL) {
        LrgWidget *row = clawt_lrg_hbox(8.0f);

        b->base = g_bytes_ref(base);
        b->base_w = base_w;
        b->base_h = base_h;
        b->view = mark_view_new(app, base, base_w, base_h,
                                clawt_point_context_get_markup(ctx), FALSE);
        lrg_widget_set_max_size(LRG_WIDGET(b->view), 480.0f, 180.0f);
        g_signal_connect(b->view, "activated",
                         G_CALLBACK(on_picture_activated), b);
        clawt_lrg_take(content, LRG_WIDGET(b->view));
        b->picture_hint = clawt_lrg_label("", "dim");
        lrg_widget_set_fill_weight(b->picture_hint, 1.0f);
        lrg_label_set_ellipsize(LRG_LABEL(b->picture_hint), TRUE);
        clawt_lrg_take(row, b->picture_hint);
        clawt_lrg_take(row, clawt_lrg_button("Mark up…", "flat",
                                             G_CALLBACK(on_markup_clicked),
                                             b));
        clawt_lrg_take(content, row);
        bubble_show_picture(b);
    }

    /* the conversation, its status line, and the entry */
    b->conversation = clawt_lrg_vbox(8.0f);
    clawt_lrg_add(content, b->conversation);
    g_object_unref(b->conversation);
    b->status = clawt_lrg_paragraph("", "dim");
    clawt_lrg_add(content, b->status);
    g_object_unref(b->status);
    b->entry = clawt_lrg_entry(NULL, mode == CLAWT_POINT_MODE_ASK
                                     ? "Ask about this…"
                                     : "Describe the work item…");
    g_signal_connect(b->entry, "submitted", G_CALLBACK(on_submitted), b);
    clawt_lrg_add(content, b->entry);
    g_object_unref(b->entry);
    clawt_lrg_take(actions, clawt_lrg_paragraph(
        mode == CLAWT_POINT_MODE_ASK
        ? "Enter asks · Ctrl+Enter logs a work item"
        : "Enter logs a work item · Ctrl+Enter asks", "dim"));
    clawt_lrg_take(actions, clawt_lrg_button("Open in full chat", "flat",
                                             G_CALLBACK(on_open_full), b));
    clawt_lrg_take(actions, clawt_lrg_button("Log work item", NULL,
                                             G_CALLBACK(on_work_clicked), b));
    clawt_lrg_take(content, actions);

    g_signal_connect(b->session, "changed", G_CALLBACK(on_session_changed),
                     b);
    b->event_handler = g_signal_connect(app->client, "event",
                                        G_CALLBACK(on_client_event), b);
    redraw(b);

    dialog = clawt_lrg_dialog(app, "Point and Chat", NULL, content,
                              mode == CLAWT_POINT_MODE_ASK ? "Ask"
                                                           : "Log work item",
                              FALSE, on_dialog_response, b, bubble_free);
    g_set_weak_pointer(&b->dialog, dialog);
    g_object_unref(dialog);
    lrg_canvas_set_focused_widget(app->canvas, b->entry);

    clawt_lrg_request(app, "agent.list", NULL, CLAWT_LRG_REQUEST_NONE, on_agents,
                      GUINT_TO_POINTER(point_state.generation), NULL);
}

/* ── From the key to the bubble ──────────────────────────────────────── */

typedef struct {
    ClawtLrgApp        *app;
    gchar              *agent;
    ClawtPointMode      mode;
    ClawtPointSettings *settings;
    ClawtPointContext  *context;
    GError             *refused;
    GBytes             *base;
    gint                base_w;
    gint                base_h;
} Opening;

static void
opening_free(Opening *o)
{
    g_free(o->agent);
    clawt_point_settings_free(o->settings);
    g_clear_pointer(&o->context, clawt_point_context_unref);
    g_clear_error(&o->refused);
    g_clear_pointer(&o->base, g_bytes_unref);
    g_free(o);
}

/* On a worker: the picture's pixels, decoded from the capture's PNG, so
   the frame loop never waits on a decoder. */
static void
decode_picture(GTask *task, gpointer source, gpointer data,
               GCancellable *cancellable)
{
    Opening *o = data;
    GBytes *png;

    (void)source; (void)cancellable;
    png = o->context != NULL ? clawt_point_context_get_image(o->context)
                             : NULL;
    if (png != NULL)
        o->base = clawt_point_image_decode_png(png, &o->base_w, &o->base_h,
                                               NULL);
    g_task_return_boolean(task, TRUE);
}

static void
on_decoded(GObject *source, GAsyncResult *res, gpointer user_data)
{
    Opening *o = g_task_get_task_data(G_TASK(res));

    (void)source; (void)user_data;
    point_state.capturing = FALSE;
    open_bubble(o->app, o->context, o->settings, o->refused, o->agent,
                o->mode, o->base, o->base_w, o->base_h);
}

static void
on_captured(GObject *source, GAsyncResult *res, gpointer user_data)
{
    Opening *o = user_data;
    GTask *task;

    (void)source;
    o->context = clawt_point_capture_finish(res, &o->refused);
    g_main_context_push_thread_default(o->app->context);
    task = g_task_new(NULL, NULL, on_decoded, NULL);
    g_task_set_task_data(task, o, (GDestroyNotify)opening_free);
    g_task_run_in_thread(task, decode_picture);
    g_object_unref(task);
    g_main_context_pop_thread_default(o->app->context);
}

/* On a worker: point.yaml, before the capture. */
static void
load_settings(GTask *task, gpointer source, gpointer data,
              GCancellable *cancellable)
{
    Opening *o = data;

    (void)source; (void)cancellable;
    o->settings = clawt_point_settings_load(NULL, NULL);
    if (o->settings == NULL)
        o->settings = clawt_point_settings_new();
    g_task_return_boolean(task, TRUE);
}

static void
on_settings_loaded(GObject *source, GAsyncResult *res, gpointer user_data)
{
    Opening *o = user_data;

    (void)source; (void)res;
    g_main_context_push_thread_default(o->app->context);
    clawt_point_capture_async(o->settings, NULL, on_captured, o);
    g_main_context_pop_thread_default(o->app->context);
}

void
clawt_lrg_point_open(ClawtLrgApp *app, const gchar *agent,
                     ClawtPointMode mode)
{
    Opening *o;
    GTask *task;

    if (point_state.capturing)
        return;
    /* one bubble: a second key press replaces the first */
    if (point_state.bubble != NULL && point_state.bubble->dialog != NULL)
        clawt_lrg_dialog_close(point_state.bubble->dialog);
    point_state.capturing = TRUE;
    o = g_new0(Opening, 1);
    o->app = app;
    o->agent = (agent != NULL && *agent != '\0') ? g_strdup(agent) : NULL;
    o->mode = mode;
    g_main_context_push_thread_default(app->context);
    task = g_task_new(NULL, NULL, on_settings_loaded, o);
    g_task_set_task_data(task, o, NULL);
    g_task_run_in_thread(task, load_settings);
    g_object_unref(task);
    g_main_context_pop_thread_default(app->context);
    clawt_lrg_app_wake(app);
}

/* ── org.clawtilla.Lrg.Point ─────────────────────────────────────────── */

static void
on_point_called(GDBusConnection *conn, const gchar *sender,
                const gchar *path, const gchar *iface, const gchar *method,
                GVariant *params, GDBusMethodInvocation *inv,
                gpointer user_data)
{
    const gchar *agent = NULL;
    const gchar *mode = NULL;
    gint value = CLAWT_POINT_MODE_ASK;

    (void)conn; (void)sender; (void)path; (void)iface; (void)method;
    g_variant_get(params, "(&s&s)", &agent, &mode);
    clawt_enum_from_nick(CLAWT_TYPE_POINT_MODE, mode, &value);
    clawt_lrg_point_open(user_data, agent, (ClawtPointMode)value);
    g_dbus_method_invocation_return_value(inv, NULL);
}

static const GDBusInterfaceVTable point_vtable = {
    on_point_called, NULL, NULL, { NULL }
};

static void
on_bus_acquired(GDBusConnection *conn, const gchar *name, gpointer user_data)
{
    g_autoptr(GError) error = NULL;

    (void)name;
    point_state.registration = g_dbus_connection_register_object(
        conn, POINT_BUS_PATH, point_state.info->interfaces[0], &point_vtable,
        user_data, NULL, &error);
    if (point_state.registration == 0)
        g_warning("Point and Chat: %s", error->message);
}

static void
on_shortcut_activated(ClawtPointShortcut *shortcut, gpointer user_data)
{
    (void)shortcut;
    clawt_lrg_point_open(user_data, NULL, CLAWT_POINT_MODE_ASK);
}

static void
on_shortcut_bound(GObject *source, GAsyncResult *res, gpointer user_data)
{
    g_autoptr(GError) error = NULL;

    (void)user_data;
    if (!clawt_point_shortcut_bind_finish(CLAWT_POINT_SHORTCUT(source), res,
                                          NULL, &error))
        g_message("Point and Chat key: %s (a desktop shortcut running "
                  "`clawtilla point` works instead)", error->message);
}

void
clawt_lrg_point_install(ClawtLrgApp *app)
{
    g_autoptr(GError) error = NULL;

    point_state.app = app;
    point_state.info = g_dbus_node_info_new_for_xml(point_xml, &error);
    g_assert_no_error(error);

    /* Both bound to the app's context, which it runs once a frame. */
    g_main_context_push_thread_default(app->context);
    point_state.owner_id = g_bus_own_name(G_BUS_TYPE_SESSION, POINT_BUS_NAME,
                                          G_BUS_NAME_OWNER_FLAGS_NONE,
                                          on_bus_acquired, NULL, NULL,
                                          app, NULL);
    point_state.shortcut = clawt_point_shortcut_new();
    g_signal_connect(point_state.shortcut, "activated",
                     G_CALLBACK(on_shortcut_activated), app);
    clawt_point_shortcut_bind_async(point_state.shortcut, NULL,
                                    "Point and Chat: ask an agent about "
                                    "what the pointer is on",
                                    NULL, on_shortcut_bound, app);
    g_main_context_pop_thread_default(app->context);
}

void
clawt_lrg_point_uninstall(ClawtLrgApp *app)
{
    (void)app;
    if (point_state.owner_id != 0)
        g_bus_unown_name(point_state.owner_id);
    point_state.owner_id = 0;
    g_clear_object(&point_state.shortcut);
    g_clear_pointer(&point_state.info, g_dbus_node_info_unref);
}

/* ── Settings: a group on the Appearance page, as in GTK ─────────────── */

static ClawtPointSettings *prefs_settings;

static void
on_pref_saved(GObject *source, GAsyncResult *result, gpointer user_data)
{
    g_autoptr(GError) error = NULL;
    g_autofree gchar *line = NULL;

    (void)source;
    if (clawt_point_settings_set_key_finish(result, &error))
        return;
    line = g_strdup_printf("That setting was not saved: %s", error->message);
    clawt_lrg_toast(user_data, line);
}

static void
prefs_set(ClawtLrgApp *app, const gchar *key, const gchar *text)
{
    g_autoptr(GError) error = NULL;

    if (!clawt_point_settings_set_text(prefs_settings, key, text, &error)) {
        clawt_lrg_toast(app, error->message);
        return;
    }
    g_main_context_push_thread_default(app->context);
    /* that key alone: another client writes this file too */
    clawt_point_settings_set_key_async(NULL, key, text, NULL, on_pref_saved,
                                       app);
    g_main_context_pop_thread_default(app->context);
}

static void
on_pref_switch(LrgCheckbox *toggle, gboolean active, gpointer user_data)
{
    prefs_set(user_data, g_object_get_data(G_OBJECT(toggle), "key"),
              active ? "true" : "false");
}

static void
on_pref_entry(LrgTextInput *input, gpointer user_data)
{
    prefs_set(user_data, g_object_get_data(G_OBJECT(input), "key"),
              clawt_lrg_entry_text(LRG_WIDGET(input)));
}

static void
on_pref_combo(LrgComboBox *combo, gpointer user_data)
{
    prefs_set(user_data, g_object_get_data(G_OBJECT(combo), "key"),
              clawt_lrg_combo_id(LRG_WIDGET(combo)));
}

void
clawt_lrg_point_add_prefs(ClawtLrgApp *app, LrgWidget *body)
{
    LrgWidget *form = clawt_lrg_form_new();
    guint i;

    /* as the file is now, not as it was the first time this was drawn */
    g_clear_pointer(&prefs_settings, clawt_point_settings_free);
    prefs_settings = clawt_point_settings_load(NULL, NULL);
    if (prefs_settings == NULL)
        prefs_settings = clawt_point_settings_new();
    clawt_lrg_take(body, clawt_lrg_section("Point and Chat"));
    clawt_lrg_take(body, clawt_lrg_paragraph(
        "Point at anything on the screen and press the key -- or run "
        "`clawtilla point` -- to ask an agent about it. This machine's "
        "settings (point.yaml), not the fleet's.", "dim"));

    /* every key of the table, its control by its type */
    for (i = 0; i < clawt_point_setting_count(); i++) {
        const ClawtPointSettingInfo *info = clawt_point_setting_nth(i);
        g_autofree gchar *text = clawt_point_settings_get_text(prefs_settings,
                                                               info->key);
        LrgWidget *control = NULL;

        switch (info->type) {
        case CLAWT_POINT_SETTING_BOOLEAN:
            control = clawt_lrg_switch(info->title,
                                       g_strcmp0(text, "true") == 0);
            g_signal_connect(control, "toggled", G_CALLBACK(on_pref_switch),
                             app);
            break;
        case CLAWT_POINT_SETTING_STRING:
        case CLAWT_POINT_SETTING_STRINGS:
        case CLAWT_POINT_SETTING_INTEGER:
            control = clawt_lrg_entry(text, info->default_text);
            g_signal_connect(control, "submitted", G_CALLBACK(on_pref_entry),
                             app);
            break;
        case CLAWT_POINT_SETTING_CHOICE:
            control = clawt_lrg_combo(info->choices, info->choices, text);
            g_signal_connect(control, "changed", G_CALLBACK(on_pref_combo),
                             app);
            break;
        }
        g_object_set_data(G_OBJECT(control), "key", (gpointer)info->key);
        /* the form takes the control's reference */
        clawt_lrg_form_add(form, info->title, control, info->doc);
    }
    clawt_lrg_take(body, form);
}
