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

static void
on_sent(GObject *source, GAsyncResult *res, gpointer user_data)
{
    g_autoptr(GError) error = NULL;

    (void)user_data;
    /* a failure is the session's status line */
    clawt_point_session_send_finish(CLAWT_POINT_SESSION(source), res, &error);
}

static void
bubble_send(LrgBubble *b, ClawtPointMode mode)
{
    const gchar *text = clawt_lrg_entry_text(b->entry);

    g_main_context_push_thread_default(b->app->context);
    clawt_point_session_send_async(b->session, mode, text, NULL, on_sent,
                                   NULL);
    g_main_context_pop_thread_default(b->app->context);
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
        lrg_dialog_close(b->dialog);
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

static void
bubble_free(gpointer p)
{
    LrgBubble *b = p;

    if (b->event_handler != 0)
        g_signal_handler_disconnect(b->app->client, b->event_handler);
    g_clear_object(&b->session);
    g_free(b->requested);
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

/* A texture from a PNG the capture made, decoded by graylib (which
   loads images by filename and picks the decoder by extension). */
static LrgWidget *
picture_of(GBytes *png)
{
    g_autofree gchar *path = NULL;
    g_autoptr(GrlImage) image = NULL;
    GrlTexture *texture;
    LrgImage *picture;
    gint fd;

    if (png == NULL)
        return NULL;
    fd = g_file_open_tmp("clawtilla-point-XXXXXX.png", &path, NULL);
    if (fd < 0)
        return NULL;
    close(fd);
    if (!g_file_set_contents(path, g_bytes_get_data(png, NULL),
                             (gssize)g_bytes_get_size(png), NULL)) {
        g_unlink(path);
        return NULL;
    }
    image = grl_image_new_from_file(path);
    g_unlink(path);
    if (image == NULL || grl_image_get_width(image) <= 0)
        return NULL;
    texture = grl_texture_new_from_image(image);
    picture = lrg_image_new();
    lrg_image_set_scale_mode(picture, LRG_IMAGE_SCALE_MODE_FIT);
    lrg_image_set_texture(picture, texture);
    lrg_widget_set_max_size(LRG_WIDGET(picture), 480.0f, 180.0f);
    g_object_unref(texture);
    return LRG_WIDGET(picture);
}

static void
open_bubble(ClawtLrgApp *app, ClawtPointContext *ctx,
            ClawtPointSettings *settings, const GError *refused,
            const gchar *agent, ClawtPointMode mode)
{
    LrgBubble *b = g_new0(LrgBubble, 1);
    LrgWidget *content = clawt_lrg_vbox(10.0f);
    LrgWidget *chip = clawt_lrg_hbox(10.0f);
    LrgWidget *chip_text = clawt_lrg_vbox(2.0f);
    LrgWidget *who = clawt_lrg_hbox(8.0f);
    LrgWidget *actions = clawt_lrg_hbox(8.0f);
    LrgWidget *picture;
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
    picture = picture_of(ctx != NULL ? clawt_point_context_get_image(ctx)
                                     : NULL);
    if (picture != NULL)
        clawt_lrg_take(content, picture);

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
    b->dialog = dialog;
    g_object_add_weak_pointer(G_OBJECT(dialog), (gpointer *)&b->dialog);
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
} Opening;

static void
opening_free(Opening *o)
{
    g_free(o->agent);
    clawt_point_settings_free(o->settings);
    g_free(o);
}

static void
on_captured(GObject *source, GAsyncResult *res, gpointer user_data)
{
    Opening *o = user_data;
    g_autoptr(GError) error = NULL;
    g_autoptr(ClawtPointContext) ctx = clawt_point_capture_finish(res,
                                                                  &error);

    (void)source;
    point_state.capturing = FALSE;
    open_bubble(o->app, ctx, o->settings, error, o->agent, o->mode);
    opening_free(o);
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
        lrg_dialog_close(point_state.bubble->dialog);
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
prefs_save_thread(GTask *task, gpointer source, gpointer data,
                  GCancellable *cancellable)
{
    (void)source; (void)cancellable;
    clawt_point_settings_save(data, NULL, NULL);
    g_task_return_boolean(task, TRUE);
}

static void
prefs_set(ClawtLrgApp *app, const gchar *key, const gchar *text)
{
    g_autoptr(GError) error = NULL;
    GTask *task;

    if (!clawt_point_settings_set_text(prefs_settings, key, text, &error)) {
        clawt_lrg_toast(app, error->message);
        return;
    }
    g_main_context_push_thread_default(app->context);
    task = g_task_new(NULL, NULL, NULL, NULL);
    g_task_set_task_data(task, clawt_point_settings_copy(prefs_settings),
                         (GDestroyNotify)clawt_point_settings_free);
    g_task_run_in_thread(task, prefs_save_thread);
    g_object_unref(task);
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

    if (prefs_settings == NULL) {
        prefs_settings = clawt_point_settings_load(NULL, NULL);
        if (prefs_settings == NULL)
            prefs_settings = clawt_point_settings_new();
    }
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
