/*
 * lrg-sidebar.c - The fleet sidebar
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * The fleet as the daemon groups it, the unread counts beside it, the
 * drag that reorders it and the menu a right-click opens -- the libregnum
 * half of clients/gtk/gtk-sidebar.c.  What the rows *say* and the order
 * they come in are decided in lrg-chat-model.c; this file draws that and
 * wires the gestures.
 *
 * It reads app->agents and app->rooms, which the shell keeps current, and
 * asks for team.list itself: the agent listing names a team by id and
 * nothing more.
 */

#include "clawt-lrg.h"
#include "clawt-lrg-chat-model.h"

#include <string.h>

/* The drag payload type: "a:<agent>" or "r:<room>". */
#define ROW_DRAG_TYPE "application/x-clawtilla-fleet-row"

typedef struct {
    ClawtLrgApp *app;
    LrgWidget   *root;
    LrgWidget   *subtitle;     /* which daemon, under the brand */
    LrgWidget   *list;         /* the rows, rebuilt on every refresh */
    JsonNode    *teams;        /* team.list, kept for the menus */
    gchar       *teams_text;   /* its serialisation, to skip no-op redraws */
    GHashTable  *collapsed;    /* folded team ids, and "fleet:ALIAS" */
    GHashTable  *fed_terms;    /* linked-fleet chips switched on (0.67.0) */
    GHashTable  *seen;         /* tokens drawn last time, for entrances */
    GPtrArray   *entries;      /* what the list was built from */
    gboolean     teams_asked;
    ClawtPage    page_seen;    /* for the Chat tab's badge */
    ClawtRosterTicker *ticker; /* the waiting dots, one for every row */
} Sidebar;

static Sidebar sidebar;

static void rebuild(ClawtLrgApp *app);

/* ── A row that can be clicked ────────────────────────────────────── */

/*
 * libregnum's boxes take no clicks of their own, so a clickable row is a
 * surface holding the content and, over it, an invisible custom widget
 * that turns a press-and-release inside it into a click.  The surface is
 * what carries clawt-row: the pointer is over the catcher, which makes
 * the surface an ancestor on the hover path, so the row's hover look
 * still applies.  A right press is left unhandled on purpose, so it
 * bubbles to the surface's context menu.
 */
typedef void (*RowClicked)(ClawtLrgApp *app, gpointer user_data);

typedef struct {
    ClawtLrgApp    *app;
    RowClicked      func;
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

    /*
     * A release inside is the click; outside is somebody changing their
     * mind -- and how a drag that started here ends, since the canvas
     * hands the press back far outside every widget when it begins.
     */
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
clickable_new(ClawtLrgApp *app, LrgWidget *content, RowClicked func,
              gpointer user_data, GDestroyNotify destroy)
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
    lrg_widget_add_class(LRG_WIDGET(surface), "clawt-row");

    /* the content keeps its layout and loses the class to the surface */
    lrg_widget_remove_class(content, "clawt-row");
    clawt_lrg_take(LRG_WIDGET(surface), content);

    lrg_custom_widget_set_paint_box(catcher, FALSE);
    g_signal_connect_data(catcher, "event", G_CALLBACK(on_catcher_event),
                          clicker,
                          (GClosureNotify)(void (*)(void))clicker_free, 0);
    clawt_lrg_take(LRG_WIDGET(surface), LRG_WIDGET(catcher));

    /* for anything in the row that wants the pointer too: a face */
    g_object_set_data(G_OBJECT(surface), "clawt-catcher", catcher);

    return LRG_WIDGET(surface);
}

/* ── Unread, as the sidebar draws it ──────────────────────────────── */

/*
 * The filled pill: filled means "for you", where every other mark in the
 * row is a coloured caption about the agent.  No 99+ cap -- at caption
 * size "99+" is wider than the number it would replace.
 */
static LrgWidget *
unread_pill(guint count)
{
    g_autofree gchar *text = g_strdup_printf("%u", count);
    LrgPanel *pill = lrg_panel_new();
    LrgWidget *label = clawt_lrg_label(text, "caption");
    LrgInsets padding = { 8.0f, 2.0f, 8.0f, 2.0f };

    lrg_panel_set_fill_children(pill, TRUE);
    lrg_panel_set_elevation(pill, 0);
    lrg_container_set_padding(LRG_CONTAINER(pill), 0.0f);
    lrg_widget_add_class(LRG_WIDGET(pill), "clawt-unread");
    lrg_widget_add_class(label, "clawt-unread");
    lrg_widget_set_margin(label, &padding);
    lrg_widget_set_valign(LRG_WIDGET(pill), LRG_ALIGN_CENTER);
    lrg_widget_set_name(LRG_WIDGET(pill), "unread-badge");
    clawt_lrg_take(LRG_WIDGET(pill), label);

    /* a new count arrives with a pop, so it is seen */
    lrg_widget_set_appear(LRG_WIDGET(pill), LRG_APPEAR_POP, 0.0f);

    return LRG_WIDGET(pill);
}

/*
 * The Chat tab's number, and the island's.  Kept in step with what the
 * sidebar can still draw: a count against a room with no row could only
 * ever climb.
 */
static void
update_unread_total(ClawtLrgApp *app)
{
    g_autoptr(GHashTable) rows = NULL;
    guint unread_total;

    if (app->agents != NULL || app->rooms != NULL) {
        rows = clawt_lrg_chat_row_rooms(app->agents, app->rooms);
        clawt_lrg_unread_prune(app->unread, rows);
    }

    unread_total = clawt_lrg_unread_badge(app->unread, app->muted,
                                          app->page == CLAWT_PAGE_CHAT);
    sidebar.page_seen = app->page;
    clawt_lrg_set_page_badge(app, CLAWT_PAGE_CHAT, unread_total, "info");

    /*
     * The sidebar is built before the header that holds the island, and
     * the island's update writes into it unconditionally.
     */
    if (app->island_widget != NULL)
        clawt_lrg_update_island(app);
}

/*
 * Ticks with the canvas.  The badge is hidden while the chat is showing
 * and nothing tells the sidebar when the page changes, so it notices.
 */
static gboolean
on_ticker_step(LrgCustomWidget *widget, gfloat dt, gpointer user_data)
{
    ClawtLrgApp *app = user_data;

    if (app->page != sidebar.page_seen)
        update_unread_total(app);

    return FALSE;
}

/* ── The waiting mark (#198 #306) ─────────────────────────────────── */

/* One frame on: the label shows it, and nothing else happens here. */
static void
on_dots_tick(ClawtRosterTicker *ticker, guint frame, gpointer user_data)
{
    lrg_label_set_text(LRG_LABEL(user_data), clawt_roster_dots_frame(frame));
}

/*
 * The dots: a label wide enough for "....", so a row does not shift as
 * they grow, following the sidebar's one ticker for as long as the label
 * lives.  Bold dots for waiting, the shimmer for a turn: movement either
 * way, and two kinds of it, so neither leans on a colour.
 */
static LrgWidget *
waiting_dots_new(ClawtLrgApp *app, const gchar *name)
{
    LrgWidget *label = clawt_lrg_label(
        clawt_roster_ticker_get_text(sidebar.ticker), "heading");

    lrg_widget_set_name(label, name);
    lrg_widget_add_class(label, "clawt-waiting-dots");
    lrg_widget_set_min_size(label,
                            (gfloat)CLAWT_ROSTER_DOTS_WIDTH * 8.0f *
                                (gfloat)app->scale,
                            0.0f);
    lrg_widget_set_valign(label, LRG_ALIGN_CENTER);
    g_signal_connect_object(sidebar.ticker, "tick", G_CALLBACK(on_dots_tick),
                            label, 0);

    return label;
}

/* ── Lifecycle verbs ──────────────────────────────────────────────── */

typedef struct {
    gchar *agent_id;
    gchar *verb;
} AgentJob;

static AgentJob *
agent_job_new(const gchar *agent_id, const gchar *verb)
{
    AgentJob *job = g_new0(AgentJob, 1);

    job->agent_id = g_strdup(agent_id);
    job->verb = g_strdup(verb);
    return job;
}

static void
agent_job_free(gpointer data)
{
    AgentJob *job = data;

    g_free(job->agent_id);
    g_free(job->verb);
    g_free(job);
}

/*
 * Refreshed whether or not it worked: a start that fails still moves the
 * agent to ERROR, and a sidebar saying "stopped" beside a toast saying
 * why it could not start is two answers on screen at once.
 */
static void
on_lifecycle_reply(ClawtLrgApp *app, JsonNode *reply, const GError *error,
                   gpointer user_data)
{
    AgentJob *job = user_data;

    /* a stopped agent's turns all ended, however the frames went */
    if (reply != NULL && g_strcmp0(job->verb, "start") != 0)
        clawt_lrg_typing_forget(app->typing, job->agent_id);

    clawt_lrg_refresh_fleet(app);

    if (g_strcmp0(job->agent_id, app->agent_id) == 0)
        clawt_lrg_show_page(app, app->page);
}

