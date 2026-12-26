/*
 * lrg-chat.c - The Chat page
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * The transcript, the composer, what a message and a conversation can be
 * made to do, and the slash commands the composer answers: the libregnum
 * half of clients/gtk/gtk-chat.c and gtk-follow.c, plus the chat's share
 * of clawt-window.c's event handling -- unread counts and typing levels
 * are kept here, in one place, for the whole window.
 *
 * Every request is async (clawt_lrg_request()), so where GTK waits inside
 * a function this file continues in a reply callback; the generation
 * counter does the job GTK's nested-wait guards did.  Everything the
 * page decides is in lrg-chat-model.c.
 */

#include "clawt-lrg.h"
#include "clawt-lrg-chat-model.h"

#include <glib/gstdio.h>
#include <graylib.h>
#include <raylib.h>
#include <string.h>
#include <unistd.h>

/*
 * The column's geometry.  A body starts past the avatar by the gutter;
 * the composer stands on the same line through CHAT_BODY_INSET, because
 * the entry's frame is the strongest vertical on the page and it belongs
 * under the text, not in the column deliberately left empty.
 */
#define CHAT_ROW_MARGIN        12
#define CHAT_AVATAR            40
#define CHAT_GUTTER            (CHAT_AVATAR + CHAT_ROW_MARGIN)
#define CHAT_BODY_INSET        clawt_chat_body_inset(CHAT_ROW_MARGIN, \
                                                     CHAT_GUTTER)

/*
 * The three breaks a reader sees, in order: a paragraph inside a message
 * (markdown's own), a new message inside a run, a new run.  A message gap
 * at or below a paragraph's reads as one wall of text.
 */
#define CHAT_PARAGRAPH_SPACING 18
#define CHAT_MESSAGE_SPACING   24
#define CHAT_RUN_SPACING       30

/* How many live steps are kept: a long turn must not grow without end. */
#define CHAT_MAX_STEPS         200

/* How many of a freshly loaded history fly in; the rest just appear. */
#define CHAT_HISTORY_ENTRANCES 8

typedef enum {
    COMPLETION_COMMAND,
    COMPLETION_MENTION,
    COMPLETION_EMOJI     /* a :shortcode: being typed (0.83.0) */
} CompletionKind;

typedef struct {
    CompletionKind  kind;
    gchar          *value;
    gboolean        takes_argument;
    LrgWidget      *widget;    /* borrowed: the row in the list */
} Completion;

typedef struct {
    gchar  *name;
    GBytes *bytes;
} PendingFile;

typedef struct {
    ClawtLrgApp *app;

    /* ── widgets ── */
    LrgWidget   *page;
    LrgWidget   *conversation_bar;
    LrgWidget   *conversation_button;
    LrgWidget   *session_bar;
    LrgWidget   *session_button;
    LrgWidget   *scroll;
    LrgWidget   *column;
    LrgWidget   *transcript;
    LrgWidget   *live_steps;     /* borrowed: the running turn's block */
    LrgWidget   *unread_rule;    /* borrowed: "New messages" in the text */
    LrgWidget   *jump;           /* the pill over the transcript */
    LrgWidget   *composer;
    LrgWidget   *activity;
    LrgWidget   *activity_label;
    LrgWidget   *completions;
    LrgWidget   *completion_card;
    LrgWidget   *attachments;
    LrgWidget   *editor;
    LrgWidget   *stop_button;
    LrgWidget   *send_button;

    /* remote view (docs/remote-view.org): the eye, Drive, the banner */
    LrgWidget   *view_switch;
    LrgWidget   *view_drive;
    LrgWidget   *view_banner;
    LrgWidget   *view_banner_label;
    gboolean     view_syncing;
    GSource     *view_timer;
    gchar       *view_context_line;
    LrgWidget   *char_probe;     /* "0000000000", for a measure in ch */
    GSimpleActionGroup *actions;

    /* ── what is on screen ── */
    gboolean     primed;         /* the first refresh has run */
    gchar       *key;            /* agent id or room id loaded */
    gchar       *room;           /* the room the daemon resolved */
    gchar       *conversation;   /* a peer, when reading one */
    gchar       *session_room;   /* session:<agent>:<sid>, when one is open */
    gchar       *session_sid;
    gchar       *session_name;
    const gchar *appending_id;   /* the message being drawn, borrowed (#152) */
    JsonNode    *appending_reactions; /* ...and its reactions, borrowed (0.83.0) */
    gchar       *open_peer;      /* --open's peer, for the next settle */
    guint        history_generation;
    guint        history_inflight;
    GPtrArray   *arrived;        /* ClawtEvent, heard while one was in flight */
    GHashTable  *shown;          /* message ids drawn */
    ClawtLrgRun  run;
    guint        run_round;      /* the group room's round last drawn */
    GPtrArray   *steps;          /* the running turn's, for the live block */
    gboolean     can_interrupt;

    /*
     * The decisions asked from the room on screen, drawn inline: the
     * records (ClawtDecision, oldest first), their cards (id -> card,
     * borrowed from the transcript) and the ones with a press in flight,
     * whose buttons are not drawn until the daemon answers -- a double
     * tap's second press has nothing to land on.
     */
    GPtrArray   *decisions;
    GHashTable  *decision_cards;
    GHashTable  *decision_pressing;

    /* ── following the live edge ── */
    gboolean     following;
    gboolean     auto_scrolling;
    gboolean     jump_instantly;
    gfloat       last_scroll;
    gint         measure;
    gfloat       measured_in;    /* the width it was resolved against */

    /* ── the composer ── */
    GPtrArray   *pending;        /* PendingFile */
    GHashTable  *drafts;         /* key -> text, this run */
    GPtrArray   *rows;           /* Completion */
    gint         highlight;
    JsonNode    *skill_commands; /* cached while the line is a command */
    guint        skill_generation; /* the selection they were asked for */
    gboolean     skill_asked;
    gboolean     sending;

    /* ── the connection this state describes ── */
    gint64       connected_at;
    ClawtClient *client_seen;
} Chat;

/* The most completion rows drawn at once; the rest are counted, not built. */
#define COMPLETION_MAX_ROWS (12)

static Chat chat;

static void append_local(ClawtLrgApp *app, const gchar *text);
static void load_history(ClawtLrgApp *app);
static void fill_conversation_bar(ClawtLrgApp *app);
static gchar *editor_text(void);
static void send_text(ClawtLrgApp *app, const gchar *text);
static void draw_live_message(ClawtLrgApp *app, ClawtEvent *event);
static void entry_changed(ClawtLrgApp *app);
static void conversation_action(ClawtLrgApp *app, const gchar *action);

/* Defined with the attachments, used by the menus before them. */
static gchar *attachment_cache_path(const gchar *id);
static gchar *attachment_display_name(const gchar *path);

/* ── Small helpers ────────────────────────────────────────────────── */

static gfloat
px(ClawtLrgApp *app, gfloat value)
{
    return value * (gfloat)app->scale;
}

/* The room selected as a room, or NULL when an agent is. */
static const gchar *
room_entry(ClawtLrgApp *app)
{
    return (app->agent_id == NULL) ? app->room_id : NULL;
}

/* What the selection is called: an export's name, a draft's key. */
static const gchar *
selected_label(ClawtLrgApp *app)
{
    return (app->agent_id != NULL) ? app->agent_id : app->room_id;
}

/*
 * Where a message typed now goes: the group room, the open named session,
 * or the agent.  NULL in a peer conversation, which is read and not
 * written.
 */
static const gchar *
send_target(ClawtLrgApp *app)
{
    if (room_entry(app) != NULL)
        return room_entry(app);

    if (chat.session_room != NULL)
        return chat.session_room;

    return (chat.conversation == NULL) ? app->agent_id : NULL;
}

/*
 * Something for the person about @target.  In its conversation while that
 * is the one on screen; a toast once they have moved on, because a line
 * in another agent's transcript reads as being about that agent.
 */
static void
say_about(ClawtLrgApp *app, const gchar *target, const gchar *text)
{
    if (g_strcmp0(target, send_target(app)) == 0)
        append_local(app, text);
    else
        clawt_lrg_toast(app, text);
}

static void
completion_free(gpointer data)
{
    Completion *row = data;

    g_free(row->value);
    g_free(row);
}

static void
pending_file_free(gpointer data)
{
    PendingFile *file = data;

    g_free(file->name);
    g_clear_pointer(&file->bytes, g_bytes_unref);
    g_free(file);
}

/*
 * The state describes one daemon.  A client switched to another one
 * starts again: whatever that daemon replays happened before this window
 * met it, and a draft keyed on an id may name somebody else's agent.
 */
static void
notice_connection(ClawtLrgApp *app)
{
    if (chat.client_seen == app->client)
        return;

    chat.client_seen = app->client;
    chat.connected_at = g_get_real_time();

    if (chat.drafts != NULL)
        g_hash_table_remove_all(chat.drafts);

    if (chat.shown != NULL)
        g_hash_table_remove_all(chat.shown);

    g_clear_pointer(&chat.key, g_free);
    g_clear_pointer(&chat.room, g_free);
    g_clear_pointer(&chat.conversation, g_free);
    g_clear_pointer(&chat.session_room, g_free);
    g_clear_pointer(&chat.session_sid, g_free);
    g_clear_pointer(&chat.session_name, g_free);
    chat.primed = FALSE;

    /* a send still out is the last daemon's; it does not hold this one's */
    chat.sending = FALSE;
}

/* ── A row that can be clicked ────────────────────────────────────── */

/*
 * The same construction as the sidebar's: a surface holding the content
 * and an invisible catcher over it that turns press-and-release into a
 * click.  Right presses are left alone so they bubble to a context menu.
 */
typedef void (*Clicked)(ClawtLrgApp *app, gpointer user_data);

typedef struct {
    ClawtLrgApp    *app;
    Clicked         func;
    gpointer        user_data;
    GDestroyNotify  destroy;
} Clicker;

static void
clicker_free(gpointer data)
{
    Clicker *clicker = data;

    if (clicker->destroy != NULL)
        clicker->destroy(clicker->user_data);

    g_free(clicker);
}

static gboolean
on_catcher_event(LrgCustomWidget *widget, LrgUIEvent *event,
                 gpointer user_data)
{
    Clicker *clicker = user_data;

    if (lrg_ui_event_get_button(event) != GRL_MOUSE_BUTTON_LEFT)
        return FALSE;

    if (lrg_ui_event_get_event_type(event) == LRG_UI_EVENT_MOUSE_BUTTON_DOWN)
        return TRUE;

    if (lrg_ui_event_get_event_type(event) == LRG_UI_EVENT_MOUSE_BUTTON_UP) {
        if (lrg_widget_contains_point(LRG_WIDGET(widget),
                                      lrg_ui_event_get_x(event),
                                      lrg_ui_event_get_y(event)))
            clicker->func(clicker->app, clicker->user_data);

        clawt_lrg_app_wake(clicker->app);
        return TRUE;
    }

    return FALSE;
}

static LrgWidget *
clickable_new(ClawtLrgApp *app, LrgWidget *content, const gchar *style_class,
              Clicked func, gpointer user_data, GDestroyNotify destroy)
{
    LrgPanel *surface = lrg_panel_new();
    LrgCustomWidget *catcher = lrg_custom_widget_new();
    Clicker *clicker = g_new0(Clicker, 1);

    clicker->app = app;
    clicker->func = func;
    clicker->user_data = user_data;
    clicker->destroy = destroy;

    lrg_panel_set_fill_children(surface, TRUE);
    lrg_panel_set_elevation(surface, 0);
    lrg_panel_set_border_color(surface, NULL);
    lrg_container_set_padding(LRG_CONTAINER(surface), 0.0f);
    lrg_widget_add_class(LRG_WIDGET(surface),
                         style_class != NULL ? style_class : "clawt-row");
    lrg_widget_remove_class(content, "clawt-row");
    clawt_lrg_take(LRG_WIDGET(surface), content);

    lrg_custom_widget_set_paint_box(catcher, FALSE);
    g_signal_connect_data(catcher, "event", G_CALLBACK(on_catcher_event),
                          clicker,
                          (GClosureNotify)(void (*)(void))clicker_free, 0);
    clawt_lrg_take(LRG_WIDGET(surface), LRG_WIDGET(catcher));

    return LRG_WIDGET(surface);
}

/* A horizontal rule that takes whatever width it is given. */
static LrgWidget *
rule_new(void)
{
    LrgSeparator *line = lrg_separator_new_with_orientation(
        LRG_ORIENTATION_HORIZONTAL);

    lrg_widget_set_fill_weight(LRG_WIDGET(line), 1.0f);
    lrg_widget_set_valign(LRG_WIDGET(line), LRG_ALIGN_CENTER);
    return LRG_WIDGET(line);
}

/* ── Images ───────────────────────────────────────────────────────── */

/*
 * Decoded straight to the size it is drawn at, never larger: a size
 * request is no cap anywhere, and a transcript of screenshots held at
 * full resolution is memory nobody asked to spend.
 */
static GrlTexture *
texture_fit(GrlImage *image, gint max_width, gint max_height)
{
    gint width = grl_image_get_width(image);
    gint height = grl_image_get_height(image);
    gdouble shrink;

    if (width <= 0 || height <= 0)
        return NULL;

    /* scale down only: a small picture at its own size, not blown up */
    shrink = MIN(1.0, MIN((gdouble)max_width / width,
                          (gdouble)max_height / height));

    if (shrink < 1.0)
        grl_image_resize(image, MAX(1, (gint)(width * shrink)),
                         MAX(1, (gint)(height * shrink)));

    return grl_texture_new_from_image(image);
}

static LrgWidget *
image_widget(GrlTexture *texture, gfloat corner)
{
    LrgImage *image = lrg_image_new_with_texture(texture);
    gfloat w = (gfloat)grl_texture_get_width(texture);
    gfloat h = (gfloat)grl_texture_get_height(texture);

    lrg_image_set_scale_mode(image, LRG_IMAGE_SCALE_MODE_FIT);
    lrg_image_set_corner_radius(image, corner);
    lrg_widget_set_min_size(LRG_WIDGET(image), w, h);
    lrg_widget_set_max_size(LRG_WIDGET(image), w, h);
    return LRG_WIDGET(image);
}

/* Bytes to a texture, through a file named after their magic number. */
static GrlTexture *
texture_from_bytes(const guchar *data, gsize length, gint max_width,
                   gint max_height)
{
    const gchar *mime = clawt_avatar_sniff_mime_type(data, length);
    g_autofree gchar *template = NULL;
    g_autofree gchar *path = NULL;
    g_autoptr(GrlImage) image = NULL;
    GrlTexture *texture = NULL;
    gint fd;

    if (mime == NULL)
        return NULL;

    template = clawt_lrg_image_template("clawtilla-picture", mime);
    if (template == NULL)
        return NULL;
    fd = g_file_open_tmp(template, &path, NULL);

    if (fd < 0)
        return NULL;

    close(fd);

    if (g_file_set_contents(path, (const gchar *)data, (gssize)length, NULL)) {
        image = grl_image_new_from_file(path);

        if (image != NULL)
            texture = texture_fit(image, max_width, max_height);
    }

    g_unlink(path);
    return texture;
}

/*
 * One picture full size, beside the conversation.  A dialog rather than
 * a window, because this canvas is the only window -- but its content is
 * the picture at its own size or shrunk to fit, never blown up.
 */
static void
show_picture(ClawtLrgApp *app, const gchar *title, GrlTexture *texture)
{
    LrgWidget *view = image_widget(texture, px(app, 8.0f));

    g_object_unref(clawt_lrg_dialog(app, title, NULL, view, NULL, FALSE,
                                    NULL, NULL, NULL));
    g_object_unref(view);
}

static void
on_avatar_preview(ClawtLrgApp *app, JsonNode *reply, const GError *error,
                  gpointer user_data)
{
    const gchar *name = user_data;
    const gchar *base64 = clawt_ipc_payload_string(
        clawt_ipc_reply_object(reply), "base64");
    g_autofree guchar *raw = NULL;
    g_autoptr(GrlTexture) texture = NULL;
    gsize length = 0;

    /*
     * A picture that has gone since the row was drawn is said out loud:
     * silence reads as the click not having registered.
     */
    if (base64 != NULL) {
        raw = g_base64_decode(base64, &length);
        texture = texture_from_bytes(raw, length, (gint)px(app, 640.0f),
                                     (gint)px(app, 640.0f));
    }

    if (texture == NULL) {
        clawt_lrg_toast(app, "That picture is no longer there.");
        return;
    }

    show_picture(app, name, texture);
}

/*
 * Fetched afresh rather than reusing the sidebar's texture: that one is
 * decoded small for a list, and blowing it up is the "larger" that is
 * not larger.
 */
static void
avatar_preview_open(ClawtLrgApp *app, gpointer user_data)
{
    const gchar *agent_id = user_data;
    JsonObject *agent = clawt_lrg_find_agent(app, agent_id);
    const gchar *name = clawt_ipc_payload_string(agent, "name");

    clawt_lrg_request(app, "agent.avatar",
                      clawt_ipc_payload_new("agent", agent_id, NULL),
                      CLAWT_LRG_QUIET, on_avatar_preview,
                      g_strdup(name != NULL ? name : agent_id), g_free);
}

/* ── Copying, exporting ───────────────────────────────────────────── */

static void
copy_text(ClawtLrgApp *app, const gchar *text, const gchar *what)
{
    g_autofree gchar *said = g_strdup_printf("%s copied.", what);

    clawt_lrg_copy(app, text);
    clawt_lrg_toast(app, said);
}

/*
 * Converts and copies, and says so when the format is not available --
 * markdown handed back under an org label is the worst of the answers.
 */
static void
copy_as(ClawtLrgApp *app, const gchar *markdown, ClawtExportFormat format,
        const gchar *what)
{
    g_autoptr(GError) error = NULL;
    g_autofree gchar *converted = clawt_export_convert(markdown, format,
                                                       &error);

    if (converted == NULL) {
        clawt_lrg_toast(app, error->message);
        return;
    }

    copy_text(app, converted, what);
}

static void
on_document_saved(GObject *source, GAsyncResult *result, gpointer user_data)
{
    ClawtLrgApp *app = chat.app;
    g_autofree gchar *contents = user_data;
    g_autoptr(GFile) file = NULL;
    g_autoptr(GError) error = NULL;

    file = lrg_file_dialog_save_finish(LRG_FILE_DIALOG(source), result,
                                       &error);

    if (file == NULL) {
        /* dismissing the dialog is not a failure worth a toast */
        if (error != NULL &&
            !g_error_matches(error, lrg_file_dialog_error_quark(),
                             LRG_FILE_DIALOG_ERROR_DISMISSED) &&
            !g_error_matches(error, lrg_file_dialog_error_quark(),
                             LRG_FILE_DIALOG_ERROR_CANCELLED))
            clawt_lrg_toast(app, error->message);

        return;
    }

    if (!g_file_replace_contents(file, contents, strlen(contents), NULL,
                                 FALSE, G_FILE_CREATE_NONE, NULL, NULL,
                                 &error))
        clawt_lrg_toast(app, error->message);
    else
        clawt_lrg_toast(app, "Saved.");
}

/*
 * The contents travel with the dialog rather than being re-derived when
 * a name is picked: by then the conversation may have moved on, and
 * saving something other than what was asked for is worse than not.
 */
static void
save_document(ClawtLrgApp *app, const gchar *contents, const gchar *basename,
              ClawtExportFormat format)
{
    g_autoptr(LrgFileDialog) dialog = lrg_file_dialog_new();
    g_autofree gchar *suggested = g_strconcat(
        basename, clawt_export_format_extension(format), NULL);

    lrg_file_dialog_set_title(dialog, "Save");
    lrg_file_dialog_set_initial_name(dialog, suggested);
    lrg_file_dialog_save(dialog, LRG_WIDGET(app->canvas), NULL,
                         on_document_saved, g_strdup(contents));
}

/*
 * Not deleted afterwards, unlike the composer's scratch file: this is a
 * conversation being taken away to keep.
 */
static void
open_document_in_editor(ClawtLrgApp *app, const gchar *contents,
                        const gchar *basename, ClawtExportFormat format)
{
    g_autofree gchar *template = g_strdup_printf(
        "%s-XXXXXX%s", basename, clawt_export_format_extension(format));
    g_autofree gchar *path = NULL;
    g_autoptr(GError) error = NULL;
    gint fd;

    /* a room id may carry a colon; a filename should not */
    g_strdelimit(template, ":/", '-');
    fd = g_file_open_tmp(template, &path, &error);

    if (fd < 0) {
        clawt_lrg_toast(app, error->message);
        return;
    }

    close(fd);

    if (!g_file_set_contents(path, contents, -1, &error)) {
        clawt_lrg_toast(app, error->message);
        g_unlink(path);
        return;
    }

    clawt_lrg_open_in_editor(app, path);
}

/* An export on its way: what is to be done with it, and what has come. */
typedef struct {
    gchar             *action;
    gchar             *label;
    ClawtHistoryPages *pages;
} Export;

static void
export_free(gpointer data)
{
    Export *export = data;

    g_free(export->action);
    g_free(export->label);
    clawt_history_pages_unref(export->pages);
    g_free(export);
}

static void
finish_export(ClawtLrgApp *app, Export *export)
{
    g_autofree gchar *caveat = clawt_history_pages_dup_caveat(export->pages);
    g_autofree gchar *markdown = NULL;
    g_autofree gchar *converted = NULL;
    g_autoptr(GError) failure = NULL;
    ClawtExportFormat format = clawt_lrg_export_format(export->action);

    /*
     * Read back from the daemon rather than scraped off the widgets: the
     * transcript on screen is the last two hundred messages, and an
     * export that stopped there would be of the window, not the talk.
     */
    markdown = clawt_export_transcript(
        export->label, clawt_history_pages_get_messages(export->pages),
        CLAWT_EXPORT_MARKDOWN, &failure);

    if (markdown == NULL) {
        clawt_lrg_toast(app, failure != NULL ? failure->message
                                              : "there is no conversation "
                                                "to export");
        return;
    }

    converted = clawt_export_convert(markdown, format, &failure);

    if (converted == NULL) {
        clawt_lrg_toast(app, failure->message);
        return;
    }

    if (g_str_has_prefix(export->action, "copy"))
        copy_text(app, converted, "Conversation");
    else if (g_str_has_prefix(export->action, "edit"))
        open_document_in_editor(app, converted, export->label, format);
    else if (g_str_has_prefix(export->action, "save"))
        save_document(app, converted, export->label, format);

    if (caveat != NULL)
        clawt_lrg_toast(app, caveat);
}

static void on_export_page(ClawtLrgApp *app, JsonNode *reply,
                           const GError *error, gpointer user_data);

/*
 * The next page, or the end.  Quiet, because a reply too big for one
 * frame is asked for again smaller; a failure that ends it is toasted in
 * on_export_page().  Takes @export.
 */
static void
export_step(ClawtLrgApp *app, Export *export)
{
    JsonNode *payload = clawt_history_pages_next(export->pages);

    if (payload == NULL) {
        finish_export(app, export);
        export_free(export);
        return;
    }

    clawt_lrg_request(app, "room.history", payload,
                      CLAWT_LRG_GUARDED | CLAWT_LRG_QUIET, on_export_page,
                      export, export_free);
}

static void
on_export_page(ClawtLrgApp *app, JsonNode *reply, const GError *error,
               gpointer user_data)
{
    Export *export = user_data;
    Export *next;

    if (!clawt_history_pages_take(export->pages, reply, error)) {
        g_autofree gchar *why = clawt_ipc_reply_toast_text(error, NULL);

        if (why != NULL)
            clawt_lrg_toast(app, why);
        return;
    }

    /* this request's own is freed when it returns */
    next = g_new0(Export, 1);
    next->action = g_strdup(export->action);
    next->label = g_strdup(export->label);
    next->pages = clawt_history_pages_ref(export->pages);
    export_step(app, next);
}

static void
conversation_action(ClawtLrgApp *app, const gchar *action)
{
    g_autoptr(JsonNode) asked = clawt_lrg_history_payload(
        room_entry(app) != NULL ? room_entry(app) : chat.session_room,
        (room_entry(app) == NULL && chat.session_room == NULL)
            ? chat.conversation : NULL,
        app->agent_id, NULL);
    const gchar *label = selected_label(app);
    Export *export;

    if (asked == NULL) {
        clawt_lrg_toast(app, "there is no conversation to export");
        return;
    }

    export = g_new0(Export, 1);
    export->action = g_strdup(action);
    export->label = g_strdup(label != NULL ? label : "chat");
    export->pages = clawt_history_pages_new(
        clawt_ipc_payload_string(json_node_get_object(asked), "room"),
        clawt_ipc_payload_string(json_node_get_object(asked), "as"));
    export_step(app, export);
}

/* ── Context menus ────────────────────────────────────────────────── */

static void
on_message_menu(GSimpleAction *action, GVariant *parameter,
                gpointer user_data)
{
    const gchar *body = user_data;
    const gchar *name = g_action_get_name(G_ACTION(action));

    if (g_strcmp0(name, "copy-markdown") == 0)
        copy_text(chat.app, body, "Message");
    else
        copy_as(chat.app, body, clawt_lrg_export_format(name), "Message");
}

/* ── What a session request was about ─────────────────────────────── */

/*
 * The selection when the request went out.  The person can click another
 * agent, or open another session, before the reply; what the reply does to
 * the view is only right for the one it was asked about.
 */
typedef struct {
    gchar *agent;
    gchar *sid;      /* the open session, or NULL */
    gchar *name;     /* the session's name, or the one asked for */
} SessionJob;

static SessionJob *
session_job_new(ClawtLrgApp *app, const gchar *name)
{
    SessionJob *job = g_new0(SessionJob, 1);

    job->agent = g_strdup(app->agent_id);
    job->sid = g_strdup(chat.session_sid);
    job->name = g_strdup(name != NULL ? name : chat.session_name);
    return job;
}

static void
session_job_free(gpointer data)
{
    SessionJob *job = data;

    g_free(job->agent);
    g_free(job->sid);
    g_free(job->name);
    g_free(job);
}

/* Whether the session @job was about is still the one on screen. */
static gboolean
session_job_on_screen(ClawtLrgApp *app, SessionJob *job)
{
    return g_strcmp0(job->agent, app->agent_id) == 0 &&
           g_strcmp0(job->sid, chat.session_sid) == 0;
}

/* ── Fork from here (VENTURE #152) ────────────────────────────────── */

static void
on_session_forked_reply(ClawtLrgApp *app, JsonNode *reply,
                        const GError *error, gpointer user_data);

/*
 * The room a message on screen forks from: the open session, or the
 * operator's main room with the agent.  A group room and a peer
 * conversation are not one agent's session to fork.
 */
static gchar *
fork_room(ClawtLrgApp *app)
{
    if (app == NULL || app->agent_id == NULL || room_entry(app) != NULL ||
        chat.conversation != NULL)
        return NULL;

    if (chat.session_room != NULL)
        return g_strdup(chat.session_room);

    return clawt_room_manager_direct_id("user", app->agent_id);
}

/* "room\nmessage-id", kept on the action; asks the daemon to fork. */
static void
on_message_fork(GSimpleAction *action, GVariant *parameter,
                gpointer user_data)
{
    const gchar *target = user_data;
    g_auto(GStrv) parts = g_strsplit(target, "\n", 2);

    (void)action;
    (void)parameter;

    if (g_strv_length(parts) != 2)
        return;

    clawt_lrg_request(chat.app, "session.fork",
                      clawt_ipc_payload_new("room", parts[0],
                                            "message_id", parts[1], NULL),
                      CLAWT_LRG_REQUEST_NONE, on_session_forked_reply,
                      session_job_new(chat.app, NULL), session_job_free);
}

/*
 * Right-clicking a message copies what was actually said, not what the
 * label renders: the body travels with the row's actions.
 */
/* ── Reactions (0.83.0) ───────────────────────────────────────────── */

/* The menu's quick reactions; the "More reactions" submenu has the rest. */
static const gchar *const quick_reactions[] = {
    "\360\237\221\215", "\342\235\244\357\270\217", "\360\237\216\211",
    "\360\237\230\202", "\360\237\221\200", "\342\234\205",
    "\360\237\231\217", "\360\237\221\216"
};

static const gchar *const more_reactions[] = {
    "\360\237\224\245", "\360\237\232\200", "\360\237\244\224", "\360\237\230\256",
    "\360\237\230\242", "\360\237\230\215", "\360\237\221\217", "\360\237\222\257",
    "\342\235\214", "\342\232\240\357\270\217", "\360\237\217\201", "\360\237\247\240",
    "\360\237\221\213", "\360\237\244\235", "\360\237\231\214", "\360\237\222\252"
};

/*
 * The operator's reaction on a message, put on or taken back.  Fire and
 * forget: `message.reaction` comes back and the history is redrawn.
 */
static void
send_reaction(const gchar *kind, const gchar *room, const gchar *message_id,
              const gchar *emoji)
{
    if (chat.app == NULL || room == NULL || message_id == NULL || emoji == NULL)
        return;

    clawt_lrg_request(chat.app, kind,
                      clawt_ipc_payload_new("room", room,
                                            "message", message_id,
                                            "emoji", emoji, NULL),
                      CLAWT_LRG_REQUEST_NONE, NULL, NULL, NULL);
}

/* "room\nmessage-id\nemoji", kept on a menu action or a chip. */
static void
react_target(const gchar *target, const gchar *kind)
{
    g_auto(GStrv) parts = g_strsplit(target, "\n", 3);

    if (g_strv_length(parts) == 3)
        send_reaction(kind, parts[0], parts[1], parts[2]);
}

static void
on_message_react(GSimpleAction *action, GVariant *parameter,
                 gpointer user_data)
{
    (void)action;
    (void)parameter;

    react_target(user_data, "message.react");
}

/* A chip: data "clawt-react" is the target, "clawt-react-mine" whether
 * the operator's own is among it (then clicking takes it back). */
static void
on_reaction_chip(LrgButton *button, gpointer user_data)
{
    gboolean mine = GPOINTER_TO_INT(g_object_get_data(G_OBJECT(button),
                                                      "clawt-react-mine"));

    (void)user_data;

    react_target(g_object_get_data(G_OBJECT(button), "clawt-react"),
                 mine ? "message.unreact" : "message.react");
}

/*
 * Under a message: a chip per emoji with its count (the operator's own
 * as a primary button, which takes it back), and -- lrg has no tooltips
 * -- a caption naming who reacted with what.  NULL with no reactions.
 */
static LrgWidget *
reactions_row_new(ClawtLrgApp *app, const gchar *room, const gchar *message_id,
                  JsonNode *reactions_node, gboolean from_user)
{
    g_autoptr(GPtrArray) reactions = clawt_reactions_from_json(reactions_node);
    g_autoptr(GPtrArray) order = g_ptr_array_new();
    g_autofree gchar *summary = NULL;
    LrgWidget *column;
    LrgWidget *chips;
    guint i;

    if (reactions->len == 0)
        return NULL;

    for (i = 0; i < reactions->len; i++) {
        const gchar *emoji = clawt_reaction_get_emoji(g_ptr_array_index(reactions, i));
        guint j;
        gboolean seen = FALSE;

        for (j = 0; j < order->len; j++)
            if (g_strcmp0(g_ptr_array_index(order, j), emoji) == 0)
                seen = TRUE;
        if (!seen)
            g_ptr_array_add(order, (gpointer)emoji);
    }

    column = clawt_lrg_vbox(px(app, 2.0f));
    chips = clawt_lrg_hbox(px(app, 4.0f));
    lrg_widget_set_halign(column, from_user ? LRG_ALIGN_END : LRG_ALIGN_START);

    for (i = 0; i < order->len; i++) {
        const gchar *emoji = g_ptr_array_index(order, i);
        g_autofree gchar *label = NULL;
        guint count = 0;
        gboolean mine = FALSE;
        LrgWidget *chip;
        guint j;

        for (j = 0; j < reactions->len; j++) {
            ClawtReaction *r = g_ptr_array_index(reactions, j);

            if (g_strcmp0(clawt_reaction_get_emoji(r), emoji) != 0)
                continue;
            count++;
            mine = mine || g_strcmp0(clawt_reaction_get_sender_id(r), "user") == 0;
        }

        label = g_strdup_printf("%s %u", emoji, count);
        chip = clawt_lrg_button(label, mine ? "primary" : "flat",
                                G_CALLBACK(on_reaction_chip), NULL);
        lrg_widget_add_class(chip, "clawt-reaction");
        g_object_set_data_full(G_OBJECT(chip), "clawt-react",
                               g_strdup_printf("%s\n%s\n%s", room, message_id,
                                               emoji), g_free);
        g_object_set_data(G_OBJECT(chip), "clawt-react-mine",
                          GINT_TO_POINTER(mine));
        clawt_lrg_take(chips, chip);
    }

    summary = clawt_reaction_summary(reactions);
    g_object_set_data(G_OBJECT(column), "clawt-chips", GUINT_TO_POINTER(order->len));
    g_object_set_data_full(G_OBJECT(column), "clawt-caption", g_strdup(summary),
                           g_free);
    clawt_lrg_take(column, chips);
    clawt_lrg_take(column, clawt_lrg_label(summary, "caption"));
    return column;
}