static void
on_interrupt_reply(ClawtLrgApp *app, JsonNode *reply, const GError *error,
                   gpointer user_data)
{
    AgentJob *job = user_data;
    g_autofree gchar *said = NULL;

    if (reply == NULL)
        return;

    /* the turn was taken out from under the code that lowers the flag */
    clawt_lrg_typing_forget(app->typing, job->agent_id);
    said = clawt_lrg_chat_interrupt_text(job->agent_id, reply);
    clawt_lrg_toast(app, said);
    clawt_lrg_refresh_fleet(app);
}

/* ── Delete, asked twice ──────────────────────────────────────────── */

typedef struct {
    gchar     *agent_id;
    LrgWidget *remove_computer;   /* nullable: none to remove */
    LrgWidget *remove_files;
} DeleteAsk;

static void
delete_ask_free(gpointer data)
{
    DeleteAsk *ask = data;

    g_free(ask->agent_id);
    g_clear_object(&ask->remove_computer);
    g_clear_object(&ask->remove_files);
    g_free(ask);
}

static void
on_removed(ClawtLrgApp *app, JsonNode *reply, const GError *error,
           gpointer user_data)
{
    const gchar *agent_id = user_data;
    g_autofree gchar *said = NULL;

    if (reply == NULL)
        return;

    said = clawt_lrg_removed_text(agent_id, reply);
    clawt_lrg_toast(app, said);
    g_hash_table_remove(app->typing, agent_id);

    /* nothing on screen may go on describing an agent that is gone */
    if (g_strcmp0(app->agent_id, agent_id) == 0)
        clawt_lrg_select_agent(app, NULL);

    clawt_lrg_refresh_fleet(app);
}

static gboolean
on_delete_confirmed_twice(ClawtLrgApp *app, LrgDialog *dialog, gint response,
                          gpointer user_data)
{
    DeleteAsk *ask = user_data;
    gboolean with_computer = ask->remove_computer != NULL &&
                             clawt_lrg_switch_active(ask->remove_computer);
    gboolean purge = clawt_lrg_switch_active(ask->remove_files);

    clawt_lrg_request(app, "agent.remove",
                      clawt_ipc_payload_new(
                          "agent", ask->agent_id,
                          "remove_computer", with_computer ? "true" : NULL,
                          "remove_files", purge ? "true" : NULL, NULL),
                      CLAWT_LRG_REQUEST_NONE, on_removed,
                      g_strdup(ask->agent_id), g_free);
    return TRUE;
}

static void
on_delete_confirmed_once(ClawtLrgApp *app, gpointer user_data)
{
    const gchar *agent_id = user_data;
    JsonObject *agent = clawt_lrg_find_agent(app, agent_id);
    const gchar *computer = clawt_ipc_payload_string(agent, "computer");
    DeleteAsk *ask = g_new0(DeleteAsk, 1);
    LrgWidget *content = clawt_lrg_vbox(10.0f);

    ask->agent_id = g_strdup(agent_id);

    /*
     * The container or VM is a separate decision, off by default: it may
     * hold work that was never anywhere else.  Removing the agent used to
     * leave it running under a name derived from an agent that no longer
     * existed.
     */
    if (g_strcmp0(computer, "container") == 0 ||
        g_strcmp0(computer, "vm") == 0) {
        g_autofree gchar *label = g_strdup_printf(
            "Also delete its %s, clawt-%s",
            g_strcmp0(computer, "vm") == 0 ? "virtual machine" : "container",
            agent_id);

        ask->remove_computer = clawt_lrg_switch(label, FALSE);
        clawt_lrg_add(content, ask->remove_computer);
    }

    /* and the files, the half with no undo, worded without euphemism */
    ask->remove_files = clawt_lrg_switch(
        "Also delete everything it owns: its persona, notes, mailbox, "
        "memories, transcripts and credentials", FALSE);
    clawt_lrg_add(content, ask->remove_files);

    g_object_unref(clawt_lrg_dialog(app, "ARE YOU REALLY SURE!?",
                     "This removes the agent from the fleet and stops it if "
                     "it is running.\n\nIts mailbox and transcripts stay on "
                     "disk -- removing an agent is reversible, deleting its "
                     "history is not.",
                     content, "Delete it for good", TRUE,
                     on_delete_confirmed_twice, ask, delete_ask_free));
    g_object_unref(content);
}

static void
ask_delete(ClawtLrgApp *app, const gchar *agent_id)
{
    g_autofree gchar *body = g_strdup_printf("Delete %s?", agent_id);

    /*
     * Twice, the second louder: removing an agent takes its process and
     * its place in every room, and one click between browsing and gone
     * is too few.
     */
    clawt_lrg_confirm(app, "Are you sure?", body, "Delete", TRUE,
                      on_delete_confirmed_once, g_strdup(agent_id), g_free);
}

/* ── The machine's own verbs ──────────────────────────────────────── */

static void
on_power_reply(ClawtLrgApp *app, JsonNode *reply, const GError *error,
               gpointer user_data)
{
    AgentJob *job = user_data;

    if (reply != NULL) {
        g_autofree gchar *said = clawt_lrg_power_text(job->agent_id, reply);

        clawt_lrg_toast(app, said);
    }

    /* a stop that failed may still have left the machine somewhere new */
    clawt_lrg_refresh_fleet(app);

    if (g_strcmp0(job->agent_id, app->agent_id) == 0)
        clawt_lrg_show_page(app, app->page);
}

/*
 * `remove` as a JSON boolean: the daemon refuses a stop that destroys the
 * machine unless told to go ahead, and the string "true" would arrive as
 * the boolean only through the lenient reader.  Sent because the asking
 * has already happened by the time this runs.
 */
static JsonNode *
power_payload(const gchar *agent_id)
{
    g_autoptr(JsonBuilder) builder = json_builder_new();

    json_builder_begin_object(builder);
    json_builder_set_member_name(builder, "agent");
    json_builder_add_string_value(builder, agent_id);
    json_builder_set_member_name(builder, "remove");
    json_builder_add_boolean_value(builder, TRUE);
    json_builder_end_object(builder);

    return json_builder_get_root(builder);
}

static void
send_power(ClawtLrgApp *app, gpointer user_data)
{
    AgentJob *job = user_data;
    AgentJob *copy = agent_job_new(job->agent_id, job->verb);

    /*
     * Spelled out per verb: a kind built with g_strconcat() is invisible
     * to `make parity`.
     */
    if (g_strcmp0(job->verb, "start") == 0)
        clawt_lrg_request(app, "computer.start", power_payload(job->agent_id),
                          CLAWT_LRG_REQUEST_NONE, on_power_reply, copy,
                          agent_job_free);
    else if (g_strcmp0(job->verb, "stop") == 0)
        clawt_lrg_request(app, "computer.stop", power_payload(job->agent_id),
                          CLAWT_LRG_REQUEST_NONE, on_power_reply, copy,
                          agent_job_free);
    else
        clawt_lrg_request(app, "computer.restart",
                          power_payload(job->agent_id),
                          CLAWT_LRG_REQUEST_NONE, on_power_reply, copy,
                          agent_job_free);
}

static void
power_machine(ClawtLrgApp *app, const gchar *agent_id, const gchar *verb)
{
    JsonObject *agent = clawt_lrg_find_agent(app, agent_id);
    AgentJob *job = agent_job_new(agent_id, verb);

    /*
     * A container that does not survive a stop makes Stop mean
     * stop-and-delete, which nobody reads it as -- so it is asked.  The
     * daemon refuses it too without the flag; the fence protects clients
     * that do not know to ask, the question stops the fence being an
     * error message to decode.
     */
    if (g_strcmp0(verb, "start") != 0 &&
        clawt_ipc_payload_boolean(agent, "computer_stop_removes", FALSE)) {
        g_autofree gchar *title = clawt_lrg_power_confirm_title(verb);
        g_autofree gchar *body = clawt_lrg_power_confirm_body(agent_id);

        clawt_lrg_confirm(app, title, body,
                          g_strcmp0(verb, "stop") == 0 ? "Stop" : "Restart",
                          TRUE, send_power, job, agent_job_free);
        return;
    }

    send_power(app, job);
    agent_job_free(job);
}

void
clawt_lrg_agent_action(ClawtLrgApp *app, const gchar *agent_id,
                       const gchar *kind)
{
    g_return_if_fail(app != NULL);

    if (agent_id == NULL || kind == NULL)
        return;

    /*
     * Each kind written out as its own literal, so `make parity` sees
     * every frame this sends; the inspector's buttons and the sidebar's
     * menu both come through here.
     */
    if (g_strcmp0(kind, "agent.start") == 0)
        clawt_lrg_request(app, "agent.start",
                          clawt_ipc_payload_new("agent", agent_id, NULL),
                          CLAWT_LRG_REQUEST_NONE, on_lifecycle_reply,
                          agent_job_new(agent_id, "start"), agent_job_free);
    else if (g_strcmp0(kind, "agent.stop") == 0)
        clawt_lrg_request(app, "agent.stop",
                          clawt_ipc_payload_new("agent", agent_id, NULL),
                          CLAWT_LRG_REQUEST_NONE, on_lifecycle_reply,
                          agent_job_new(agent_id, "stop"), agent_job_free);
    else if (g_strcmp0(kind, "agent.restart") == 0)
        clawt_lrg_request(app, "agent.restart",
                          clawt_ipc_payload_new("agent", agent_id, NULL),
                          CLAWT_LRG_REQUEST_NONE, on_lifecycle_reply,
                          agent_job_new(agent_id, "restart"), agent_job_free);
    else if (g_strcmp0(kind, "agent.interrupt") == 0)
        clawt_lrg_request(app, "agent.interrupt",
                          clawt_ipc_payload_new("agent", agent_id, NULL),
                          CLAWT_LRG_REQUEST_NONE, on_interrupt_reply,
                          agent_job_new(agent_id, "interrupt"),
                          agent_job_free);
    else if (g_strcmp0(kind, "agent.remove") == 0 ||
             g_strcmp0(kind, "delete") == 0)
        ask_delete(app, agent_id);
    else if (g_strcmp0(kind, "computer.start") == 0)
        power_machine(app, agent_id, "start");
    else if (g_strcmp0(kind, "computer.stop") == 0)
        power_machine(app, agent_id, "stop");
    else if (g_strcmp0(kind, "computer.restart") == 0)
        power_machine(app, agent_id, "restart");
    else
        g_warning("clawt_lrg_agent_action: no such action %s", kind);
}

/* ── Moving things between teams ──────────────────────────────────── */

/*
 * A team change and then, maybe, a reorder.  The team first because it
 * is the coarser of the two: an agent in the right team at the wrong
 * position is a better failure than the reverse.  The reorder is sent
 * only after the team was accepted, so a refusal leaves the arrangement
 * untouched instead of half applied.
 */
typedef struct {
    gchar    *who;          /* agent or room id */
    gboolean  is_room;
    gchar    *team;
    gchar    *team_label;
    gchar    *then_order;   /* nullable: a fleet.reorder to send after */
} MoveJob;

static void
move_job_free(gpointer data)
{
    MoveJob *job = data;

    g_free(job->who);
    g_free(job->team);
    g_free(job->team_label);
    g_free(job->then_order);
    g_free(job);
}

static void
on_reordered(ClawtLrgApp *app, JsonNode *reply, const GError *error,
             gpointer user_data)
{
    clawt_lrg_refresh_fleet(app);
}

static void
send_reorder(ClawtLrgApp *app, const gchar *order)
{
    /*
     * The whole list rather than "move this one here": the daemon numbers
     * them from what it is given, so one frame describes the arrangement
     * completely and a stale view cannot produce a half-applied reorder.
     */
    clawt_lrg_request(app, "fleet.reorder",
                      clawt_ipc_payload_new("entries", order, NULL),
                      CLAWT_LRG_REQUEST_NONE, on_reordered, NULL, NULL);
}

static void
on_moved(ClawtLrgApp *app, JsonNode *reply, const GError *error,
         gpointer user_data)
{
    MoveJob *job = user_data;
    g_autofree gchar *said = NULL;

    if (reply == NULL) {
        clawt_lrg_refresh_fleet(app);
        return;
    }

    said = clawt_lrg_moved_text(job->who, job->team, job->team_label);
    clawt_lrg_toast(app, said);

    if (job->then_order != NULL)
        send_reorder(app, job->then_order);
    else
        clawt_lrg_refresh_fleet(app);
}

static void
move_to_team(ClawtLrgApp *app, const gchar *who, gboolean is_room,
             const gchar *team, const gchar *team_label,
             const gchar *then_order)
{
    MoveJob *job = g_new0(MoveJob, 1);

    job->who = g_strdup(who);
    job->is_room = is_room;
    job->team = g_strdup(team != NULL ? team : "");
    job->team_label = g_strdup(team_label);
    job->then_order = g_strdup(then_order);

    /*
     * A room's team is presentation and nothing else: it changes neither
     * who is in the room nor who a message reaches.
     */
    if (is_room)
        clawt_lrg_request(app, "room.set",
                          clawt_ipc_payload_new("room", who,
                                                "team", job->team, NULL),
                          CLAWT_LRG_REQUEST_NONE, on_moved, job,
                          move_job_free);
    else
        clawt_lrg_request(app, "agent.set",
                          clawt_ipc_payload_new("agent", who, "key", "team",
                                                "value", job->team, NULL),
                          CLAWT_LRG_REQUEST_NONE, on_moved, job,
                          move_job_free);
}

/* ── Drag and drop ────────────────────────────────────────────────── */

/*
 * The token travels, never the widget: a refresh can rebuild every row
 * mid-drag, and an id survives that where a pointer does not.
 */
static LrgDragPayload *
on_drag_prepare(LrgDragSource *source, gfloat x, gfloat y, gpointer user_data)
{
    const gchar *token = user_data;
    LrgDragPayload *payload = lrg_drag_payload_new_string(
        ROW_DRAG_TYPE, token, LRG_DRAG_ACTION_MOVE);

    lrg_drag_payload_set_label(payload, token + 2);
    return payload;
}

static void
on_drag_begin(LrgDragSource *source, LrgDragPayload *payload,
              gpointer user_data)
{
    /* faded, so it is obvious which row is in flight */
    lrg_widget_set_opacity(user_data, 0.4f);
}

static void
on_drag_end(LrgDragSource *source, LrgDragPayload *payload, gboolean dropped,
            LrgDragAction action, gpointer user_data)
{
    lrg_widget_set_opacity(user_data, 1.0f);
}

/*
 * Dropping on a team's heading puts the row on that team -- the team
 * only; a heading names a group, not a position, and the group may be
 * folded with nothing on screen to show where it went.
 */
static gboolean
on_header_drop(LrgDropTarget *target, LrgDragPayload *payload, gfloat x,
               gfloat y, gpointer user_data)
{
    ClawtLrgApp *app = sidebar.app;
    LrgWidget *header = user_data;
    const gchar *token = lrg_drag_payload_get_string(payload);
    const gchar *team = g_object_get_data(G_OBJECT(header), "clawt-team");
    const gchar *label = g_object_get_data(G_OBJECT(header),
                                           "clawt-team-label");
    const gchar *was;

    if (token == NULL || team == NULL || strlen(token) < 3)
        return FALSE;

    /*
     * Already there: accepted, not refused -- the chip sliding back reads
     * as "that did not work", and it did; there was nothing to do.
     */
    was = clawt_lrg_entry_team_of(sidebar.entries, token);

    if (g_strcmp0(was != NULL ? was : "", team) == 0)
        return TRUE;

    move_to_team(app, token + 2, g_str_has_prefix(token, "r:"), team, label,
                 NULL);
    return TRUE;
}

static gboolean
on_row_drop(LrgDropTarget *target, LrgDragPayload *payload, gfloat x,
            gfloat y, gpointer user_data)
{
    ClawtLrgApp *app = sidebar.app;
    LrgWidget *onto = user_data;
    const gchar *token = lrg_drag_payload_get_string(payload);
    const gchar *onto_token = g_object_get_data(G_OBJECT(onto), "clawt-token");
    const gchar *onto_team = g_object_get_data(G_OBJECT(onto), "clawt-team");
    const gchar *from_team;
    g_autofree gchar *order = NULL;
    gboolean after;

    if (token == NULL || onto_token == NULL || strlen(token) < 3)
        return FALSE;

    /*
     * Above or below, by which half was dropped on -- without it a row
     * could never be placed last.
     */
    after = y > lrg_widget_get_world_y(onto) +
                lrg_widget_get_height(onto) / 2.0f;

    order = clawt_lrg_reorder_entries(sidebar.entries, token, onto_token,
                                      after);

    if (order == NULL)
        return FALSE;

    /*
     * Dropped among another team's rows, so it joins that team: the
     * daemon returns the fleet grouped, and a reorder alone would be
     * sorted straight back under its own heading -- a drop that visibly
     * worked and then reverted.
     */
    from_team = clawt_lrg_entry_team_of(sidebar.entries, token);

    if (g_strcmp0(from_team != NULL ? from_team : "",
                  onto_team != NULL ? onto_team : "") != 0) {
        move_to_team(app, token + 2, g_str_has_prefix(token, "r:"),
                     onto_team,
                     clawt_lrg_team_name(sidebar.teams, onto_team), order);
        return TRUE;
    }

    send_reorder(app, order);
    return TRUE;
}

static void
make_draggable(LrgWidget *row, const gchar *token)
{
    static const gchar *const types[] = { ROW_DRAG_TYPE, NULL };
    LrgDragSource *source = lrg_drag_source_new();
    LrgDropTarget *target = lrg_drop_target_new(types, LRG_DRAG_ACTION_MOVE);

    /* both halves on every row: anything picked up, anything dropped on */
    g_object_set_data_full(G_OBJECT(row), "clawt-token", g_strdup(token),
                           g_free);
    g_signal_connect_data(source, "prepare", G_CALLBACK(on_drag_prepare),
                          g_strdup(token),
                          (GClosureNotify)(void (*)(void))g_free, 0);
    g_signal_connect(source, "drag-begin", G_CALLBACK(on_drag_begin), row);
    g_signal_connect(source, "drag-end", G_CALLBACK(on_drag_end), row);
    lrg_widget_add_drag_source(row, source);

    g_signal_connect(target, "drop", G_CALLBACK(on_row_drop), row);
    lrg_widget_add_drop_target(row, target);
}