guint
clawt_lrg_chat_debug_reactions(ClawtLrgApp *app, JsonNode *reactions,
                               gchar **caption)
{
    g_autoptr(LrgWidget) row = NULL;
    guint chips;

    *caption = NULL;
    row = reactions_row_new(app, "room", "m-1", reactions, FALSE);
    if (row == NULL)
        return 0;
    chips = GPOINTER_TO_UINT(g_object_get_data(G_OBJECT(row), "clawt-chips"));
    *caption = g_strdup(g_object_get_data(G_OBJECT(row), "clawt-caption"));
    return chips;
}

/*
 * The menu's "React" section: the quick ones, and a submenu of more.
 * Each action is msg.react-N with its target on the closure.
 */
static void
add_react_section(GSimpleActionGroup *group, GMenu *menu, const gchar *room,
                  const gchar *message_id)
{
    g_autoptr(GMenu) section = g_menu_new();
    g_autoptr(GMenu) more = g_menu_new();
    guint n = 0;
    guint i;

    for (i = 0; i < G_N_ELEMENTS(quick_reactions) + G_N_ELEMENTS(more_reactions); i++) {
        const gchar *emoji = i < G_N_ELEMENTS(quick_reactions)
            ? quick_reactions[i]
            : more_reactions[i - G_N_ELEMENTS(quick_reactions)];
        g_autofree gchar *name = g_strdup_printf("react-%u", n++);
        g_autofree gchar *detailed = g_strdup_printf("msg.%s", name);
        g_autofree gchar *names = clawt_emoji_describe(emoji);
        g_autofree gchar *label = g_strdup_printf("%s  %s", emoji,
                                                  names != NULL ? names : "");
        g_autoptr(GSimpleAction) action = g_simple_action_new(name, NULL);

        g_signal_connect_data(action, "activate", G_CALLBACK(on_message_react),
                              g_strdup_printf("%s\n%s\n%s", room, message_id,
                                              emoji),
                              (GClosureNotify)(void (*)(void))g_free, 0);
        g_action_map_add_action(G_ACTION_MAP(group), G_ACTION(action));
        g_menu_append(i < G_N_ELEMENTS(quick_reactions) ? section : more,
                      label, detailed);
    }

    g_menu_append_submenu(section, "More reactions", G_MENU_MODEL(more));
    g_menu_append_section(menu, "React", G_MENU_MODEL(section));
}

static void
attach_message_menu(LrgWidget *row, const gchar *body)
{
    static const gchar *const names[] = {
        "copy-markdown", "copy-text", "copy-org"
    };
    g_autoptr(GSimpleActionGroup) group = g_simple_action_group_new();
    g_autoptr(GMenu) menu = g_menu_new();
    gchar *kept = g_strdup(body);
    g_autofree gchar *room = (chat.appending_id != NULL)
        ? fork_room(chat.app) : NULL;
    gsize i;

    g_object_set_data_full(G_OBJECT(row), "clawt-body", kept, g_free);

    for (i = 0; i < G_N_ELEMENTS(names); i++) {
        g_autoptr(GSimpleAction) action = g_simple_action_new(names[i], NULL);

        g_signal_connect(action, "activate", G_CALLBACK(on_message_menu),
                         kept);
        g_action_map_add_action(G_ACTION_MAP(group), G_ACTION(action));
    }

    g_menu_append(menu, "Copy", "msg.copy-markdown");
    g_menu_append(menu, "Copy as text", "msg.copy-text");
    g_menu_append(menu, "Copy as org", "msg.copy-org");

    /* A message with an id in a known room can take a reaction. */
    if (chat.appending_id != NULL && chat.room != NULL)
        add_react_section(group, menu, chat.room, chat.appending_id);

    /* A message with an id, in a conversation with one agent: forkable. */
    if (room != NULL) {
        g_autoptr(GSimpleAction) fork = g_simple_action_new("fork", NULL);
        g_autoptr(GMenu) section = g_menu_new();

        g_signal_connect_data(fork, "activate", G_CALLBACK(on_message_fork),
                              g_strdup_printf("%s\n%s", room,
                                              chat.appending_id),
                              (GClosureNotify)(void (*)(void))g_free, 0);
        g_action_map_add_action(G_ACTION_MAP(group), G_ACTION(fork));
        g_menu_append(section, "Fork from here", "msg.fork");
        g_menu_append_section(menu, NULL, G_MENU_MODEL(section));
    }

    lrg_widget_insert_action_group(row, "msg", G_ACTION_GROUP(group));
    lrg_widget_set_context_menu(row, G_MENU_MODEL(menu));
}

/* ── Attachments in the transcript ────────────────────────────────── */

static void
on_attachment_saved(GObject *source, GAsyncResult *result, gpointer user_data)
{
    ClawtLrgApp *app = chat.app;
    g_autofree gchar *from_path = user_data;
    g_autoptr(GFile) target = NULL;
    g_autoptr(GFile) from = g_file_new_for_path(from_path);
    g_autoptr(GError) error = NULL;

    target = lrg_file_dialog_save_finish(LRG_FILE_DIALOG(source), result,
                                         &error);

    if (target == NULL) {
        if (error != NULL &&
            !g_error_matches(error, lrg_file_dialog_error_quark(),
                             LRG_FILE_DIALOG_ERROR_DISMISSED) &&
            !g_error_matches(error, lrg_file_dialog_error_quark(),
                             LRG_FILE_DIALOG_ERROR_CANCELLED))
            clawt_lrg_toast(app, error->message);

        return;
    }

    if (!g_file_copy(from, target, G_FILE_COPY_OVERWRITE, NULL, NULL, NULL,
                     &error))
        clawt_lrg_toast(app, error->message);
    else
        clawt_lrg_toast(app, "Saved.");
}

static void
on_attachment_removed(ClawtLrgApp *app, JsonNode *reply, const GError *error,
                      gpointer user_data)
{
    const gchar *path = user_data;
    g_autofree gchar *probe = attachment_cache_path("x");
    g_autofree gchar *cache = g_path_get_dirname(probe);
    g_autofree gchar *dir = g_path_get_dirname(path);

    if (reply == NULL)
        return;

    /* And this machine's own copy, or the chat goes on showing it. */
    if (g_strcmp0(dir, cache) == 0)
        g_unlink(path);

    clawt_lrg_toast(app, "Deleted. The message still names it.");
    load_history(app);
}

/* A file to delete, and the agent whose exchange directory it is in. */
typedef struct {
    gchar *path;
    gchar *agent;
} DoomedFile;

static void
doomed_file_free(gpointer data)
{
    DoomedFile *doomed = data;

    g_free(doomed->path);
    g_free(doomed->agent);
    g_free(doomed);
}

static void
on_attachment_delete_confirmed(ClawtLrgApp *app, gpointer user_data)
{
    const DoomedFile *doomed = user_data;
    g_autofree gchar *name = g_path_get_basename(doomed->path);

    /*
     * Through the daemon, which owns the exchange directory and checks
     * the name: a client that deletes by path is a client that can be
     * asked to delete any path.
     */
    clawt_lrg_request(app, "attachment.remove",
                      clawt_ipc_payload_new("agent", doomed->agent,
                                            "name", name, NULL),
                      CLAWT_LRG_REQUEST_NONE, on_attachment_removed,
                      g_strdup(doomed->path), g_free);
}

static void
open_with_desktop(ClawtLrgApp *app, const gchar *path)
{
    g_autofree gchar *uri = g_filename_to_uri(path, NULL, NULL);

    if (uri != NULL)
        clawt_lrg_open_uri(app, uri);
}

static void
on_attachment_menu(GSimpleAction *action, GVariant *parameter,
                   gpointer user_data)
{
    ClawtLrgApp *app = chat.app;
    const gchar *path = user_data;
    const gchar *name = g_action_get_name(G_ACTION(action));

    if (g_strcmp0(name, "open") == 0) {
        open_with_desktop(app, path);
    } else if (g_strcmp0(name, "copy-path") == 0) {
        copy_text(app, path, "Path");
    } else if (g_strcmp0(name, "save") == 0) {
        g_autoptr(LrgFileDialog) dialog = lrg_file_dialog_new();
        g_autofree gchar *base = attachment_display_name(path);

        lrg_file_dialog_set_title(dialog, "Save a copy");
        lrg_file_dialog_set_initial_name(dialog, base);
        lrg_file_dialog_save(dialog, LRG_WIDGET(app->canvas), NULL,
                             on_attachment_saved, g_strdup(path));
    } else if (g_strcmp0(name, "delete") == 0) {
        /* settled now: in a room no agent is on screen to ask it of (#1002) */
        g_autofree gchar *owner = clawt_lrg_attachment_owner(
            app->rooms, room_entry(app), app->agent_id, path);
        g_autofree gchar *base = g_path_get_basename(path);
        g_autofree gchar *body = NULL;
        DoomedFile *doomed;

        if (owner == NULL) {
            clawt_lrg_toast(app, "Nothing says which agent in this room has "
                                 "that file, so it cannot be deleted here.");
            return;
        }

        body = g_strdup_printf(
            "\342\200\234%s\342\200\235 will be deleted from %s's exchange "
            "directory, with the daemon's own copy. This cannot be undone, and the message will still "
            "name the file.", base, owner);
        doomed = g_new0(DoomedFile, 1);
        doomed->path = g_strdup(path);
        doomed->agent = g_steal_pointer(&owner);

        clawt_lrg_confirm(app, "Delete this file?", body, "Delete", TRUE,
                          on_attachment_delete_confirmed, doomed,
                          doomed_file_free);
    }
}

static void
attach_attachment_menu(LrgWidget *widget, const gchar *path)
{
    static const gchar *const names[] = { "open", "save", "copy-path",
                                          "delete" };
    g_autoptr(GSimpleActionGroup) group = g_simple_action_group_new();
    g_autoptr(GMenu) menu = g_menu_new();
    g_autoptr(GMenu) main_section = g_menu_new();
    g_autoptr(GMenu) danger = g_menu_new();
    gchar *kept = g_strdup(path);
    gsize i;

    g_object_set_data_full(G_OBJECT(widget), "clawt-path", kept, g_free);

    for (i = 0; i < G_N_ELEMENTS(names); i++) {
        g_autoptr(GSimpleAction) action = g_simple_action_new(names[i], NULL);

        g_signal_connect(action, "activate", G_CALLBACK(on_attachment_menu),
                         kept);
        g_action_map_add_action(G_ACTION_MAP(group), G_ACTION(action));
    }

    g_menu_append(main_section, "Open", "file.open");
    g_menu_append(main_section, "Save a copy\342\200\246", "file.save");
    g_menu_append(main_section, "Copy path", "file.copy-path");
    g_menu_append_section(menu, NULL, G_MENU_MODEL(main_section));
    g_menu_append(danger, "Delete permanently", "file.delete");
    g_menu_append_section(menu, NULL, G_MENU_MODEL(danger));

    lrg_widget_insert_action_group(widget, "file", G_ACTION_GROUP(group));
    lrg_widget_set_context_menu(widget, G_MENU_MODEL(menu));
}

static void
on_picture_clicked(ClawtLrgApp *app, gpointer user_data)
{
    const gchar *path = user_data;
    g_autoptr(GrlImage) image = grl_image_new_from_file(path);
    g_autoptr(GrlTexture) texture = NULL;
    g_autofree gchar *title = g_path_get_basename(path);

    if (image != NULL)
        texture = texture_fit(image, (gint)px(app, 900.0f),
                              (gint)px(app, 640.0f));

    if (texture == NULL) {
        clawt_lrg_toast(app, "That picture cannot be opened here.");
        return;
    }

    show_picture(app, title, texture);
}

static void
on_file_chip_clicked(ClawtLrgApp *app, gpointer user_data)
{
    open_with_desktop(app, user_data);
}

/*
 * The name a chip or "Save a copy" shows for @path: a daemon copy is
 * cached under its id, and the id's random prefix is not part of the
 * name it was sent with (clawt_lrg_attachment_display_name()).
 */
static gchar *
attachment_display_name(const gchar *path)
{
    g_autofree gchar *probe = attachment_cache_path("x");
    g_autofree gchar *cache_dir = g_path_get_dirname(probe);

    return clawt_lrg_attachment_display_name(path, cache_dir);
}

/*
 * A file that is not a picture: a name, a size and the same menu, and a
 * click opens it -- a PDF in a conversation is something to read, not a
 * path to go and find.
 */
static void
append_file_chip(ClawtLrgApp *app, LrgWidget *into, const gchar *path,
                 gboolean from_user)
{
    g_autoptr(GFile) file = g_file_new_for_path(path);
    g_autoptr(GFileInfo) info = g_file_query_info(
        file, G_FILE_ATTRIBUTE_STANDARD_SIZE, G_FILE_QUERY_INFO_NONE, NULL,
        NULL);
    g_autofree gchar *name = attachment_display_name(path);
    g_autofree gchar *label = NULL;
    LrgWidget *content = clawt_lrg_hbox(8.0f);
    LrgWidget *chip;

    if (info != NULL) {
        g_autofree gchar *size = g_format_size(
            (guint64)g_file_info_get_size(info));

        label = g_strdup_printf("%s  \302\267  %s", name, size);
    } else {
        label = g_strdup(name);
    }

    lrg_container_set_padding(LRG_CONTAINER(content), 10.0f);
    clawt_lrg_take(content, clawt_lrg_badge("FILE", "info"));
    clawt_lrg_take(content, clawt_lrg_label(label, NULL));

    chip = clickable_new(app, content, "clawt-card", on_file_chip_clicked,
                         g_strdup(path), g_free);
    lrg_widget_set_halign(chip, from_user ? LRG_ALIGN_END : LRG_ALIGN_START);
    attach_attachment_menu(chip, path);
    clawt_lrg_take(into, chip);
}

/* One attachment, wherever it now is on this machine. */
static void
append_attachment(ClawtLrgApp *app, LrgWidget *into, const gchar *path,
                  gboolean from_user)
{
    g_autoptr(GrlImage) image = NULL;
    g_autoptr(GrlTexture) texture = NULL;
    LrgWidget *picture;

    if (!g_file_test(path, G_FILE_TEST_EXISTS))
        return;

    if (clawt_lrg_looks_like_image(path))
        image = grl_image_new_from_file(path);

    /* big enough to see, as a chat client shows one; an SVG gets a chip */
    if (image != NULL)
        texture = texture_fit(image, (gint)px(app, 460.0f),
                              (gint)px(app, 320.0f));

    if (texture == NULL) {
        append_file_chip(app, into, path, from_user);
        return;
    }

    picture = clickable_new(app, image_widget(texture, px(app, 12.0f)),
                            "clawt-card", on_picture_clicked, g_strdup(path),
                            g_free);
    lrg_widget_set_halign(picture,
                          from_user ? LRG_ALIGN_END : LRG_ALIGN_START);
    lrg_widget_set_appear(picture, LRG_APPEAR_ZOOM, 0.05f);
    attach_attachment_menu(picture, path);
    clawt_lrg_take(into, picture);
}

typedef struct {
    LrgWidget *into;      /* held */
    gboolean   from_user;
    gchar     *id;
} AttachmentFetch;

static void
attachment_fetch_free(gpointer data)
{
    AttachmentFetch *fetch = data;

    g_clear_object(&fetch->into);
    g_free(fetch->id);
    g_free(fetch);
}

static gchar *
attachment_cache_path(const gchar *id)
{
    g_autofree gchar *safe = g_strdup(id);

    /* an id is the daemon's, and never a path of its own */
    g_strdelimit(safe, "/\\", '_');
    return g_build_filename(g_get_user_cache_dir(), "clawtilla",
                            "attachments", safe, NULL);
}

/*
 * Keeps a fetched file where every preview looks for it.
 *
 * Returns: (transfer full) (nullable): its path here, or %NULL
 */
static gchar *
cache_attachment(const gchar *id, GBytes *file)
{
    g_autofree gchar *path = attachment_cache_path(id);
    g_autofree gchar *dir = g_path_get_dirname(path);
    const gchar *data;
    gsize length = 0;

    if (file == NULL || g_mkdir_with_parents(dir, 0700) != 0)
        return NULL;

    data = g_bytes_get_data(file, &length);

    if (!g_file_set_contents(path, data != NULL ? data : "", (gssize)length,
                             NULL))
        return NULL;

    return g_steal_pointer(&path);
}

static void
on_agent_attachment(ClawtLrgApp *app, GBytes *file, gpointer user_data)
{
    AttachmentFetch *fetch = user_data;
    g_autofree gchar *path = cache_attachment(fetch->id, file);

    if (path == NULL)
        return;

    append_attachment(app, fetch->into, path, fetch->from_user);
    clawt_lrg_app_wake(app);
}

/*
 * An agent's file is `clawt:<id>`: a copy the daemon took at send time,
 * on a machine that may not be this one, which is why the bytes travel.
 * Cached so a transcript redrawn on every switch does not fetch every
 * picture in it again.
 */
static void
fetch_agent_attachment(ClawtLrgApp *app, LrgWidget *into, const gchar *id,
                       gboolean from_user)
{
    g_autofree gchar *path = attachment_cache_path(id);
    AttachmentFetch *fetch;

    if (g_file_test(path, G_FILE_TEST_EXISTS)) {
        append_attachment(app, into, path, from_user);
        return;
    }

    fetch = g_new0(AttachmentFetch, 1);
    fetch->into = g_object_ref(into);
    fetch->from_user = from_user;
    fetch->id = g_strdup(id);

    clawt_lrg_get_attachment(app, id, CLAWT_LRG_QUIET, on_agent_attachment,
                             fetch, attachment_fetch_free);
}

/*
 * A thumbnail under any message that carried a picture, so scrolling
 * back still shows what was sent rather than a path nobody remembers.
 */
static void
attachment_previews_append(ClawtLrgApp *app, LrgWidget *row,
                           const gchar *body, gboolean from_user)
{
    g_autoptr(GPtrArray) refs = clawt_lrg_attachment_refs(body);
    guint i;

    for (i = 0; i < refs->len; i++) {
        ClawtLrgAttachmentRef *ref = g_ptr_array_index(refs, i);

        if (ref->daemon_copy)
            fetch_agent_attachment(app, row, ref->value, from_user);
        else
            append_attachment(app, row, ref->value, from_user);
    }
}

/* ── A conversation's files ───────────────────────────────────────── */

/* The edge of a tile's picture, before scaling. */
#define GALLERY_THUMB 160.0f

/*
 * How many tiles ask for a picture.  Each is a request, and a
 * conversation with hundreds of files would otherwise queue hundreds of
 * them the moment the panel opened; the rest show their kind.
 */
#define GALLERY_PICTURES 60

/* A tile waiting for its picture or its first lines. */
typedef struct {
    LrgWidget *holder;    /* held */
    gchar     *id;
    gchar     *kind;
} GalleryFill;

static void
gallery_fill_free(gpointer data)
{
    GalleryFill *fill = data;

    g_clear_object(&fill->holder);
    g_free(fill->id);
    g_free(fill->kind);
    g_free(fill);
}

/* Replaces a tile's placeholder with @widget (transfer full). */
static void
gallery_fill_with(ClawtLrgApp *app, GalleryFill *fill, LrgWidget *widget)
{
    lrg_container_remove_all(LRG_CONTAINER(fill->holder));
    clawt_lrg_take(fill->holder, widget);
    clawt_lrg_app_wake(app);
}

/* attachment.get answered: cache the bytes and draw the picture. */
static void
on_gallery_picture(ClawtLrgApp *app, GBytes *file, gpointer user_data)
{
    GalleryFill *fill = user_data;
    g_autofree gchar *path = cache_attachment(fill->id, file);
    g_autoptr(GrlImage) image = NULL;
    g_autoptr(GrlTexture) texture = NULL;

    if (path == NULL)
        return;

    image = grl_image_new_from_file(path);

    if (image != NULL)
        texture = texture_fit(image, (gint)px(app, GALLERY_THUMB),
                              (gint)px(app, GALLERY_THUMB));

    if (texture != NULL)
        gallery_fill_with(app, fill, image_widget(texture, px(app, 6.0f)));
}

/* attachment.thumbnail answered: a PDF's first page, or a text's lines. */
static void
on_gallery_thumbnail(ClawtLrgApp *app, JsonNode *reply, const GError *error,
                     gpointer user_data)
{
    GalleryFill *fill = user_data;
    JsonObject *result = clawt_ipc_reply_object(reply);
    const gchar *text = clawt_ipc_payload_string(result, "text");
    const gchar *encoded = clawt_ipc_payload_string(result, "base64");

    if (text != NULL) {
        LrgWidget *label = clawt_lrg_label(text, "caption");

        lrg_widget_set_max_size(label, px(app, GALLERY_THUMB),
                                px(app, GALLERY_THUMB));
        gallery_fill_with(app, fill, label);
        return;
    }

    if (encoded != NULL) {
        gsize length = 0;
        g_autofree guchar *raw = g_base64_decode(encoded, &length);
        g_autoptr(GrlTexture) texture = texture_from_bytes(
            raw, length, (gint)px(app, GALLERY_THUMB),
            (gint)px(app, GALLERY_THUMB));

        if (texture != NULL)
            gallery_fill_with(app, fill,
                              image_widget(texture, px(app, 6.0f)));
    }
}

/*
 * Asks for a tile's picture: an image's own bytes (from the cache when
 * the transcript already fetched them), or attachment.thumbnail for a
 * PDF's first page and a text file's first lines.  Quiet: a build
 * without poppler refuses every PDF, and a toast per tile would bury
 * the panel -- the tile keeps its kind label, which says as much.
 */
static void
gallery_request_picture(ClawtLrgApp *app, LrgWidget *holder,
                        ClawtLrgGalleryRow *row)
{
    GalleryFill *fill;

    if (!row->daemon_copy || !row->exists)
        return;

    if (g_strcmp0(row->kind, "image") == 0) {
        g_autofree gchar *path = attachment_cache_path(row->target);

        if (g_file_test(path, G_FILE_TEST_EXISTS)) {
            g_autoptr(GrlImage) image = grl_image_new_from_file(path);
            g_autoptr(GrlTexture) texture = NULL;

            if (image != NULL)
                texture = texture_fit(image, (gint)px(app, GALLERY_THUMB),
                                      (gint)px(app, GALLERY_THUMB));

            if (texture != NULL) {
                lrg_container_remove_all(LRG_CONTAINER(holder));
                clawt_lrg_take(holder, image_widget(texture,
                                                    px(app, 6.0f)));
            }

            return;
        }
    } else if (g_strcmp0(row->kind, "pdf") != 0 &&
               g_strcmp0(row->kind, "text") != 0) {
        return;
    }

    fill = g_new0(GalleryFill, 1);
    fill->holder = g_object_ref(holder);
    fill->id = g_strdup(row->target);
    fill->kind = g_strdup(row->kind);

    if (g_strcmp0(row->kind, "image") == 0) {
        clawt_lrg_get_attachment(app, row->target, CLAWT_LRG_QUIET,
                                 on_gallery_picture, fill,
                                 gallery_fill_free);
    } else {
        JsonNode *payload = clawt_ipc_payload_new("id", row->target, NULL);

        /* an integer, which attachment.thumbnail reads `size` as */
        json_object_set_int_member(json_node_get_object(payload), "size",
                                   (gint64)px(app, GALLERY_THUMB));
        clawt_lrg_request(app, "attachment.thumbnail", payload,
                          CLAWT_LRG_QUIET, on_gallery_thumbnail, fill,
                          gallery_fill_free);
    }
}

/* A tile's file, fetched to the cache, then opened or acted on. */
typedef struct {
    gchar *id;
    gchar *action;
} GalleryOpen;

static void
gallery_open_free(gpointer data)
{
    GalleryOpen *open = data;

    g_free(open->id);
    g_free(open->action);
    g_free(open);
}

/* What a tile's click and menu do, once the file is on this machine. */
static void
gallery_act(ClawtLrgApp *app, const gchar *action, const gchar *path)
{
    if (g_strcmp0(action, "copy-path") == 0) {
        copy_text(app, path, "Path");
    } else if (g_strcmp0(action, "save") == 0) {
        g_autoptr(LrgFileDialog) dialog = lrg_file_dialog_new();
        g_autofree gchar *base = attachment_display_name(path);

        lrg_file_dialog_set_title(dialog, "Save a copy");
        lrg_file_dialog_set_initial_name(dialog, base);
        lrg_file_dialog_save(dialog, LRG_WIDGET(app->canvas), NULL,
                             on_attachment_saved, g_strdup(path));
    } else {
        open_with_desktop(app, path);
    }
}

static void
on_gallery_fetched(ClawtLrgApp *app, GBytes *file, gpointer user_data)
{
    GalleryOpen *open = user_data;
    g_autofree gchar *path = NULL;

    /* a failure to read it has been toasted already */
    if (file == NULL)
        return;

    path = cache_attachment(open->id, file);

    if (path == NULL) {
        clawt_lrg_toast(app, "That file could not be kept here.");
        return;
    }

    gallery_act(app, open->action, path);
}

/*
 * Resolves a tile's target to a local file and acts on it: an id is
 * fetched once into the attachment cache the transcript uses; an old
 * message's host path is used only when this machine can open it.
 */
static void
gallery_resolve(ClawtLrgApp *app, const gchar *target, const gchar *action)
{
    g_autofree gchar *path = NULL;
    GalleryOpen *open;

    if (target == NULL)
        return;

    if (target[0] == '/') {
        if (g_file_test(target, G_FILE_TEST_IS_REGULAR))
            gallery_act(app, action, target);
        else
            clawt_lrg_toast(app, "That file is not available here.");

        return;
    }

    path = attachment_cache_path(target);

    if (g_file_test(path, G_FILE_TEST_EXISTS)) {
        gallery_act(app, action, path);
        return;
    }

    open = g_new0(GalleryOpen, 1);
    open->id = g_strdup(target);
    open->action = g_strdup(action);
    clawt_lrg_get_attachment(app, target, CLAWT_LRG_REQUEST_NONE,
                             on_gallery_fetched, open, gallery_open_free);
}

static void
on_gallery_tile_clicked(ClawtLrgApp *app, gpointer user_data)
{
    gallery_resolve(app, user_data, "open");
}

static void
on_gallery_menu(GSimpleAction *action, GVariant *parameter,
                gpointer user_data)
{
    gallery_resolve(chat.app, user_data, g_action_get_name(G_ACTION(action)));
}

/*
 * A tile's menu: Open, Save a copy, Copy path.  Not Delete, which
 * removes a file from an agent's exchange -- not where a gallery tile's
 * bytes are kept.
 */
static void
attach_gallery_menu(LrgWidget *widget, const gchar *target)
{
    static const gchar *const names[] = { "open", "save", "copy-path" };
    g_autoptr(GSimpleActionGroup) group = g_simple_action_group_new();
    g_autoptr(GMenu) menu = g_menu_new();
    gchar *kept = g_strdup(target);
    gsize i;

    g_object_set_data_full(G_OBJECT(widget), "clawt-target", kept, g_free);

    for (i = 0; i < G_N_ELEMENTS(names); i++) {
        g_autoptr(GSimpleAction) action = g_simple_action_new(names[i], NULL);

        g_signal_connect(action, "activate", G_CALLBACK(on_gallery_menu),
                         kept);
        g_action_map_add_action(G_ACTION_MAP(group), G_ACTION(action));
    }

    g_menu_append(menu, "Open", "gallery.open");
    g_menu_append(menu, "Save a copy\342\200\246", "gallery.save");
    g_menu_append(menu, "Copy path", "gallery.copy-path");

    lrg_widget_insert_action_group(widget, "gallery", G_ACTION_GROUP(group));
    lrg_widget_set_context_menu(widget, G_MENU_MODEL(menu));
}

/* attachment.list answered: the panel, one tile per file. */
static void
on_gallery_listed(ClawtLrgApp *app, JsonNode *reply, const GError *error,
                  gpointer user_data)
{
    g_autoptr(GPtrArray) rows = NULL;
    LrgWidget *content;
    LrgScrollBox *scroll;
    LrgWidget *grid;
    guint i;

    if (reply == NULL)
        return;

    rows = clawt_lrg_gallery_rows(reply);
    content = clawt_lrg_vbox(px(app, 10.0f));

    if (rows->len == 0) {
        clawt_lrg_take(content, clawt_lrg_label(
            "No files yet. Files sent in this conversation, by you or the "
            "agent, appear here.", "muted"));
        g_object_unref(clawt_lrg_dialog(app, "Files in this conversation",
                                        NULL, content, NULL, FALSE, NULL,
                                        NULL, NULL));
        g_object_unref(content);
        return;
    }

    grid = LRG_WIDGET(lrg_wrap_box_new());
    lrg_wrap_box_set_line_spacing(LRG_WRAP_BOX(grid), px(app, 12.0f));
    lrg_container_set_spacing(LRG_CONTAINER(grid), px(app, 12.0f));

    for (i = 0; i < rows->len; i++) {
        ClawtLrgGalleryRow *row = g_ptr_array_index(rows, i);
        LrgWidget *tile = clawt_lrg_vbox(px(app, 4.0f));
        LrgWidget *holder = clawt_lrg_vbox(0.0f);
        LrgWidget *card;
        g_autofree gchar *kind = g_ascii_strup(row->kind, -1);

        lrg_container_set_padding(LRG_CONTAINER(tile), px(app, 8.0f));
        lrg_widget_set_min_size(holder, px(app, GALLERY_THUMB),
                                px(app, GALLERY_THUMB));
        lrg_widget_set_max_size(tile, px(app, GALLERY_THUMB + 16.0f), -1.0f);

        /* the kind until a picture replaces it, and for good otherwise */
        clawt_lrg_take(holder, clawt_lrg_badge(row->exists ? kind : "GONE",
                                               row->exists ? "info"
                                                           : "warn"));
        clawt_lrg_add(tile, holder);
        /*
         * Cut short at the tile's edge: "alice · 2026-11-19 01:57 ·
         * 297 bytes" ran past a 160-pixel tile into the next one.
         */
        clawt_lrg_take(tile, clawt_lrg_one_line(row->name, NULL));
        clawt_lrg_take(tile, clawt_lrg_one_line(row->subtitle, "caption"));

        if (i < GALLERY_PICTURES)
            gallery_request_picture(app, holder, row);

        g_object_unref(holder);

        if (row->exists) {
            card = clickable_new(app, tile, "clawt-card",
                                 on_gallery_tile_clicked,
                                 g_strdup(row->target), g_free);
            attach_gallery_menu(card, row->target);
        } else {
            card = tile;
            lrg_widget_add_class(card, "clawt-card");
        }

        clawt_lrg_take(grid, card);
    }

    scroll = lrg_scroll_box_new();
    lrg_scroll_box_set_hscroll(scroll, FALSE);
    lrg_scroll_box_set_vscroll(scroll, TRUE);
    lrg_scroll_box_set_child(scroll, grid);
    g_object_unref(grid);
    lrg_widget_set_min_size(LRG_WIDGET(scroll), px(app, 720.0f),
                            px(app, 480.0f));
    lrg_widget_set_max_size(LRG_WIDGET(scroll), -1.0f, px(app, 480.0f));
    clawt_lrg_take(content, LRG_WIDGET(scroll));

    g_object_unref(clawt_lrg_dialog(app, "Files in this conversation", NULL,
                                    content, NULL, FALSE, NULL, NULL, NULL));
    g_object_unref(content);
}

/*
 * The Files panel: every file this conversation carried, newest first.
 * attachment.list reads the room's whole history for attachment blocks,
 * so it lists what the transcript names -- from any client -- and marks
 * a file deleted since as gone.
 */
static void
on_files_clicked(LrgButton *button, gpointer user_data)
{
    ClawtLrgApp *app = user_data;
    JsonNode *payload;

    (void)button;

    if (chat.room != NULL)
        payload = clawt_ipc_payload_new("room", chat.room, NULL);
    else if (app->agent_id != NULL)
        payload = clawt_ipc_payload_new("agent", app->agent_id, NULL);
    else
        return;

    clawt_lrg_request(app, "attachment.list", payload,
                      CLAWT_LRG_REQUEST_NONE, on_gallery_listed, NULL, NULL);
}

/* ── The transcript ───────────────────────────────────────────────── */

static gint
run_spacing(ClawtLrgApp *app)
{
    gint set = clawt_appearance_get_run_spacing(app->appearance);

    return set > 0 ? set : CHAT_RUN_SPACING;
}

/*
 * A new message inside a run: derived from the run gap so a reader who
 * changes that keeps the order, and never at or below a paragraph.
 */
static gint
message_spacing(ClawtLrgApp *app)
{
    gint run = run_spacing(app);
    gint gap = run - (CHAT_RUN_SPACING - CHAT_MESSAGE_SPACING);

    if (gap <= CHAT_PARAGRAPH_SPACING)
        gap = CHAT_PARAGRAPH_SPACING + 1;

    return MIN(gap, run);
}

/* "Today", "Yesterday" or "Wednesday 25 August", between rules. */
static LrgWidget *
day_divider_new(ClawtLrgApp *app, GDateTime *when)
{
    LrgWidget *row = clawt_lrg_hbox(12.0f);
    g_autofree gchar *text = clawt_chat_day_label(when, NULL);
    LrgInsets margin = { px(app, CHAT_ROW_MARGIN), px(app, 24.0f),
                         px(app, CHAT_ROW_MARGIN), 0.0f };

    clawt_lrg_take(row, rule_new());
    clawt_lrg_take(row, clawt_lrg_label(text, "caption"));
    clawt_lrg_take(row, rule_new());
    lrg_widget_set_margin(row, &margin);
    return row;
}

/*
 * A group room's marks around one message: where a round begins
 * (@before, when the round changes) -- drawn like the day's divider,
 * with clawt_round_label() -- and after it the note naming any mention
 * that was kept and not delivered, with the reason.  The history and the
 * live event path both come through here, as the GTK and web clients'
 * do, so reopening a room shows what watching it showed.
 */
static void
append_round_marks(ClawtLrgApp *app, gint64 round, const gchar *skipped,
                   const gchar *skip_reason, gboolean before)
{
    g_autofree gchar *note = NULL;

    if (before) {
        if (round > 0 && (guint)round != chat.run_round) {
            LrgWidget *row = clawt_lrg_hbox(12.0f);
            g_autofree gchar *text = clawt_round_label((guint)round);
            LrgInsets margin = { px(app, CHAT_ROW_MARGIN), px(app, 18.0f),
                                 px(app, CHAT_ROW_MARGIN), 0.0f };

            clawt_lrg_take(row, rule_new());
            clawt_lrg_take(row, clawt_lrg_label(text, "caption"));
            clawt_lrg_take(row, rule_new());
            lrg_widget_set_margin(row, &margin);
            clawt_lrg_take(chat.transcript, row);
            chat.run_round = (guint)round;

            /* A new round starts a new run, so its first sender is named. */
            clawt_lrg_run_reset(&chat.run);
        }
        return;
    }

    note = clawt_round_skip_note(skipped, skip_reason);

    if (note != NULL) {
        LrgWidget *line = clawt_lrg_paragraph(note, "muted");
        LrgInsets margin = { px(app, CHAT_ROW_MARGIN + CHAT_GUTTER),
                             px(app, 2.0f), px(app, CHAT_ROW_MARGIN), 0.0f };

        lrg_widget_set_margin(line, &margin);
        clawt_lrg_take(chat.transcript, line);
    }
}

static void
on_crosstalk_flow(LrgButton *button, gpointer user_data)
{
    clawt_lrg_flow_open(user_data,
                        g_object_get_data(G_OBJECT(button), "room"));
}

/*
 * The daemon's summary of a conversation this agent had with another
 * agent or a bot (orchestration.crosstalk_summary), under the message:
 * libclawt's badge and one "View in Flow" button per exchange the note
 * summarises.  The history and the live path both come through here.
 */
static void
append_crosstalk_marks(ClawtLrgApp *app, const gchar *rooms,
                       const gchar *answer_from)
{
    g_auto(GStrv) targets = clawt_crosstalk_split_targets(rooms);
    /* A handed-back answer says whose it is (`answer_from`, 0.34.2). */
    g_autofree gchar *answer = (answer_from != NULL && *answer_from != '\0')
        ? clawt_message_answer_label(answer_from) : NULL;
    guint n = g_strv_length(targets);
    LrgWidget *row;
    LrgInsets margin = { px(app, CHAT_ROW_MARGIN + CHAT_GUTTER),
                         px(app, 4.0f), px(app, CHAT_ROW_MARGIN), 0.0f };
    guint i;

    if (n == 0 || chat.transcript == NULL)
        return;

    row = clawt_lrg_hbox(px(app, 8.0f));
    clawt_lrg_take(row, clawt_lrg_badge(
        answer != NULL ? answer : clawt_crosstalk_mark_label(), "info"));

    for (i = 0; i < n; i++) {
        g_autofree gchar *label = clawt_crosstalk_flow_label(i, n);
        LrgWidget *button = clawt_lrg_button(label, "flat",
                                             G_CALLBACK(on_crosstalk_flow),
                                             app);

        g_object_set_data_full(G_OBJECT(button), "room",
                               g_strdup(targets[i]), g_free);
        lrg_widget_add_class(button, "caption");
        lrg_widget_set_valign(button, LRG_ALIGN_CENTER);
        clawt_lrg_take(row, button);
    }

    lrg_widget_set_margin(row, &margin);
    clawt_lrg_take(chat.transcript, row);
}

/*
 * Under what an agent wrote at the end of a turn that asked a teammate
 * something (`waiting_on`, since 0.34.2): libclawt's line saying what is
 * being waited for, so "I have asked" reads as the interim line it is.
 */
static void
append_waiting_mark(ClawtLrgApp *app, const gchar *waiting_on)
{
    g_autofree gchar *note = NULL;
    LrgWidget *line;
    LrgInsets margin = { px(app, CHAT_ROW_MARGIN + CHAT_GUTTER),
                         px(app, 2.0f), px(app, CHAT_ROW_MARGIN), 0.0f };

    if (waiting_on == NULL || *waiting_on == '\0' || chat.transcript == NULL)
        return;

    note = clawt_message_waiting_note(waiting_on);
    line = clawt_lrg_paragraph(note, "muted");
    lrg_widget_set_margin(line, &margin);
    clawt_lrg_take(chat.transcript, line);
}

/*
 * A change note: an agent's configuration changed by somebody else, as
 * one quiet row -- the kind as a badge (the kind's icon is an emoji,
 * which the face this draws with need not have), then the note's lines.
 * Not a message: nobody said it, so it has no face or name.
 */
static void
append_change_note(ClawtLrgApp *app, const gchar *change, const gchar *body)
{
    ClawtChangeKind kind = CLAWT_CHANGE_SETTING;
    g_auto(GStrv) lines = NULL;
    g_autofree gchar *joined = NULL;
    LrgWidget *mark;

    if (chat.transcript == NULL)
        return;

    /*
     * One line: the caption under a mark draws each line as a paragraph
     * of its own, which spread a two-line note into what read as two
     * notes.  "--", not a dot or a dash, for the face's glyph set.
     */
    lines = g_strsplit(body != NULL ? body : "", "\n", -1);
    joined = g_strjoinv("  --  ", lines);

    (void)clawt_change_kind_from_nick(change, &kind);
    mark = clawt_lrg_message_mark(clawt_change_kind_label(kind), "neutral",
                                  joined, FALSE,
                                  px(app, CHAT_ROW_MARGIN + CHAT_GUTTER));
    lrg_widget_set_name(mark, "clawt-change-note");
    clawt_lrg_take(chat.transcript, mark);
}

/* A message's tick in a conversation with another fleet (0.73.0). */
static void
append_delivery_mark(ClawtLrgApp *app, const gchar *state)
{
    const gchar *tick = clawt_fed_delivery_label(state);
    LrgWidget *line;
    LrgInsets margin = { px(app, CHAT_ROW_MARGIN), 0.0f, px(app, CHAT_ROW_MARGIN), 0.0f };

    if (tick == NULL || chat.transcript == NULL)
        return;
    line = clawt_lrg_label(tick, "caption");
    lrg_widget_set_halign(line, LRG_ALIGN_END);
    lrg_widget_set_margin(line, &margin);
    lrg_widget_set_name(line, "clawt-fed-delivery");
    clawt_lrg_take(chat.transcript, line);
}

static void
on_task_chip(LrgButton *button, gpointer user_data)
{
    /* the task board is where the rest of the story is */
    clawt_lrg_show_page(user_data, CLAWT_PAGE_TASKS);
}

/*
 * The task and the hop count belong to a message, not a run: a delegated
 * reply in your own chat is exactly the one you want to know was
 * delegated, and a hop count climbing is what tells a loop from a talk.
 */
static void
append_message_chips(ClawtLrgApp *app, LrgWidget *into, const gchar *task,
                     gint64 depth)
{
    g_autofree gchar *chip = clawt_lrg_task_chip_text(task);
    g_autofree gchar *hops = clawt_lrg_hop_text(depth);

    if (chip != NULL) {
        LrgWidget *button = clawt_lrg_button(chip, "flat",
                                             G_CALLBACK(on_task_chip), app);

        lrg_widget_add_class(button, "caption");
        lrg_widget_set_valign(button, LRG_ALIGN_CENTER);
        clawt_lrg_take(into, button);
    }

    if (hops != NULL)
        clawt_lrg_take(into, clawt_lrg_badge(hops, "warn"));
}

/*
 * The face at the head of a run, from the sender's own listing -- in a
 * room the senders are several -- and a button only when there is a
 * picture to enlarge: initials behind a button offer to enlarge a letter.
 */
static LrgWidget *
sender_avatar(ClawtLrgApp *app, const gchar *sender, const gchar *name)
{
    JsonObject *agent = clawt_lrg_find_agent(app, sender);
    gboolean has_avatar = clawt_ipc_payload_boolean(agent, "has_avatar",
                                                    FALSE);
    LrgWidget *face = clawt_lrg_avatar(
        app, name, sender, has_avatar,
        clawt_ipc_payload_string(agent, "color"), px(app, CHAT_AVATAR),
        clawt_lrg_typing_busy(app->typing, sender, FALSE));

    if (!has_avatar)
        return face;

    face = clickable_new(app, face, "clawt-tab", avatar_preview_open,
                         g_strdup(sender), g_free);
    lrg_widget_set_valign(face, LRG_ALIGN_CENTER);
    return face;
}

/* ── Folding a long request from another agent ────────────────────── */

/*
 * One folded message: its two forms, and who the exchange is between.
 * Owned by the box holding both forms, so it lives exactly as long as
 * the widgets its callbacks touch; the callbacks borrow it.
 */
typedef struct {
    ClawtLrgApp *app;
    LrgWidget   *folded;    /* borrowed: the one-line row */
    LrgWidget   *opened;    /* borrowed: the body and its actions */
    gchar       *agent;
    gchar       *peer;
} Fold;

static void
fold_free(gpointer data)
{
    Fold *fold = data;

    g_free(fold->agent);
    g_free(fold->peer);
    g_free(fold);
}

static void
fold_open(ClawtLrgApp *app, gpointer user_data)
{
    Fold *fold = user_data;

    lrg_widget_set_visible(fold->folded, FALSE);
    lrg_widget_set_visible(fold->opened, TRUE);
    clawt_lrg_app_wake(app);
}

static void
on_fold_less(LrgButton *button, gpointer user_data)
{
    Fold *fold = user_data;

    (void)button;
    lrg_widget_set_visible(fold->opened, FALSE);
    lrg_widget_set_visible(fold->folded, TRUE);
    clawt_lrg_app_wake(fold->app);
}

/* What the exchange view asked for, so a late reply knows its pair. */
typedef struct {
    gchar *agent;
    gchar *peer;
} ExchangeAsk;

static void
exchange_ask_free(gpointer data)
{
    ExchangeAsk *ask = data;

    g_free(ask->agent);
    g_free(ask->peer);
    g_free(ask);
}

/*
 * The exchange, in a dialog: one peer's requests and this agent's
 * written answers, from the room's own history through
 * clawt_chat_exchange() -- the same filter the GTK and web clients use,
 * so the three list the same lines.  The tool steps are never in it:
 * they are fetched separately from history, and this does not ask.
 */
static void
on_exchange_history(ClawtLrgApp *app, JsonNode *reply, const GError *error,
                    gpointer user_data)
{
    ExchangeAsk *ask = user_data;
    JsonObject *root = clawt_ipc_reply_object(reply);
    JsonArray *messages = (root != NULL &&
                           json_object_has_member(root, "messages"))
        ? json_object_get_array_member(root, "messages") : NULL;
    g_autoptr(JsonArray) exchange = NULL;
    g_autofree gchar *title = NULL;
    LrgWidget *list;
    LrgScrollBox *scroll;
    guint i;

    (void)error;

    if (reply == NULL)
        return;

    exchange = clawt_chat_exchange(messages, ask->agent, ask->peer);
    title = clawt_chat_exchange_title(ask->agent, ask->peer);
    list = clawt_lrg_vbox(px(app, 14.0f));

    for (i = 0; i < json_array_get_length(exchange); i++) {
        JsonObject *message = json_array_get_object_element(exchange, i);
        const gchar *sender = clawt_ipc_payload_string(message, "sender");
        gint64 ts = clawt_ipc_payload_int(message, "ts", 0);
        g_autoptr(GDateTime) at = (ts > 0)
            ? g_date_time_new_from_unix_local(ts) : NULL;
        g_autofree gchar *when = clawt_chat_time_label(at);
        g_autofree gchar *who = (when != NULL)
            ? g_strdup_printf("%s \xc2\xb7 %s", sender != NULL ? sender : "?",
                              when)
            : g_strdup(sender != NULL ? sender : "?");
        LrgWidget *entry = clawt_lrg_vbox(px(app, 4.0f));
        const gchar *body = clawt_ipc_payload_string(message, "body");

        clawt_lrg_take(entry, clawt_lrg_label(who, "caption"));

        /*
         * The peer's requests on a card, the answers bare: the one
         * difference that says who is speaking down a long column.
         */
        if (g_strcmp0(sender, ask->peer) == 0)
            clawt_lrg_take(entry, clawt_lrg_card(
                clawt_lrg_markdown(app, body != NULL ? body : "")));
        else
            clawt_lrg_take(entry,
                           clawt_lrg_markdown(app, body != NULL ? body : ""));

        clawt_lrg_take(list, entry);
    }

    if (json_array_get_length(exchange) == 0)
        clawt_lrg_take(list, clawt_lrg_paragraph(
            "Nothing between them in this conversation's recent history.",
            "muted"));

    scroll = lrg_scroll_box_new();
    lrg_scroll_box_set_hscroll(scroll, FALSE);
    lrg_scroll_box_set_vscroll(scroll, TRUE);
    lrg_scroll_box_set_kinetic(scroll, TRUE);
    lrg_scroll_box_set_child(scroll, list);
    g_object_unref(list);
    lrg_widget_set_min_size(LRG_WIDGET(scroll), px(app, 520.0f),
                            px(app, 420.0f));

    g_object_unref(clawt_lrg_dialog(app, title, NULL, LRG_WIDGET(scroll),
                                    NULL, FALSE, NULL, NULL, NULL));
    g_object_unref(scroll);
}

static void
on_view_exchange(LrgButton *button, gpointer user_data)
{
    Fold *fold = user_data;
    ExchangeAsk *ask = g_new0(ExchangeAsk, 1);

    (void)button;
    ask->agent = g_strdup(fold->agent);
    ask->peer = g_strdup(fold->peer);

    clawt_lrg_request(fold->app, "room.history",
                      clawt_lrg_exchange_payload(fold->agent, fold->peer),
                      CLAWT_LRG_GUARDED, on_exchange_history, ask,
                      exchange_ask_free);
}

/*
 * The folded form and the opened form of a message, one of them shown.
 * Folded is a clickable row with the first line, ellipsized -- an
 * LrgLabel draws one line, which is exactly a preview's shape.  Opened
 * is the body the transcript would have drawn anyway, @text, with
 * "Show less" and "View exchange" under it.
 */
static LrgWidget *
fold_box_new(ClawtLrgApp *app, LrgWidget *text, const gchar *sender,
             const gchar *viewer, const gchar *body)
{
    LrgWidget *box = clawt_lrg_vbox(0.0f);
    LrgWidget *line = clawt_lrg_hbox(px(app, 8.0f));
    LrgWidget *opened = clawt_lrg_vbox(px(app, 6.0f));
    LrgWidget *actions = clawt_lrg_hbox(px(app, 10.0f));
    LrgWidget *preview_label;
    Fold *fold = g_new0(Fold, 1);
    g_autofree gchar *preview = clawt_chat_fold_preview(body);

    fold->app = app;
    fold->agent = g_strdup(viewer);
    fold->peer = g_strdup(sender);
    g_object_set_data_full(G_OBJECT(box), "fold", fold, fold_free);

    preview_label = clawt_lrg_label(preview, "muted");
    lrg_label_set_ellipsize(LRG_LABEL(preview_label), TRUE);
    lrg_widget_set_fill_weight(preview_label, 1.0f);
    clawt_lrg_take(line, clawt_lrg_label("\xe2\x96\xb8", "muted"));
    clawt_lrg_take(line, preview_label);
    fold->folded = clickable_new(app, line, "clawt-row", fold_open, fold,
                                 NULL);

    clawt_lrg_take(actions, clawt_lrg_button(
        clawt_chat_fold_show_less_label(), "flat",
        G_CALLBACK(on_fold_less), fold));
    clawt_lrg_take(actions, clawt_lrg_button(
        clawt_chat_fold_view_exchange_label(), "flat",
        G_CALLBACK(on_view_exchange), fold));

    clawt_lrg_take(opened, text);
    clawt_lrg_take(opened, actions);
    fold->opened = opened;
    lrg_widget_set_visible(opened, FALSE);

    clawt_lrg_take(box, fold->folded);
    clawt_lrg_take(box, opened);

    return box;
}

/* The operator's turn: a bubble in the accent, on the right. */
static LrgWidget *
own_bubble_new(ClawtLrgApp *app, const gchar *body)
{
    LrgPanel *bubble = lrg_panel_new();
    LrgWidget *text = clawt_lrg_markdown(app, body);

    /*
     * Only the operator's turns are bubbles: an agent's runs to dozens of
     * lines with headings and code, and a container that long reads as a
     * panel.  The asymmetry is what says who is speaking at a glance.
     */
    lrg_panel_set_fill_children(bubble, TRUE);
    lrg_panel_set_elevation(bubble, 0);
    lrg_container_set_padding(LRG_CONTAINER(bubble), px(app, 12.0f));
    lrg_widget_add_class(LRG_WIDGET(bubble), "clawt-bubble-mine");
    lrg_widget_set_halign(LRG_WIDGET(bubble), LRG_ALIGN_END);

    if (app->theme != NULL)
        lrg_markdown_label_set_text_color(
            LRG_MARKDOWN_LABEL(text),
            lrg_theme_get_color(app->theme, LRG_THEME_COLOR_TEXT_ON_ACCENT));

    clawt_lrg_take(LRG_WIDGET(bubble), text);
    return LRG_WIDGET(bubble);
}

/*
 * One message, drawn into the transcript.  @ts is the message's own
 * time in seconds, or 0 for one that arrived without one -- which gets
 * no stamp rather than the moment it happened to be drawn.
 */
/*
 * A merged delivery's note as one block per result: its label as a small
 * heading, the result beneath.  Split by clawt_merge_split(), the one
 * reader of the format the router writes, so GTK and the web client
 * cannot split the same note differently.
 */
static LrgWidget *
merge_sections_new(ClawtLrgApp *app, const gchar *preface, gchar **labels,
                   gchar **texts)
{
    LrgWidget *box = clawt_lrg_vbox(px(app, 6.0f));
    guint i;

    if (preface != NULL)
        clawt_lrg_take(box, clawt_lrg_markdown(app, preface));

    for (i = 0; labels != NULL && labels[i] != NULL; i++) {
        LrgWidget *section = clawt_lrg_vbox(px(app, 2.0f));

        clawt_lrg_take(section, clawt_lrg_label(labels[i], "heading"));
        clawt_lrg_take(section,
                       clawt_lrg_markdown(app, texts != NULL && texts[i] != NULL
                                               ? texts[i] : ""));
        clawt_lrg_take(box, clawt_lrg_card(section));
    }

    return box;
}

static void
append_message(ClawtLrgApp *app, const gchar *sender, const gchar *body,
               gint64 ts, const gchar *task, gint64 depth, gboolean animate,
               gboolean acknowledged, gint64 merged, gint64 consult,
               gboolean interrupted, const gchar *steered)
{
    g_autofree gchar *merge_preface = NULL;
    g_auto(GStrv) merge_labels = NULL;
    g_auto(GStrv) merge_texts = NULL;
    guint n_sections = 0;
    gboolean from_user = g_strcmp0(sender, "user") == 0;
    g_autoptr(GDateTime) when = (ts > 0) ? g_date_time_new_from_unix_local(ts)
                                         : g_date_time_new_now_local();
    g_autofree gchar *stamp = (ts > 0) ? clawt_chat_time_label(when) : NULL;
    JsonObject *agent = clawt_lrg_find_agent(app, sender);
    const gchar *name = clawt_ipc_payload_string(agent, "name");
    /* another fleet's agent reads as atlas@lab, not its sender id */
    g_autofree gchar *sender_label = clawt_fed_sender_label(sender);
    LrgWidget *row = clawt_lrg_vbox(px(app, 4.0f));
    LrgInsets margin = { px(app, CHAT_ROW_MARGIN), 0.0f,
                         px(app, CHAT_ROW_MARGIN), 0.0f };
    gboolean new_day = FALSE;
    gboolean run_start;

    if (name == NULL)
        name = sender_label;

    run_start = clawt_lrg_run_advance(&chat.run, sender, when, &new_day);

    if (new_day)
        clawt_lrg_take(chat.transcript, day_divider_new(app, when));

    if (from_user) {
        if (run_start) {
            /*
             * The time once, above the first bubble; no name and no face,
             * since it is always the same person and the side says so.
             */
            LrgWidget *line = clawt_lrg_hbox(6.0f);

            lrg_widget_set_halign(line, LRG_ALIGN_END);
            append_message_chips(app, line, task, depth);

            if (stamp != NULL)
                clawt_lrg_take(line, clawt_lrg_label(stamp, "caption"));

            clawt_lrg_take(row, line);
        }

        {
            LrgWidget *bubble = own_bubble_new(app, body);

            /* about seven tenths of the column: wide enough to read as a
             * bubble, narrow enough to be one */
            if (chat.measure > 0)
                lrg_widget_set_max_size(bubble, (gfloat)chat.measure * 0.72f,
                                        -1.0f);

            if (animate)
                lrg_widget_set_appear(bubble, LRG_APPEAR_POP, 0.0f);

            clawt_lrg_take(row, bubble);
        }
    } else {
        LrgWidget *line = clawt_lrg_hbox(0.0f);
        LrgWidget *gutter = clawt_lrg_hbox(0.0f);
        LrgPanel *card = lrg_panel_new();
        LrgWidget *text;

        if (merged > 0)
            n_sections = clawt_merge_split(body, &merge_preface,
                                           &merge_labels, &merge_texts);

        text = n_sections > 0
            ? merge_sections_new(app, merge_preface, merge_labels, merge_texts)
            : clawt_lrg_markdown(app, body);

        /*
         * Another agent's long request to this one is one line until it
         * is opened (clawt_chat_should_fold()), the rule the GTK and web
         * transcripts ask; a merged delivery already draws as sections.
         */
        if (n_sections == 0) {
            const gchar *viewer = clawt_lrg_fold_viewer(
                room_entry(app), chat.conversation, app->agent_id);

            if (clawt_chat_should_fold(sender, viewer, body))
                text = fold_box_new(app, text, sender, viewer, body);
        }

        if (run_start) {
            LrgWidget *header = clawt_lrg_hbox(px(app, 10.0f));
            LrgWidget *who = clawt_lrg_label(name, "heading");

            lrg_widget_set_valign(who, LRG_ALIGN_CENTER);
            clawt_lrg_take(header, sender_avatar(app, sender, name));
            clawt_lrg_take(header, who);

            if (stamp != NULL) {
                LrgWidget *at = clawt_lrg_label(stamp, "caption");

                lrg_widget_set_valign(at, LRG_ALIGN_CENTER);
                clawt_lrg_take(header, at);
            }

            append_message_chips(app, header, task, depth);
            clawt_lrg_take(row, header);
        }

        /*
         * A real slot the width of the avatar and its gap, so every body
         * in the run starts on one line.  A continuation puts its time
         * there: the half of a message boundary that space cannot carry
         * -- six pixels more than a paragraph is perceptible and not
         * nameable; a time is unambiguous.
         */
        lrg_widget_set_min_size(gutter, px(app, CHAT_GUTTER), 0.0f);
        lrg_widget_set_max_size(gutter, px(app, CHAT_GUTTER), -1.0f);

        if (!run_start && stamp != NULL) {
            LrgWidget *at = clawt_lrg_label(stamp, "caption");

            lrg_label_set_alignment(LRG_LABEL(at), LRG_TEXT_ALIGN_RIGHT);
            lrg_widget_set_fill_weight(at, 1.0f);
            lrg_widget_set_valign(at, LRG_ALIGN_START);
            lrg_widget_add_class(at, "muted");
            {
                LrgInsets pad = { 0.0f, px(app, 12.0f),
                                  px(app, CHAT_GUTTER - CHAT_AVATAR), 0.0f };

                lrg_widget_set_margin(at, &pad);
            }
            clawt_lrg_take(gutter, at);
        }

        /*
         * The body on a soft surface card, filling the column: a wrapping
         * body at its natural width is a ribbon with an empty band beside
         * it, which is what GTK's FILL alignment was fixing.
         */
        lrg_panel_set_fill_children(card, TRUE);
        lrg_panel_set_elevation(card, 0);
        lrg_container_set_padding(LRG_CONTAINER(card), px(app, 12.0f));
        lrg_widget_add_class(LRG_WIDGET(card), "clawt-bubble");
        lrg_widget_set_fill_weight(LRG_WIDGET(card), 1.0f);
        clawt_lrg_take(LRG_WIDGET(card), text);

        if (animate)
            lrg_widget_set_appear(LRG_WIDGET(card), LRG_APPEAR_FLY_UP, 0.0f);

        clawt_lrg_take(line, gutter);
        clawt_lrg_take(line, LRG_WIDGET(card));
        clawt_lrg_take(row, line);
    }

    /*
     * An answer recorded without waking the agent it answers, marked on
     * that message: unmarked, an answer the asker never took a turn on
     * reads as having been ignored.  No tooltip to hide the reason in,
     * so the label is the whole of it.
     */
    if (acknowledged) {
        LrgWidget *ack = clawt_lrg_badge(clawt_message_ack_label(), "neutral");

        lrg_widget_set_halign(ack, from_user ? LRG_ALIGN_END : LRG_ALIGN_START);
        if (!from_user) {
            LrgInsets pad = { px(app, CHAT_GUTTER), 0.0f, 0.0f, 0.0f };

            lrg_widget_set_margin(ack, &pad);
        }
        clawt_lrg_take(row, ack);
    }

    /*
     * A consultation's question or answer: the agent that answered had
     * no tool that acts, which a reader needs before taking the answer
     * as a report of work done.
     */
    if (clawt_message_consult_label((gint)consult) != NULL) {
        LrgWidget *mark = clawt_lrg_badge(
            clawt_message_consult_label((gint)consult), "info");

        lrg_widget_set_halign(mark, from_user ? LRG_ALIGN_END
                                              : LRG_ALIGN_START);
        if (!from_user) {
            LrgInsets pad = { px(app, CHAT_GUTTER), 0.0f, 0.0f, 0.0f };

            lrg_widget_set_margin(mark, &pad);
        }
        clawt_lrg_take(row, mark);
    }

    /*
     * The daemon's notice that a turn was cut short and will not be
     * resumed, in warning colours: it says the request above it was not
     * finished.  The label carries the whole of it here, as above, with
     * the explanation under it since there is no tooltip to put it in.
     */
    if (interrupted)
        clawt_lrg_take(row, clawt_lrg_message_mark(
            clawt_message_interrupted_label(), "warn",
            clawt_message_interrupted_tooltip(), from_user,
            px(app, CHAT_GUTTER)));

    /*
     * Handed to the turn that was already running: a quiet badge with
     * its explanation, so the message does not read as one still
     * waiting for a turn of its own.
     */
    if (steered != NULL)
        clawt_lrg_take(row, clawt_lrg_message_mark(
            clawt_message_steered_label(), "neutral",
            clawt_message_steered_tooltip(steered), from_user,
            px(app, CHAT_GUTTER)));

    /* Its reactions (0.83.0). */
    if (chat.appending_id != NULL && chat.room != NULL) {
        LrgWidget *reactions = reactions_row_new(app, chat.room,
                                                 chat.appending_id,
                                                 chat.appending_reactions,
                                                 from_user);

        if (reactions != NULL)
            clawt_lrg_take(row, reactions);
    }

    attachment_previews_append(app, row, body, from_user);
    attach_message_menu(row, body);

    /*
     * Turns further apart than the paragraphs inside one, and a new run
     * further still; after a day divider, close, so the date belongs to
     * the block beneath it.
     */
    margin.top = px(app, !run_start ? (gfloat)message_spacing(app)
                                    : (new_day ? 6.0f
                                               : (gfloat)run_spacing(app)));
    lrg_widget_set_margin(row, &margin);
    clawt_lrg_take(chat.transcript, row);
}

/* A reply that came from the client, not from the agent. */
static void
append_local(ClawtLrgApp *app, const gchar *text)
{
    if (chat.transcript == NULL)
        return;

    /*
     * Following again: the operator just asked to see this, and output
     * appended below the fold looks like a command that did nothing.
     */
    chat.following = TRUE;
    chat.auto_scrolling = FALSE;
    append_message(app, "clawtilla", text, 0, NULL, 0, TRUE, FALSE, 0, 0, FALSE,
                   NULL);
    clawt_lrg_app_wake(app);
}

/* ── Turn steps ───────────────────────────────────────────────────── */

static LrgWidget *
step_label(const gchar *text, const gchar *tone, gboolean monospace)
{
    LrgWidget *label = clawt_lrg_paragraph(text, monospace ? "mono"
                                                           : "caption");

    /*
     * Only a failure and a trimmed result are coloured, or colour stops
     * meaning anything.  @tone is clawt_lrg_step_tone()'s answer.
     */
    if (tone != NULL)
        lrg_widget_add_class(label, clawt_lrg_tone_class(tone));
    else
        lrg_widget_add_class(label, "muted");

    return label;
}

static void
on_app_found(ClawtLrgApp *app, JsonNode *reply, const GError *error,
             gpointer user_data)
{
    const gchar *url;

    (void)user_data;

    /* A refusal was toasted already; there is nothing to open. */
    if (error != NULL || reply == NULL || !JSON_NODE_HOLDS_OBJECT(reply))
        return;

    url = json_object_get_string_member_with_default(
        json_node_get_object(reply), "url", NULL);

    if (url != NULL)
        clawt_lrg_open_uri(app, url);
}