/* ── The context menu ─────────────────────────────────────────────── */

/*
 * One action group per row, holding the row's agent: the menu acts on
 * what was right-clicked, whatever happens to be selected, and a refresh
 * rebuilding the sidebar under an open menu cannot redirect it.
 */
typedef struct {
    ClawtLrgApp *app;
    gchar       *agent_id;
    gchar       *dm_room;    /* the operator's conversation with it */
    gboolean     muted;      /* when the menu was built */
} MenuTarget;

static void
menu_target_free(gpointer data)
{
    MenuTarget *target = data;

    g_free(target->agent_id);
    g_free(target->dm_room);
    g_free(target);
}

/*
 * "Mark as read" and "Mark all as read": the conversation's count, or
 * every count, cleared for every client through `room.read`.
 */
static void
on_menu_read(GSimpleAction *action, GVariant *parameter, gpointer user_data)
{
    MenuTarget *target = user_data;
    const gchar *name = g_action_get_name(G_ACTION(action));

    (void)parameter;

    if (g_strcmp0(name, "mark-all-read") == 0) {
        clawt_lrg_mark_all_read(target->app);
        return;
    }

    /* silenced, or let through again, for every client */
    if (g_strcmp0(name, "mute") == 0) {
        clawt_lrg_set_agent_muted(target->app, target->agent_id,
                                  !target->muted);
        return;
    }

    if (target->dm_room == NULL)
        return;

    if (clawt_lrg_unread_clear(target->app->unread, target->dm_room))
        clawt_lrg_sidebar_refresh(target->app);

    clawt_lrg_mark_room_read(target->app, target->dm_room, NULL);
}

/*
 * The notice section, first in the menu: reading what an agent said is
 * the most common thing done to it from here.  The label carries the
 * count (clawt_agent_menu_read_label(), the words every client uses) and
 * each item is greyed when there is nothing for it to clear.  Mute
 * notifications / Unmute is the last item, so every notice action is in
 * one section.
 */
static void
append_read_section(GMenu *menu, GSimpleActionGroup *group,
                    MenuTarget *target, guint unread, guint total)
{
    static const gchar *const verbs[] = { "mark-read", "mark-all-read",
                                          "mute" };
    g_autoptr(GMenu) section = g_menu_new();
    g_autofree gchar *label = clawt_agent_menu_read_label(unread);
    g_autofree gchar *mute = clawt_agent_menu_mute_label(target->muted);
    gsize i;

    for (i = 0; i < G_N_ELEMENTS(verbs); i++) {
        g_autoptr(GSimpleAction) action = g_simple_action_new(verbs[i], NULL);

        g_signal_connect(action, "activate", G_CALLBACK(on_menu_read),
                         target);

        if (i < 2)
            g_simple_action_set_enabled(action,
                                        i == 0 ? unread > 0 : total > 0);

        g_action_map_add_action(G_ACTION_MAP(group), G_ACTION(action));
    }

    g_menu_append(section, label, "agent.mark-read");
    g_menu_append(section, "Mark all as read", "agent.mark-all-read");

    /*
     * One item that flips, worded by clawt_agent_menu_mute_label() as
     * every client words it.
     */
    g_menu_append(section, mute, "agent.mute");
    g_menu_append_section(menu, NULL, G_MENU_MODEL(section));
}

static void
on_menu_lifecycle(GSimpleAction *action, GVariant *parameter,
                  gpointer user_data)
{
    MenuTarget *target = user_data;
    const gchar *name = g_action_get_name(G_ACTION(action));

    if (g_strcmp0(name, "start") == 0)
        clawt_lrg_agent_action(target->app, target->agent_id, "agent.start");
    else if (g_strcmp0(name, "stop") == 0)
        clawt_lrg_agent_action(target->app, target->agent_id, "agent.stop");
    else if (g_strcmp0(name, "restart") == 0)
        clawt_lrg_agent_action(target->app, target->agent_id,
                               "agent.restart");
    else if (g_strcmp0(name, "delete") == 0)
        clawt_lrg_agent_action(target->app, target->agent_id, "agent.remove");
    else if (g_strcmp0(name, "computer-start") == 0)
        clawt_lrg_agent_action(target->app, target->agent_id,
                               "computer.start");
    else if (g_strcmp0(name, "computer-stop") == 0)
        clawt_lrg_agent_action(target->app, target->agent_id,
                               "computer.stop");
    else if (g_strcmp0(name, "computer-restart") == 0)
        clawt_lrg_agent_action(target->app, target->agent_id,
                               "computer.restart");
}

static void
on_menu_team(GSimpleAction *action, GVariant *parameter, gpointer user_data)
{
    MenuTarget *target = user_data;
    const gchar *team = g_variant_get_string(parameter, NULL);
    g_autoptr(GVariant) state = g_action_get_state(G_ACTION(action));

    /*
     * The item already ticked is an ordinary thing to choose from a radio
     * menu, and writing it back would render every agent and toast about
     * a move that did not happen.
     */
    if (state != NULL && g_strcmp0(g_variant_get_string(state, NULL),
                                   team) == 0)
        return;

    g_simple_action_set_state(action, g_variant_new_string(team));
    move_to_team(target->app, target->agent_id, FALSE, team,
                 clawt_lrg_team_name(sidebar.teams, team), NULL);
}

static void
attach_agent_menu(ClawtLrgApp *app, LrgWidget *row,
                  const ClawtLrgAgentRow *agent)
{
    static const gchar *const verbs[] = {
        "start", "stop", "restart", "delete",
        "computer-start", "computer-stop", "computer-restart"
    };
    g_autoptr(GSimpleActionGroup) group = g_simple_action_group_new();
    g_autoptr(GMenu) menu = g_menu_new();
    g_autoptr(GMenu) lifecycle = g_menu_new();
    g_autoptr(GMenu) grouping = g_menu_new();
    g_autoptr(GMenu) teams = g_menu_new();
    g_autoptr(GMenu) machine = g_menu_new();
    g_autoptr(GMenu) danger = g_menu_new();
    g_autoptr(GPtrArray) ids = g_ptr_array_new_with_free_func(g_free);
    g_autoptr(GPtrArray) labels = g_ptr_array_new_with_free_func(g_free);
    MenuTarget *target = g_new0(MenuTarget, 1);
    gsize i;

    target->app = app;
    target->agent_id = g_strdup(agent->id);
    target->dm_room = g_strdup(agent->dm_room);
    target->muted = g_hash_table_contains(app->muted, agent->id);
    g_object_set_data_full(G_OBJECT(row), "clawt-menu-target", target,
                           menu_target_free);

    append_read_section(menu, group, target, agent->unread,
                        clawt_lrg_unread_total(app->unread));

    for (i = 0; i < G_N_ELEMENTS(verbs); i++) {
        g_autoptr(GSimpleAction) action = g_simple_action_new(verbs[i], NULL);

        g_signal_connect(action, "activate", G_CALLBACK(on_menu_lifecycle),
                         target);

        /* greyed out rather than offered to fail, by the inspector's rules */
        if (i < 4)
            g_simple_action_set_enabled(
                action, clawt_lrg_agent_verb_allowed(agent->state, verbs[i]));

        g_action_map_add_action(G_ACTION_MAP(group), G_ACTION(action));
    }

    /* stateful with a string target: drawn as radios, current ticked */
    {
        g_autoptr(GSimpleAction) action = g_simple_action_new_stateful(
            "team", G_VARIANT_TYPE_STRING, g_variant_new_string(agent->team));

        g_signal_connect(action, "activate", G_CALLBACK(on_menu_team),
                         target);
        g_action_map_add_action(G_ACTION_MAP(group), G_ACTION(action));
    }

    g_menu_append(lifecycle, "Start", "agent.start");
    g_menu_append(lifecycle, "Stop", "agent.stop");
    g_menu_append(lifecycle, "Restart", "agent.restart");
    g_menu_append_section(menu, NULL, G_MENU_MODEL(lifecycle));

    clawt_lrg_team_choices(sidebar.teams, agent->team, ids, labels);

    for (i = 0; i < ids->len; i++) {
        g_autoptr(GMenuItem) item = g_menu_item_new(
            g_ptr_array_index(labels, i), NULL);

        g_menu_item_set_action_and_target_value(
            item, "agent.team",
            g_variant_new_string(g_ptr_array_index(ids, i)));
        g_menu_append_item(teams, item);
    }

    g_menu_append_submenu(grouping, "Team", G_MENU_MODEL(teams));
    g_menu_append_section(menu, NULL, G_MENU_MODEL(grouping));

    /*
     * The machine's verbs under a submenu that names it, and only when
     * there is a machine: a chat-only agent's menu is exactly what it was
     * without them, and whether a type has one is the daemon's answer
     * (clawt_computer_type_has_machine()), so a backend added later
     * appears here untouched.
     */
    if (agent->machine) {
        g_autoptr(GMenu) power = g_menu_new();
        g_autofree gchar *label = g_strdup_printf("Computer (%s)",
                                                  agent->computer);

        g_menu_append(power, "Start", "agent.computer-start");
        g_menu_append(power, "Stop", "agent.computer-stop");
        g_menu_append(power, "Restart", "agent.computer-restart");
        g_menu_append_submenu(machine, label, G_MENU_MODEL(power));
        g_menu_append_section(menu, NULL, G_MENU_MODEL(machine));
    }

    /* its own section, so Delete is never the neighbour of Restart */
    g_menu_append(danger, "Delete\342\200\246", "agent.delete");
    g_menu_append_section(menu, NULL, G_MENU_MODEL(danger));

    lrg_widget_insert_action_group(row, "agent", G_ACTION_GROUP(group));
    lrg_widget_set_context_menu(row, G_MENU_MODEL(menu));
}

/* ── Rows ─────────────────────────────────────────────────────────── */

static void
on_agent_clicked(ClawtLrgApp *app, gpointer user_data)
{
    gboolean again = app->page == CLAWT_PAGE_CHAT &&
                     g_strcmp0(app->agent_id, user_data) == 0;

    clawt_lrg_select_agent(app, user_data);

    /* the agent on screen, clicked again: its own conversation, read */
    if (again)
        clawt_lrg_chat_reopen(app);
}

static void
on_room_clicked(ClawtLrgApp *app, gpointer user_data)
{
    clawt_lrg_select_room(app, user_data);
}

static void
on_team_clicked(ClawtLrgApp *app, gpointer user_data)
{
    const gchar *team = user_data;

    /*
     * Folding is a view preference, kept in the client: it belongs to the
     * person at this screen, not to the fleet.
     */
    if (g_hash_table_contains(sidebar.collapsed, team))
        g_hash_table_remove(sidebar.collapsed, team);
    else
        g_hash_table_add(sidebar.collapsed, g_strdup(team));

    rebuild(app);
}

static LrgWidget *
team_header(ClawtLrgApp *app, const ClawtLrgSidebarEntry *entry)
{
    static const gchar *const types[] = { ROW_DRAG_TYPE, NULL };
    LrgWidget *box = clawt_lrg_hbox(8.0f);
    LrgWidget *title;
    LrgWidget *header;
    LrgDropTarget *drop;
    LrgInsets margin = { 0.0f, 10.0f, 0.0f, 0.0f };

    lrg_container_set_padding(LRG_CONTAINER(box), 6.0f);
    clawt_lrg_take(box, clawt_lrg_label(entry->collapsed ? "\342\226\270"
                                                          : "\342\226\276",
                                        "muted"));
    title = clawt_lrg_label(entry->title, "heading");
    lrg_widget_set_fill_weight(title, 1.0f);
    lrg_widget_set_valign(title, LRG_ALIGN_CENTER);
    lrg_label_set_ellipsize(LRG_LABEL(title), TRUE);
    clawt_lrg_take(box, title);

    /*
     * Its tags, small: they are what makes a team the office's custodians
     * or the home of ephemeral helpers, and a renamed team is otherwise
     * indistinguishable from any other in the list.
     */
    {
        g_autofree gchar *tags = clawt_lrg_team_tags(sidebar.teams, entry->id);

        if (tags != NULL && *tags != '\0') {
            LrgWidget *mark = clawt_lrg_badge(tags, "neutral");

            lrg_widget_set_name(mark, "clawt-team-tags");
            clawt_lrg_take(box, mark);
        }
    }

    /*
     * Running out of total, and how many are working.  A folded team
     * hides exactly the rows that would have shown a turn, so the heading
     * is the only place left to say the team is busy -- hence the
     * shimmer on it as well as on the rows.
     */
    /* dots while anybody on it waits between turns: folded, it is not idle */
    if (entry->waiting > 0)
        clawt_lrg_take(box, waiting_dots_new(app, "clawt-team-waiting"));

    clawt_lrg_take(box, clawt_lrg_badge(entry->subtitle,
                                        entry->running > 0 ? "info"
                                                           : "neutral"));

    header = clickable_new(app, box, on_team_clicked, g_strdup(entry->id),
                           g_free);
    lrg_widget_set_margin(header, &margin);

    if (entry->busy > 0) {
        lrg_widget_add_class(header, "clawt-busy");
        lrg_widget_set_name(header, "clawt-team-busy");
    }

    /*
     * A drop target, so an agent can be dragged onto its team rather than
     * picked from a menu -- and the canvas lights the heading while a
     * drag hovers it, which is what tells anybody that it would take one.
     */
    g_object_set_data_full(G_OBJECT(header), "clawt-team",
                           g_strdup(entry->id), g_free);
    g_object_set_data_full(G_OBJECT(header), "clawt-team-label",
                           g_strdup(entry->title), g_free);
    drop = lrg_drop_target_new(types, LRG_DRAG_ACTION_MOVE);
    g_signal_connect(drop, "drop", G_CALLBACK(on_header_drop), header);
    lrg_widget_add_drop_target(header, drop);

    return header;
}

static LrgWidget *
agent_row(ClawtLrgApp *app, const ClawtLrgSidebarEntry *entry)
{
    g_autoptr(ClawtLrgAgentRow) agent = clawt_lrg_agent_row_new(
        entry->object, app->unread, app->typing,
        clawt_appearance_get_show_descriptions(app->appearance));
    LrgWidget *content = clawt_lrg_row(agent->name, agent->subtitle);
    LrgWidget *badges = clawt_lrg_vbox(4.0f);
    LrgWidget *row;
    LrgWidget *avatar;
    g_autofree gchar *token = clawt_lrg_entry_token(entry);

    lrg_container_set_padding(LRG_CONTAINER(content), 8.0f);

    /*
     * The badges stack, one above the other, rather than sit in a row:
     * HOST beside CHIEF beside "stopped" is wider than what the sidebar
     * has after a face, and the last of them was cut by the sidebar's
     * edge.  The text column is the row's flexible child, so it takes
     * whatever the face and the widest badge leave (libregnum 0.8.6); it
     * used to be capped at a fixed 160, which wrapped a description into
     * a narrow strip even beside one short badge.
     */
    lrg_widget_set_halign(badges, LRG_ALIGN_END);
    lrg_widget_set_valign(badges, LRG_ALIGN_CENTER);

    /*
     * The face, so picking an agent out starts with recognising it rather
     * than reading; it glows in its own colour while its process is up.
     */
    clawt_lrg_face_note(agent->id,
                        clawt_ipc_payload_string(entry->object, "face"));
    avatar = clawt_lrg_avatar(app, agent->name, agent->id, agent->has_avatar,
                              agent->color, 34.0f * (gfloat)app->scale,
                              agent->live);
    clawt_lrg_row_add_prefix(content, avatar);

    /*
     * The unread count, and not the mailbox depth: the depth is work
     * waiting for the agent, close to the opposite of word waiting for
     * you -- which is in the subtitle instead.
     */
    agent->muted = g_hash_table_contains(app->muted, agent->id);

    if (agent->unread > 0) {
        LrgWidget *pill = unread_pill(agent->unread);

        /*
         * A muted agent keeps its pill, dimmed, so something is still
         * seen to be there -- but nothing else on the row asks for
         * attention, and it is in no total.
         */
        if (agent->muted) {
            lrg_widget_remove_class(pill, "clawt-unread");
            lrg_widget_add_class(pill, "muted");
        }

        clawt_lrg_take(badges, pill);
    }

    /*
     * Waiting between turns on work in flight (#198 #306): the dots,
     * with the reason in the subtitle (the model put it there).
     */
    if (agent->waiting)
        clawt_lrg_take(badges, waiting_dots_new(app, "clawt-waiting"));

    /*
     * Running on one of its fallbacks: the answers come from a model
     * nobody picked for it.  Why and until when is on its Overview page,
     * since nothing here has a tooltip to put it in.
     */
    if (agent->fallback != NULL)
        clawt_lrg_take(badges, clawt_lrg_badge(agent->fallback, "warn"));

    /* an agent that can run commands on this machine looks different */
    if (agent->host)
        clawt_lrg_take(badges, clawt_lrg_badge("HOST", "bad"));

    if (g_strcmp0(clawt_ipc_payload_string(entry->object, "state"),
                  "external") == 0)
        clawt_lrg_take(badges, clawt_lrg_badge("EXTERNAL", "info"));

    /*
     * Which standing, from the library, and never both.  No `default:`,
     * so a standing added later is a -Wswitch warning here rather than an
     * agent silently going unmarked.
     */
    switch (agent->standing) {
    case CLAWT_TEAM_BADGE_CHIEF:
        clawt_lrg_take(badges, clawt_lrg_badge("CHIEF", "info"));
        break;
    case CLAWT_TEAM_BADGE_LEAD:
        clawt_lrg_take(badges, clawt_lrg_badge("LEAD", "good"));
        break;
    case CLAWT_TEAM_BADGE_NONE:
        break;
    }

    /* its own tools taken away: it cannot touch the host (VENTURE #431) */
    if (clawt_ipc_payload_boolean(entry->object, "confine_tools", FALSE))
        clawt_lrg_take(badges, clawt_lrg_badge(
            clawt_agent_confine_tools_badge(), "good"));

    /* an ephemeral helper, amber once its work is done and it awaits reaping */
    if (agent->helper)
        clawt_lrg_take(badges, clawt_lrg_badge("HELPER", agent->helper_tone));

    /*
     * The state in words when it is anything but running: the glow is a
     * colour, and a colour is never the only signal.
     */
    if (!agent->live)
        clawt_lrg_take(badges, clawt_lrg_badge(agent->state,
                                              agent->state_tone));

    /* each badge its natural width, flush right, however many there are */
    {
        GList *l;

        for (l = lrg_container_get_children(LRG_CONTAINER(badges)); l != NULL;
             l = l->next)
            lrg_widget_set_halign(l->data, LRG_ALIGN_END);
    }

    if (lrg_container_get_children(LRG_CONTAINER(badges)) != NULL)
        clawt_lrg_row_add_suffix(content, badges);
    else
        g_object_unref(badges);

    row = clickable_new(app, content, on_agent_clicked, g_strdup(agent->id),
                        g_free);
    lrg_widget_set_name(row, "clawt-agent-row");
    g_object_set_data_full(G_OBJECT(row), "clawt-team", g_strdup(agent->team),
                           g_free);

    /*
     * The eyes follow the pointer anywhere over the row: the catcher on
     * top of it gets the pointer before the face beneath would, and the
     * row is what a person is pointing at.
     */
    {
        LrgWidget *face = g_object_get_data(G_OBJECT(avatar), "clawt-face");
        LrgWidget *catcher = g_object_get_data(G_OBJECT(row), "clawt-catcher");

        if (face != NULL && catcher != NULL)
            clawt_lrg_face_track(face, catcher);
    }

    if (agent->unread > 0 && !agent->muted)
        lrg_widget_add_class(row, "heading");

    /* a turn running: movement, which nobody has to learn */
    if (agent->busy)
        lrg_widget_add_class(row, "clawt-busy");

    if (app->agent_id != NULL && g_strcmp0(app->agent_id, agent->id) == 0)
        lrg_widget_add_class(row, "clawt-row-selected");

    make_draggable(row, token);
    attach_agent_menu(app, row, agent);

    return row;
}