/*
 * Asks the daemon for the app before opening it: an app is swept after
 * thirty days while the step that names it can stay on screen, and a
 * browser opened on "not found" is a worse answer than a toast.  The
 * reply's address is the daemon's current connectors.apps_web_url.
 */
static void
on_app_link_clicked(LrgButton *button, gpointer user_data)
{
    const gchar *agent_id = g_object_get_data(G_OBJECT(button),
                                              "clawt-app-agent");
    const gchar *app_id = g_object_get_data(G_OBJECT(button), "clawt-app-id");

    if (agent_id == NULL || app_id == NULL)
        return;

    clawt_lrg_request(user_data, "connector.app_get",
                      clawt_ipc_payload_new("agent", agent_id, "app", app_id,
                                            NULL),
                      0, on_app_found, NULL, NULL);
}

/*
 * An MCP app in the conversation.  lrg has no HTML engine, so it links
 * to the web client's view of the app, which draws it in its sandboxed
 * frame -- the recorded parity choice for this feature.
 */
static LrgWidget *
app_link(ClawtLrgApp *app, ClawtTurnStep *step)
{
    g_autofree gchar *label = NULL;
    g_autofree gchar *url = NULL;
    LrgWidget *button;

    if (!clawt_lrg_step_app_link(step, &label, &url))
        return NULL;

    button = clawt_lrg_button(label, "flat", G_CALLBACK(on_app_link_clicked),
                              app);
    g_object_set_data_full(G_OBJECT(button), "clawt-app-agent",
                           g_strdup(clawt_turn_step_get_agent_id(step)),
                           g_free);
    g_object_set_data_full(G_OBJECT(button), "clawt-app-id",
                           g_strdup(clawt_turn_step_get_app_id(step)),
                           g_free);

    return button;
}

/*
 * One run of tool calls, collapsed to its summary and expandable to the
 * command lines in it: the prose between the calls is what somebody is
 * reading, and the commands are what they want when the answer looks
 * wrong -- selectable there, not hidden in a tooltip.
 */
static LrgWidget *
step_run_new(ClawtLrgApp *app, GPtrArray *steps, guint from, guint to,
             guint failed)
{
    g_autofree gchar *summary = clawt_turn_step_run_summary(steps, from, to);
    LrgExpander *expander = lrg_expander_new(summary);
    LrgWidget *inner = clawt_lrg_vbox(2.0f);
    guint i;

    lrg_container_set_padding(LRG_CONTAINER(inner), px(app, 8.0f));
    lrg_widget_add_class(inner, "clawt-terminal");

    for (i = from; i < to; i++) {
        ClawtTurnStep *step = g_ptr_array_index(steps, i);
        g_autofree gchar *line = NULL;

        /* calls only: an outcome marker with no name reads as a bug */
        if (!clawt_turn_step_is_call(step))
            continue;

        line = clawt_turn_step_summary(step);
        clawt_lrg_take(inner, step_label(line, clawt_lrg_step_tone(step),
                                         TRUE));
    }

    lrg_expander_set_child(expander, inner);
    g_object_unref(inner);

    if (failed > 0)
        lrg_widget_add_class(lrg_expander_get_header(expander),
                             clawt_lrg_tone_class("bad"));

    return LRG_WIDGET(expander);
}

/*
 * Steps into a box: runs collapsed, prose as written.  One renderer for
 * the live block and for history, because two renderers of one kind of
 * content drift.
 */
static LrgWidget *
steps_box_new(ClawtLrgApp *app, GPtrArray *steps, guint from, guint end)
{
    LrgWidget *box = clawt_lrg_vbox(2.0f);
    LrgInsets margin = { px(app, CHAT_BODY_INSET), px(app, 6.0f),
                         px(app, CHAT_ROW_MARGIN), px(app, 6.0f) };
    guint i;

    lrg_widget_set_margin(box, &margin);

    for (i = from; i < end; ) {
        ClawtTurnStep *step = g_ptr_array_index(steps, i);

        if (clawt_turn_step_joins_run(step)) {
            guint run_start = i;
            guint failed = 0;

            i = clawt_turn_step_run_extent(steps, i, end, NULL, &failed);
            clawt_lrg_take(box, step_run_new(app, steps, run_start, i,
                                             failed));
            continue;
        }

        {
            g_autofree gchar *line = clawt_lrg_step_line(step);
            LrgWidget *link = app_link(app, step);

            clawt_lrg_take(box, step_label(line, clawt_lrg_step_tone(step),
                                           FALSE));

            if (link != NULL)
                clawt_lrg_take(box, link);
        }

        i++;
    }

    return box;
}

static void
steps_append_sealed(ClawtLrgApp *app, GPtrArray *steps, guint from,
                    guint end)
{
    if (steps == NULL || end <= from || chat.transcript == NULL)
        return;

    clawt_lrg_take(chat.transcript, steps_box_new(app, steps, from, end));
}

/*
 * The live block, redrawn whole: a run's line changes as it grows ("Ran
 * 5 commands" becoming 6), which is an edit, and redrawing a bounded list
 * is less state than tracking which row that was.  Always last, so a
 * message that arrived mid-turn sits above the work still going on.
 */
static void
steps_rebuild(ClawtLrgApp *app)
{
    if (chat.transcript == NULL)
        return;

    if (chat.live_steps != NULL) {
        lrg_container_remove_child(LRG_CONTAINER(chat.transcript),
                                   chat.live_steps);
        chat.live_steps = NULL;
    }

    if (chat.steps == NULL || chat.steps->len == 0)
        return;

    chat.live_steps = steps_box_new(app, chat.steps, 0, chat.steps->len);
    lrg_widget_add_class(chat.live_steps, "clawt-busy");
    clawt_lrg_take(chat.transcript, chat.live_steps);
}

static void
steps_add_live(ClawtLrgApp *app, ClawtTurnStep *step)
{
    if (chat.steps == NULL)
        chat.steps = g_ptr_array_new_with_free_func(
            (GDestroyNotify)clawt_turn_step_free);

    while (chat.steps->len >= CHAT_MAX_STEPS)
        g_ptr_array_remove_index(chat.steps, 0);

    g_ptr_array_add(chat.steps, clawt_turn_step_copy(step));
    steps_rebuild(app);
}

/*
 * The turn ended: its steps stay where they are, no longer ours.  They
 * used to vanish when the answer arrived, which read as text being
 * deleted from a conversation somebody was reading -- because it was.
 */
static void
steps_seal(void)
{
    if (chat.live_steps != NULL)
        lrg_widget_remove_class(chat.live_steps, "clawt-busy");

    chat.live_steps = NULL;

    if (chat.steps != NULL)
        g_ptr_array_set_size(chat.steps, 0);
}

/* ── Following the live edge ──────────────────────────────────────── */

/*
 * The one place `following` changes to TRUE, and so the one place what
 * the chat draws about not following is cleared: the rule in the text
 * and the pill over it go together, on every path that comes back.
 */
static void
set_following(gboolean following)
{
    chat.following = following;

    if (!following)
        return;

    if (chat.unread_rule != NULL) {
        lrg_container_remove_child(LRG_CONTAINER(chat.transcript),
                                   chat.unread_rule);
        chat.unread_rule = NULL;
    }

    if (chat.jump != NULL)
        lrg_widget_set_visible(chat.jump, FALSE);
}

/*
 *   ------------------  New messages  ------------------
 *
 * Stores nothing: it is exactly as durable as `following`, which is what
 * lets it promise "these arrived while you were up there" rather than a
 * read position it could not keep across a restart.
 */
static LrgWidget *
unread_rule_new(ClawtLrgApp *app)
{
    LrgWidget *row = clawt_lrg_hbox(12.0f);
    LrgInsets margin = { px(app, CHAT_ROW_MARGIN), px(app, 18.0f),
                         px(app, CHAT_ROW_MARGIN), 0.0f };

    clawt_lrg_take(row, rule_new());
    clawt_lrg_take(row, clawt_lrg_badge("New messages", "info"));
    clawt_lrg_take(row, rule_new());
    lrg_widget_set_margin(row, &margin);
    lrg_widget_set_appear(row, LRG_APPEAR_FADE, 0.0f);
    return row;
}

/*
 * Something arrived that the reader is not looking at.  Only from the
 * event path, so a history replay or the client's own output can never
 * trip it; at most one rule, because the second arrival belongs under
 * the first's.
 */
static void
note_arrival(ClawtLrgApp *app)
{
    if (chat.following || chat.transcript == NULL)
        return;

    /* the one drawn on opening may still be up; the pill is news either way */
    if (chat.unread_rule == NULL) {
        chat.unread_rule = unread_rule_new(app);
        clawt_lrg_take(chat.transcript, chat.unread_rule);
    }

    if (chat.jump != NULL)
        lrg_widget_set_visible(chat.jump, TRUE);
}

static void
scroll_to_end(gboolean animate)
{
    gfloat max_y = 0.0f;

    lrg_scroll_box_get_max_scroll(LRG_SCROLL_BOX(chat.scroll), NULL, &max_y);
    chat.auto_scrolling = animate;
    lrg_scroll_box_scroll_to(LRG_SCROLL_BOX(chat.scroll), 0.0f, max_y,
                             animate);
    chat.last_scroll = lrg_scroll_box_get_scroll_y(LRG_SCROLL_BOX(chat.scroll));
}

static void
on_jump_clicked(LrgButton *button, gpointer user_data)
{
    ClawtLrgApp *app = user_data;

    set_following(TRUE);
    scroll_to_end(TRUE);
    clawt_lrg_app_wake(app);
}

/*
 * The column's width: the appearance's measure, resolved against what
 * the transcript has to sit in and the width of a zero in its font --
 * `ch`, which is what the web client renders a character count with.
 */
static void
update_measure(ClawtLrgApp *app)
{
    gfloat probe_w = 0.0f;
    gfloat available = lrg_widget_get_width(chat.scroll);
    gint measure;

    lrg_widget_measure(chat.char_probe, &probe_w, NULL);

    measure = clawt_measure_resolve_px(
        clawt_appearance_get_measure_unit(app->appearance),
        clawt_appearance_get_measure_amount(app->appearance),
        (gint)available, probe_w / 10.0, (gint)px(app, CHAT_BODY_INSET));

    if (measure == chat.measure && available == chat.measured_in)
        return;

    chat.measured_in = available;

    /*
     * Floor and ceiling both: a centred column would otherwise take its
     * content's natural width and change size with every message.  The
     * floor stops at what there is, since the resolver deliberately has
     * no upper bound.
     */
    chat.measure = measure;
    lrg_widget_set_min_size(chat.column, MIN((gfloat)measure, available),
                            0.0f);
    lrg_widget_set_max_size(chat.column, (gfloat)measure, -1.0f);
    lrg_widget_set_min_size(chat.composer, MIN((gfloat)measure, available),
                            0.0f);
    lrg_widget_set_max_size(chat.composer, (gfloat)measure, -1.0f);
    lrg_widget_queue_layout(chat.page);
}

/*
 * Ticks with the canvas: the follower GTK hung off its adjustment.
 *
 * Content grew with the view held still -- a message, a step, the window
 * resized and every body re-wrapped -- and the reader was at the bottom:
 * follow it down.  The view moved upward while nothing of ours was
 * moving it: the reader scrolled away, and is left there.  Back at the
 * bottom by any route: following again, which clears the rule and pill.
 */
static gboolean
on_follow_step(LrgCustomWidget *widget, gfloat dt, gpointer user_data)
{
    ClawtLrgApp *app = user_data;
    LrgScrollBox *scroll = LRG_SCROLL_BOX(chat.scroll);
    gfloat max_y = 0.0f;
    gfloat page_h;
    gfloat y;
    gboolean at_bottom;

    update_measure(app);

    lrg_scroll_box_get_max_scroll(scroll, NULL, &max_y);
    page_h = lrg_widget_get_height(chat.scroll);
    y = lrg_scroll_box_get_scroll_y(scroll);
    at_bottom = clawt_transcript_is_at_bottom(y, max_y + page_h, page_h);

    if (chat.auto_scrolling) {
        if (y < chat.last_scroll - 0.5f) {
            /* our scroll is always downward; upward is a person */
            chat.auto_scrolling = FALSE;
            chat.following = FALSE;
        } else if (max_y - y < 1.0f) {
            chat.auto_scrolling = FALSE;
        }
    } else if (at_bottom) {
        if (!chat.following)
            set_following(TRUE);
    } else if (y != chat.last_scroll) {
        chat.following = FALSE;
    } else if (chat.following) {
        scroll_to_end(!chat.jump_instantly);
        chat.jump_instantly = FALSE;
        chat.last_scroll = y;
        return TRUE;
    }

    chat.last_scroll = y;
    return chat.auto_scrolling;
}

/* ── Unread and typing, for the whole window ──────────────────────── */

/*
 * The sidebar redraws its rows and the tab's number from app->unread and
 * app->typing; this is where those change.
 */
static void
fleet_marks_changed(ClawtLrgApp *app)
{
    clawt_lrg_sidebar_refresh(app);
}

static void
set_activity(const gchar *text)
{
    if (chat.activity == NULL)
        return;

    lrg_widget_set_visible(chat.activity, text != NULL);

    if (text != NULL)
        lrg_label_set_text(LRG_LABEL(chat.activity_label), text);
}

/*
 * Stop is shown only while there is a turn to stop, and only for an
 * agent that declares `interrupt`: an embedded agent takes its turn
 * inside the daemon and must not be offered a button that would refuse.
 */
static void
sync_stop(gboolean busy)
{
    if (chat.stop_button != NULL)
        lrg_widget_set_visible(chat.stop_button, busy && chat.can_interrupt);
}

/* The selected agent's activity, from the typing set and the listing. */
static void
sync_selected_activity(ClawtLrgApp *app)
{
    JsonObject *agent = clawt_lrg_selected_agent(app);
    gboolean busy;
    g_autofree gchar *line = NULL;

    if (agent == NULL) {
        sync_stop(FALSE);
        set_activity(NULL);
        return;
    }

    chat.can_interrupt = strstr(clawt_ipc_payload_string(agent, "caps") != NULL
                                ? clawt_ipc_payload_string(agent, "caps")
                                : "", "interrupt") != NULL;

    /*
     * Asked of the listing as well as the frames: selecting an agent
     * already mid-turn, or connecting to a daemon that has been working,
     * produces no frame at all.
     */
    busy = g_strcmp0(clawt_ipc_payload_string(agent, "state"),
                     "running") == 0 &&
           clawt_lrg_typing_busy(app->typing, app->agent_id,
                                 clawt_ipc_payload_boolean(agent, "busy",
                                                           FALSE));

    if (busy)
        line = clawt_lrg_typing_activity(
            TRUE, (chat.room != NULL &&
                   clawt_lrg_typing_in_room(app->typing, app->agent_id,
                                            chat.room))
                  ? NULL : clawt_ipc_payload_string(agent, "peer"));

    set_activity(line);
    sync_stop(busy);
}

/* ── History ──────────────────────────────────────────────────────── */

typedef struct {
    guint      generation;
    JsonNode  *messages;      /* the history reply, held for the steps */
    GPtrArray *steps;         /* the room's steps, held for the decisions */
} HistoryLoad;

static void
history_load_free(gpointer data)
{
    HistoryLoad *load = data;

    /*
     * Counted down here, in the destroy, because a guarded reply that is
     * dropped never reaches its callback -- and an in-flight count that
     * only went down on success would wedge the stuck-view retry for good.
     */
    if (chat.history_inflight > 0)
        chat.history_inflight--;

    /* nothing is left that could draw over them */
    if (chat.history_inflight == 0 && chat.arrived != NULL)
        g_ptr_array_set_size(chat.arrived, 0);

    g_clear_pointer(&load->messages, json_node_unref);
    g_clear_pointer(&load->steps, g_ptr_array_unref);
    g_free(load);
}

/*
 * Keeps what is heard while a history is on its way.  The reads take a few
 * round trips and the transcript is emptied when the last one lands, so a
 * message routed after the daemon answered the first was drawn, wiped, and
 * gone until the next reload.
 */
static void
hold_arrival(ClawtEvent *event)
{
    if (chat.history_inflight == 0)
        return;

    if (chat.arrived == NULL)
        chat.arrived = g_ptr_array_new_with_free_func(
            (GDestroyNotify)clawt_event_free);

    g_ptr_array_add(chat.arrived, clawt_event_copy(event));
}

/* The steps the listing just answered for hold every step heard so far. */
static void
forget_held_steps(void)
{
    guint i;

    for (i = (chat.arrived != NULL) ? chat.arrived->len : 0; i > 0; i--) {
        ClawtEvent *event = g_ptr_array_index(chat.arrived, i - 1);

        if (g_strcmp0(clawt_event_get_kind(event), "turn.step") == 0)
            g_ptr_array_remove_index(chat.arrived, i - 1);
    }
}

/*
 * Draws what was held and the history did not have, under it.  The room is
 * asked here rather than on arrival: until the history answers, a first
 * load does not know which room it is for.
 */
static void
replay_arrivals(ClawtLrgApp *app)
{
    g_autoptr(GPtrArray) held = g_steal_pointer(&chat.arrived);
    guint i;

    for (i = 0; held != NULL && i < held->len; i++) {
        ClawtEvent *event = g_ptr_array_index(held, i);

        if (g_strcmp0(clawt_event_get_kind(event), "turn.step") == 0) {
            g_autoptr(ClawtTurnStep) step =
                clawt_turn_step_new_from_event(event);

            if (step != NULL && chat.room != NULL &&
                g_strcmp0(clawt_turn_step_get_room_id(step),
                          chat.room) == 0)
                steps_add_live(app, step);
        } else if (clawt_event_get_detail(event, "id") != NULL) {
            draw_live_message(app, event);
        }
    }

    /* the turn may have ended in the meantime, with nothing to seal then */
    if (app->agent_id != NULL && chat.room != NULL &&
        !clawt_lrg_typing_in_room(app->typing, app->agent_id, chat.room))
        steps_seal();
}

/*
 * Emptying the transcript: the rule and the live block are borrowed
 * pointers into it and go first, or the next edge removes a widget that
 * is already gone.  Following again, so a fresh history draws no rule.
 */
static void
reset_transcript(void)
{
    chat.unread_rule = NULL;
    chat.live_steps = NULL;

    if (chat.steps != NULL)
        g_ptr_array_set_size(chat.steps, 0);

    /* the cards are borrowed from the transcript, which is emptied below */
    if (chat.decisions != NULL)
        g_ptr_array_set_size(chat.decisions, 0);
    if (chat.decision_cards != NULL)
        g_hash_table_remove_all(chat.decision_cards);

    clawt_lrg_run_reset(&chat.run);
    chat.run_round = 0;

    if (chat.transcript != NULL)
        clawt_lrg_clear(chat.transcript);

    set_following(TRUE);
}

/* ── Decisions inline ─────────────────────────────────────────────── */

static void inline_card_fill(ClawtLrgApp *app, LrgWidget *card,
                             ClawtDecision *decision);
static void inline_fetch(ClawtLrgApp *app);

/* A press reached the daemon, or was refused by it. */
static void
on_inline_answered(ClawtLrgApp *app, JsonNode *reply, const GError *error,
                   gpointer user_data)
{
    const gchar *id = user_data;
    JsonObject *root = clawt_ipc_reply_object(reply);
    g_autoptr(ClawtDecision) settled = NULL;
    ClawtDecision *held;
    LrgWidget *card;
    guint index;

    g_hash_table_remove(chat.decision_pressing, id);

    if (root != NULL && json_object_has_member(root, "decision"))
        settled = clawt_decision_new_from_object(
            json_object_get_object_member(root, "decision"));

    held = clawt_lrg_inline_decision_find(chat.decisions, id);
    card = g_hash_table_lookup(chat.decision_cards, id);

    /*
     * Refused -- the toast already says what happened instead (somebody
     * settled it first, or it is gone) -- so the room's list is read
     * again and the card redrawn from it, rather than offering buttons
     * the daemon will refuse a second time.
     */
    if (settled == NULL || held == NULL || card == NULL) {
        inline_fetch(app);
        return;
    }

    if (g_ptr_array_find(chat.decisions, held, &index)) {
        g_ptr_array_index(chat.decisions, index) = g_steal_pointer(&settled);
        clawt_decision_free(held);
        held = g_ptr_array_index(chat.decisions, index);
    }

    inline_card_fill(app, card, held);
    clawt_lrg_app_wake(app);
}

static void
on_inline_option(LrgButton *button, gpointer user_data)
{
    ClawtLrgApp *app = user_data;
    const gchar *id = g_object_get_data(G_OBJECT(button), "decision-id");
    const gchar *option = g_object_get_data(G_OBJECT(button), "option");
    ClawtDecision *held = clawt_lrg_inline_decision_find(chat.decisions, id);
    LrgWidget *card = (id != NULL)
        ? g_hash_table_lookup(chat.decision_cards, id) : NULL;

    /* a second press while the first is in flight is not sent at all */
    if (id == NULL || option == NULL || held == NULL ||
        g_hash_table_contains(chat.decision_pressing, id))
        return;

    g_hash_table_add(chat.decision_pressing, g_strdup(id));

    if (card != NULL)
        inline_card_fill(app, card, held);

    clawt_lrg_request(app, "decision.answer",
                      clawt_ipc_payload_new("decision", id, "answer", option,
                                            "via", CLAWT_DECISION_VIA_CHAT,
                                            NULL),
                      CLAWT_LRG_REQUEST_NONE, on_inline_answered,
                      g_strdup(id), g_free);
}

/*
 * The card's contents from its record: who asks and the question; the
 * options as buttons while it is open and nothing is in flight; and the
 * footer the model writes -- the default and its deadline, or how it
 * ended and who ended it.
 */
static void
inline_card_fill(ClawtLrgApp *app, LrgWidget *card, ClawtDecision *decision)
{
    LrgWidget *body = g_object_get_data(G_OBJECT(card), "inline-body");
    g_autofree gchar *who = NULL;
    g_autofree gchar *footer = NULL;
    const gchar *id = clawt_decision_get_id(decision);
    gboolean pressing = g_hash_table_contains(chat.decision_pressing, id);

    if (body == NULL)
        return;

    clawt_lrg_clear(body);

    who = g_strdup_printf("%s asks", clawt_decision_get_agent(decision));
    clawt_lrg_take(body, clawt_lrg_label(who, "caption"));

    /* Who it was put to first, as the inbox says it. */
    {
        g_autofree gchar *routed = clawt_decision_routed_text(decision);

        if (routed != NULL)
            clawt_lrg_take(body, clawt_lrg_label(routed, "muted"));
    }
    clawt_lrg_take(body, clawt_lrg_paragraph(
                             clawt_decision_get_question(decision), "heading"));

    if (clawt_decision_can_reveal(decision))
        clawt_lrg_take(body, clawt_lrg_reveal_button(app, id));

    if (clawt_lrg_inline_decision_pressable(decision) && !pressing) {
        const gchar * const *options = clawt_decision_get_options(decision);
        guint i;

        for (i = 0; options[i] != NULL; i++) {
            LrgWidget *pick = clawt_lrg_button(options[i], NULL,
                                               G_CALLBACK(on_inline_option),
                                               app);

            g_object_set_data_full(G_OBJECT(pick), "decision-id",
                                   g_strdup(id), g_free);
            g_object_set_data_full(G_OBJECT(pick), "option",
                                   g_strdup(options[i]), g_free);
            lrg_widget_set_halign(pick, LRG_ALIGN_START);
            clawt_lrg_take(body, pick);
        }
    } else if (pressing) {
        clawt_lrg_take(body, clawt_lrg_paragraph("Answering\342\200\246",
                                                 "muted"));
    } else if (clawt_decision_get_state(decision) == CLAWT_DECISION_OPEN) {
        clawt_lrg_take(body, clawt_lrg_paragraph(
                                 "No options offered: answer it in Decisions.",
                                 "muted"));
    }

    footer = clawt_lrg_inline_decision_footer(decision, NULL);

    if (footer != NULL)
        clawt_lrg_take(body, clawt_lrg_paragraph(footer, "muted"));
}

/*
 * One decision as a card in the transcript, unless it is drawn already.
 * Appended, then the live step block is moved back under it, so a turn
 * still running stays the live edge.
 */
static void
inline_card_append(ClawtLrgApp *app, ClawtDecision *decision)
{
    LrgWidget *body;
    LrgWidget *card;
    const gchar *id = clawt_decision_get_id(decision);

    if (chat.transcript == NULL ||
        g_hash_table_contains(chat.decision_cards, id))
        return;

    /*
     * clawt_lrg_card() takes the body's reference, so the card is what
     * keeps it alive and the pointer kept on it is borrowed.  This
     * dropped a second reference here, which freed the body under the
     * card: every inline decision then cleared and filled a dead
     * container -- criticals on every room with a question in it, and a
     * segfault once the memory was reused.
     */
    body = clawt_lrg_vbox(px(app, 6.0f));
    card = clawt_lrg_card(body);
    lrg_widget_add_class(card, "decision-card");
    g_object_set_data(G_OBJECT(card), "inline-body", body);

    g_hash_table_insert(chat.decision_cards, g_strdup(id), card);
    inline_card_fill(app, card, decision);
    clawt_lrg_take(chat.transcript, card);

    if (chat.live_steps != NULL)
        steps_rebuild(app);
}

/*
 * The room's list again: new ones drawn at the live end, held ones
 * redrawn from what the daemon now says, gone ones taken out.  What a
 * `decision.asked` and a refused press both come back to.
 */
static void
on_inline_list(ClawtLrgApp *app, JsonNode *reply, const GError *error,
               gpointer user_data)
{
    g_autoptr(GPtrArray) fresh = NULL;
    GHashTableIter iter;
    gpointer key;
    gpointer value;
    guint i;

    if (reply == NULL || GPOINTER_TO_UINT(user_data) != chat.history_generation)
        return;

    fresh = clawt_lrg_inline_decisions(reply);

    /* gone from the room's list: deleted while on screen */
    g_hash_table_iter_init(&iter, chat.decision_cards);
    while (g_hash_table_iter_next(&iter, &key, &value))
        if (clawt_lrg_inline_decision_find(fresh, key) == NULL) {
            ClawtDecision *held = clawt_lrg_inline_decision_find(chat.decisions,
                                                                 key);

            if (held != NULL)
                g_ptr_array_remove(chat.decisions, held);
            lrg_container_remove_child(LRG_CONTAINER(chat.transcript), value);
            g_hash_table_iter_remove(&iter);
        }

    for (i = 0; i < fresh->len; i++) {
        ClawtDecision *now = g_ptr_array_index(fresh, i);
        const gchar *id = clawt_decision_get_id(now);
        ClawtDecision *held = clawt_lrg_inline_decision_find(chat.decisions, id);
        LrgWidget *card = g_hash_table_lookup(chat.decision_cards, id);

        if (held != NULL)
            g_ptr_array_remove(chat.decisions, held);

        g_ptr_array_add(chat.decisions, clawt_decision_copy(now));
        now = g_ptr_array_index(chat.decisions, chat.decisions->len - 1);

        if (card != NULL)
            inline_card_fill(app, card, now);
        else
            inline_card_append(app, now);
    }

    clawt_lrg_app_wake(app);
}

static void
inline_fetch(ClawtLrgApp *app)
{
    if (chat.room == NULL)
        return;

    clawt_lrg_request(app, "decision.list",
                      clawt_ipc_payload_new("room", chat.room, NULL),
                      CLAWT_LRG_QUIET, on_inline_list,
                      GUINT_TO_POINTER(chat.history_generation), NULL);
}

/* A `decision.*` event, folded into the inline view by the model. */
static void
on_decision_event(ClawtLrgApp *app, ClawtEvent *event)
{
    const gchar *id = clawt_event_get_detail(event, "decision");
    LrgWidget *card = (id != NULL)
        ? g_hash_table_lookup(chat.decision_cards, id) : NULL;

    switch (clawt_lrg_inline_decision_event(chat.decisions, chat.room, event)) {
    case CLAWT_LRG_INLINE_NONE:
        return;

    case CLAWT_LRG_INLINE_REDRAW:
        if (card != NULL)
            inline_card_fill(app, card,
                             clawt_lrg_inline_decision_find(chat.decisions, id));
        break;

    case CLAWT_LRG_INLINE_FETCH:
        inline_fetch(app);
        break;

    case CLAWT_LRG_INLINE_REMOVE:
        if (card != NULL) {
            lrg_container_remove_child(LRG_CONTAINER(chat.transcript), card);
            g_hash_table_remove(chat.decision_cards, id);
        }
        break;
    }

    clawt_lrg_app_wake(app);
}

static void
draw_history(ClawtLrgApp *app, JsonNode *history, GPtrArray *steps,
             GPtrArray *decisions)
{
    JsonObject *root = clawt_ipc_reply_object(history);
    JsonArray *messages = (root != NULL &&
                           json_object_has_member(root, "messages"))
        ? json_object_get_array_member(root, "messages") : NULL;
    guint n = (messages != NULL) ? json_array_get_length(messages) : 0;
    guint s_at = 0;
    guint d_at = 0;
    gint rule_at = -1;
    guint i;

    reset_transcript();
    g_hash_table_remove_all(chat.shown);

    /*
     * Where "New messages" goes: above the first message somebody else
     * sent after the operator's read mark (`read_upto`, held by the
     * daemon), by the rule every client shares.  Not in a peer
     * conversation, which has no mark.
     */
    if (chat.conversation == NULL)
        rule_at = clawt_unread_rule_index(
            messages, clawt_ipc_payload_string(root, "read_upto"));

    /* held for the inline view, which redraws them as events arrive */
    for (i = 0; decisions != NULL && i < decisions->len; i++)
        g_ptr_array_add(chat.decisions,
                        clawt_decision_copy(g_ptr_array_index(decisions, i)));

    if (n == 0) {
        g_autofree gchar *body = g_strdup_printf(
            "Nothing has been said here yet. Whatever you write to %s "
            "starts it.", selected_label(app) != NULL ? selected_label(app)
                                                       : "this room");

        clawt_lrg_take(chat.transcript,
                       clawt_lrg_empty_state("A fresh conversation", body));
    }

    /*
     * Messages and steps merged on time, so each stretch of tool calls
     * sits between the message that prompted it and the answer it made;
     * every step drawn here is sealed, being history by definition.
     */
    for (i = 0; i < n; i++) {
        JsonObject *message = json_array_get_object_element(messages, i);
        const gchar *sender = clawt_ipc_payload_string(message, "sender");
        const gchar *id = clawt_ipc_payload_string(message, "id");
        gint64 ts = clawt_ipc_payload_int(message, "ts", 0);
        guint run = clawt_lrg_steps_before(steps, s_at, ts, id);
        guint asked = clawt_lrg_decisions_before(chat.decisions, d_at, ts);

        steps_append_sealed(app, steps, s_at, run);
        s_at = run;

        /* each question where it was asked, by the rule all three share */
        while (d_at < asked)
            inline_card_append(app, g_ptr_array_index(chat.decisions, d_at++));

        if (id != NULL)
            g_hash_table_add(chat.shown, g_strdup(id));

        /* above the message, labelling the block underneath it */
        if ((gint)i == rule_at && chat.unread_rule == NULL) {
            chat.unread_rule = unread_rule_new(app);
            clawt_lrg_take(chat.transcript, chat.unread_rule);
        }

        /* a change note is one compact row, and nothing more */
        if (clawt_ipc_payload_string(message, "change") != NULL) {
            append_change_note(app,
                               clawt_ipc_payload_string(message, "change"),
                               clawt_ipc_payload_string(message, "body"));
            continue;
        }

        append_round_marks(app, clawt_ipc_payload_int(message, "round", 0),
                           NULL, NULL, TRUE);
        chat.appending_id = clawt_ipc_payload_string(message, "id");
        chat.appending_reactions = json_object_get_member(message, "reactions");
        append_message(app, sender != NULL ? sender : "?",
                       clawt_ipc_payload_string(message, "body") != NULL
                           ? clawt_ipc_payload_string(message, "body") : "",
                       ts, clawt_ipc_payload_string(message, "task"),
                       clawt_ipc_payload_int(message, "depth", 0),
                       i + CHAT_HISTORY_ENTRANCES >= n,
                       clawt_ipc_payload_int(message, "acknowledged", 0) != 0,
                       clawt_ipc_payload_int(message, "merged", 0),
                       clawt_ipc_payload_int(message, "consult", 0),
                       clawt_ipc_payload_int(message, "interrupted", 0) != 0,
                       clawt_ipc_payload_string(message, "steered"));
        chat.appending_id = NULL;
        chat.appending_reactions = NULL;
        append_crosstalk_marks(app,
                               clawt_ipc_payload_string(message,
                                                        "crosstalk_room"),
                               clawt_ipc_payload_string(message,
                                                        "answer_from"));
        append_waiting_mark(app,
                            clawt_ipc_payload_string(message, "waiting_on"));
        append_delivery_mark(app, clawt_ipc_payload_string(message, "delivery"));
        append_round_marks(app, 0,
                           clawt_ipc_payload_string(message, "skipped"),
                           clawt_ipc_payload_string(message, "skip_reason"),
                           FALSE);
    }

    if (steps != NULL)
        steps_append_sealed(app, steps, s_at, steps->len);

    while (d_at < chat.decisions->len)
        inline_card_append(app, g_ptr_array_index(chat.decisions, d_at++));

    /*
     * Everything just drawn is read.  A message that arrived during the
     * wait was counted against the old room; it is on screen now.
     */
    if (clawt_lrg_unread_clear(app->unread, chat.room))
        fleet_marks_changed(app);

    /*
     * And read for the daemon, up to the last message drawn -- after the
     * history, whose `read_upto` placed the rule above, and only when
     * the daemon holds marks at all.
     */
    if (chat.conversation == NULL && n > 0 && root != NULL &&
        json_object_has_member(root, "read_upto"))
        clawt_lrg_mark_room_read(
            app, chat.room,
            clawt_ipc_payload_string(
                json_array_get_object_element(messages, n - 1), "id"));

    /*
     * Following since reset_transcript(), and not set again here: that is
     * what clears the rule, and it took away the one just drawn above.
     */
    chat.jump_instantly = TRUE;
    replay_arrivals(app);
    sync_selected_activity(app);
    clawt_lrg_app_wake(app);
}

/*
 * The last of the three history reads.  A failed decision listing still
 * draws the conversation, without them -- the inbox has them all.
 */
static void
on_history_decisions(ClawtLrgApp *app, JsonNode *reply, const GError *error,
                     gpointer user_data)
{
    HistoryLoad *load = user_data;
    g_autoptr(GPtrArray) decisions = NULL;

    if (load->generation != chat.history_generation)
        return;

    decisions = clawt_lrg_inline_decisions(reply);
    draw_history(app, load->messages, load->steps, decisions);
}

static void
on_steps(ClawtLrgApp *app, JsonNode *reply, const GError *error,
         gpointer user_data)
{
    HistoryLoad *load = user_data;
    HistoryLoad *next;
    g_autoptr(GPtrArray) steps = g_ptr_array_new_with_free_func(
        (GDestroyNotify)clawt_turn_step_free);
    JsonObject *root = clawt_ipc_reply_object(reply);
    guint i;

    if (load->generation != chat.history_generation)
        return;

    if (root != NULL && json_object_has_member(root, "steps")) {
        JsonArray *array = json_object_get_array_member(root, "steps");

        for (i = 0; array != NULL && i < json_array_get_length(array); i++) {
            JsonObject *entry = json_array_get_object_element(array, i);
            ClawtTurnStep *step;

            if (entry == NULL)
                continue;

            step = clawt_turn_step_new_from_object(
                entry, clawt_ipc_payload_string(entry, "agent"));

            if (step != NULL)
                g_ptr_array_add(steps, step);
        }

        forget_held_steps();
    }

    /*
     * And the decisions asked from this room, before drawing: a failed
     * step listing still draws the conversation, without them.
     */
    next = g_new0(HistoryLoad, 1);
    next->generation = load->generation;
    next->messages = json_node_ref(load->messages);
    next->steps = g_ptr_array_ref(steps);
    chat.history_inflight++;

    clawt_lrg_request(app, "decision.list",
                      clawt_ipc_payload_new("room", chat.room, NULL),
                      CLAWT_LRG_GUARDED | CLAWT_LRG_QUIET, on_history_decisions,
                      next, history_load_free);
}

static void
on_history(ClawtLrgApp *app, JsonNode *reply, const GError *error,
           gpointer user_data)
{
    HistoryLoad *load = user_data;
    HistoryLoad *next;

    /* a newer load owns the view; this one must not touch it */
    if (load->generation != chat.history_generation)
        return;

    g_clear_pointer(&chat.room, g_free);

    /*
     * A failed load leaves the pane blank and the room unset rather than
     * the old conversation under a new heading; unset is recoverable --
     * the next message for it, or a click on it again, loads it.
     */
    if (reply == NULL) {
        reset_transcript();
        return;
    }

    /* the room the daemon resolved is what later messages are matched on */
    chat.room = g_strdup(clawt_ipc_payload_string(
        clawt_ipc_reply_object(reply), "room"));

    next = g_new0(HistoryLoad, 1);
    next->generation = load->generation;
    next->messages = json_node_ref(reply);
    chat.history_inflight++;

    clawt_lrg_request(app, "room.steps",
                      clawt_ipc_payload_new("room", chat.room, NULL),
                      CLAWT_LRG_GUARDED | CLAWT_LRG_QUIET, on_steps, next,
                      history_load_free);
}

static void
load_history(ClawtLrgApp *app)
{
    JsonNode *payload;
    HistoryLoad *load;

    /*
     * A named session is its own room, read as the operator. A group
     * room still wins, and a peer conversation is unchanged.
     */
    payload = clawt_lrg_history_payload(
        room_entry(app) != NULL ? room_entry(app) : chat.session_room,
        (room_entry(app) == NULL && chat.session_room == NULL)
            ? chat.conversation : NULL,
        app->agent_id, NULL);

    /*
     * No conversation at all -- nothing selected, or the agent removed:
     * a blank pane is the honest rendering, and there is nothing to wait
     * for.
     */
    if (payload == NULL) {
        chat.history_generation++;
        g_clear_pointer(&chat.room, g_free);
        reset_transcript();
        g_hash_table_remove_all(chat.shown);

        if (chat.transcript != NULL)
            clawt_lrg_take(chat.transcript, clawt_lrg_empty_state(
                "Pick somebody to talk to",
                "Choose an agent or a room from the sidebar. Its "
                "conversation opens here."));

        set_activity(NULL);
        sync_stop(FALSE);
        return;
    }

    load = g_new0(HistoryLoad, 1);
    load->generation = ++chat.history_generation;
    chat.history_inflight++;

    clawt_lrg_request(app, "room.history", payload, CLAWT_LRG_GUARDED,
                      on_history, load, history_load_free);
}

/* ── Named sessions ───────────────────────────────────────────────── */

static const gchar SESSION_SHARED_SENTENCE[] =
    "Persona, memories, skills and tasks are shared. This "
    "session has its own history and CLI context.";

static void
clear_named_session(void)
{
    g_clear_pointer(&chat.session_room, g_free);
    g_clear_pointer(&chat.session_sid, g_free);
    g_clear_pointer(&chat.session_name, g_free);
}

static void
fill_session_bar(ClawtLrgApp *app)
{
    GAction *action;

    if (chat.session_bar == NULL)
        return;

    /*
     * Shown whenever an agent is on screen and no group room is: New
     * session has to be reachable before the first one exists, including
     * an agent with no peers.
     */
    if (app->agent_id == NULL || room_entry(app) != NULL) {
        lrg_widget_set_visible(chat.session_bar, FALSE);
        return;
    }

    lrg_widget_set_visible(chat.session_bar, TRUE);
    lrg_button_set_text(LRG_BUTTON(chat.session_button),
                        chat.session_name != NULL ? chat.session_name
                                                  : "Sessions");

    action = g_action_map_lookup_action(G_ACTION_MAP(chat.actions),
                                        "session");

    if (action != NULL)
        g_simple_action_set_state(
            G_SIMPLE_ACTION(action),
            g_variant_new_string(chat.session_sid != NULL
                                 ? chat.session_sid : ""));
}

static void
adopt_session(ClawtLrgApp *app, const gchar *room, const gchar *sid,
              const gchar *name)
{
    if (room == NULL || sid == NULL || sid[0] == '\0')
        return;

    g_clear_pointer(&chat.conversation, g_free);
    clear_named_session();
    chat.session_room = g_strdup(room);
    chat.session_sid = g_strdup(sid);
    chat.session_name = g_strdup(name != NULL && name[0] != '\0'
                                 ? name : "New session");
    load_history(app);
    fill_conversation_bar(app);
}

void
clawt_lrg_chat_open_session(ClawtLrgApp *app, const gchar *room,
                            const gchar *sid, const gchar *name)
{
    if (chat.page != NULL)
        adopt_session(app, room, sid, name);
}

static void
leave_session(ClawtLrgApp *app)
{
    g_clear_pointer(&chat.conversation, g_free);
    clear_named_session();
    load_history(app);
    fill_conversation_bar(app);
}

/*
 * A session made for an agent that is no longer the one on screen is not
 * opened: its room under another agent's name would send what is typed next
 * to the wrong one.  Said instead, with where it is.
 */
static gboolean
session_made_elsewhere(ClawtLrgApp *app, SessionJob *job, JsonObject *made)
{
    const gchar *name = clawt_ipc_payload_string(made, "name");
    g_autofree gchar *said = NULL;

    if (g_strcmp0(job->agent, app->agent_id) == 0)
        return FALSE;

    said = g_strdup_printf("\"%s\" is ready in %s's sessions.",
                           name != NULL && *name != '\0' ? name
                                                         : "New session",
                           job->agent != NULL ? job->agent : "the agent");
    clawt_lrg_toast(app, said);
    return TRUE;
}

static void
on_session_made(ClawtLrgApp *app, JsonNode *reply, const GError *error,
                gpointer user_data)
{
    SessionJob *job = user_data;
    JsonObject *root = clawt_ipc_reply_object(reply);

    (void)error;

    if (reply == NULL)
        return;

    if (session_made_elsewhere(app, job, root))
        return;

    adopt_session(app, clawt_ipc_payload_string(root, "room"),
                  clawt_ipc_payload_string(root, "sid"),
                  clawt_ipc_payload_string(root, "name"));
}

/* The fork is made: open it, and say how the agent got its context. */
static void
on_session_forked_reply(ClawtLrgApp *app, JsonNode *reply,
                        const GError *error, gpointer user_data)
{
    JsonObject *root = clawt_ipc_reply_object(reply);
    SessionJob *job = user_data;
    g_autofree gchar *said = NULL;

    (void)error;

    if (reply == NULL || root == NULL)
        return;

    if (session_made_elsewhere(app, job, root))
        return;

    if (g_strcmp0(clawt_ipc_payload_string(root, "mode"), "native") == 0)
        said = g_strdup("Forked: native fork.");
    else
        said = g_strdup_printf("Forked: replayed %" G_GINT64_FORMAT
                               " messages to the agent with your first "
                               "message.",
                               clawt_ipc_payload_int(root, "replayed", 0));

    adopt_session(app, clawt_ipc_payload_string(root, "room"),
                  clawt_ipc_payload_string(root, "sid"),
                  clawt_ipc_payload_string(root, "name"));
    clawt_lrg_toast(app, said);
}

static void
on_session_left(ClawtLrgApp *app, JsonNode *reply, const GError *error,
                gpointer user_data)
{
    (void)error;

    /* another one opened since is not the one that went */
    if (reply == NULL || !session_job_on_screen(app, user_data))
        return;

    leave_session(app);
}

static void
on_session_renamed(ClawtLrgApp *app, JsonNode *reply, const GError *error,
                   gpointer user_data)
{
    SessionJob *job = user_data;
    JsonObject *root = clawt_ipc_reply_object(reply);
    const gchar *got;

    (void)error;

    if (reply == NULL || !session_job_on_screen(app, job))
        return;

    got = clawt_ipc_payload_string(root, "name");
    g_free(chat.session_name);
    chat.session_name = g_strdup(got != NULL ? got : job->name);
    fill_session_bar(app);
}

static void
on_session_open(ClawtLrgApp *app, JsonNode *reply, const GError *error,
                gpointer user_data)
{
    gchar *sid = user_data;
    JsonObject *root = clawt_ipc_reply_object(reply);
    JsonArray *sessions = NULL;
    guint i;

    (void)error;

    if (reply == NULL)
        return;

    if (root != NULL && json_object_has_member(root, "sessions"))
        sessions = json_object_get_array_member(root, "sessions");

    for (i = 0; sessions != NULL && i < json_array_get_length(sessions); i++) {
        JsonObject *one = json_array_get_object_element(sessions, i);

        if (g_strcmp0(clawt_ipc_payload_string(one, "sid"), sid) == 0) {
            adopt_session(app, clawt_ipc_payload_string(one, "room"), sid,
                          clawt_ipc_payload_string(one, "name"));
            return;
        }
    }

    append_local(app, "That session is not open.");
}

static void
on_session_reset(ClawtLrgApp *app, JsonNode *reply, const GError *error,
                 gpointer user_data)
{
    SessionJob *job = user_data;
    g_autofree gchar *note = NULL;

    (void)error;

    if (reply == NULL)
        return;

    note = g_strdup_printf(
        "Session \"%s\" reset. The main conversation was not cleared.",
        job->name != NULL ? job->name : "this session");

    if (session_job_on_screen(app, job))
        append_local(app, note);
    else
        clawt_lrg_toast(app, note);
}

static void
on_session_lines(ClawtLrgApp *app, JsonNode *reply, const GError *error,
                 gpointer user_data)
{
    JsonObject *root = clawt_ipc_reply_object(reply);
    JsonArray *sessions = NULL;
    GString *text;
    guint i;

    (void)error;
    (void)user_data;

    if (reply == NULL)
        return;

    if (root != NULL && json_object_has_member(root, "sessions"))
        sessions = json_object_get_array_member(root, "sessions");

    text = g_string_new("Named sessions:");

    if (sessions == NULL || json_array_get_length(sessions) == 0)
        g_string_append(text, " none. /session new opens one.");

    for (i = 0; sessions != NULL && i < json_array_get_length(sessions); i++) {
        JsonObject *one = json_array_get_object_element(sessions, i);
        gint64 unread = clawt_ipc_payload_int(one, "unread", 0);

        g_string_append_printf(
            text, "\n%s (%" G_GINT64_FORMAT " unread) %s",
            clawt_ipc_payload_string(one, "name") != NULL
                ? clawt_ipc_payload_string(one, "name") : "session",
            unread,
            clawt_ipc_payload_string(one, "sid") != NULL
                ? clawt_ipc_payload_string(one, "sid") : "");
    }

    {
        g_autofree gchar *note = g_string_free(text, FALSE);

        append_local(app, note);
    }
}

static void
on_session_chosen(GSimpleAction *action, GVariant *parameter,
                  gpointer user_data)
{
    ClawtLrgApp *app = user_data;
    const gchar *sid = g_variant_get_string(parameter, NULL);

    g_simple_action_set_state(action, g_variant_new_string(sid));

    if (sid[0] == '\0') {
        leave_session(app);
        return;
    }

    clawt_lrg_request(app, "session.list",
                      clawt_ipc_payload_new("agent", app->agent_id, NULL),
                      CLAWT_LRG_GUARDED, on_session_open, g_strdup(sid),
                      g_free);
}

static void
on_session_new_action(GSimpleAction *action, GVariant *parameter,
                      gpointer user_data)
{
    ClawtLrgApp *app = user_data;

    (void)action;
    (void)parameter;

    if (app->agent_id == NULL)
        return;

    clawt_lrg_request(app, "session.new",
                      clawt_ipc_payload_new("agent", app->agent_id, NULL),
                      CLAWT_LRG_REQUEST_NONE, on_session_made,
                      session_job_new(app, NULL), session_job_free);
}

static void
on_session_rename_action(GSimpleAction *action, GVariant *parameter,
                         gpointer user_data)
{
    ClawtLrgApp *app = user_data;
    g_autofree gchar *text = editor_text();

    (void)action;
    (void)parameter;

    if (chat.session_sid == NULL)
        return;

    if (text != NULL)
        g_strstrip(text);

    if (text == NULL || text[0] == '\0') {
        append_local(app, "Type /session rename <name>, or a name in the "
                          "box, then Rename.");
        return;
    }

    clawt_lrg_request(app, "session.rename",
                      clawt_ipc_payload_new("agent", app->agent_id,
                                            "sid", chat.session_sid,
                                            "name", text, NULL),
                      CLAWT_LRG_REQUEST_NONE, on_session_renamed,
                      session_job_new(app, text), session_job_free);
}

static void
on_session_archive_action(GSimpleAction *action, GVariant *parameter,
                          gpointer user_data)
{
    ClawtLrgApp *app = user_data;

    (void)action;
    (void)parameter;

    if (chat.session_sid == NULL)
        return;

    clawt_lrg_request(app, "session.archive",
                      clawt_ipc_payload_new("agent", app->agent_id,
                                            "sid", chat.session_sid, NULL),
                      CLAWT_LRG_REQUEST_NONE, on_session_left,
                      session_job_new(app, NULL), session_job_free);
}

static void
on_session_delete_action(GSimpleAction *action, GVariant *parameter,
                         gpointer user_data)
{
    ClawtLrgApp *app = user_data;
    gboolean confirm = GPOINTER_TO_INT(g_object_get_data(G_OBJECT(action),
                                                        "confirm"));

    (void)parameter;

    if (chat.session_sid == NULL)
        return;

    clawt_lrg_request(app, "session.delete",
                      clawt_ipc_payload_new("agent", app->agent_id,
                                            "sid", chat.session_sid,
                                            "confirm",
                                            confirm ? "true" : NULL,
                                            NULL),
                      CLAWT_LRG_REQUEST_NONE,
                      confirm ? on_session_left : NULL,
                      session_job_new(app, NULL), session_job_free);
}

/*
 * Menu row: the name, an unread count when there is one, and how long
 * ago the session was touched.  last_ts is seconds.
 */
static gchar *
session_activity_label(const gchar *name, gint64 last_ts, gint64 unread)
{
    g_autofree gchar *base = NULL;
    g_autofree gchar *ago = NULL;

    if (unread > 0)
        base = g_strdup_printf("%s (%" G_GINT64_FORMAT ")", name, unread);
    else
        base = g_strdup(name != NULL ? name : "session");

    if (last_ts <= 0)
        return g_steal_pointer(&base);

    ago = clawt_time_ago_label(last_ts * G_USEC_PER_SEC, g_get_real_time());

    if (ago == NULL || ago[0] == '\0')
        return g_steal_pointer(&base);

    return g_strdup_printf("%s · %s", base, ago);
}

static void
on_session_list_menu(ClawtLrgApp *app, JsonNode *reply, const GError *error,
                     gpointer user_data)
{
    JsonObject *root = clawt_ipc_reply_object(reply);
    JsonArray *sessions = NULL;
    g_autoptr(GMenu) menu = g_menu_new();
    g_autoptr(GMenu) section = g_menu_new();
    guint i;

    (void)error;
    (void)user_data;

    if (reply == NULL || chat.session_button == NULL)
        return;

    if (root != NULL && json_object_has_member(root, "sessions"))
        sessions = json_object_get_array_member(root, "sessions");

    {
        g_autoptr(GMenuItem) item = g_menu_item_new("Main", NULL);

        g_menu_item_set_action_and_target_value(item, "chat.session",
                                                g_variant_new_string(""));
        g_menu_append_item(menu, item);
    }

    g_menu_append(section, "New session", "chat.session-new");

    for (i = 0; sessions != NULL && i < json_array_get_length(sessions); i++) {
        JsonObject *one = json_array_get_object_element(sessions, i);
        const gchar *sid = clawt_ipc_payload_string(one, "sid");
        const gchar *name = clawt_ipc_payload_string(one, "name");
        gint64 unread = clawt_ipc_payload_int(one, "unread", 0);
        gint64 last_ts = clawt_ipc_payload_int(one, "last_ts", 0);
        g_autofree gchar *label = NULL;
        g_autofree gchar *lineage = NULL;
        g_autoptr(GMenuItem) item = NULL;

        if (sid == NULL)
            continue;

        label = session_activity_label(name != NULL ? name : "session",
                                       last_ts, unread);
        lineage = clawt_session_lineage_label(one);

        if (lineage != NULL) {
            gchar *with_lineage = g_strdup_printf("%s \xe2\x80\x94 %s",
                                                  label, lineage);

            g_free(label);
            label = with_lineage;
        }
        item = g_menu_item_new(label, NULL);
        g_menu_item_set_action_and_target_value(item, "chat.session",
                                                g_variant_new_string(sid));
        g_menu_append_item(section, item);
    }

    if (chat.session_sid != NULL) {
        g_menu_append(section, "Rename", "chat.session-rename");
        g_menu_append(section, "Archive", "chat.session-archive");
        g_menu_append(section, "Delete", "chat.session-delete");
        g_menu_append(section, "Yes, delete it", "chat.session-delete-yes");
    }

    g_menu_append_section(menu, SESSION_SHARED_SENTENCE,
                          G_MENU_MODEL(section));
    clawt_lrg_popup_menu(app, chat.session_button, G_MENU_MODEL(menu));
}

static void
session_picker(LrgButton *button, gpointer user_data)
{
    ClawtLrgApp *app = user_data;

    (void)button;

    if (app->agent_id == NULL)
        return;

    clawt_lrg_request(app, "session.list",
                      clawt_ipc_payload_new("agent", app->agent_id, NULL),
                      CLAWT_LRG_GUARDED, on_session_list_menu, NULL, NULL);
}

/*
 * /session, the same verbs the other composers answer. The sentence is
 * on the menu that New session opens; this path says it once too.
 */
static void
session_slash(ClawtLrgApp *app, const gchar *argument)
{
    g_autofree gchar *word = NULL;
    g_autofree gchar *rest = NULL;

    if (app->agent_id == NULL)
        return;

    if (argument == NULL || g_strcmp0(argument, "list") == 0) {
        clawt_lrg_request(app, "session.list",
                          clawt_ipc_payload_new("agent", app->agent_id, NULL),
                          CLAWT_LRG_GUARDED, on_session_lines, NULL, NULL);
        return;
    }

    {
        const gchar *space = strchr(argument, ' ');

        word = (space != NULL)
            ? g_strndup(argument, (gsize)(space - argument))
            : g_strdup(argument);

        if (space != NULL) {
            rest = g_strdup(space + 1);
            g_strstrip(rest);

            if (rest[0] == '\0')
                g_clear_pointer(&rest, g_free);
        }
    }

    if (g_strcmp0(word, "new") == 0) {
        append_local(app, SESSION_SHARED_SENTENCE);
        clawt_lrg_request(app, "session.new",
                          clawt_ipc_payload_new("agent", app->agent_id,
                                                "name", rest, NULL),
                          CLAWT_LRG_REQUEST_NONE, on_session_made,
                          session_job_new(app, rest), session_job_free);
        return;
    }

    if (chat.session_sid == NULL) {
        append_local(app, "Open a named session first.");
        return;
    }

    if (g_strcmp0(word, "rename") == 0) {
        if (rest == NULL) {
            append_local(app, "Type /session rename <name>.");
            return;
        }

        clawt_lrg_request(app, "session.rename",
                          clawt_ipc_payload_new("agent", app->agent_id,
                                                "sid", chat.session_sid,
                                                "name", rest, NULL),
                          CLAWT_LRG_REQUEST_NONE, on_session_renamed,
                          session_job_new(app, rest), session_job_free);
        return;
    }

    if (g_strcmp0(word, "archive") == 0) {
        clawt_lrg_request(app, "session.archive",
                          clawt_ipc_payload_new("agent", app->agent_id,
                                                "sid", chat.session_sid,
                                                NULL),
                          CLAWT_LRG_REQUEST_NONE, on_session_left,
                          session_job_new(app, NULL), session_job_free);
        return;
    }

    if (g_strcmp0(word, "delete") == 0) {
        gboolean confirm = g_strcmp0(rest, "confirm") == 0;

        if (!confirm) {
            g_autofree gchar *name = g_strdup(chat.session_name != NULL
                                              ? chat.session_name
                                              : "this session");
            g_autofree gchar *loss = g_strdup_printf(
                "Delete \"%s\"? The transcript and the libreclaw "
                "conversation cannot come back. Send again with confirm.",
                name);

            append_local(app, loss);
            return;
        }

        clawt_lrg_request(app, "session.delete",
                          clawt_ipc_payload_new("agent", app->agent_id,
                                                "sid", chat.session_sid,
                                                "confirm", "true", NULL),
                          CLAWT_LRG_REQUEST_NONE, on_session_left,
                          session_job_new(app, NULL), session_job_free);
        return;
    }

    append_local(app, "/session new|<name>, rename <name>, archive, delete");
}

/* ── The conversation picker ──────────────────────────────────────── */

static void
fill_conversation_bar(ClawtLrgApp *app)
{
    g_autoptr(GPtrArray) peers = NULL;

    fill_session_bar(app);
    g_autofree gchar *label = NULL;
    GAction *action;
    gboolean own;

    if (chat.conversation_bar == NULL)
        return;

    /*
     * A peer conversation is read-only: typing there would post as the
     * operator into a room the operator is not in, and what the composer
     * sends is a message to the agent, landing in the main chat while
     * somebody looked at another.  Disabled, never hidden -- a composer
     * that vanishes reads as a lost connection.  A group is typed into.
     */
    own = chat.conversation == NULL || room_entry(app) != NULL;
    lrg_widget_set_enabled(chat.editor, own);
    lrg_text_editor_set_read_only(LRG_TEXT_EDITOR(chat.editor), !own);
    /*
     * "--", not an em dash: the composer draws in the monospace face,
     * whose glyph set need not have one, and it came out as "?".
     */
    lrg_text_editor_set_placeholder(
        LRG_TEXT_EDITOR(chat.editor),
        own ? "Message  --  / for commands, Ctrl+G to write it in "
              "$EDITOR"
            : "A conversation between two agents: read-only here");

    if (app->agent_id == NULL) {
        lrg_widget_set_visible(chat.conversation_bar, FALSE);
        return;
    }

    /*
     * Filled from the room listing per agent, because a direct room is
     * created the first time two agents speak; one that has never
     * delegated has one conversation and no switcher at all.
     */
    peers = clawt_lrg_conversation_peers(app->rooms, app->agent_id);
    lrg_widget_set_visible(chat.conversation_bar,
                           peers->len > 0 || chat.conversation != NULL);

    label = clawt_lrg_conversation_label(chat.conversation);
    lrg_button_set_text(LRG_BUTTON(chat.conversation_button), label);

    action = g_action_map_lookup_action(G_ACTION_MAP(chat.actions),
                                        "conversation");

    if (action != NULL)
        g_simple_action_set_state(
            G_SIMPLE_ACTION(action),
            g_variant_new_string(chat.conversation != NULL
                                 ? chat.conversation : ""));
}

static void
on_conversation_chosen(GSimpleAction *action, GVariant *parameter,
                       gpointer user_data)
{
    ClawtLrgApp *app = user_data;
    const gchar *peer = g_variant_get_string(parameter, NULL);

    g_simple_action_set_state(action, g_variant_new_string(peer));
    clear_named_session();
    g_clear_pointer(&chat.conversation, g_free);

    if (*peer != '\0')
        chat.conversation = g_strdup(peer);

    load_history(app);
    fill_conversation_bar(app);
}

void
clawt_lrg_mark_room_read(ClawtLrgApp *app, const gchar *room_id,
                         const gchar *upto)
{
    if (room_id == NULL)
        return;

    clawt_lrg_request(app, "room.read",
                      clawt_ipc_payload_new("room", room_id, "upto", upto,
                                            NULL),
                      CLAWT_LRG_QUIET, NULL, NULL, NULL);
}

void
clawt_lrg_mark_all_read(ClawtLrgApp *app)
{
    g_autoptr(JsonBuilder) builder = json_builder_new();

    json_builder_begin_object(builder);
    json_builder_set_member_name(builder, "all");
    json_builder_add_boolean_value(builder, TRUE);
    json_builder_end_object(builder);

    /* Cleared here at once; the daemon's events say the same a moment on. */
    g_hash_table_remove_all(app->unread);
    fleet_marks_changed(app);

    clawt_lrg_request(app, "room.read", json_builder_get_root(builder),
                      CLAWT_LRG_QUIET, NULL, NULL, NULL);
}

void
clawt_lrg_chat_reopen(ClawtLrgApp *app)
{
    /*
     * A re-click did nothing while a peer conversation was open, so
     * replies arriving in the operator's own conversation kept counting
     * on the agent's row, and clicking the row -- the gesture anybody
     * tries -- neither showed them nor cleared the badge.
     */
    if (clawt_lrg_unread_clear(app->unread, app->room_id))
        fleet_marks_changed(app);

    /* And for every other client, whose counts are the daemon's. */
    clawt_lrg_mark_room_read(app, app->room_id, NULL);

    if (chat.page == NULL ||
        (chat.conversation == NULL && chat.session_room == NULL))
        return;

    g_clear_pointer(&chat.conversation, g_free);
    clear_named_session();
    load_history(app);
    fill_conversation_bar(app);
}

void
clawt_lrg_chat_reload(ClawtLrgApp *app)
{
    /* the transcript on screen, read again: a tick under it changed (0.73.0) */
    if (chat.page != NULL)
        load_history(app);
}

static void
conversation_picker(LrgButton *button, gpointer user_data)
{
    ClawtLrgApp *app = user_data;
    g_autoptr(GMenu) menu = g_menu_new();
    g_autoptr(GPtrArray) peers = clawt_lrg_conversation_peers(app->rooms,
                                                              app->agent_id);
    guint i;

    /*
     * The operator's own first and always: it is the one the client
     * opens on, and an agent with peers still needs the way back.
     */
    {
        g_autoptr(GMenuItem) item = g_menu_item_new("Chat", NULL);

        g_menu_item_set_action_and_target_value(item, "chat.conversation",
                                                g_variant_new_string(""));
        g_menu_append_item(menu, item);
    }

    for (i = 0; i < peers->len; i++) {
        g_autofree gchar *label = clawt_lrg_conversation_label(
            g_ptr_array_index(peers, i));
        g_autoptr(GMenuItem) item = g_menu_item_new(label, NULL);

        g_menu_item_set_action_and_target_value(
            item, "chat.conversation",
            g_variant_new_string(g_ptr_array_index(peers, i)));
        g_menu_append_item(menu, item);
    }

    clawt_lrg_popup_menu(app, LRG_WIDGET(button), G_MENU_MODEL(menu));
}

/* ── Drafts ───────────────────────────────────────────────────────── */

/*
 * The composer's contents in the client's own store, so a half-typed
 * message survives the client closing; keyed with the connection's name,
 * because two fleets can each hold an agent called `chief`.  Errors are
 * dropped: a draft is a convenience, and a dialog about a file nobody
 * has heard of while clicking between agents is worse than losing it.
 */
static void
chat_persist_draft(ClawtLrgApp *app, const gchar *id, const gchar *text)
{
    g_autofree gchar *key = NULL;

    if (id == NULL)
        return;

    key = clawt_draft_key(clawt_connection_get_name(app->connection), id);
    clawt_draft_store_set(NULL, key, text, NULL);

    if (text != NULL && *text != '\0')
        g_hash_table_insert(chat.drafts, g_strdup(id), g_strdup(text));
    else
        g_hash_table_remove(chat.drafts, id);
}

/* Memory first -- within a run it is authoritative -- then the file. */
static gchar *
stored_draft(ClawtLrgApp *app, const gchar *id)
{
    const gchar *held;
    g_autofree gchar *key = NULL;

    if (id == NULL)
        return NULL;

    held = g_hash_table_lookup(chat.drafts, id);

    if (held != NULL)
        return g_strdup(held);

    key = clawt_draft_key(clawt_connection_get_name(app->connection), id);
    return clawt_draft_store_get(NULL, key);
}

/* ── The composer ─────────────────────────────────────────────────── */

static gchar *
editor_text(void)
{
    return clawt_lrg_editor_text(chat.editor);
}