static LrgWidget *
room_row(ClawtLrgApp *app, const ClawtLrgSidebarEntry *entry)
{
    LrgWidget *content = clawt_lrg_row(entry->title, entry->subtitle);
    LrgWidget *glyph = clawt_lrg_badge("#", "info");

    LrgWidget *row;
    g_autofree gchar *token = clawt_lrg_entry_token(entry);
    guint unread = clawt_lrg_unread_count(app->unread, entry->id);

    lrg_container_set_padding(LRG_CONTAINER(content), 8.0f);
    lrg_widget_set_min_size(glyph, 34.0f * (gfloat)app->scale, 0.0f);
    clawt_lrg_row_add_prefix(content, glyph);

    if (unread > 0)
        clawt_lrg_row_add_suffix(content, unread_pill(unread));

    row = clickable_new(app, content, on_room_clicked, g_strdup(entry->id),
                        g_free);
    lrg_widget_set_name(row, "room_row");
    g_object_set_data_full(G_OBJECT(row), "clawt-team", g_strdup(entry->team),
                           g_free);

    if (app->agent_id == NULL && g_strcmp0(app->room_id, entry->id) == 0)
        lrg_widget_add_class(row, "clawt-row-selected");

    make_draggable(row, token);
    return row;
}

/* ── Linked fleets (0.67.0) ───────────────────────────────────────── */

/*
 * A chip, or a fleet heading's fold: switches @user_data (a term, or a
 * "fleet:ALIAS" fold key) in a set this client keeps.  Which fleets
 * somebody is looking at is about them, so it never reaches the daemon.
 */
static void
on_fed_chip_clicked(ClawtLrgApp *app, gpointer user_data)
{
    const gchar *term = user_data;

    if (g_hash_table_contains(sidebar.fed_terms, term))
        g_hash_table_remove(sidebar.fed_terms, term);
    else
        g_hash_table_add(sidebar.fed_terms, g_strdup(term));
    rebuild(app);
}

static void
on_fed_fold_clicked(ClawtLrgApp *app, gpointer user_data)
{
    const gchar *key = user_data;

    if (g_hash_table_contains(sidebar.collapsed, key))
        g_hash_table_remove(sidebar.collapsed, key);
    else
        g_hash_table_add(sidebar.collapsed, g_strdup(key));
    rebuild(app);
}

static LrgWidget *
fed_chip(ClawtLrgApp *app, const gchar *label, const gchar *term)
{
    gboolean on = g_hash_table_contains(sidebar.fed_terms, term);
    LrgWidget *chip = clickable_new(app, clawt_lrg_badge(label, on ? "info" : "neutral"),
                                    on_fed_chip_clicked, g_strdup(term), g_free);

    lrg_widget_set_name(chip, "clawt-fed-chip");
    return chip;
}

/*
 * Chips three to a line: an lrg box does not wrap, and a row of every
 * owner and tag would push the sidebar wider than the window.
 */
static void
fed_chip_lines(ClawtLrgApp *app, GPtrArray *chips)
{
    LrgWidget *line = NULL;
    guint i;

    for (i = 0; i < chips->len; i++) {
        if (i % 3 == 0) {
            LrgInsets margin = { 0.0f, 2.0f, 0.0f, 0.0f };

            line = clawt_lrg_hbox(4.0f);
            lrg_container_set_padding(LRG_CONTAINER(line), 2.0f);
            lrg_widget_set_margin(line, &margin);
            clawt_lrg_take(sidebar.list, line);
        }
        clawt_lrg_take(line, g_ptr_array_index(chips, i));
    }
}

static LrgWidget *
fed_header(ClawtLrgApp *app, JsonObject *fleet, guint shown, gboolean folded)
{
    const gchar *alias = clawt_ipc_payload_string(fleet, "alias");
    const gchar *label = clawt_ipc_payload_string(fleet, "label");
    const gchar *tier = clawt_ipc_payload_string(fleet, "tier");
    LrgWidget *box = clawt_lrg_hbox(8.0f);
    LrgWidget *title;
    LrgWidget *header;
    g_autofree gchar *count = g_strdup_printf("%u", shown);
    LrgInsets margin = { 0.0f, 10.0f, 0.0f, 0.0f };

    lrg_container_set_padding(LRG_CONTAINER(box), 6.0f);
    clawt_lrg_take(box, clawt_lrg_label(folded ? "\342\226\270" : "\342\226\276", "muted"));
    clawt_lrg_take(box, clawt_lrg_badge(
        clawt_fed_health_glyph(clawt_ipc_payload_string(fleet, "health")),
        clawt_fed_badge_tone(clawt_ipc_payload_string(fleet, "health_tone"))));
    /*
     * A muted or hidden-but-shown fleet is drawn quiet, as GTK dims its
     * header and the web greys it; this one was drawn at full strength.
     */
    title = clawt_lrg_label(label != NULL ? label : alias,
                            clawt_ipc_payload_boolean(fleet, "muted", FALSE)
                                || clawt_ipc_payload_boolean(fleet, "hidden", FALSE)
                            ? "muted" : "heading");
    lrg_widget_set_fill_weight(title, 1.0f);
    lrg_widget_set_valign(title, LRG_ALIGN_CENTER);
    lrg_label_set_ellipsize(LRG_LABEL(title), TRUE);
    clawt_lrg_take(box, title);
    {
        LrgWidget *badge = clawt_lrg_badge(tier != NULL ? tier : "",
            clawt_fed_badge_tone(clawt_ipc_payload_string(fleet, "tier_tone")));

        lrg_widget_set_name(badge, "clawt-fed-tier");
        clawt_lrg_take(box, badge);
    }
    /* The link's weather (0.71.0): its traffic as a sparkline. */
    {
        g_autofree gchar *spark = clawt_fed_traffic_spark(fleet);
        g_autofree gchar *weather = clawt_fed_weather_line(fleet);

        (void)weather;
        if (*spark != '\0') {
            LrgWidget *bars = clawt_lrg_label(spark, "caption");
            lrg_widget_set_name(bars, "clawt-fed-weather");
            clawt_lrg_take(box, bars);
        }
    }
    clawt_lrg_take(box, clawt_lrg_label(count, "muted"));

    header = clickable_new(app, box, on_fed_fold_clicked,
                           g_strdup_printf("fleet:%s", alias != NULL ? alias : ""),
                           g_free);
    lrg_widget_set_name(header, "clawt-fed-section");
    lrg_widget_set_margin(header, &margin);
    return header;
}