void
clawt_lrg_chat_save_draft(ClawtLrgApp *app)
{
    g_autofree gchar *text = NULL;

    /* the box is about chat.key only while the daemon is still that one */
    if (chat.page == NULL || chat.key == NULL ||
        chat.client_seen != app->client)
        return;

    text = editor_text();
    chat_persist_draft(app, chat.key, text);
}

static void
editor_focus_end(ClawtLrgApp *app)
{
    LrgTextEditor *editor = LRG_TEXT_EDITOR(chat.editor);
    guint lines = lrg_text_editor_get_line_count(editor);
    const gchar *last = (lines > 0)
        ? lrg_text_editor_get_line(editor, lines - 1) : NULL;

    lrg_text_editor_set_cursor(editor, lines > 0 ? lines - 1 : 0,
                               last != NULL ? (guint)g_utf8_strlen(last, -1)
                                            : 0);
    lrg_canvas_set_focused_widget(app->canvas, chat.editor);
}

static void
editor_set_text(ClawtLrgApp *app, const gchar *text)
{
    lrg_text_editor_set_text(LRG_TEXT_EDITOR(chat.editor),
                             text != NULL ? text : "");
    editor_focus_end(app);
}

/*
 * The text up to the caret, not the whole buffer: somebody going back to
 * correct an earlier `@` is typing there, and a completion taken from the
 * end would offer names for a mention they are not writing.
 */
static gchar *
editor_text_to_cursor(void)
{
    LrgTextEditor *editor = LRG_TEXT_EDITOR(chat.editor);
    GString *out = g_string_new(NULL);
    guint line = 0;
    guint column = 0;
    guint i;

    lrg_text_editor_get_cursor(editor, &line, &column);

    for (i = 0; i < line; i++) {
        g_string_append(out, lrg_text_editor_get_line(editor, i));
        g_string_append_c(out, '\n');
    }

    {
        const gchar *current = lrg_text_editor_get_line(editor, line);

        if (current != NULL) {
            const gchar *end = g_utf8_offset_to_pointer(
                current, MIN((glong)column, g_utf8_strlen(current, -1)));

            g_string_append_len(out, current, end - current);
        }
    }

    return g_string_free(out, FALSE);
}

/* ── Pending attachments ──────────────────────────────────────────── */

static void refresh_attachment_strip(ClawtLrgApp *app);

static void
on_drop_pending(LrgButton *button, gpointer user_data)
{
    PendingFile *file = g_object_get_data(G_OBJECT(button), "clawt-pending");

    g_ptr_array_remove(chat.pending, file);
    refresh_attachment_strip(user_data);
}

/* A row of chips above the composer, one per queued file. */
static void
refresh_attachment_strip(ClawtLrgApp *app)
{
    guint i;

    clawt_lrg_clear(chat.attachments);
    lrg_widget_set_visible(chat.attachments, chat.pending->len > 0);

    for (i = 0; i < chat.pending->len; i++) {
        PendingFile *file = g_ptr_array_index(chat.pending, i);
        LrgWidget *chip = clawt_lrg_hbox(6.0f);
        LrgWidget *card;
        LrgWidget *drop;
        g_autofree gchar *text = g_strdup_printf(
            "%s (%" G_GSIZE_FORMAT " KB)", file->name,
            (g_bytes_get_size(file->bytes) + 1023) / 1024);

        clawt_lrg_take(chip, clawt_lrg_label(text, "caption"));
        drop = clawt_lrg_button("\303\227", "flat",
                                G_CALLBACK(on_drop_pending), app);
        g_object_set_data(G_OBJECT(drop), "clawt-pending", file);
        clawt_lrg_take(chip, drop);

        card = clawt_lrg_card(chip);
        lrg_container_set_padding(LRG_CONTAINER(card), px(app, 6.0f));
        lrg_widget_set_appear(card, LRG_APPEAR_POP, 0.0f);
        clawt_lrg_take(chat.attachments, card);
    }

    clawt_lrg_app_wake(app);
}

static void
queue_attachment(ClawtLrgApp *app, const gchar *name, GBytes *bytes)
{
    PendingFile *file;
    g_autoptr(GError) error = NULL;

    if (bytes == NULL || g_bytes_get_size(bytes) == 0)
        return;

    /* The one limit, for a pasted picture too; a picked file met it first. */
    if (!clawt_attachment_check_size(name, g_bytes_get_size(bytes), &error)) {
        clawt_lrg_toast(app, error->message);
        return;
    }

    file = g_new0(PendingFile, 1);
    file->name = g_strdup(name);
    file->bytes = g_bytes_ref(bytes);
    g_ptr_array_add(chat.pending, file);
    refresh_attachment_strip(app);
}

void
clawt_lrg_chat_debug_attach(ClawtLrgApp *app, const gchar *name,
                            const gchar *text)
{
    g_autoptr(GBytes) bytes = g_bytes_new(text, strlen(text));

    queue_attachment(app, name, bytes);
}

static void
on_files_chosen(GObject *source, GAsyncResult *result, gpointer user_data)
{
    ClawtLrgApp *app = user_data;
    g_autoptr(GListModel) files = NULL;
    g_autoptr(GError) error = NULL;
    guint i;

    files = lrg_file_dialog_open_multiple_finish(LRG_FILE_DIALOG(source),
                                                 result, &error);

    if (files == NULL) {
        if (error != NULL &&
            !g_error_matches(error, lrg_file_dialog_error_quark(),
                             LRG_FILE_DIALOG_ERROR_DISMISSED) &&
            !g_error_matches(error, lrg_file_dialog_error_quark(),
                             LRG_FILE_DIALOG_ERROR_CANCELLED))
            clawt_lrg_toast(app, error->message);

        return;
    }

    for (i = 0; i < g_list_model_get_n_items(files); i++) {
        g_autoptr(GFile) file = g_list_model_get_item(files, i);
        g_autofree gchar *name = g_file_get_basename(file);
        g_autoptr(GBytes) bytes = NULL;
        g_autoptr(GError) read_error = NULL;

        bytes = clawt_attachment_load(file, &read_error);

        if (bytes == NULL) {
            clawt_lrg_toast(app, read_error->message);
            continue;
        }

        queue_attachment(app, name, bytes);
    }
}

static void
pick_files(ClawtLrgApp *app)
{
    g_autoptr(LrgFileDialog) dialog = lrg_file_dialog_new();

    lrg_file_dialog_set_title(dialog, "Send with this message");
    lrg_file_dialog_open_multiple(dialog, LRG_WIDGET(app->canvas), NULL,
                                  on_files_chosen, app);
}

static void
on_attach_clicked(LrgButton *button, gpointer user_data)
{
    pick_files(user_data);
}

/* ── Pasting a picture ────────────────────────────────────────────── */

static void
queue_pasted_png(ClawtLrgApp *app, GBytes *png)
{
    g_autofree gchar *name = g_strdup_printf(
        "pasted-%" G_GINT64_FORMAT ".png", g_get_real_time() / G_USEC_PER_SEC);

    /*
     * PNG, because a pasted screenshot is pixels with no file behind it,
     * and every model that reads images reads PNG.
     */
    queue_attachment(app, name, png);
}

static void
on_pasted_png(GObject *source, GAsyncResult *result, gpointer user_data)
{
    ClawtLrgApp *app = user_data;
    g_autoptr(GBytes) out = NULL;

    if (!g_subprocess_communicate_finish(G_SUBPROCESS(source), result, &out,
                                         NULL, NULL) || out == NULL ||
        g_bytes_get_size(out) == 0) {
        lrg_text_editor_paste_clipboard(LRG_TEXT_EDITOR(chat.editor));
        return;
    }

    queue_pasted_png(app, out);
}

static void
on_clipboard_types(GObject *source, GAsyncResult *result, gpointer user_data)
{
    ClawtLrgApp *app = user_data;
    g_autofree gchar *types = NULL;
    g_autoptr(GSubprocess) fetch = NULL;

    if (!g_subprocess_communicate_utf8_finish(G_SUBPROCESS(source), result,
                                              &types, NULL, NULL) ||
        types == NULL || strstr(types, "image/png") == NULL) {
        /* no picture: the text paste the key was going to do anyway */
        lrg_text_editor_paste_clipboard(LRG_TEXT_EDITOR(chat.editor));
        clawt_lrg_app_wake(app);
        return;
    }

    fetch = g_subprocess_new(G_SUBPROCESS_FLAGS_STDOUT_PIPE |
                             G_SUBPROCESS_FLAGS_STDERR_SILENCE, NULL,
                             "wl-paste", "--no-newline", "--type", "image/png",
                             NULL);

    if (fetch == NULL) {
        lrg_text_editor_paste_clipboard(LRG_TEXT_EDITOR(chat.editor));
        return;
    }

    g_subprocess_communicate_async(fetch, NULL, NULL, on_pasted_png, app);
}

/*
 * Ctrl+V takes a picture when the clipboard holds one, and only then --
 * an image copied from a browser usually carries a URL too, and getting
 * both is worse than either.  Wayland's clipboard is asked through
 * wl-paste (raylib's GLFW cannot read it there); X11's through raylib.
 *
 * Returns: %TRUE when the key was taken here (the paste follows later)
 */
static gboolean
paste_image(ClawtLrgApp *app)
{
    if (g_getenv("WAYLAND_DISPLAY") != NULL) {
        g_autoptr(GSubprocess) probe = g_subprocess_new(
            G_SUBPROCESS_FLAGS_STDOUT_PIPE | G_SUBPROCESS_FLAGS_STDERR_SILENCE,
            NULL, "wl-paste", "--list-types", NULL);

        if (probe == NULL)
            return FALSE;

        g_subprocess_communicate_utf8_async(probe, NULL, NULL,
                                            on_clipboard_types, app);
        return TRUE;
    }

    {
        Image image = GetClipboardImage();
        unsigned char *png;
        gint size = 0;

        if (image.data == NULL)
            return FALSE;

        png = ExportImageToMemory(image, ".png", &size);
        UnloadImage(image);

        if (png == NULL || size <= 0)
            return FALSE;

        {
            g_autoptr(GBytes) bytes = g_bytes_new(png, (gsize)size);

            MemFree(png);
            queue_pasted_png(app, bytes);
        }

        return TRUE;
    }
}

/* ── Composing in $EDITOR ─────────────────────────────────────────── */

/* What is being written, and whose message box it was opened from. */
typedef struct {
    gchar *path;
    gchar *key;          /* chat.key then */
    gchar *draft;        /* its key in the draft store */
} ComposeJob;

static void
compose_job_free(ComposeJob *job)
{
    g_free(job->path);
    g_free(job->key);
    g_free(job->draft);
    g_free(job);
}

G_DEFINE_AUTOPTR_CLEANUP_FUNC(ComposeJob, compose_job_free)

/*
 * Puts @text where it was started.  An editor is open for minutes, and the
 * person looks at other conversations meanwhile: dropped into whichever box
 * is on screen, it replaced that agent's draft with a message for another.
 */
static void
compose_deliver(ClawtLrgApp *app, ComposeJob *job, const gchar *text)
{
    g_autofree gchar *now = NULL;
    g_autofree gchar *held = NULL;
    g_autofree gchar *said = NULL;

    if (job->key == NULL) {
        editor_set_text(app, text);
        return;
    }

    if (chat.key != NULL)
        now = clawt_draft_key(clawt_connection_get_name(app->connection),
                              chat.key);

    if (g_strcmp0(now, job->draft) == 0) {
        editor_set_text(app, text);
        return;
    }

    /* that conversation's draft, as if it had been typed there */
    held = clawt_draft_key(clawt_connection_get_name(app->connection),
                           job->key);

    if (g_strcmp0(held, job->draft) == 0)
        chat_persist_draft(app, job->key, text);
    else
        clawt_draft_store_set(NULL, job->draft, text, NULL);

    said = g_strdup_printf("What you wrote is in %s's message box.",
                           job->key);
    clawt_lrg_toast(app, said);
}

static void
on_compose_finished(GObject *source, GAsyncResult *result, gpointer user_data)
{
    ClawtLrgApp *app = chat.app;
    g_autoptr(ComposeJob) job = user_data;
    const gchar *path = job->path;
    g_autoptr(GError) error = NULL;
    g_autofree gchar *written = NULL;

    if (!g_subprocess_wait_check_finish(G_SUBPROCESS(source), result,
                                        &error)) {
        clawt_lrg_toast(app, error->message);
        g_unlink(path);
        return;
    }

    /*
     * The trailing newline every editor adds is stripped, or it arrives
     * as an empty line at the end of every message composed this way.
     */
    if (g_file_get_contents(path, &written, NULL, NULL)) {
        g_strchomp(written);
        compose_deliver(app, job, written);
    }

    g_unlink(path);
    clawt_lrg_app_wake(app);
}

/*
 * Ctrl+G: what is typed goes to $EDITOR and whatever comes out comes
 * back -- seeded, so it extends a draft rather than replacing it.  .md,
 * so an editor that picks a mode by extension picks one for prose.
 */
static void
compose_in_editor(ClawtLrgApp *app)
{
    const gchar *editor = g_getenv("VISUAL");
    g_autofree gchar *path = NULL;
    g_autofree gchar *current = editor_text();
    g_autoptr(GError) error = NULL;
    g_auto(GStrv) parts = NULL;
    g_autoptr(GPtrArray) argv = g_ptr_array_new_with_free_func(g_free);
    g_autoptr(GSubprocess) process = NULL;
    ComposeJob *job;
    gint fd;
    guint i;

    if (editor == NULL || *editor == '\0')
        editor = g_getenv("EDITOR");

    if (editor == NULL || *editor == '\0') {
        clawt_lrg_toast(app, "no editor found; set $EDITOR or $VISUAL");
        return;
    }

    fd = g_file_open_tmp("clawtilla-message-XXXXXX.md", &path, &error);

    if (fd < 0) {
        clawt_lrg_toast(app, error->message);
        return;
    }

    close(fd);

    if (!g_file_set_contents(path, current != NULL ? current : "", -1,
                             &error) ||
        !g_shell_parse_argv(editor, NULL, &parts, &error)) {
        clawt_lrg_toast(app, error->message);
        g_unlink(path);
        return;
    }

    for (i = 0; parts[i] != NULL; i++)
        g_ptr_array_add(argv, g_strdup(parts[i]));

    g_ptr_array_add(argv, g_strdup(path));
    g_ptr_array_add(argv, NULL);

    process = g_subprocess_newv((const gchar *const *)argv->pdata,
                                G_SUBPROCESS_FLAGS_NONE, &error);

    if (process == NULL) {
        clawt_lrg_toast(app, error->message);
        g_unlink(path);
        return;
    }

    job = g_new0(ComposeJob, 1);
    job->path = g_steal_pointer(&path);
    job->key = g_strdup(chat.key);

    if (chat.key != NULL)
        job->draft = clawt_draft_key(
            clawt_connection_get_name(app->connection), chat.key);

    g_subprocess_wait_check_async(process, NULL, on_compose_finished, job);
}

/* ── Completion: "/" and "@" ──────────────────────────────────────── */

static gboolean
completion_showing(void)
{
    return chat.completion_card != NULL &&
           lrg_widget_get_visible(chat.completion_card) &&
           chat.rows->len > 0;
}

static void
completion_hide(void)
{
    if (chat.completion_card != NULL)
        lrg_widget_set_visible(chat.completion_card, FALSE);

    chat.highlight = -1;
}

/*
 * The highlight on @index and off everything else -- every row, since a
 * list showing two highlighted names is worse than none: it is the thing
 * Return acts on.
 */
static void
completion_highlight_set(gint index)
{
    guint i;

    chat.highlight = index;

    for (i = 0; i < chat.rows->len; i++) {
        Completion *row = g_ptr_array_index(chat.rows, i);

        if ((gint)i == index)
            lrg_widget_add_class(row->widget, "clawt-row-selected");
        else
            lrg_widget_remove_class(row->widget, "clawt-row-selected");
    }
}

/*
 * Moves the highlight, wrapping; from nothing, Down takes the first and
 * Up the last, which reaches the bottom of a long roster in one key.
 */
static gboolean
completion_move(gint delta)
{
    gint count = (gint)chat.rows->len;
    gint next;

    if (count == 0)
        return FALSE;

    if (chat.highlight < 0)
        next = (delta > 0) ? 0 : count - 1;
    else
        next = ((chat.highlight + delta) % count + count) % count;

    completion_highlight_set(next);
    return TRUE;
}

/*
 * Replaces the half-typed `@name` at the caret with the chosen one: only
 * the prefix, so the `@` and the rest of the line stay as written.  The
 * member is copied first, because the edit refills the list and frees
 * the row it came from.
 */
static void
insert_mention(ClawtLrgApp *app, const gchar *member)
{
    LrgTextEditor *editor = LRG_TEXT_EDITOR(chat.editor);
    g_autofree gchar *filled = g_strconcat(member, " ", NULL);
    g_autofree gchar *to_cursor = editor_text_to_cursor();
    g_autofree gchar *prefix = clawt_mention_prefix_at(to_cursor,
                                                       strlen(to_cursor));
    guint line = 0;
    guint column = 0;
    guint length;

    if (prefix == NULL)
        return;

    length = (guint)g_utf8_strlen(prefix, -1);
    lrg_text_editor_get_cursor(editor, &line, &column);
    lrg_text_editor_select_range(editor, line, column - MIN(column, length),
                                 line, column);
    lrg_text_editor_insert_text(editor, filled);
    lrg_canvas_set_focused_widget(app->canvas, chat.editor);
}

/*
 * The `:partial` before the cursor becomes @glyph (0.83.0): the same
 * span clawt_emoji_prefix_at() found, selected and typed over.
 */
static void
insert_emoji(ClawtLrgApp *app, const gchar *glyph)
{
    LrgTextEditor *editor = LRG_TEXT_EDITOR(chat.editor);
    g_autofree gchar *to_cursor = editor_text_to_cursor();
    g_autofree gchar *prefix = NULL;
    gsize start = 0;
    guint line = 0;
    guint column = 0;
    guint length;

    prefix = clawt_emoji_prefix_at(to_cursor, strlen(to_cursor), &start);
    if (prefix == NULL)
        return;

    /* the colon and what follows it, in characters */
    length = (guint)g_utf8_strlen(to_cursor + start, -1);
    lrg_text_editor_get_cursor(editor, &line, &column);
    lrg_text_editor_select_range(editor, line, column - MIN(column, length),
                                 line, column);
    lrg_text_editor_insert_text(editor, glyph);
    lrg_canvas_set_focused_widget(app->canvas, chat.editor);
}

static void
completion_apply(ClawtLrgApp *app, guint index)
{
    Completion *row;
    g_autofree gchar *value = NULL;
    CompletionKind kind;
    gboolean takes_argument;

    if (index >= chat.rows->len)
        return;

    row = g_ptr_array_index(chat.rows, index);
    value = g_strdup(row->value);
    kind = row->kind;
    takes_argument = row->takes_argument;
    completion_hide();

    if (kind == COMPLETION_MENTION) {
        insert_mention(app, value);
        return;
    }

    if (kind == COMPLETION_EMOJI) {
        insert_emoji(app, value);
        return;
    }

    /* a trailing space when it takes an argument: the next key is that */
    {
        g_autofree gchar *filled = g_strconcat(value,
                                               takes_argument ? " " : "",
                                               NULL);

        editor_set_text(app, filled);
    }
}

/*
 * Tab passes TRUE: it is unambiguously the completion key.  Return
 * passes FALSE, because with nothing highlighted Return has always sent
 * the message, and taking that over would break every /command typed.
 */
static gboolean
completion_take(ClawtLrgApp *app, gboolean fallback_first)
{
    gint index = chat.highlight;

    if (index < 0) {
        if (!fallback_first || chat.rows->len == 0)
            return FALSE;

        index = 0;
    }

    if ((guint)index >= chat.rows->len)
        return FALSE;

    completion_apply(app, (guint)index);
    return TRUE;
}

static void
on_completion_clicked(ClawtLrgApp *app, gpointer user_data)
{
    Completion *clicked = user_data;
    guint i;

    for (i = 0; i < chat.rows->len; i++) {
        if (g_ptr_array_index(chat.rows, i) == clicked) {
            completion_apply(app, i);
            return;
        }
    }
}

static void
completion_add(ClawtLrgApp *app, CompletionKind kind, const gchar *value,
               const gchar *title, const gchar *subtitle,
               gboolean takes_argument)
{
    Completion *row = g_new0(Completion, 1);
    LrgWidget *content = clawt_lrg_vbox(2.0f);

    /*
     * One line each, the description ellipsized -- not clawt_lrg_row(),
     * whose subtitle is a wrapping markdown paragraph.  A list of sixty
     * skills, rebuilt per keystroke, each paragraph re-measured as every
     * later row was added, took 2.6 s a key: the window looked hung the
     * moment "/" opened it.  A completion is read at a glance; the whole
     * description is on the Skills page.
     */
    clawt_lrg_take(content, clawt_lrg_label(title, NULL));
    if (subtitle != NULL && *subtitle != '\0') {
        LrgWidget *line = clawt_lrg_label(subtitle, "muted");

        lrg_label_set_ellipsize(LRG_LABEL(line), TRUE);
        lrg_widget_set_fill_weight(line, 1.0f);
        clawt_lrg_take(content, line);
    }

    row->kind = kind;
    row->value = g_strdup(value);
    row->takes_argument = takes_argument;
    lrg_container_set_padding(LRG_CONTAINER(content), px(app, 6.0f));
    row->widget = clickable_new(app, content, NULL, on_completion_clicked,
                                row, NULL);
    g_ptr_array_add(chat.rows, row);
    clawt_lrg_take(chat.completions, row->widget);
}

static void
completion_begin(void)
{
    clawt_lrg_clear(chat.completions);
    g_ptr_array_set_size(chat.rows, 0);
    chat.highlight = -1;
}

static void
completion_reveal(ClawtLrgApp *app)
{
    gboolean any = chat.rows->len > 0;

    if (any && !lrg_widget_get_visible(chat.completion_card))
        lrg_widget_play_appear(chat.completion_card);

    lrg_widget_set_visible(chat.completion_card, any);
    clawt_lrg_app_wake(app);
}

/*
 * `:jo` before the cursor offers the matching emoji (0.83.0), the same
 * rule every client keeps (clawt_emoji_prefix_at(), clawt_emoji_complete()).
 */
static gboolean
emoji_rows_fill(ClawtLrgApp *app)
{
    g_autofree gchar *to_cursor = editor_text_to_cursor();
    g_autofree gchar *prefix = clawt_emoji_prefix_at(to_cursor,
                                                     strlen(to_cursor), NULL);
    g_autoptr(GPtrArray) choices = NULL;
    guint i;

    if (prefix == NULL)
        return FALSE;
    choices = clawt_emoji_complete(prefix, COMPLETION_MAX_ROWS);
    if (choices->len == 0)
        return FALSE;

    completion_begin();
    for (i = 0; i < choices->len; i++) {
        const LcEmojiInfo *info = g_ptr_array_index(choices, i);
        g_autofree gchar *label = clawt_emoji_choice_label(info);

        completion_add(app, COMPLETION_EMOJI, lc_emoji_info_get_glyph(info),
                       label, NULL, FALSE);
    }
    return TRUE;
}

/*
 * The room's members as the person types "@", in the same list as the
 * commands -- "/" and "@" cannot both start the word being typed, and a
 * second list would be a second set of rules about when one is showing.
 * A conversation with one agent has nobody else to name.
 */
static gboolean
mention_rows_fill(ClawtLrgApp *app)
{
    g_autoptr(GPtrArray) roster = NULL;
    g_autoptr(GPtrArray) candidates = NULL;
    g_autofree gchar *to_cursor = NULL;
    g_autofree gchar *prefix = NULL;
    gboolean offer_all = FALSE;
    guint i;

    if (room_entry(app) == NULL)
        return FALSE;

    roster = clawt_lrg_room_roster(app->rooms, room_entry(app));
    to_cursor = editor_text_to_cursor();

    /* NULL is "not writing a mention"; "" is "the @ was just typed" */
    prefix = clawt_mention_prefix_at(to_cursor, strlen(to_cursor));

    if (prefix == NULL)
        return FALSE;

    candidates = clawt_lrg_mention_rows(prefix, roster, &offer_all);

    if (candidates->len == 0)
        return FALSE;

    completion_begin();

    for (i = 0; i < candidates->len; i++) {
        const gchar *member = g_ptr_array_index(candidates, i);
        g_autofree gchar *label = g_strconcat("@", member, NULL);

        completion_add(app, COMPLETION_MENTION, member, label, NULL, FALSE);
    }

    if (offer_all)
        completion_add(app, COMPLETION_MENTION, CLAWT_MENTION_ALL,
                       "@" CLAWT_MENTION_ALL,
                       "Everybody in this room. One turn each.", FALSE);

    return TRUE;
}

static void
on_skill_commands(ClawtLrgApp *app, JsonNode *reply, const GError *error,
                  gpointer user_data)
{
    g_clear_pointer(&chat.skill_commands, json_node_unref);

    if (reply != NULL)
        chat.skill_commands = json_node_ref(reply);

    /* still typing a command: draw the agent's own beside the built-ins */
    entry_changed(app);
}

/*
 * The agent's own commands, cached for as long as the line stays a
 * command: asked once rather than per key, and dropped when the line
 * stops being a command or the selection changes, so a skill enabled
 * while the window is open is offered the next time a slash is typed.
 */
static void skill_commands_forget(void);

static JsonNode *
skill_commands_cached(ClawtLrgApp *app)
{
    /*
     * Another agent selected since they were asked: they are its
     * commands, not this one's.  And a reply the selection guard dropped
     * left `skill_asked` set with nothing cached, so without this the
     * list stayed empty until the line stopped being a command.
     */
    if (chat.skill_generation != app->generation) {
        skill_commands_forget();
        chat.skill_generation = app->generation;
    }

    if (chat.skill_commands != NULL || chat.skill_asked ||
        app->agent_id == NULL)
        return chat.skill_commands;

    chat.skill_asked = TRUE;
    clawt_lrg_request(app, "skill.commands",
                      clawt_ipc_payload_new("agent", app->agent_id, NULL),
                      CLAWT_LRG_GUARDED | CLAWT_LRG_QUIET, on_skill_commands,
                      NULL, NULL);
    return NULL;
}

static void
skill_commands_forget(void)
{
    g_clear_pointer(&chat.skill_commands, json_node_unref);
    chat.skill_asked = FALSE;
}

/*
 * The matching commands as the person types "/": discoverability rather
 * than completion -- the list is there to be read, and anybody who knows
 * the command just keeps typing.
 */
static void
entry_changed(ClawtLrgApp *app)
{
    g_autofree gchar *text = NULL;
    const ClawtLrgSlashCommand *commands;
    JsonNode *skills;
    guint n = 0;
    guint more;
    guint i;

    if (chat.editor == NULL)
        return;

    text = editor_text();

    if (!clawt_lrg_slash_completing(text)) {
        if (!mention_rows_fill(app) && !emoji_rows_fill(app))
            completion_begin();

        completion_reveal(app);
        skill_commands_forget();
        return;
    }

    completion_begin();
    commands = clawt_lrg_slash_commands(&n);
    more = 0;

    for (i = 0; i < n; i++) {
        g_autofree gchar *label = NULL;

        if (!g_str_has_prefix(commands[i].name, text))
            continue;

        if (chat.rows->len >= COMPLETION_MAX_ROWS) {
            more++;
            continue;
        }
        label = clawt_lrg_slash_label(commands[i].name, commands[i].argument);
        completion_add(app, COMPLETION_COMMAND, commands[i].name, label,
                       commands[i].summary, commands[i].argument != NULL);
    }

    /*
     * ...and the agent's own, in the same list: a skill's /name is the
     * same kind of thing as a built-in, and two lists would need two
     * dismiss rules and two keyboard behaviours.
     */
    skills = skill_commands_cached(app);

    if (skills != NULL) {
        JsonObject *root = clawt_ipc_reply_object(skills);
        JsonArray *array = (root != NULL &&
                            json_object_has_member(root, "commands"))
            ? json_object_get_array_member(root, "commands") : NULL;

        for (i = 0; array != NULL && i < json_array_get_length(array); i++) {
            JsonObject *command = json_array_get_object_element(array, i);
            const gchar *hint = clawt_ipc_payload_string(command,
                                                         "argument_hint");
            const gchar *bare = clawt_ipc_payload_string(command, "name");
            g_autofree gchar *name = g_strconcat("/", bare != NULL ? bare : "",
                                                 NULL);
            g_autofree gchar *label = NULL;

            if (bare == NULL || !g_str_has_prefix(name, text))
                continue;

            if (chat.rows->len >= COMPLETION_MAX_ROWS) {
                more++;
                continue;
            }
            label = clawt_lrg_slash_label(name, hint);
            completion_add(app, COMPLETION_COMMAND, name, label,
                           clawt_ipc_payload_string(command, "description"),
                           hint != NULL);
        }
    }

    /*
     * Said, not silently dropped: a list that stops at twelve with no
     * sign would read as "that is all of them".
     */
    if (more > 0) {
        g_autofree gchar *said = g_strdup_printf(
            "and %u more \xe2\x80\x94 keep typing to narrow it", more);

        clawt_lrg_take(chat.completions, clawt_lrg_label(said, "caption"));
    }

    completion_reveal(app);
}

guint
clawt_lrg_chat_debug_type(ClawtLrgApp *app, const gchar *text, JsonNode *skills)
{
    if (chat.editor == NULL)
        return 0;

    g_clear_pointer(&chat.skill_commands, json_node_unref);
    if (skills != NULL)
        chat.skill_commands = json_node_ref(skills);
    chat.skill_asked = TRUE;
    chat.skill_generation = app->generation;

    lrg_text_editor_set_text(LRG_TEXT_EDITOR(chat.editor), text);
    /* the caret where typing leaves it: after the last character */
    lrg_text_editor_set_cursor(LRG_TEXT_EDITOR(chat.editor),
        lrg_text_editor_get_line_count(LRG_TEXT_EDITOR(chat.editor)) - 1,
        G_MAXUINT);
    entry_changed(app);
    return chat.rows->len;
}

gchar *
clawt_lrg_chat_debug_pick(ClawtLrgApp *app, guint index)
{
    if (chat.editor == NULL)
        return NULL;
    completion_apply(app, index);
    return editor_text();
}

static void
on_editor_changed(LrgTextEditor *editor, gpointer user_data)
{
    entry_changed(user_data);
}

/* ── Keys the composer takes before the editor does ───────────────── */

/*
 * LrgTextEditor consumes Up, Down, Tab and Escape for itself, and the
 * canvas offers a key to the focused widget before anything else -- so a
 * completion list could never be driven from the keyboard.  The editor
 * is a final type with no key signal, so its class's handle_event is
 * wrapped once: the wrapper acts only on an editor marked as this
 * composer and hands every other editor, and every key it does not want,
 * to the original.  (A key-filter signal on LrgTextEditor would make
 * this unnecessary.)
 */
static gboolean (*editor_class_handle_event)(LrgWidget        *widget,
                                             const LrgUIEvent *event);

#define COMPOSER_MARK "clawt-lrg-chat-composer"

static gboolean
composer_key(ClawtLrgApp *app, GrlKey key, LrgInputModifiers mods)
{
    gboolean shift = (mods & LRG_INPUT_MODIFIER_SHIFT) != 0;
    gboolean ctrl = (mods & LRG_INPUT_MODIFIER_CTRL) != 0;

    /*
     * The list first, and only while it is showing, so every key does
     * exactly what it did before the moment it closes.
     */
    if (completion_showing()) {
        if (key == GRL_KEY_DOWN)
            return completion_move(1);

        if (key == GRL_KEY_UP)
            return completion_move(-1);

        if (key == GRL_KEY_TAB)
            return completion_take(app, TRUE);

        if (key == GRL_KEY_ESCAPE) {
            completion_hide();
            return TRUE;
        }

        if ((key == GRL_KEY_ENTER || key == GRL_KEY_KP_ENTER) && !shift &&
            completion_take(app, FALSE))
            return TRUE;
    }

    /*
     * Enter sends; Shift+Enter is a newline.  A chat box where Enter
     * inserts a newline is one nobody can send from.
     */
    if (key == GRL_KEY_ENTER || key == GRL_KEY_KP_ENTER) {
        if (shift)
            return FALSE;

        {
            g_autofree gchar *text = editor_text();

            send_text(app, text);
        }

        return TRUE;
    }

    if (!ctrl)
        return FALSE;

    /*
     * Ctrl+G writes the message in $EDITOR; with Shift it takes the
     * whole conversation there as org.  Same gesture; the difference is
     * how much of it was meant.
     */
    if (key == GRL_KEY_G) {
        if (shift)
            conversation_action(app, "edit-org");
        else
            compose_in_editor(app);

        return TRUE;
    }

    /* Ctrl+V is taken only when there is a picture to take */
    if (key == GRL_KEY_V && !shift)
        return paste_image(app);

    return FALSE;
}

static gboolean
composer_handle_event(LrgWidget *widget, const LrgUIEvent *event)
{
    if (g_object_get_data(G_OBJECT(widget), COMPOSER_MARK) != NULL &&
        lrg_ui_event_get_event_type(event) == LRG_UI_EVENT_KEY_DOWN &&
        composer_key(chat.app, lrg_ui_event_get_key(event),
                     lrg_ui_event_get_modifiers(event))) {
        clawt_lrg_app_wake(chat.app);
        return TRUE;
    }

    return editor_class_handle_event(widget, event);
}

static void
wrap_editor_keys(void)
{
    LrgWidgetClass *klass = g_type_class_ref(LRG_TYPE_TEXT_EDITOR);

    /* once per process; the class reference is kept for its life */
    if (klass->handle_event == composer_handle_event)
        return;

    editor_class_handle_event = klass->handle_event;
    klass->handle_event = composer_handle_event;
}

/* ── Slash commands ───────────────────────────────────────────────── */

typedef struct {
    gchar *target;      /* where it was typed, as send_target() names it */
    gchar *agent_id;
    gchar *command;
    gchar *argument;
} CommandJob;

static CommandJob *
command_job_new(ClawtLrgApp *app, const gchar *agent_id,
                const gchar *command, const gchar *argument)
{
    CommandJob *job = g_new0(CommandJob, 1);

    job->target = g_strdup(send_target(app));
    job->agent_id = g_strdup(agent_id);
    job->command = g_strdup(command);
    job->argument = g_strdup(argument);
    return job;
}

static void
command_job_free(gpointer data)
{
    CommandJob *job = data;

    g_free(job->target);
    g_free(job->agent_id);
    g_free(job->command);
    g_free(job->argument);
    g_free(job);
}

/* The same command, for the request that carries it on. */
static CommandJob *
command_job_new_for(CommandJob *job)
{
    CommandJob *next = g_new0(CommandJob, 1);

    next->target = g_strdup(job->target);
    next->agent_id = g_strdup(job->agent_id);
    next->command = g_strdup(job->command);
    next->argument = g_strdup(job->argument);
    return next;
}

static void
on_agents_listed(ClawtLrgApp *app, JsonNode *reply, const GError *error,
                 gpointer user_data)
{
    g_autofree gchar *text = NULL;

    if (reply == NULL)
        return;

    text = clawt_lrg_chat_agents_text(reply);
    append_local(app, text);
}

static void
on_lifecycle_requested(ClawtLrgApp *app, JsonNode *reply, const GError *error,
                       gpointer user_data)
{
    CommandJob *job = user_data;

    if (reply != NULL) {
        g_autofree gchar *said = g_strdup_printf("%s: %s requested.",
                                                 job->agent_id,
                                                 job->command + 1);

        say_about(app, job->target, said);
    }

    clawt_lrg_refresh_fleet(app);
}

static void
on_interrupted(ClawtLrgApp *app, JsonNode *reply, const GError *error,
               gpointer user_data)
{
    CommandJob *job = user_data;
    g_autofree gchar *said = NULL;

    if (reply == NULL)
        return;

    /*
     * Lowered at once: the turn was taken out from under the code that
     * lowers the indicator, so the frame may never come, and a Stop still
     * showing after a stop reads as the press having failed.
     */
    clawt_lrg_typing_forget(app->typing, job->agent_id);

    /* the line and the button are about whoever is selected now */
    if (g_strcmp0(job->agent_id, app->agent_id) == 0) {
        set_activity(NULL);
        sync_stop(FALSE);
    }

    fleet_marks_changed(app);

    said = clawt_lrg_chat_interrupt_text(job->agent_id, reply);

    if (g_strcmp0(job->command, "/interrupt") == 0)
        say_about(app, job->target, said);
    else
        clawt_lrg_toast(app, said);

    clawt_lrg_refresh_fleet(app);
}

static void
on_reset(ClawtLrgApp *app, JsonNode *reply, const GError *error,
         gpointer user_data)
{
    CommandJob *job = user_data;
    g_autofree gchar *said = NULL;

    if (reply != NULL) {
        said = clawt_lrg_chat_reset_text(reply);
        say_about(app, job->target, said);
    }

    clawt_lrg_refresh_fleet(app);
}

static void
on_retry_history(ClawtLrgApp *app, JsonNode *reply, const GError *error,
                 gpointer user_data)
{
    const gchar *last;

    if (reply == NULL)
        return;

    last = clawt_lrg_chat_last_user_message(reply);

    if (last == NULL) {
        append_local(app, "You have not said anything to resend.");
        return;
    }

    /*
     * Put in the box rather than sent: retry usually means "that did not
     * go how I wanted", and changing a word first is the point.
     */
    editor_set_text(app, last);
}

static void
on_files_listed(ClawtLrgApp *app, JsonNode *reply, const GError *error,
                gpointer user_data)
{
    CommandJob *job = user_data;
    const gchar *path;

    if (reply == NULL)
        return;

    if (g_strcmp0(job->command, "/files") == 0 || job->argument == NULL) {
        g_autofree gchar *text = clawt_lrg_chat_files_text(reply);

        /* a listing nobody is there to read is not worth a toast */
        if (g_strcmp0(job->target, send_target(app)) == 0)
            append_local(app, text);
        return;
    }

    /* the daemon's path, never one built here */
    path = clawt_lrg_chat_file_path(reply, job->argument);

    if (path != NULL) {
        clawt_lrg_open_in_editor(app, path);
        return;
    }

    {
        g_autofree gchar *said = g_strdup_printf(
            "%s has no file called '%s'. /files lists them.", job->agent_id,
            job->argument);

        say_about(app, job->target, said);
    }
}

static void
on_memories(ClawtLrgApp *app, JsonNode *reply, const GError *error,
            gpointer user_data)
{
    g_autofree gchar *text = NULL;

    if (reply == NULL)
        return;

    text = clawt_lrg_chat_memory_text(reply);
    append_local(app, text);
}

/* A skill's prompt went to the conversation it was typed in. */
static void
on_sent_elsewhere(ClawtLrgApp *app, JsonNode *reply, const GError *error,
                  gpointer user_data)
{
    CommandJob *job = user_data;
    g_autofree gchar *said = NULL;
    gboolean waiting = FALSE;

    if (reply == NULL)
        return;

    said = clawt_lrg_chat_send_note(job->target, reply, &waiting);

    if (said == NULL)
        said = g_strdup_printf("%s was sent to %s.", job->command,
                               job->agent_id);

    clawt_lrg_toast(app, said);
}

static void
on_skill_expanded(ClawtLrgApp *app, JsonNode *reply, const GError *error,
                  gpointer user_data)
{
    CommandJob *job = user_data;
    const gchar *prompt = clawt_ipc_payload_string(
        clawt_ipc_reply_object(reply), "prompt");

    /*
     * Not a built-in and not a skill: said, never sent -- a mistyped
     * command reaching the model as prose is how a person learns to
     * distrust the feature.
     */
    if (reply == NULL || prompt == NULL) {
        g_autofree gchar *said = clawt_lrg_slash_unknown_text(job->command);

        say_about(app, job->target, said);
        return;
    }

    /*
     * Expanded by the daemon, so this client and the others send
     * identical text, and then sent down the ordinary path: one send,
     * with its attachments, drafts and stopped-agent handling.
     */
    if (g_strcmp0(job->target, send_target(app)) == 0 && !chat.sending) {
        send_text(app, prompt);
        return;
    }

    /*
     * The person has gone to another conversation: it still goes to the
     * one it was typed in, and takes nothing from the box now on screen --
     * not its text, not its attachments, not what the operator sees there.
     */
    clawt_lrg_request(app, "msg.send",
                      clawt_ipc_payload_new("target", job->target,
                                            "body", prompt, "from", "user",
                                            NULL),
                      CLAWT_LRG_REQUEST_NONE, on_sent_elsewhere,
                      command_job_new_for(job), command_job_free);
}

/*
 * Recall is not about one agent, so it goes to the memory page, and the
 * query with it (clawt_lrg_recall_search()).
 */

static void
run_slash_command(ClawtLrgApp *app, const gchar *text)
{
    g_autofree gchar *name = NULL;
    g_autofree gchar *rest = NULL;
    const gchar *agent = app->agent_id;

    clawt_lrg_slash_split(text, &name, &rest);

    if (clawt_lrg_slash_find(name) == NULL) {
        /* perhaps one of the agent's own skills */
        if (agent == NULL) {
            g_autofree gchar *said = clawt_lrg_slash_unknown_text(name);

            append_local(app, said);
            return;
        }

        {
            g_autoptr(JsonBuilder) builder = json_builder_new();

            json_builder_begin_object(builder);
            json_builder_set_member_name(builder, "agent");
            json_builder_add_string_value(builder, agent);
            json_builder_set_member_name(builder, "name");
            json_builder_add_string_value(builder, name + 1);

            if (rest != NULL) {
                json_builder_set_member_name(builder, "arguments");
                json_builder_add_string_value(builder, rest);
            }

            json_builder_end_object(builder);
            clawt_lrg_request(app, "skill.expand",
                              json_builder_get_root(builder), CLAWT_LRG_QUIET,
                              on_skill_expanded,
                              command_job_new(app, agent, name, rest),
                              command_job_free);
        }

        return;
    }

    if (g_strcmp0(name, "/help") == 0) {
        g_autofree gchar *help = clawt_lrg_slash_help();

        append_local(app, help);
        return;
    }

    if (g_strcmp0(name, "/clear") == 0) {
        reset_transcript();
        g_hash_table_remove_all(chat.shown);
        append_local(app, "Cleared on screen. The transcript on disk is "
                          "untouched -- reopen this agent to see it again.");
        return;
    }

    if (g_strcmp0(name, "/compose") == 0) {
        editor_set_text(app, "");
        compose_in_editor(app);
        return;
    }

    if (g_strcmp0(name, "/attach") == 0) {
        pick_files(app);
        return;
    }

    if (g_strcmp0(name, "/flow") == 0) {
        clawt_lrg_show_page(app, CLAWT_PAGE_FLOW);
        return;
    }

    if (g_strcmp0(name, "/tasks") == 0) {
        clawt_lrg_show_page(app, CLAWT_PAGE_TASKS);
        return;
    }

    if (g_strcmp0(name, "/new") == 0) {
        clawt_lrg_new_agent_dialog(app);
        return;
    }

    if (g_strcmp0(name, "/agents") == 0) {
        clawt_lrg_request(app, "agent.list", NULL, CLAWT_LRG_REQUEST_NONE,
                          on_agents_listed, NULL, NULL);
        return;
    }

    if (g_strcmp0(name, "/recall") == 0) {
        clawt_lrg_show_page(app, CLAWT_PAGE_MEMORY);

        clawt_lrg_recall_search(app, rest != NULL ? rest : "");

        return;
    }

    if (clawt_lrg_slash_needs_agent(name) && agent == NULL) {
        append_local(app, clawt_lrg_slash_needs_agent_text(
                              room_entry(app) != NULL));
        return;
    }

    if (g_strcmp0(name, "/start") == 0) {
        clawt_lrg_request(app, "agent.start",
                          clawt_ipc_payload_new("agent", agent, NULL),
                          CLAWT_LRG_REQUEST_NONE, on_lifecycle_requested,
                          command_job_new(app, agent, name, NULL),
                          command_job_free);
        return;
    }

    if (g_strcmp0(name, "/stop") == 0) {
        clawt_lrg_request(app, "agent.stop",
                          clawt_ipc_payload_new("agent", agent, NULL),
                          CLAWT_LRG_REQUEST_NONE, on_lifecycle_requested,
                          command_job_new(app, agent, name, NULL),
                          command_job_free);
        return;
    }

    if (g_strcmp0(name, "/restart") == 0) {
        clawt_lrg_request(app, "agent.restart",
                          clawt_ipc_payload_new("agent", agent, NULL),
                          CLAWT_LRG_REQUEST_NONE, on_lifecycle_requested,
                          command_job_new(app, agent, name, NULL),
                          command_job_free);
        return;
    }

    if (g_strcmp0(name, "/interrupt") == 0) {
        clawt_lrg_request(app, "agent.interrupt",
                          clawt_ipc_payload_new("agent", agent, NULL),
                          CLAWT_LRG_REQUEST_NONE, on_interrupted,
                          command_job_new(app, agent, name, NULL),
                          command_job_free);
        return;
    }

    if (g_strcmp0(name, "/reset") == 0) {
        /*
         * A named session drops that one libreclaw conversation. The
         * main room keeps agent.reset, which clears every one.
         */
        if (chat.session_sid != NULL && room_entry(app) == NULL) {
            clawt_lrg_request(app, "session.reset",
                              clawt_ipc_payload_new("agent", agent,
                                                    "sid", chat.session_sid,
                                                    NULL),
                              CLAWT_LRG_REQUEST_NONE, on_session_reset,
                              session_job_new(app, NULL), session_job_free);
            return;
        }

        clawt_lrg_request(app, "agent.reset",
                          clawt_ipc_payload_new("agent", agent, NULL),
                          CLAWT_LRG_REQUEST_NONE, on_reset,
                          command_job_new(app, agent, name, NULL),
                          command_job_free);
        return;
    }

    if (g_strcmp0(name, "/session") == 0) {
        session_slash(app, rest);
        return;
    }

    if (g_strcmp0(name, "/retry") == 0) {
        const gchar *room = (room_entry(app) == NULL &&
                             chat.session_room != NULL)
            ? chat.session_room : agent;

        clawt_lrg_request(app, "room.history",
                          clawt_ipc_payload_new("room", room, "as", "user",
                                                NULL),
                          CLAWT_LRG_GUARDED, on_retry_history, NULL, NULL);
        return;
    }

    if (g_strcmp0(name, "/export") == 0 || g_strcmp0(name, "/copy") == 0) {
        g_autofree gchar *what = g_strdup_printf(
            "%s-%s", g_strcmp0(name, "/copy") == 0 ? "copy" : "save",
            rest != NULL ? rest : "markdown");

        conversation_action(app, what);
        return;
    }

    if (g_strcmp0(name, "/files") == 0 || g_strcmp0(name, "/edit") == 0) {
        clawt_lrg_request(app, "agent.files",
                          clawt_ipc_payload_new("agent", agent, NULL),
                          CLAWT_LRG_REQUEST_NONE, on_files_listed,
                          command_job_new(app, agent, name, rest),
                          command_job_free);
        return;
    }

    if (g_strcmp0(name, "/memory") == 0) {
        if (rest != NULL)
            clawt_lrg_request(app, "memory.search",
                              clawt_ipc_payload_new("agent", agent,
                                                    "query", rest, NULL),
                              CLAWT_LRG_GUARDED, on_memories, NULL,
                              NULL);
        else
            clawt_lrg_request(app, "memory.list",
                              clawt_ipc_payload_new("agent", agent, NULL),
                              CLAWT_LRG_GUARDED, on_memories, NULL,
                              NULL);
        return;
    }
}

/* ── Sending ──────────────────────────────────────────────────────── */

typedef struct {
    gchar     *target;     /* room id or agent id */
    gchar     *draft_key;
    gchar     *typed;      /* what the composer held, to clear it after */
    gchar     *body;       /* what goes, before the attachment block */
    GPtrArray *files;      /* ClawtLrgSentFile, in queue order */
    guint      waiting;    /* files not yet answered for */
    guint      fleet;      /* app->fleet when Send was pressed */
} SendJob;

static void
send_job_free(SendJob *job)
{
    g_free(job->target);
    g_free(job->draft_key);
    g_free(job->typed);
    g_free(job->body);
    g_clear_pointer(&job->files, g_ptr_array_unref);
    g_free(job);
}

static void
on_sent(ClawtLrgApp *app, JsonNode *reply, const GError *error,
        gpointer user_data)
{
    SendJob *job = user_data;
    g_autofree gchar *note = NULL;
    gboolean here = g_strcmp0(chat.key, job->draft_key) == 0;
    gboolean waiting = FALSE;

    /* the last daemon's, whose drafts and send in flight are not these */
    if (job->fleet != app->fleet)
        return;

    chat.sending = FALSE;

    if (reply == NULL)
        return;

    /*
     * Not drawn here: the daemon publishes an event for every message it
     * routes, this one included, and that is the version carrying the
     * room the transcript is filtered on.  The composer is emptied only
     * if it still holds what was sent -- somebody may have gone on typing
     * while the reply was on its way.
     */
    {
        g_autofree gchar *now = here ? editor_text()
                                     : stored_draft(app, job->draft_key);

        if (g_strcmp0(now, job->typed) == 0) {
            if (here)
                lrg_text_editor_set_text(LRG_TEXT_EDITOR(chat.editor), "");

            chat_persist_draft(app, job->draft_key, NULL);
        }
    }

    note = clawt_lrg_chat_send_note(job->target, reply, &waiting);

    if (note != NULL)
        clawt_lrg_toast(app, note);

    /* another conversation is on screen: neither its line nor its place */
    if (!here)
        return;

    set_activity(waiting ? "delivered -- waiting for a reply" : NULL);
    set_following(TRUE);
    chat.auto_scrolling = FALSE;
}

static void
send_now(ClawtLrgApp *app, SendJob *job)
{
    g_autofree gchar *expanded = NULL;
    g_autofree gchar *full = NULL;

    /*
     * The window went to another daemon while the files were on their
     * way: the target is an id, and that daemon may have an agent of the
     * same one.  The text is that conversation's draft by now.
     */
    if (job->fleet != app->fleet) {
        g_autofree gchar *line = g_strdup_printf(
            "Not sent to %s: the connection changed while its files were "
            "going out. The text is kept as a draft there.", job->target);

        clawt_lrg_toast(app, line);
        send_job_free(job);
        return;
    }

    /* a complete :shortcode: typed and never picked is its emoji (0.83.0) */
    expanded = clawt_emoji_expand(job->body);
    full = clawt_lrg_body_with_attachments(
        expanded != NULL ? expanded : job->body, job->files);

    /*
     * The room when one is selected, the agent otherwise: msg.send
     * resolves either, a room id naming the room and an agent id the
     * direct conversation with it.
     */
    clawt_lrg_request(app, "msg.send",
                      clawt_ipc_payload_new("target", job->target,
                                            "body", full, "from", "user",
                                            NULL),
                      CLAWT_LRG_REQUEST_NONE, on_sent, job,
                      (GDestroyNotify)send_job_free);
}

typedef struct {
    SendJob *job;
    guint    index;
} PutJob;

static void
on_put(ClawtLrgApp *app, JsonNode *reply, const GError *error,
       gpointer user_data)
{
    PutJob *put = user_data;
    ClawtLrgSentFile *file = g_ptr_array_index(put->job->files, put->index);
    JsonObject *root = clawt_ipc_reply_object(reply);

    if (root != NULL) {
        file->saved = TRUE;
        file->host_path = g_strdup(clawt_ipc_payload_string(root,
                                                            "host_path"));
        file->path = g_strdup(clawt_ipc_payload_string(root, "path"));
        file->id = g_strdup(clawt_ipc_payload_string(root, "id"));
    }

    /* the message goes once every file has an answer, saved or not */
    if (--put->job->waiting == 0)
        send_now(app, put->job);
}

/*
 * Hands the queued files to the daemon, which writes them where the
 * agent can reach them and says what path the agent should use -- not
 * the host path, for an agent in a container.
 */
static void
send_with_attachments(ClawtLrgApp *app, SendJob *job)
{
    guint i;

    job->files = g_ptr_array_new_with_free_func(
        (GDestroyNotify)clawt_lrg_sent_file_free);

    if (chat.pending->len == 0) {
        send_now(app, job);
        return;
    }

    job->waiting = chat.pending->len;

    for (i = 0; i < chat.pending->len; i++) {
        PendingFile *pending = g_ptr_array_index(chat.pending, i);
        ClawtLrgSentFile *file = g_new0(ClawtLrgSentFile, 1);
        PutJob *put = g_new0(PutJob, 1);

        file->name = g_strdup(pending->name);
        g_ptr_array_add(job->files, file);
        put->job = job;
        put->index = i;

        /* they go one after another; the library holds the queue */
        clawt_lrg_put_attachment(app, app->agent_id, pending->name,
                                 pending->bytes, CLAWT_LRG_REQUEST_NONE,
                                 on_put, put, g_free);
    }

    g_ptr_array_set_size(chat.pending, 0);
    refresh_attachment_strip(app);
}


/* ── Remote view ─────────────────────────────────────────────────── */

/*
 * The eye, as in clawtilla-gtk (gtk-view.c): a switch beside the
 * composer that lets this conversation's agent see the screen, a Drive
 * switch that lets it act too, and a banner filled with the tone's
 * colour above the composer while it is on.  ClawtViewHost does the
 * offering and serving; clawt_view_lease_tone() and _label() say how it
 * is drawn, so this client and GTK cannot disagree about it.
 */

#define VIEW_CONTEXT_SECONDS (3)

static ClawtViewLease *
view_lease(ClawtLrgApp *app)
{
    if (app->view_host == NULL)
        return NULL;
    if (room_entry(app) != NULL)
        return clawt_view_host_get_lease(app->view_host, room_entry(app));
    if (chat.session_room != NULL)
        return clawt_view_host_get_lease(app->view_host, chat.session_room);
    return clawt_view_host_get_agent_lease(app->view_host, app->agent_id);
}

static void
on_view_context(GObject *source, GAsyncResult *result, gpointer data)
{
    gchar *line = clawt_view_host_context_finish(CLAWT_VIEW_HOST(source),
                                                 result);

    (void)data;
    g_free(chat.view_context_line);
    chat.view_context_line = line;
}

static gboolean
on_view_tick(gpointer data)
{
    ClawtLrgApp *app = data;
    ClawtViewLease *lease = view_lease(app);

    if (lease != NULL && clawt_view_host_is_mine(app->view_host, lease))
        clawt_view_host_context_async(app->view_host, lease, NULL,
                                      on_view_context, NULL);
    else
        g_clear_pointer(&chat.view_context_line, g_free);
    return G_SOURCE_CONTINUE;
}

static void
view_timer_set(ClawtLrgApp *app, gboolean on)
{
    if (on && chat.view_timer == NULL) {
        /* On the app's own context, named where the source is attached. */
        GSource *source = g_timeout_source_new_seconds(VIEW_CONTEXT_SECONDS);

        g_source_set_callback(source, on_view_tick, app, NULL);
        g_source_attach(source, app->context);
        chat.view_timer = source;
        on_view_tick(app);
    } else if (!on && chat.view_timer != NULL) {
        g_source_destroy(chat.view_timer);
        g_clear_pointer(&chat.view_timer, g_source_unref);
        g_clear_pointer(&chat.view_context_line, g_free);
    }
}

static void
view_tone_classes(LrgWidget *widget, ClawtViewTone tone, const gchar *suffix)
{
    ClawtViewTone all[] = { CLAWT_VIEW_TONE_OBSERVE, CLAWT_VIEW_TONE_DRIVE };
    guint i;

    if (widget == NULL)
        return;
    for (i = 0; i < G_N_ELEMENTS(all); i++) {
        g_autofree gchar *klass = g_strconcat(clawt_view_tone_css_class(all[i]),
                                              suffix, NULL);

        if (all[i] == tone)
            lrg_widget_add_class(widget, klass);
        else
            lrg_widget_remove_class(widget, klass);
    }
}

void
clawt_lrg_view_sync(ClawtLrgApp *app)
{
    ClawtViewLease *lease;
    ClawtViewTone tone;
    g_autofree gchar *label = NULL;

    if (chat.view_switch == NULL)
        return;

    lease = view_lease(app);
    tone = clawt_view_lease_tone(lease);
    label = clawt_view_lease_label(lease);

    /* The switch follows the lease, whoever made it; no offer fires. */
    chat.view_syncing = TRUE;
    lrg_checkbox_set_checked(LRG_CHECKBOX(chat.view_switch), lease != NULL);
    chat.view_syncing = FALSE;

    view_tone_classes(chat.editor, tone, "");
    view_tone_classes(chat.view_banner, tone, "-banner");
    if (chat.view_banner_label != NULL && label != NULL)
        lrg_label_set_text(LRG_LABEL(chat.view_banner_label), label);
    lrg_widget_set_visible(chat.view_banner, lease != NULL);

    view_timer_set(app, lease != NULL &&
                        clawt_view_host_is_mine(app->view_host, lease));
    app->dirty = TRUE;
}

static void
on_view_offered(GObject *source, GAsyncResult *result, gpointer data)
{
    ClawtLrgApp *app = data;
    g_autoptr(GError) error = NULL;
    g_autoptr(ClawtViewLease) lease = clawt_view_host_offer_finish(
        CLAWT_VIEW_HOST(source), result, &error);

    if (lease == NULL) {
        g_autofree gchar *message = g_strdup_printf(
            "Remote view did not turn on: %s", error->message);

        clawt_lrg_toast(app, message);
    }
    clawt_lrg_view_sync(app);
}

static void
on_view_switch(LrgCheckbox *toggle, gboolean active, gpointer data)
{
    ClawtLrgApp *app = data;

    if (chat.view_syncing || app->view_host == NULL)
        return;

    if (!active) {
        clawt_view_host_withdraw(app->view_host, view_lease(app));
        return;
    }

    if (room_entry(app) == NULL && chat.session_room == NULL &&
        app->agent_id == NULL) {
        clawt_lrg_view_sync(app);
        return;
    }

    /* Drive is for this offer only: the next one starts from watching. */
    clawt_view_host_offer_async(
        app->view_host,
        room_entry(app) != NULL ? room_entry(app) : chat.session_room,
        room_entry(app) == NULL && chat.session_room == NULL ? app->agent_id
                                                             : NULL,
        clawt_lrg_switch_active(chat.view_drive), NULL, on_view_offered, app);
    lrg_checkbox_set_checked(LRG_CHECKBOX(chat.view_drive), FALSE);
}

static void
on_view_banner_off(LrgButton *button, gpointer data)
{
    ClawtLrgApp *app = data;

    (void)button;
    if (app->view_host != NULL)
        clawt_view_host_withdraw(app->view_host, view_lease(app));
}

static void
on_view_host_changed(ClawtViewHost *host, const gchar *room, gpointer data)
{
    (void)host;
    (void)room;
    clawt_lrg_view_sync(data);
}

void
clawt_lrg_view_attach(ClawtLrgApp *app)
{
    clawt_lrg_view_detach(app);
    if (app->client == NULL)
        return;

    app->view_host = clawt_view_host_new(app->client);
    g_signal_connect(app->view_host, "changed",
                     G_CALLBACK(on_view_host_changed), app);
    clawt_lrg_view_sync(app);
}

void
clawt_lrg_view_detach(ClawtLrgApp *app)
{
    view_timer_set(app, FALSE);
    if (app->view_host != NULL) {
        g_signal_handlers_disconnect_by_data(app->view_host, app);
        g_clear_object(&app->view_host);
    }
}

/* The message with the context line in front, while this client serves. */
static gchar *
view_decorate(ClawtLrgApp *app, const gchar *body)
{
    ClawtViewLease *lease = view_lease(app);

    if (lease == NULL || chat.view_context_line == NULL ||
        !clawt_view_host_is_mine(app->view_host, lease))
        return g_strdup(body);
    return g_strdup_printf("%s\n\n%s", chat.view_context_line, body);
}

static LrgWidget *
build_view_banner(ClawtLrgApp *app)
{
    LrgWidget *row = clawt_lrg_hbox(px(app, 8.0f));

    lrg_container_set_padding(LRG_CONTAINER(row), px(app, 10.0f));
    chat.view_banner_label = clawt_lrg_one_line("", "heading");
    lrg_widget_set_fill_weight(chat.view_banner_label, 1.0f);
    clawt_lrg_add(row, chat.view_banner_label);
    g_object_unref(chat.view_banner_label);
    clawt_lrg_take(row, clawt_lrg_button("Turn off", "danger",
                                         G_CALLBACK(on_view_banner_off), app));
    lrg_widget_set_visible(row, FALSE);
    chat.view_banner = row;
    return row;
}

static void
build_view_controls(ClawtLrgApp *app, LrgWidget *entry_row)
{
    chat.view_switch = clawt_lrg_switch("Remote view", FALSE);
    lrg_widget_set_valign(chat.view_switch, LRG_ALIGN_END);
    g_signal_connect(chat.view_switch, "toggled",
                     G_CALLBACK(on_view_switch), app);
    clawt_lrg_add(entry_row, chat.view_switch);
    g_object_unref(chat.view_switch);

    chat.view_drive = clawt_lrg_switch("Drive", FALSE);
    lrg_widget_set_valign(chat.view_drive, LRG_ALIGN_END);
    clawt_lrg_add(entry_row, chat.view_drive);
    g_object_unref(chat.view_drive);
}

static void
send_text(ClawtLrgApp *app, const gchar *text)
{
    const gchar *target = send_target(app);
    SendJob *job;

    /* a room is somewhere to send to, exactly as an agent is */
    if (target == NULL || text == NULL || *text == '\0')
        return;

    completion_hide();

    /* a command never reaches the agent as prose */
    if (text[0] == '/') {
        g_autofree gchar *command = g_strdup(text);

        lrg_text_editor_set_text(LRG_TEXT_EDITOR(chat.editor), "");
        run_slash_command(app, command);
        return;
    }

    if (chat.sending)
        return;

    chat.sending = TRUE;
    job = g_new0(SendJob, 1);
    job->target = g_strdup(target);
    job->draft_key = g_strdup(chat.key);
    job->fleet = app->fleet;

    /*
     * Only what the box holds is cleared by the reply.  A skill's prompt
     * was never in it, and whatever is there by now was typed since.
     */
    {
        g_autofree gchar *now = editor_text();

        if (g_strcmp0(now, text) == 0)
            job->typed = g_steal_pointer(&now);
    }

    /* While this client serves remote view, what the operator sees. */
    job->body = view_decorate(app, text);
    send_with_attachments(app, job);
}

static void
on_send_clicked(LrgButton *button, gpointer user_data)
{
    g_autofree gchar *text = editor_text();

    send_text(user_data, text);
}

/*
 * Ends what the agent is doing and leaves it running -- deliberately not
 * agent.stop, which takes the agent and its machine down when somebody
 * only wanted a runaway turn to end.
 */
static void
on_stop_turn_clicked(LrgButton *button, gpointer user_data)
{
    ClawtLrgApp *app = user_data;

    if (app->agent_id == NULL)
        return;

    clawt_lrg_request(app, "agent.interrupt",
                      clawt_ipc_payload_new("agent", app->agent_id, NULL),
                      CLAWT_LRG_REQUEST_NONE, on_interrupted,
                      command_job_new(app, app->agent_id, "stop-button", NULL),
                      command_job_free);
}

/* ── Page actions ─────────────────────────────────────────────────── */

static void
on_page_action(GSimpleAction *action, GVariant *parameter, gpointer user_data)
{
    conversation_action(user_data, g_action_get_name(G_ACTION(action)));
}