/* Where the window was when a remote conversation was asked for. */
typedef struct {
    guint     seq;
    guint     generation;
    ClawtPage page;
    gboolean  nowhere;      /* nothing was selected: --open, at startup */
} FedOpen;

static guint fed_open_seq = 0;

static void
on_fed_opened(ClawtLrgApp *app, JsonNode *reply, const GError *error, gpointer user_data)
{
    FedOpen *asked = user_data;
    JsonObject *o = clawt_ipc_reply_object(reply);
    const gchar *room = o != NULL ? clawt_ipc_payload_string(o, "room") : NULL;

    (void)error;

    /*
     * Opening is one step of somebody going somewhere.  If they have
     * since gone elsewhere -- another conversation, another page, another
     * remote agent -- the room is still made and in the list, and the
     * window stays where they put it.  A refusal is toasted either way.
     * At startup the window picks a first agent by itself, which is
     * nobody going anywhere.
     */
    if (asked->seq != fed_open_seq ||
        (!asked->nowhere && (asked->generation != app->generation ||
                             asked->page != app->page)))
        return;

    if (room != NULL)
        clawt_lrg_select_room(app, room);
}

/* Opens the conversation with another fleet's agent, `AGENT@ALIAS`. */
void
clawt_lrg_open_remote(ClawtLrgApp *app, const gchar *ref)
{
    JsonObject *o = json_object_new();
    JsonNode *payload = json_node_new(JSON_NODE_OBJECT);
    FedOpen *asked = g_new0(FedOpen, 1);

    asked->seq = ++fed_open_seq;
    asked->generation = app->generation;
    asked->page = app->page;
    asked->nowhere = app->agent_id == NULL && app->room_id == NULL;
    json_object_set_string_member(o, "ref", ref);
    json_node_take_object(payload, o);
    clawt_lrg_request(app, "federation.open", payload, CLAWT_LRG_REQUEST_NONE,
                      on_fed_opened, asked, g_free);
}

/* A remote agent clicked: open the conversation with it, a `fed:` room. */
static void
on_fed_agent_clicked(ClawtLrgApp *app, gpointer user_data)
{
    clawt_lrg_open_remote(app, user_data);
}

static LrgWidget *
fed_agent_row(ClawtLrgApp *app, JsonObject *fleet, JsonObject *agent)
{
    const gchar *tone = NULL;
    const gchar *presence = clawt_fed_agent_presence(agent, &tone);
    const gchar *team = clawt_ipc_payload_string(agent, "team");
    const gchar *name = clawt_ipc_payload_string(agent, "name");
    /*
     * An owned link's model and computer (VENTURE #233) ride on the row's
     * line: this client has no hover, and a click opens the conversation.
     */
    const gchar *model = clawt_ipc_payload_string(agent, "model");
    const gchar *computer = clawt_ipc_payload_string(agent, "computer");
    g_autofree gchar *line = g_strdup_printf("%s%s%s%s%s%s%s", presence,
                                             team != NULL ? " \302\267 " : "",
                                             team != NULL ? team : "",
                                             model != NULL ? " \302\267 " : "",
                                             model != NULL ? model : "",
                                             computer != NULL ? " \302\267 " : "",
                                             computer != NULL ? computer : "");
    LrgWidget *row = clawt_lrg_row(name != NULL ? name
                                                : clawt_ipc_payload_string(agent, "id"),
                                   line);

    LrgWidget *clickable;

    lrg_container_set_padding(LRG_CONTAINER(row), 6.0f);
    clawt_lrg_row_add_prefix(row, clawt_lrg_badge("\342\227\217", clawt_fed_badge_tone(tone)));
    if (clawt_fed_agent_is_lead(fleet, agent))
        clawt_lrg_row_add_suffix(row, clawt_lrg_badge("lead", "good"));
    clickable = clickable_new(app, row, on_fed_agent_clicked,
                              g_strdup(clawt_ipc_payload_string(agent, "ref")), g_free);
    lrg_widget_set_name(clickable, "clawt-fed-agent");
    return clickable;
}

/*
 * One task this fleet handed a linked fleet (VENTURE #233): its title,
 * then its state and who has it, under the fleet's people.
 */
static LrgWidget *
fed_task_row(JsonObject *task)
{
    const gchar *title = clawt_ipc_payload_string(task, "title");
    const gchar *assignee = clawt_ipc_payload_string(task, "assignee");
    const gchar *state = clawt_ipc_payload_string(task, "state");
    g_autofree gchar *line = g_strdup_printf("%s%s%s", state != NULL ? state : "unknown",
                                             assignee != NULL ? " \302\267 " : "",
                                             assignee != NULL ? assignee : "");
    LrgWidget *row = clawt_lrg_row(title != NULL && *title != '\0'
                                   ? title : clawt_ipc_payload_string(task, "id"), line);

    lrg_container_set_padding(LRG_CONTAINER(row), 6.0f);
    clawt_lrg_row_add_prefix(row, clawt_lrg_badge("\342\206\227", "neutral"));
    lrg_widget_set_name(row, "clawt-fed-task");
    return row;
}

/*
 * The linked fleets after this fleet's own, as the GTK and web clients
 * draw them: the chips clawt_fed_filter_chips() offers (online and the
 * tiers always, owners and tags behind More unless one is on), then a
 * section per fleet clawt_fed_filter_matches() lets through.
 */
static void
append_fleets(ClawtLrgApp *app)
{
    JsonObject *root = clawt_ipc_reply_object(app->agents);
    JsonNode *member = (root != NULL) ? json_object_get_member(root, "fleets") : NULL;
    JsonArray *fleets = (member != NULL && JSON_NODE_HOLDS_ARRAY(member))
        ? json_node_get_array(member) : NULL;
    g_autoptr(GPtrArray) chips = NULL;
    g_autoptr(GPtrArray) shown = g_ptr_array_new();
    g_autoptr(GPtrArray) terms = g_ptr_array_new();
    gboolean more = g_hash_table_contains(sidebar.fed_terms, "more");
    gboolean show_hidden = g_hash_table_contains(sidebar.fed_terms, "hidden");
    gboolean extra = FALSE;
    gboolean any_hidden = FALSE;
    GHashTableIter iter;
    gpointer key;
    guint i;

    if (fleets == NULL || json_array_get_length(fleets) == 0)
        return;

    g_hash_table_iter_init(&iter, sidebar.fed_terms);
    while (g_hash_table_iter_next(&iter, &key, NULL))
        g_ptr_array_add(terms, key);
    g_ptr_array_add(terms, NULL);

    {
        LrgWidget *title = clawt_lrg_label("LINKED FLEETS", "caption");
        LrgInsets margin = { 0.0f, 14.0f, 0.0f, 0.0f };

        lrg_widget_set_margin(title, &margin);
        clawt_lrg_take(sidebar.list, title);
    }

    chips = clawt_fed_filter_chips(fleets);
    for (i = 0; i < chips->len; i++) {
        ClawtFedChip *chip = g_ptr_array_index(chips, i);
        gboolean basic = g_strcmp0(chip->kind, "online") == 0
            || g_strcmp0(chip->kind, "tier") == 0;

        if (!basic)
            extra = TRUE;
        if (!basic && !more && !g_hash_table_contains(sidebar.fed_terms, chip->term))
            continue;
        g_ptr_array_add(shown, fed_chip(app, chip->label, chip->term));
    }
    if (extra)
        g_ptr_array_add(shown, fed_chip(app, more ? "Fewer" : "More\342\200\246", "more"));
    for (i = 0; i < json_array_get_length(fleets); i++) {
        JsonObject *fleet = json_array_get_object_element(fleets, i);

        if (json_object_has_member(fleet, "hidden")
            && json_object_get_boolean_member(fleet, "hidden"))
            any_hidden = TRUE;
    }
    if (any_hidden)
        g_ptr_array_add(shown, fed_chip(app, "Show hidden", "hidden"));
    fed_chip_lines(app, shown);

    for (i = 0; i < json_array_get_length(fleets); i++) {
        JsonObject *fleet = json_array_get_object_element(fleets, i);
        JsonArray *agents = json_object_has_member(fleet, "agents")
            ? json_object_get_array_member(fleet, "agents") : NULL;
        g_autofree gchar *fold = g_strdup_printf("fleet:%s",
            clawt_ipc_payload_string(fleet, "alias"));
        gboolean folded = g_hash_table_contains(sidebar.collapsed, fold);
        guint n = agents != NULL ? json_array_get_length(agents) : 0;
        guint j;

        if (!clawt_fed_filter_matches(fleet, (gchar **)terms->pdata, show_hidden))
            continue;
        clawt_lrg_take(sidebar.list, fed_header(app, fleet, n, folded));
        for (j = 0; !folded && j < n; j++)
            clawt_lrg_take(sidebar.list,
                           fed_agent_row(app, fleet, json_array_get_object_element(agents, j)));
        /* The work handed to it from here, under its people (VENTURE #233). */
        if (!folded) {
            g_autoptr(GPtrArray) handed = clawt_fed_fleet_tasks(fleet);

            for (j = 0; j < handed->len; j++)
                clawt_lrg_take(sidebar.list, fed_task_row(g_ptr_array_index(handed, j)));
        }
    }
}