static void
build_actions(ClawtLrgApp *app, LrgWidget *owner)
{
    static const gchar *const names[] = {
        "copy-text", "copy-markdown", "copy-org",
        "edit-text", "edit-markdown", "edit-org",
        "save-text", "save-markdown", "save-org"
    };
    g_autoptr(GMenu) menu = g_menu_new();
    g_autoptr(GMenu) copy = g_menu_new();
    g_autoptr(GMenu) edit = g_menu_new();
    g_autoptr(GMenu) save = g_menu_new();
    gsize i;

    chat.actions = g_simple_action_group_new();

    for (i = 0; i < G_N_ELEMENTS(names); i++) {
        g_autoptr(GSimpleAction) action = g_simple_action_new(names[i], NULL);

        g_signal_connect(action, "activate", G_CALLBACK(on_page_action), app);
        g_action_map_add_action(G_ACTION_MAP(chat.actions), G_ACTION(action));
    }

    {
        g_autoptr(GSimpleAction) action = g_simple_action_new_stateful(
            "conversation", G_VARIANT_TYPE_STRING, g_variant_new_string(""));

        g_signal_connect(action, "activate",
                         G_CALLBACK(on_conversation_chosen), app);
        g_action_map_add_action(G_ACTION_MAP(chat.actions), G_ACTION(action));
    }

    {
        g_autoptr(GSimpleAction) action = g_simple_action_new_stateful(
            "session", G_VARIANT_TYPE_STRING, g_variant_new_string(""));
        g_autoptr(GSimpleAction) make = g_simple_action_new("session-new",
                                                            NULL);
        g_autoptr(GSimpleAction) rename = g_simple_action_new(
            "session-rename", NULL);
        g_autoptr(GSimpleAction) archive = g_simple_action_new(
            "session-archive", NULL);
        g_autoptr(GSimpleAction) drop = g_simple_action_new("session-delete",
                                                            NULL);
        g_autoptr(GSimpleAction) drop_yes = g_simple_action_new(
            "session-delete-yes", NULL);

        g_object_set_data(G_OBJECT(drop_yes), "confirm", GINT_TO_POINTER(1));
        g_signal_connect(action, "activate",
                         G_CALLBACK(on_session_chosen), app);
        g_signal_connect(make, "activate",
                         G_CALLBACK(on_session_new_action), app);
        g_signal_connect(rename, "activate",
                         G_CALLBACK(on_session_rename_action), app);
        g_signal_connect(archive, "activate",
                         G_CALLBACK(on_session_archive_action), app);
        g_signal_connect(drop, "activate",
                         G_CALLBACK(on_session_delete_action), app);
        g_signal_connect(drop_yes, "activate",
                         G_CALLBACK(on_session_delete_action), app);
        g_action_map_add_action(G_ACTION_MAP(chat.actions), G_ACTION(action));
        g_action_map_add_action(G_ACTION_MAP(chat.actions), G_ACTION(make));
        g_action_map_add_action(G_ACTION_MAP(chat.actions), G_ACTION(rename));
        g_action_map_add_action(G_ACTION_MAP(chat.actions), G_ACTION(archive));
        g_action_map_add_action(G_ACTION_MAP(chat.actions), G_ACTION(drop));
        g_action_map_add_action(G_ACTION_MAP(chat.actions), G_ACTION(drop_yes));
    }

    lrg_widget_insert_action_group(chat.page, "chat",
                                   G_ACTION_GROUP(chat.actions));

    /*
     * Right-clicking the conversation rather than one message: on the
     * scroller, so the empty space under the last message counts -- that
     * is where somebody actually right-clicks.
     */
    g_menu_append(copy, "Copy conversation as text", "chat.copy-text");
    g_menu_append(copy, "Copy conversation as markdown", "chat.copy-markdown");
    g_menu_append(copy, "Copy conversation as org", "chat.copy-org");
    g_menu_append(edit, "Open in $EDITOR as text", "chat.edit-text");
    g_menu_append(edit, "Open in $EDITOR as markdown", "chat.edit-markdown");
    g_menu_append(edit, "Open in $EDITOR as org", "chat.edit-org");
    g_menu_append(save, "Save as text\342\200\246", "chat.save-text");
    g_menu_append(save, "Save as markdown\342\200\246", "chat.save-markdown");
    g_menu_append(save, "Save as org\342\200\246", "chat.save-org");
    g_menu_append_section(menu, NULL, G_MENU_MODEL(copy));
    g_menu_append_section(menu, NULL, G_MENU_MODEL(edit));
    g_menu_append_section(menu, NULL, G_MENU_MODEL(save));

    lrg_widget_set_context_menu(owner, G_MENU_MODEL(menu));
}

/* ── Building ─────────────────────────────────────────────────────── */

static LrgWidget *
build_composer(ClawtLrgApp *app)
{
    LrgWidget *composer = clawt_lrg_vbox(px(app, 6.0f));
    LrgWidget *entry_row = clawt_lrg_hbox(px(app, 8.0f));
    LrgWidget *attach;
    LrgInsets margin = { px(app, CHAT_BODY_INSET), px(app, 6.0f),
                         px(app, CHAT_ROW_MARGIN), px(app, 14.0f) };
    LrgCustomWidget *spinner_dot;

    lrg_widget_set_margin(composer, &margin);

    /*
     * The activity line: a chat that shows nothing between the question
     * and the answer is indistinguishable from a broken one, and a turn
     * can run for minutes.
     */
    chat.activity = clawt_lrg_hbox(px(app, 8.0f));
    lrg_container_set_padding(LRG_CONTAINER(chat.activity), px(app, 6.0f));
    lrg_widget_add_class(chat.activity, "clawt-busy");
    lrg_widget_add_class(chat.activity, "clawt-row");
    spinner_dot = lrg_custom_widget_new();
    lrg_custom_widget_set_preferred_width(spinner_dot, 0.0f);
    lrg_custom_widget_set_paint_box(spinner_dot, FALSE);
    clawt_lrg_take(chat.activity, LRG_WIDGET(spinner_dot));
    chat.activity_label = clawt_lrg_label("", "caption");
    lrg_widget_add_class(chat.activity_label, "muted");
    clawt_lrg_add(chat.activity, chat.activity_label);
    g_object_unref(chat.activity_label);
    lrg_widget_set_visible(chat.activity, FALSE);

    /* A turn that has shown nothing, offered to rescue (lrg-rescue.c). */
    clawt_lrg_take(composer, clawt_lrg_rescue_build(app));

    clawt_lrg_add(composer, chat.activity);
    g_object_unref(chat.activity);

    /* the completion list, on a card above the entry */
    chat.completions = clawt_lrg_vbox(2.0f);
    chat.completion_card = clawt_lrg_card(NULL);
    lrg_container_set_padding(LRG_CONTAINER(chat.completion_card),
                              px(app, 6.0f));
    {
        LrgScrollBox *list_scroll = lrg_scroll_box_new();

        lrg_scroll_box_set_hscroll(list_scroll, FALSE);
        lrg_scroll_box_set_vscroll(list_scroll, TRUE);
        lrg_scroll_box_set_child(list_scroll, chat.completions);
        lrg_widget_set_max_size(LRG_WIDGET(list_scroll), -1.0f,
                                px(app, 240.0f));
        clawt_lrg_take(chat.completion_card, LRG_WIDGET(list_scroll));
    }
    g_object_unref(chat.completions);
    lrg_widget_set_appear(chat.completion_card, LRG_APPEAR_FLY_UP, 0.0f);
    lrg_widget_set_visible(chat.completion_card, FALSE);
    clawt_lrg_add(composer, chat.completion_card);
    g_object_unref(chat.completion_card);

    /* the queued files, hidden until there are some */
    chat.attachments = clawt_lrg_hbox(px(app, 6.0f));
    lrg_widget_set_visible(chat.attachments, FALSE);
    clawt_lrg_add(composer, chat.attachments);
    g_object_unref(chat.attachments);

    /* the entry itself, glass with a rim light */
    chat.editor = clawt_lrg_editor(NULL, NULL);
    lrg_widget_add_class(chat.editor, "clawt-composer");
    lrg_text_editor_set_submit_on_enter(LRG_TEXT_EDITOR(chat.editor), FALSE);
    lrg_text_editor_set_highlight_current_line(LRG_TEXT_EDITOR(chat.editor),
                                               FALSE);
    lrg_text_editor_set_placeholder(
        LRG_TEXT_EDITOR(chat.editor),
        "Message  --  / for commands, Ctrl+G to write it in "
        "$EDITOR");
    lrg_widget_set_min_size(chat.editor, 0.0f, px(app, 64.0f));
    lrg_widget_set_max_size(chat.editor, -1.0f, px(app, 200.0f));
    lrg_widget_set_fill_weight(chat.editor, 1.0f);
    g_object_set_data(G_OBJECT(chat.editor), COMPOSER_MARK,
                      GINT_TO_POINTER(1));
    g_signal_connect(chat.editor, "changed", G_CALLBACK(on_editor_changed),
                     app);
    wrap_editor_keys();
    clawt_lrg_add(entry_row, chat.editor);
    g_object_unref(chat.editor);

    build_view_controls(app, entry_row);

    {
        LrgWidget *files = clawt_lrg_button("Files", "flat",
                                            G_CALLBACK(on_files_clicked),
                                            app);

        lrg_widget_set_valign(files, LRG_ALIGN_END);
        clawt_lrg_take(entry_row, files);
    }

    attach = clawt_lrg_button("Attach", "flat", G_CALLBACK(on_attach_clicked),
                              app);
    lrg_widget_set_valign(attach, LRG_ALIGN_END);
    clawt_lrg_take(entry_row, attach);

    /*
     * Stop, beside Send rather than in the agent's menu: it is about the
     * turn in front of you, and the menu's Stop takes the agent down.
     */
    chat.stop_button = clawt_lrg_button("Stop turn", "danger",
                                        G_CALLBACK(on_stop_turn_clicked),
                                        app);
    lrg_widget_set_valign(chat.stop_button, LRG_ALIGN_END);
    lrg_widget_set_visible(chat.stop_button, FALSE);
    lrg_widget_set_appear(chat.stop_button, LRG_APPEAR_POP, 0.0f);
    clawt_lrg_add(entry_row, chat.stop_button);
    g_object_unref(chat.stop_button);

    chat.send_button = clawt_lrg_button("Send", "primary",
                                        G_CALLBACK(on_send_clicked), app);
    lrg_widget_set_valign(chat.send_button, LRG_ALIGN_END);
    clawt_lrg_add(entry_row, chat.send_button);
    g_object_unref(chat.send_button);

    clawt_lrg_take(composer, build_view_banner(app));
    clawt_lrg_take(composer, entry_row);
    return composer;
}

static LrgWidget *
build(ClawtLrgApp *app)
{
    LrgWidget *page = clawt_lrg_vbox(0.0f);
    LrgOverlay *stage = lrg_overlay_new();
    LrgScrollBox *scroll = lrg_scroll_box_new();
    LrgCustomWidget *follower = lrg_custom_widget_new();
    LrgWidget *column = clawt_lrg_vbox(0.0f);
    LrgWidget *bar = clawt_lrg_hbox(px(app, 8.0f));
    LrgWidget *jump_pill;
    LrgInsets bar_margin = { px(app, 18.0f), px(app, 10.0f), px(app, 18.0f),
                             0.0f };
    LrgInsets jump_margin = { 0.0f, 0.0f, 0.0f, px(app, 14.0f) };

    memset(&chat, 0, sizeof(chat));
    chat.app = app;
    chat.page = page;
    chat.shown = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
    chat.decisions = g_ptr_array_new_with_free_func(
        (GDestroyNotify)clawt_decision_free);
    chat.decision_cards = g_hash_table_new_full(g_str_hash, g_str_equal,
                                                g_free, NULL);
    chat.decision_pressing = g_hash_table_new_full(g_str_hash, g_str_equal,
                                                   g_free, NULL);
    chat.drafts = g_hash_table_new_full(g_str_hash, g_str_equal, g_free,
                                        g_free);
    chat.pending = g_ptr_array_new_with_free_func(pending_file_free);
    chat.rows = g_ptr_array_new_with_free_func(completion_free);
    chat.highlight = -1;
    chat.following = TRUE;
    chat.client_seen = app->client;
    chat.connected_at = g_get_real_time();

    /* which conversation is on screen, when there is more than one */
    lrg_widget_set_margin(bar, &bar_margin);
    clawt_lrg_take(bar, clawt_lrg_label("Conversation", "caption"));
    chat.conversation_button = clawt_lrg_button("Chat", "flat",
                                                G_CALLBACK(conversation_picker),
                                                app);
    lrg_widget_add_class(chat.conversation_button, "clawt-tab");
    clawt_lrg_add(bar, chat.conversation_button);
    g_object_unref(chat.conversation_button);
    lrg_widget_set_visible(bar, FALSE);
    chat.conversation_bar = bar;
    clawt_lrg_take(page, bar);

    {
        LrgWidget *sbar = clawt_lrg_hbox(px(app, 8.0f));

        lrg_widget_set_margin(sbar, &bar_margin);
        clawt_lrg_take(sbar, clawt_lrg_label("Session", "caption"));
        chat.session_button = clawt_lrg_button("Sessions", "flat",
                                               G_CALLBACK(session_picker),
                                               app);
        lrg_widget_add_class(chat.session_button, "clawt-tab");
        clawt_lrg_add(sbar, chat.session_button);
        g_object_unref(chat.session_button);
        lrg_widget_set_visible(sbar, FALSE);
        chat.session_bar = sbar;
        clawt_lrg_take(page, sbar);
    }

    /*
     * The transcript: the hero.  A column bounded by the reader's measure
     * and centred, so a wider window widens the margins rather than the
     * lines; inside a scroller that stays at the window edge, where the
     * wheel and the bar are reachable.
     */
    chat.transcript = clawt_lrg_vbox(0.0f);
    lrg_widget_set_name(chat.transcript, "transcript-column");
    clawt_lrg_add(column, chat.transcript);
    g_object_unref(chat.transcript);

    {
        LrgWidget *bottom = clawt_lrg_vbox(0.0f);

        /* the last turn does not sit against the composer */
        lrg_widget_set_min_size(bottom, 0.0f, px(app, 18.0f));
        clawt_lrg_take(column, bottom);
    }

    lrg_widget_set_halign(column, LRG_ALIGN_CENTER);
    lrg_container_set_padding(LRG_CONTAINER(column), px(app, 8.0f));
    chat.column = column;

    lrg_scroll_box_set_hscroll(scroll, FALSE);
    lrg_scroll_box_set_vscroll(scroll, TRUE);
    lrg_scroll_box_set_kinetic(scroll, TRUE);
    lrg_scroll_box_set_child(scroll, column);
    g_object_unref(column);
    chat.scroll = LRG_WIDGET(scroll);
    clawt_lrg_take(LRG_WIDGET(stage), LRG_WIDGET(scroll));

    /*
     * The pill that says something arrived while you were reading: over
     * the transcript, centred, clear of the composer.  It appears only
     * when a message has arrived while not following -- a control always
     * there while you read carries no information.
     */
    jump_pill = clawt_lrg_button("\342\206\223  New messages", "primary",
                                 G_CALLBACK(on_jump_clicked), app);
    lrg_widget_set_halign(jump_pill, LRG_ALIGN_CENTER);
    lrg_widget_set_valign(jump_pill, LRG_ALIGN_END);
    lrg_widget_set_margin(jump_pill, &jump_margin);
    lrg_widget_set_appear(jump_pill, LRG_APPEAR_FLY_UP, 0.0f);
    lrg_widget_set_visible(jump_pill, FALSE);
    chat.jump = jump_pill;
    clawt_lrg_take(LRG_WIDGET(stage), jump_pill);

    lrg_widget_set_fill_weight(LRG_WIDGET(stage), 1.0f);
    clawt_lrg_take(page, LRG_WIDGET(stage));

    /*
     * The composer follows the transcript's column: the same width, the
     * same padding and the same centring, so the thing you read and the
     * thing you type into are one column -- a full-width entry under a
     * narrow column of text looks like a rendering fault.
     */
    chat.composer = clawt_lrg_vbox(0.0f);
    lrg_widget_set_halign(chat.composer, LRG_ALIGN_CENTER);
    lrg_container_set_padding(LRG_CONTAINER(chat.composer), px(app, 8.0f));
    clawt_lrg_take(chat.composer, build_composer(app));
    clawt_lrg_add(page, chat.composer);
    g_object_unref(chat.composer);

    /* the measuring stick for a measure counted in characters */
    chat.char_probe = clawt_lrg_label("0000000000", NULL);
    lrg_widget_set_visible(chat.char_probe, FALSE);
    clawt_lrg_add(page, chat.char_probe);
    g_object_unref(chat.char_probe);

    /* the follower: draws nothing, ticks with the canvas */
    lrg_custom_widget_set_paint_box(follower, FALSE);
    lrg_custom_widget_set_preferred_width(follower, 0.0f);
    lrg_custom_widget_set_preferred_height(follower, 0.0f);
    g_signal_connect(follower, "step", G_CALLBACK(on_follow_step), app);
    clawt_lrg_take(page, LRG_WIDGET(follower));

    build_actions(app, LRG_WIDGET(scroll));

    /* the first refresh, straight after this, loads the conversation */
    return page;
}

/* ── Refresh and events ───────────────────────────────────────────── */

static void
refresh(ClawtLrgApp *app)
{
    const gchar *key = selected_label(app);

    if (chat.page == NULL)
        return;

    notice_connection(app);

    /* The eye follows the conversation on screen. */
    clawt_lrg_view_sync(app);

    /* The rescue card is about the agent on screen. */
    clawt_lrg_rescue_refresh(app);

    if (!chat.primed || g_strcmp0(key, chat.key) != 0) {
        g_autofree gchar *leaving = editor_text();
        g_autofree gchar *held = NULL;

        /* keep what was being written wherever we are leaving */
        if (chat.key != NULL)
            chat_persist_draft(app, chat.key, leaving);

        chat.primed = TRUE;
        g_free(chat.key);
        chat.key = g_strdup(key);

        /*
         * A different agent opens on its operator conversation; landing
         * in a conversation between two others would be the wrong room
         * under every agent it was shown for.
         */
        g_clear_pointer(&chat.conversation, g_free);
        clear_named_session();

        /* unless --open named one of its peer conversations */
        chat.conversation = g_steal_pointer(&chat.open_peer);
        g_clear_pointer(&chat.room, g_free);
        skill_commands_forget();
        completion_hide();
        g_ptr_array_set_size(chat.pending, 0);
        refresh_attachment_strip(app);

        held = stored_draft(app, key);
        lrg_text_editor_set_text(LRG_TEXT_EDITOR(chat.editor),
                                 held != NULL ? held : "");

        /*
         * Opening a conversation is the only thing that clears its count:
         * not scrolling, not time passing -- a counter that decays on its
         * own is one you stop trusting.  The shell has already set the
         * room to the agent's direct one.
         */
        if (clawt_lrg_unread_clear(app->unread, app->room_id))
            fleet_marks_changed(app);

        load_history(app);
        lrg_canvas_set_focused_widget(app->canvas, chat.editor);
    } else if (chat.open_peer != NULL) {
        /* --open named a peer conversation of the agent already shown */
        g_free(chat.conversation);
        chat.conversation = g_steal_pointer(&chat.open_peer);
        clear_named_session();
        load_history(app);
    } else if (key != NULL && chat.room == NULL &&
               chat.history_inflight == 0) {
        /*
         * A transcript with no room lost its load, and a click on it
         * again is what a person actually tries against a stuck view.
         */
        load_history(app);
    }

    fill_conversation_bar(app);
    sync_selected_activity(app);
    clawt_lrg_app_wake(app);
}

/*
 * A message as it arrived, into the transcript on screen.  Nothing when it
 * is for another room or already there.
 */
static void
draw_live_message(ClawtLrgApp *app, ClawtEvent *event)
{
    const gchar *room = clawt_event_get_subject(event);
    const gchar *from = clawt_event_get_detail(event, "from");
    const gchar *body = clawt_event_get_detail(event, "body");
    const gchar *id = clawt_event_get_detail(event, "id");

    /*
     * Matched on the room and only the room: matching the sender drew an
     * agent's reply to a peer into the operator's chat with it.
     */
    if (chat.transcript != NULL && chat.room != NULL &&
        g_strcmp0(room, chat.room) == 0 &&
        (id == NULL || !g_hash_table_contains(chat.shown, id))) {
        if (id != NULL)
            g_hash_table_add(chat.shown, g_strdup(id));

        /* the rule goes above the first thing not yet seen */
        note_arrival(app);

        /* a change note: one compact row, never a message or a turn */
        if (clawt_event_get_detail(event, "change") != NULL) {
            append_change_note(app, clawt_event_get_detail(event, "change"),
                               body);
            return;
        }

        append_round_marks(app, clawt_event_get_detail_int(event, "round"),
                           NULL, NULL, TRUE);
        /*
         * The event's time is when the daemon routed it: the record's
         * own time, as the history's `ts` is.  This passed 0, so a live
         * message had no time in its header until the room was reopened.
         */
        chat.appending_id = clawt_event_get_detail(event, "id");
        append_message(app, from != NULL ? from : "?",
                       body != NULL ? body : "",
                       clawt_event_get_timestamp(event) / G_USEC_PER_SEC,
                       clawt_event_get_detail(event, "task"), 0, TRUE,
                       clawt_event_get_detail_int(event, "acknowledged") != 0,
                       clawt_event_get_detail_int(event, "merged"),
                       clawt_event_get_detail_int(event, "consult"),
                       clawt_event_get_detail_int(event, "interrupted") != 0,
                       NULL);
        chat.appending_id = NULL;
        append_crosstalk_marks(app,
                               clawt_event_get_detail(event, "crosstalk_room"),
                               clawt_event_get_detail(event, "answer_from"));
        append_waiting_mark(app,
                            clawt_event_get_detail(event, "waiting_on"));
        append_round_marks(app, 0, clawt_event_get_detail(event, "skipped"),
                           clawt_event_get_detail(event, "skip_reason"),
                           FALSE);

        /*
         * The reply is the end of the turn: the indicator drops too, but
         * the message overtakes it often enough to leave a spinner under
         * an answer already there.
         */
        if (clawt_chat_reply_ends_wait(from, app->agent_id))
            set_activity(NULL);

        /*
         * On screen is read: without this the daemon's count climbs for
         * the conversation being watched, and the next client to connect
         * shows it.  Not a peer conversation, which is never counted.
         */
        if (chat.conversation == NULL && g_strcmp0(from, "user") != 0)
            clawt_lrg_mark_room_read(app, chat.room, id);
    }
}

static void
on_message_event(ClawtLrgApp *app, ClawtEvent *event)
{
    const gchar *room = clawt_event_get_subject(event);
    const gchar *from = clawt_event_get_detail(event, "from");
    JsonObject *agent = clawt_lrg_selected_agent(app);
    g_autoptr(GHashTable) rows = NULL;

    hold_arrival(event);

    if (chat.transcript != NULL && chat.room != NULL &&
        g_strcmp0(room, chat.room) == 0) {
        gboolean noted = clawt_event_get_detail(event, "change") != NULL;

        draw_live_message(app, event);

        if (noted)
            return;
    } else if (chat.history_inflight == 0 && chat.conversation == NULL &&
               app->agent_id != NULL && room != NULL &&
               g_strcmp0(room, chat.room) != 0 &&
               g_strcmp0(room, clawt_ipc_payload_string(agent,
                                                        "dm_room")) == 0) {
        /*
         * The daemon says this is the selected agent's own conversation
         * and the transcript's room disagrees: the transcript is what is
         * wrong (a failed or superseded load), and reloading resolves it
         * with this message already in the history.
         */
        load_history(app);
    }

    /*
     * Anything not for the room on screen counts -- against the room,
     * and only for rooms the sidebar draws a row for.
     */
    rows = clawt_lrg_chat_row_rooms(app->agents, app->rooms);

    if (clawt_lrg_unread_note(app->unread, room, chat.room, from,
                              clawt_event_get_detail(event, "change"),
                              clawt_event_get_timestamp(event),
                              chat.connected_at, rows))
        fleet_marks_changed(app);
}

static void
on_typing_event(ClawtLrgApp *app, ClawtEvent *event)
{
    const gchar *agent = clawt_event_get_subject(event);
    const gchar *room = clawt_event_get_detail(event, "room");
    gboolean typing = g_strcmp0(clawt_event_get_detail(event, "typing"),
                                "true") == 0;
    gboolean edge;

    /*
     * A level, re-sent every 25 seconds per room: folded into the set,
     * and only the set's edge redraws the sidebar.
     */
    edge = clawt_lrg_typing_note(app->typing, agent, room, typing);

    if (g_strcmp0(agent, app->agent_id) == 0) {
        /* the steps of the turn that ended here are sealed, not removed */
        if (!typing && chat.room != NULL && g_strcmp0(room, chat.room) == 0)
            steps_seal();

        /*
         * Who it is for when it is not for you: "thinking" under a chat
         * while the agent answers a peer is the lie the sidebar told.
         */
        if (typing && (room == NULL || g_strcmp0(room, chat.room) != 0)) {
            g_autofree gchar *line = clawt_lrg_typing_activity(
                TRUE, clawt_event_get_detail(event, "peer"));

            set_activity(line);
            sync_stop(TRUE);
        } else {
            sync_selected_activity(app);
        }
    }

    if (edge)
        fleet_marks_changed(app);
}

/*
 * session.created, session.changed or session.deleted for the agent on
 * screen.  The bar's cached name is not the list.  Ask for the list,
 * and if the room on screen is no longer in it, go back to the main dm.
 */
static void
on_session_listed(ClawtLrgApp *app, JsonNode *reply, const GError *error,
                  gpointer user_data)
{
    JsonObject *root = clawt_ipc_reply_object(reply);
    JsonArray *sessions = NULL;
    gboolean found = FALSE;
    guint i;

    (void)error;
    (void)user_data;

    if (reply == NULL || app->agent_id == NULL)
        return;

    if (root != NULL && json_object_has_member(root, "sessions"))
        sessions = json_object_get_array_member(root, "sessions");

    if (chat.session_room != NULL) {
        for (i = 0; sessions != NULL &&
             i < json_array_get_length(sessions); i++) {
            JsonObject *one = json_array_get_object_element(sessions, i);
            const gchar *room = clawt_ipc_payload_string(one, "room");
            const gchar *name = clawt_ipc_payload_string(one, "name");

            if (g_strcmp0(room, chat.session_room) != 0)
                continue;

            found = TRUE;

            if (name != NULL && g_strcmp0(name, chat.session_name) != 0) {
                g_free(chat.session_name);
                chat.session_name = g_strdup(name);
            }
        }

        if (!found) {
            leave_session(app);
            return;
        }
    }

    fill_session_bar(app);
}

static void
on_session_event(ClawtLrgApp *app, ClawtEvent *event)
{
    g_autofree gchar *agent = NULL;
    const gchar *subject = clawt_event_get_subject(event);

    if (app->agent_id == NULL)
        return;

    if (!clawt_session_parse(subject, &agent, NULL))
        return;

    if (g_strcmp0(agent, app->agent_id) != 0)
        return;

    clawt_lrg_request(app, "session.list",
                      clawt_ipc_payload_new("agent", app->agent_id, NULL),
                      CLAWT_LRG_GUARDED, on_session_listed, NULL, NULL);
}

static void
on_event(ClawtLrgApp *app, ClawtEvent *event)
{
    const gchar *kind = clawt_event_get_kind(event);

    if (kind == NULL)
        return;

    /*
     * A conversation read anywhere -- here, another client, the CLI --
     * takes the daemon's count.  Before the page check, because the
     * sidebar's pills are drawn whether or not the chat was ever built.
     */
    if (g_strcmp0(kind, "room.read") == 0) {
        if (clawt_lrg_unread_apply_read(
                app->unread, clawt_event_get_subject(event),
                clawt_event_get_detail_int(event, "unread")))
            fleet_marks_changed(app);
        return;
    }

    /*
     * Before the page is built there is no transcript to draw into, but
     * the window's unread counts and typing levels are kept here all the
     * same -- so only those two run.
     */
    if (chat.page == NULL) {
        if (g_strcmp0(kind, "agent.typing") == 0 &&
            clawt_lrg_typing_note(app->typing, clawt_event_get_subject(event),
                                  clawt_event_get_detail(event, "room"),
                                  g_strcmp0(clawt_event_get_detail(event,
                                                                   "typing"),
                                            "true") == 0))
            fleet_marks_changed(app);

        return;
    }

    notice_connection(app);

    if (g_strcmp0(kind, "message") == 0) {
        on_message_event(app, event);
        return;
    }

    if (g_strcmp0(kind, "agent.typing") == 0) {
        on_typing_event(app, event);
        return;
    }

    /* A silent turn offered to rescue, or no longer silent. */
    if (g_str_has_prefix(kind, "turn.no_reply")) {
        if (app->agent_id != NULL &&
            g_strcmp0(clawt_event_get_subject(event), app->agent_id) == 0)
            clawt_lrg_rescue_refresh(app);
        return;
    }

    if (g_strcmp0(kind, "turn.step") == 0) {
        g_autoptr(ClawtTurnStep) step = clawt_turn_step_new_from_event(event);

        /*
         * Only the conversation on screen: an agent can be mid-turn in
         * three rooms at once, and a peer exchange's tool calls under the
         * operator's chat would read as work nobody asked for.
         */
        hold_arrival(event);

        if (step != NULL && chat.room != NULL &&
            g_strcmp0(clawt_turn_step_get_room_id(step), chat.room) == 0)
            steps_add_live(app, step);

        return;
    }

    /*
     * A message in the room on screen was steered into the turn already
     * running: redrawn, so it carries the mark.
     */
    /* A reaction put on or taken back in the room on screen (0.83.0). */
    if (g_strcmp0(kind, "message.reaction") == 0) {
        if (chat.room != NULL &&
            g_strcmp0(clawt_event_get_detail(event, "room"), chat.room) == 0)
            load_history(app);
        return;
    }

    if (g_strcmp0(kind, "turn.steered") == 0) {
        if (chat.room != NULL &&
            g_strcmp0(clawt_event_get_detail(event, "room"), chat.room) == 0)
            load_history(app);
        return;
    }

    if (g_strcmp0(kind, "message.refused") == 0) {
        const gchar *from = clawt_event_get_detail(event, "from");
        const gchar *to = clawt_event_get_detail(event, "to");
        const gchar *reason = clawt_event_get_detail(event, "reason");
        g_autofree gchar *said = g_strdup_printf(
            "%s to %s was stopped: %s", from != NULL ? from : "?",
            to != NULL ? to : "?", reason != NULL ? reason : "a limit");

        /*
         * Invisible otherwise: two agents just stop, and the conversation
         * appears to trail off for no reason.  The alerts drawer records
         * every one (lrg-alerts.c), where it can be found an hour later;
         * the transcript says it too when it is about the one on screen.
         */
        if (chat.room != NULL &&
            g_strcmp0(clawt_event_get_subject(event), chat.room) == 0)
            append_local(app, said);

        return;
    }

    /*
     * State describing a process is cleared when the process ends, all
     * of it: a stopped agent's turns all ended, whatever frames arrived.
     */
    if (g_strcmp0(kind, "agent.state") == 0) {
        const gchar *state = clawt_event_get_detail(event, "state");

        if (g_strcmp0(state, "running") != 0 &&
            clawt_lrg_typing_forget(app->typing,
                                    clawt_event_get_subject(event)))
            fleet_marks_changed(app);

        if (g_strcmp0(clawt_event_get_subject(event), app->agent_id) == 0)
            sync_selected_activity(app);

        return;
    }

    /* the inline view of a decision asked from the room on screen */
    if (g_str_has_prefix(kind, "decision.")) {
        on_decision_event(app, event);
        return;
    }

    /* a skill enabled or removed changes what "/" offers */
    if (g_str_has_prefix(kind, "skill."))
        skill_commands_forget();

    /* a peer conversation may have begun: the picker gains an entry */
    if (g_str_has_prefix(kind, "room."))
        fill_conversation_bar(app);

    if (g_str_has_prefix(kind, "session."))
        on_session_event(app, event);
}

static const ClawtLrgPage page_impl = {
    CLAWT_PAGE_CHAT, build, refresh, on_event
};

void
clawt_lrg_chat_open_conversation(ClawtLrgApp *app, const gchar *peer)
{
    (void)app;

    /*
     * Held, not applied: the agent is selected after this, and the
     * page's refresh -- which clears the conversation whenever the
     * agent changes -- is what takes it, so the two cannot race.
     */
    g_free(chat.open_peer);
    chat.open_peer = g_strdup(peer);
}

const ClawtLrgPage *
clawt_lrg_chat_page(void)
{
    return &page_impl;
}