static void
rebuild(ClawtLrgApp *app)
{
    g_autoptr(GHashTable) now_seen = g_hash_table_new_full(g_str_hash,
                                                           g_str_equal,
                                                           g_free, NULL);
    guint appeared = 0;
    guint i;

    if (sidebar.list == NULL)
        return;

    g_clear_pointer(&sidebar.entries, g_ptr_array_unref);
    sidebar.entries = clawt_lrg_sidebar_entries(app->agents, sidebar.teams,
                                                app->rooms,
                                                sidebar.collapsed);

    clawt_lrg_clear(sidebar.list);

    for (i = 0; i < sidebar.entries->len; i++) {
        ClawtLrgSidebarEntry *entry = g_ptr_array_index(sidebar.entries, i);
        g_autofree gchar *key = g_strdup_printf("%d:%s", (gint)entry->kind,
                                                entry->id);
        LrgWidget *row = NULL;

        switch (entry->kind) {
        case CLAWT_LRG_ENTRY_TEAM:
            row = team_header(app, entry);
            break;
        case CLAWT_LRG_ENTRY_AGENT:
            row = agent_row(app, entry);
            break;
        case CLAWT_LRG_ENTRY_ROOM:
            row = room_row(app, entry);
            break;
        case CLAWT_LRG_ENTRY_EMPTY:
            row = clawt_lrg_row(entry->title, entry->subtitle);
            break;
        }

        /*
         * Only what is new flies in.  The sidebar is rebuilt on every
         * fleet event, and a list that re-enters each time somebody
         * speaks would never hold still long enough to read.
         */
        if (!g_hash_table_contains(sidebar.seen, key))
            clawt_lrg_appear(app, row, appeared++);

        g_hash_table_add(now_seen, g_steal_pointer(&key));
        clawt_lrg_take(sidebar.list, row);
    }

    g_hash_table_unref(sidebar.seen);
    sidebar.seen = g_hash_table_ref(now_seen);

    /*
     * The ticker runs while some row or folded team shows the dots, and
     * not at all otherwise: an idle fleet costs no timeout.
     */
    clawt_roster_ticker_set_wanted(sidebar.ticker,
                                   clawt_lrg_sidebar_wants_dots(
                                       sidebar.entries));

    append_fleets(app);

    update_unread_total(app);
    clawt_lrg_app_wake(app);
}

/* ── Teams ────────────────────────────────────────────────────────── */

static void
on_teams(ClawtLrgApp *app, JsonNode *reply, const GError *error,
         gpointer user_data)
{
    g_autofree gchar *text = NULL;

    sidebar.teams_asked = FALSE;

    /*
     * A daemon that answered nothing leaves the last list in place: a
     * menu offering only "No team" reads as a fleet with no teams, which
     * is a different and wrong statement from "we could not ask".
     */
    if (reply == NULL)
        return;

    text = json_to_string(reply, FALSE);

    if (g_strcmp0(text, sidebar.teams_text) == 0)
        return;

    g_free(sidebar.teams_text);
    sidebar.teams_text = g_steal_pointer(&text);
    g_clear_pointer(&sidebar.teams, json_node_unref);
    sidebar.teams = json_node_copy(reply);
    rebuild(app);
}

/* ── The shell's entry points ─────────────────────────────────────── */

static void
on_new_agent(LrgButton *button, gpointer user_data)
{
    clawt_lrg_new_agent_dialog(user_data);
}

static void
on_new_room(LrgButton *button, gpointer user_data)
{
    clawt_lrg_new_room_dialog(user_data);
}

/*
 * The rows are capped to the sidebar they are in.  The build sets the
 * historical 340; a drag updates it, and only when the number changes,
 * because set_max_size queues a layout on every call.
 */
void
clawt_lrg_sidebar_set_breadth(ClawtLrgApp *app, gfloat width)
{
    static gfloat applied = -1.0f;
    gfloat pad;
    gfloat next;

    if (app == NULL || sidebar.list == NULL)
        return;

    pad = 28.0f * (gfloat)app->scale;
    next = width - pad;

    if (next < 1.0f)
        next = 1.0f;

    if (next == applied)
        return;

    applied = next;
    lrg_widget_set_max_size(sidebar.list, next, -1.0f);
}

LrgWidget *
clawt_lrg_sidebar_build(ClawtLrgApp *app)
{
    LrgWidget *root = clawt_lrg_vbox(10.0f);
    LrgWidget *brand = clawt_lrg_vbox(0.0f);
    LrgWidget *actions = clawt_lrg_hbox(8.0f);
    LrgWidget *new_agent;
    LrgWidget *new_room;
    LrgScrollBox *scroll = lrg_scroll_box_new();
    LrgCustomWidget *ticker = lrg_custom_widget_new();
    g_autofree gchar *where = clawt_connection_describe(app->connection);

    g_clear_object(&sidebar.ticker);
    memset(&sidebar, 0, sizeof(sidebar));
    sidebar.app = app;
    /* on the app's own context, which is not the thread default here */
    sidebar.ticker = clawt_roster_ticker_new(app->context, 0);
    sidebar.root = root;
    sidebar.fed_terms = g_hash_table_new_full(g_str_hash, g_str_equal, g_free,
                                              NULL);
    sidebar.collapsed = g_hash_table_new_full(g_str_hash, g_str_equal, g_free,
                                              NULL);
    sidebar.seen = g_hash_table_new_full(g_str_hash, g_str_equal, g_free,
                                         NULL);
    sidebar.page_seen = app->page;

    lrg_widget_add_class(root, "clawt-chrome");
    lrg_container_set_padding(LRG_CONTAINER(root), 14.0f);

    /* the brand: the product, and which daemon this window is talking to */
    clawt_lrg_take(brand, clawt_lrg_label("clawtilla", "title"));
    sidebar.subtitle = clawt_lrg_label(where, "caption");
    lrg_widget_add_class(sidebar.subtitle, "muted");
    clawt_lrg_add(brand, sidebar.subtitle);
    lrg_widget_set_appear(brand, LRG_APPEAR_FADE, 0.0f);
    clawt_lrg_take(root, brand);

    new_agent = clawt_lrg_button("+ New agent", "primary",
                                 G_CALLBACK(on_new_agent), app);
    new_room = clawt_lrg_button("# New room", "flat",
                                G_CALLBACK(on_new_room), app);
    lrg_widget_set_fill_weight(new_agent, 1.0f);
    lrg_widget_set_fill_weight(new_room, 1.0f);
    clawt_lrg_take(actions, new_agent);
    clawt_lrg_take(actions, new_room);
    clawt_lrg_take(root, actions);

    sidebar.list = clawt_lrg_vbox(2.0f);

    /*
     * The rows get the sidebar's width and no more, so a long description
     * wraps under its name instead of pushing the state badge off the
     * edge: a scroll box hands its child the child's natural width.
     * The sidebar is 340 wide with 14 of padding a side.
     */
    lrg_widget_set_max_size(sidebar.list, (340.0f - 28.0f) * (gfloat)app->scale,
                            -1.0f);
    lrg_scroll_box_set_hscroll(scroll, FALSE);
    lrg_scroll_box_set_vscroll(scroll, TRUE);
    lrg_scroll_box_set_kinetic(scroll, TRUE);
    lrg_scroll_box_set_child(scroll, sidebar.list);
    lrg_widget_set_fill_weight(LRG_WIDGET(scroll), 1.0f);
    g_object_unref(sidebar.list);
    clawt_lrg_take(root, LRG_WIDGET(scroll));

    /* the badge watcher draws nothing and takes no room */
    lrg_custom_widget_set_paint_box(ticker, FALSE);
    lrg_custom_widget_set_preferred_width(ticker, 0.0f);
    lrg_custom_widget_set_preferred_height(ticker, 0.0f);
    g_signal_connect(ticker, "step", G_CALLBACK(on_ticker_step), app);
    clawt_lrg_take(root, LRG_WIDGET(ticker));

    rebuild(app);
    return root;
}

void
clawt_lrg_sidebar_refresh(ClawtLrgApp *app)
{
    g_autofree gchar *where = NULL;

    if (sidebar.root == NULL)
        return;

    where = clawt_connection_describe(app->connection);
    lrg_label_set_text(LRG_LABEL(sidebar.subtitle), where);

    /*
     * The teams' names come from their own listing, asked alongside every
     * fleet refresh (a team renamed reaches this client as a re-listing
     * of the agents); the rows are drawn now from what was known and
     * again only if the answer changed.
     */
    if (!sidebar.teams_asked && clawt_client_is_connected(app->client)) {
        sidebar.teams_asked = TRUE;
        clawt_lrg_request(app, "team.list", NULL, CLAWT_LRG_QUIET, on_teams,
                          NULL, NULL);
    }

    rebuild(app);
}
