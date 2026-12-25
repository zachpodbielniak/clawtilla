/*
 * gtk-sidebar.c - The sidebar
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * The fleet as the daemon groups it, the unread counts beside it, the
 * drag that reorders it, and the menu a right-click opens.
 *
 * One of the pages split out of clawt-window.c.  Everything it needs
 * from the window -- the instance struct, and the helpers more than one
 * page uses -- comes from clawt-window-private.h.
 */

#include "clawt-window-private.h"
#include "clawt-gtk-face.h"

#include <string.h>

/* ── Sidebar ─────────────────────────────────────────────────────── */

/*
 * A coloured dot for the agent's state.
 *
 * Colour alone is never the only signal -- the state is also in the
 * tooltip and in the inspector -- because a dot is exactly the kind of
 * cue that disappears for a colourblind reader.
 */
static GtkWidget *
state_dot(const gchar *state)
{
    GtkWidget *dot = gtk_image_new();
    const gchar *icon = "media-record-symbolic";
    gtk_widget_add_css_class(dot, "clawt-agent-state");
    const gchar *css = NULL;

    if (g_strcmp0(state, "running") == 0)
        css = "success";
    else if (g_strcmp0(state, "error") == 0 || g_strcmp0(state, "shadow") == 0)
        css = "error";
    else if (g_strcmp0(state, "degraded") == 0 ||
             g_strcmp0(state, "starting") == 0 ||
             g_strcmp0(state, "stopping") == 0)
        css = "warning";
    else
        css = "dim-label";

    gtk_image_set_from_icon_name(GTK_IMAGE(dot), icon);
    gtk_widget_add_css_class(dot, css);
    gtk_widget_set_tooltip_text(dot, state);

    return dot;
}

/* ── Unread ──────────────────────────────────────────────────────── */

static guint
unread_for(ClawtWindow *self, const gchar *room_id)
{
    if (room_id == NULL || self->unread == NULL)
        return 0;

    return GPOINTER_TO_UINT(g_hash_table_lookup(self->unread, room_id));
}

/*
 * The total on the Chat tab of the page switcher.
 *
 * libadwaita draws this itself and draws it *accent-coloured* only when
 * `needs-attention` is set beside `badge-number` -- its own rule reads
 * the accent token, so a palette recolours it and this client writes no
 * CSS for it at all.
 *
 * Not shown while you are already on the chat page with the sidebar
 * open: the sidebar beside it is saying exactly *which* agent, which is
 * strictly more information, and a badge on the page you are looking at
 * is noise.  It stays when the sidebar is collapsed to a drawer, because
 * then there is nothing else saying so.
 */
void
clawt_gtk_update_unread_tab(ClawtWindow *self)
{
    guint total;
    gboolean hide;

    if (self->unread == NULL)
        return;

    /*
     * Less the muted agents' conversations (clawt_unread_total()): their
     * pills stay on their rows, dimmed, and a mute is exactly the
     * operator asking for no number anywhere else.
     */
    total = clawt_unread_total(self->unread, self->muted);

    hide = clawt_gtk_current_page(self) == CLAWT_PAGE_CHAT &&
           self->split != NULL &&
           !adw_overlay_split_view_get_collapsed(self->split);

    clawt_gtk_set_page_badge(self, CLAWT_PAGE_CHAT, hide ? 0 : total,
                             !hide && total > 0);
}

/*
 * Counts a message that arrived somewhere you are not looking.
 *
 * The rule is the room, not the sender: a room that is on screen never
 * accrues unread whatever the scroll position -- that case belongs to
 * the transcript's own "New messages" pill, which deliberately carries
 * no count -- and a room that is not on screen accrues one.  Only rooms
 * that are somebody's conversation with the operator count, so the
 * fleet's agent-to-agent traffic never does.
 */
void
clawt_gtk_note_unread(ClawtWindow *self, ClawtEvent *event, const gchar *from)
{
    const gchar *room_id = clawt_event_get_subject(event);
    const gchar *agent_id = NULL;
    guint count;

    /*
     * The rule is clawt_unread_should_count(), in libclawt, because the
     * web client applies the same one -- and two implementations of it
     * would differ exactly once, on the case nobody looked at.
     *
     * `sidebar_rooms` is the set of conversations this client draws a
     * row for.  It is what keeps peer traffic and routine rooms out of
     * the count: there is no row to click to clear those, so a number
     * against one could only ever climb.
     */
    if (!clawt_unread_should_count_message(room_id, self->selected_room, from,
                                   clawt_event_get_detail(event, "change"),
                                   clawt_event_get_timestamp(event),
                                   self->connected_at,
                                   self->sidebar_rooms))
        return;

    /*
     * Counted against the room rather than the agent whose room it is.
     *
     * It used to resolve the room to an agent and give up when there
     * was none -- which is every group room, so a group could never
     * light a badge and a chat you have to remember to open is a chat
     * you forget.  Every row in the sidebar has a room, so the room is
     * the thing both kinds of row have in common.
     */
    (void)agent_id;

    count = unread_for(self, room_id) + 1;
    g_hash_table_insert(self->unread, g_strdup(room_id),
                        GUINT_TO_POINTER(count));
}

/*
 * Tells the daemon a conversation has been read.
 *
 * The count is the daemon's now (see room.read in docs/ipc-protocol.org),
 * so clearing it here alone would light up again on the next listing --
 * and every other client would go on showing it.  Fire and forget: the
 * daemon answers with a `room.read` event that every client, this one
 * included, zeroes its pill on, and a daemon too old to know the verb
 * answers an error nobody needs to see.
 *
 * @upto is the last message on screen, so a reply that lands between
 * the history load and this request still counts; %NULL means the
 * newest, which is what "Mark as read" and a re-click mean.
 */
void
clawt_gtk_mark_room_read(ClawtWindow *self, const gchar *room_id,
                         const gchar *upto)
{
    if (self->client == NULL || room_id == NULL)
        return;

    clawt_client_request_async(self->client, "room.read",
                               clawt_build_payload("room", room_id,
                                                   "upto", upto, NULL),
                               NULL, NULL, NULL);
}

/*
 * The `room.read` event: somebody -- this client, another one, the CLI
 * -- has read a conversation, so its pill takes the daemon's number,
 * which is 0 unless the mark was set short of the newest message.
 */
void
clawt_gtk_apply_room_read(ClawtWindow *self, const gchar *room_id,
                          gint64 unread)
{
    if (room_id == NULL || self->unread == NULL)
        return;

    if (unread <= 0 || g_strcmp0(room_id, self->selected_room) == 0)
        g_hash_table_remove(self->unread, room_id);
    else
        g_hash_table_insert(self->unread, g_strdup(room_id),
                            GUINT_TO_POINTER((guint)unread));

    clawt_gtk_update_unread_tab(self);
}

/*
 * The count of messages waiting for *you*, as a filled pill.
 *
 * Filled is the whole signal.  Everything else in that row -- HOST,
 * CHIEF, the queue number that used to be here -- is a coloured caption,
 * so a filled pill is unambiguous against all of them without anything
 * moving: filled means for you, text means about the agent.
 *
 * No 99+ cap.  The usual reason is width and it is measurably false
 * here: at the client's caption size "99+" is wider than the three-digit
 * number it would replace.
 */
static GtkWidget *
unread_badge(guint count)
{
    g_autofree gchar *text = g_strdup_printf("%u", count);
    GtkWidget *label = gtk_label_new(text);

    gtk_widget_add_css_class(label, "caption");
    gtk_widget_add_css_class(label, "clawt-unread-badge");
    gtk_widget_set_tooltip_text(
        label, count == 1 ? "1 message you have not read"
                          : "messages you have not read");
    gtk_widget_set_valign(label, GTK_ALIGN_CENTER);

    return label;
}

/* One frame on: the label shows it.  Nothing else happens here. */
static void
on_roster_tick(ClawtRosterTicker *ticker, guint frame, gpointer user_data)
{
    gtk_label_set_text(GTK_LABEL(user_data), clawt_roster_dots_frame(frame));
}

GtkWidget *
clawt_gtk_roster_dots_new(ClawtRosterTicker *ticker,
                          const gchar       *css_class,
                          const gchar       *tip)
{
    GtkWidget *label = gtk_label_new(clawt_roster_ticker_get_text(ticker));

    /*
     * Fixed width and left-aligned, so "...." growing out of "" never
     * pushes the badges beside it about.  Bold, and dots rather than a
     * spinner: a turn spins, a wait ticks, and the two read apart without
     * anybody having to know what a colour means.
     */
    gtk_label_set_width_chars(GTK_LABEL(label), CLAWT_ROSTER_DOTS_WIDTH);
    gtk_label_set_max_width_chars(GTK_LABEL(label), CLAWT_ROSTER_DOTS_WIDTH);
    gtk_label_set_xalign(GTK_LABEL(label), 0.0);
    gtk_widget_set_valign(label, GTK_ALIGN_CENTER);
    gtk_widget_add_css_class(label, "heading");
    gtk_widget_add_css_class(label, "clawt-waiting-dots");
    if (css_class != NULL)
        gtk_widget_add_css_class(label, css_class);
    if (tip != NULL)
        gtk_widget_set_tooltip_text(label, tip);

    /* tied to the label's life: a rebuilt sidebar drops its old handlers */
    g_signal_connect_object(ticker, "tick", G_CALLBACK(on_roster_tick),
                            label, 0);

    return label;
}

static GtkWidget *
agent_row(ClawtWindow *self, JsonObject *agent, guint unread)
{
    GtkWidget *row = adw_action_row_new();
    GtkWidget *box = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);
    const gchar *state = clawt_json_string(agent, "state", "stopped");
    const gchar *agent_id = clawt_json_string(agent, "id", "");
    const gchar *name = clawt_json_string(agent, "name", agent_id);
    gboolean has_avatar = clawt_json_boolean(agent, "has_avatar", FALSE);
    gtk_widget_add_css_class(row, "clawt-agent-row");
    gtk_widget_add_css_class(box, "clawt-agent-caps");
    const gchar *caps = clawt_json_string(agent, "caps", "");
    gint64 depth = json_object_has_member(agent, "mailbox_depth")
                   ? json_object_get_int_member(agent, "mailbox_depth") : 0;

    /*
     * What it is doing, in place of its description while it is doing
     * it.
     *
     * A list of agents that all say "running" answers the wrong
     * question. The one worth answering is whether anything is
     * happening -- and, when it is, who it is happening for: an agent
     * busy for three minutes on a peer's question looks exactly like
     * one busy on yours.
     */
    {
        gboolean busy = json_object_has_member(agent, "busy") &&
                        json_object_get_boolean_member(agent, "busy");
        const gchar *peer = clawt_json_string(agent, "peer", NULL);
        const gchar *description =
            clawt_json_string(agent, "description", "");
        gboolean show_descriptions =
            clawt_appearance_get_show_descriptions(self->appearance);
        g_autofree gchar *activity = NULL;

        /*
         * The queue moved here in full when the trailing edge became the
         * unread count's.  Two numbers in one 281px row, both about
         * "messages" and meaning opposite things, is not readable -- and
         * the depth was already written out here anyway.
         *
         * Said for a stopped agent too, which the badge never was: mail
         * waiting for an agent that is not running is exactly the case
         * durable mailboxes exist for, and that row had no subtitle at
         * all.
         */
        {
            /*
             * What it is doing comes from the library, so that this row,
             * the web client's badge and the CLI's WORK column cannot
             * drift into three descriptions of one field.  What is
             * *waiting* stays here: the queue is merged into the
             * subtitle only in this client, because only this client has
             * nowhere else to put it.
             */
            g_autofree gchar *doing = clawt_agent_activity_label(busy, peer);
            g_autofree gchar *hold = clawt_hold_label(
                clawt_json_boolean(agent, "held", FALSE),
                clawt_json_boolean(agent, "draining", FALSE));

            /*
             * A hold outranks what the agent is doing, because it
             * changes what "working" means: a draining agent is
             * finishing its last turn and will not start another.
             */
            if (hold != NULL && depth > 0)
                activity = g_strdup_printf(
                    "%s \302\267 %" G_GINT64_FORMAT " waiting", hold, depth);
            else if (hold != NULL)
                activity = g_steal_pointer(&hold);
            else if (doing != NULL && depth > 0)
                activity = g_strdup_printf(
                    "%s · %" G_GINT64_FORMAT " waiting", doing, depth);
            else if (doing != NULL)
                activity = g_steal_pointer(&doing);
            else if (depth > 0)
                activity = g_strdup_printf(
                    "%" G_GINT64_FORMAT " waiting to be read", depth);
        }

        /*
         * The description under the name, unless somebody has turned
         * that off -- at which point it becomes the row's tooltip
         * rather than disappearing.  A description is written to be
         * read; what this setting is about is a fleet of ten agents
         * with a paragraph each not fitting on a screen.
         *
         * The *activity* is never hidden.  It is transient status
         * rather than the description -- the comment above already
         * says it stands "in place of its description while it is
         * doing it" -- and a list that stops saying which agents are
         * working answers a different question from the one this
         * setting was turned off to answer.
         */
        clawt_gtk_set_row_text(row,
                               clawt_json_string(agent, "name",
                                                 clawt_json_string(agent, "id", "?")),
                               activity != NULL
                         ? activity
                         : (show_descriptions ? description : NULL));

        if (!show_descriptions && *description != '\0')
            gtk_widget_set_tooltip_text(row, description);

        /* Keep a long description from consuming the whole navigation
         * pane, while retaining the complete text on hover. */
        adw_action_row_set_title_lines(ADW_ACTION_ROW(row), 1);
        adw_action_row_set_subtitle_lines(ADW_ACTION_ROW(row), 2);
        {
            g_autofree gchar *tip = g_strdup_printf("%s\n%s", name,
                activity != NULL ? activity : description);
            gtk_widget_set_tooltip_text(row, tip);
        }

        /*
         * A spinner beside the dot, because a colour that means "busy"
         * is a colour somebody has to learn and movement is not.
         */
        /*
         * And dots when it is waiting (#198 #306): not in a turn, but a
         * wait pending or a task open -- a gate running, say.  Without
         * them such an agent looked exactly like one with nothing to do.
         * The rule is the library's, never both with the spinner.
         */
        switch (clawt_roster_agent_activity(agent)) {
        case CLAWT_AGENT_ACTIVITY_WORKING:
            if (busy) {
                GtkWidget *spinner = gtk_spinner_new();

                gtk_spinner_set_spinning(GTK_SPINNER(spinner), TRUE);
                gtk_widget_set_tooltip_text(spinner, "taking a turn");
                gtk_box_append(GTK_BOX(box), spinner);
            }
            break;
        case CLAWT_AGENT_ACTIVITY_WAITING: {
            g_autofree gchar *tip = clawt_roster_agent_tip(
                agent, g_get_real_time() / G_USEC_PER_SEC);

            gtk_box_append(GTK_BOX(box),
                           clawt_gtk_roster_dots_new(self->roster_ticker,
                                                     "clawt-waiting", tip));
            break;
        }
        case CLAWT_AGENT_ACTIVITY_IDLE:
        default:
            break;
        }
    }

    /*
     * The face, so picking an agent out of the list does not start with
     * reading its name.  Built through the one shared face-builder the
     * transcript and the inspector also call -- three copies of "how is
     * this agent drawn" is how the sidebar ended up as the client that
     * never got a face at all while the transcript header did.
     */
    {
        GtkWidget *face;

        /*
         * The daemon's resolved face, remembered for every other place
         * that draws this agent -- the transcript and the inspector
         * call the same builder without the agent.list entry in hand.
         */
        clawt_gtk_face_note(agent_id, clawt_json_string(agent, "face", NULL));
        face = clawt_gtk_build_avatar(self->client, name, agent_id,
                                      has_avatar,
                                      clawt_json_string(agent, "color", NULL),
                                      32);

        /*
         * The eyes follow the pointer anywhere over the row, not only
         * over the face itself: the row is what a person is pointing
         * at, and a face that looks up only when the pointer is on it
         * would barely move.
         */
        if (CLAWT_GTK_IS_FACE(face))
            clawt_gtk_face_track(CLAWT_GTK_FACE(face), row);

        adw_action_row_add_prefix(ADW_ACTION_ROW(row), face);
    }

    adw_action_row_add_prefix(ADW_ACTION_ROW(row), state_dot(state));

    /*
     * The unread count, and *not* the mailbox depth.
     *
     * This row drew the depth for a long time, tooltipped "messages
     * waiting", and the event handler's own comment called it "what
     * tells you something happened elsewhere".  The intent was right and
     * it was wired to the wrong number: the depth is the agent's inbound
     * queue -- work waiting for it to read -- which is close to the
     * opposite.  An agent that has just answered you has depth 0 and
     * showed nothing, while one buried in peer traffic showed a large
     * number and had said nothing to you at all.
     */
    if (unread > 0 && clawt_gtk_agent_muted(self, agent_id)) {
        /*
         * A muted agent keeps its pill, dimmed, so the operator can still
         * see something is there -- but not the bold title, which is the
         * row asking for attention the mute said not to ask for.
         */
        GtkWidget *pill = unread_badge(unread);

        gtk_widget_add_css_class(pill, "dim-label");
        gtk_widget_add_css_class(pill, "clawt-unread-muted");
        gtk_widget_set_tooltip_text(pill, "Muted: not counted anywhere else");
        gtk_box_append(GTK_BOX(box), pill);
    } else if (unread > 0) {
        gtk_box_append(GTK_BOX(box), unread_badge(unread));

        /*
         * ...and the title goes bold.  Colour is never the only signal
         * here -- the same rule the state dot already follows -- and
         * bold survives both a colourblind reader and a glance.
         */
        gtk_widget_add_css_class(row, "clawt-unread");
    }

    /*
     * A HOST badge is not decoration: an agent that can run commands on
     * the real machine should be visibly different from one that cannot,
     * at a glance, in the list.
     */
    /*
     * Running on somebody else's backend: the conversation may have
     * started afresh, and the answer is coming from a model nobody
     * picked for this agent.  The sentence saying why and until when is
     * the tooltip.
     */
    {
        GtkWidget *fallback = clawt_gtk_failover_badge(agent, TRUE);

        if (fallback != NULL)
            gtk_box_append(GTK_BOX(box), fallback);
    }

    if (strstr(caps, "host-control") != NULL)
        gtk_box_append(GTK_BOX(box),
                       clawt_gtk_badge("HOST", "error",
                                       "this agent can run commands on this machine"));

    /*
     * A Grok bot is a member of the list and not a process.  The badge
     * is the only control it gets: start and stop are not verbs it has.
     */
    if (g_strcmp0(clawt_json_string(agent, "state", ""), "external") == 0)
        gtk_box_append(GTK_BOX(box),
                       clawt_gtk_badge("EXTERNAL", "accent",
                                       "a Grok bot running elsewhere"));

    /*
     * Who may put work on somebody's list.
     *
     * Which of the two badges -- and that it is never both -- is
     * clawt_team_badge_for()'s, in the library, because the web
     * sidebar draws the same pair and two answers to "is this agent a
     * lead" would differ exactly once.  `team_role` has been in
     * `agent.list` since the sidebar learned to group by team and
     * neither client drew it, so the chief was marked and every lead
     * under it was not.
     *
     * No `default:`, so a standing added to the enum draws a -Wswitch
     * warning here rather than silently going unmarked -- which is the
     * failure this whole badge has already had once, and it reports
     * itself to nobody.
     */
    switch (clawt_team_badge_for(
                clawt_json_boolean(agent, "chief_of_staff", FALSE),
                clawt_json_string(agent, "team_role", NULL))) {
    case CLAWT_TEAM_BADGE_CHIEF:
        gtk_box_append(GTK_BOX(box),
                       clawt_gtk_badge("CHIEF", "accent",
                                       "hands work to the other agents"));
        break;
    case CLAWT_TEAM_BADGE_LEAD:
        gtk_box_append(GTK_BOX(box),
                       clawt_gtk_badge("LEAD", "success",
                                       "hands work to its own team"));
        break;
    case CLAWT_TEAM_BADGE_NONE:
        break;
    }

    /* its own tools taken away: it cannot touch the host (VENTURE #431) */
    if (clawt_json_boolean(agent, "confine_tools", FALSE))
        gtk_box_append(GTK_BOX(box),
                       clawt_gtk_badge(clawt_agent_confine_tools_badge(),
                                       "success",
                                       clawt_agent_confine_tools_explanation()));

    /* an ephemeral helper, amber once its work is done and it awaits reaping */
    {
        const gchar *tone = NULL;
        g_autofree gchar *tooltip = NULL;

        if (clawt_ephemeral_badge_for(agent, &tone, &tooltip))
            gtk_box_append(GTK_BOX(box),
                           clawt_gtk_badge("HELPER", clawt_gtk_tone_class(tone),
                                           tooltip));
    }

    adw_action_row_add_suffix(ADW_ACTION_ROW(row), box);

    g_object_set_data_full(G_OBJECT(row), "agent-id",
                           g_strdup(clawt_json_string(agent, "id", "")),
                           g_free);

    /*
     * The context menu decides what to grey out from here rather than
     * asking the daemon again: a right-click has to be instant, and the
     * sidebar was drawn from the same reply a moment ago.
     */
    g_object_set_data_full(G_OBJECT(row), "agent-state", g_strdup(state),
                           g_free);

    /*
     * The team, for the same reason: the context menu's Team submenu
     * ticks the one this agent is already on, and asking the daemon
     * which that is would be a round trip between the click and the
     * menu appearing.
     */
    g_object_set_data_full(G_OBJECT(row), "agent-team",
                           g_strdup(clawt_json_string(agent, "team", "")),
                           g_free);

    /*
     * What kind of machine it has, and whether stopping that machine
     * destroys it.
     *
     * Both come from the daemon rather than being worked out here.
     * Whether a computer type has a machine is a library question, and a
     * client answering it from a list of its own would offer Stop on a
     * backend added later -- or fail to offer it -- with nothing to say
     * which. And `stop_removes` has to be known *before* the menu item
     * is pressed, because for a container the contents do not come back.
     */
    {
        gboolean machine =
            json_object_has_member(agent, "computer_machine") &&
            json_object_get_boolean_member(agent, "computer_machine");
        gboolean removes =
            json_object_has_member(agent, "computer_stop_removes") &&
            json_object_get_boolean_member(agent, "computer_stop_removes");

        g_object_set_data(G_OBJECT(row), "agent-machine",
                          GINT_TO_POINTER(machine));
        g_object_set_data(G_OBJECT(row), "agent-stop-removes",
                          GINT_TO_POINTER(removes));
        g_object_set_data_full(
            G_OBJECT(row), "agent-computer",
            g_strdup(clawt_json_string(agent, "computer", "none")), g_free);
    }

    /*
     * And how it is drawn, which the transcript needs when a run header
     * is built for it.  Kept on the row rather than fetched with
     * agent.show at selection time: the sidebar was drawn from the same
     * reply a moment ago, and a round trip between clicking an agent and
     * seeing its first message is a round trip nobody asked for.
     *
     * "agent-has-avatar" rather than a path: the bytes themselves come
     * from clawt_gtk_avatar_texture()'s own cache, keyed on the agent id
     * clawt_window already carries selected -- a path only ever worked
     * when the client and the daemon shared a filesystem.
     */
    g_object_set_data_full(
        G_OBJECT(row), "agent-has-avatar",
        g_strdup(has_avatar ? "1" : ""), g_free);
    g_object_set_data_full(G_OBJECT(row), "agent-color",
                           g_strdup(clawt_json_string(agent, "color", "")),
                           g_free);

    return row;
}

/* ── Grouping the fleet by team ──────────────────────────────────── */

/*
 * Whether a team is folded away.
 *
 * Kept in the client rather than in clawtilla.yaml. Which teams somebody
 * has collapsed while working on something else is a view preference,
 * like the fonts -- it belongs to the person at this screen, not to the
 * fleet, and syncing it between machines would be actively wrong.
 */
static gboolean
team_is_collapsed(ClawtWindow *self, const gchar *team_id)
{
    if (self->collapsed_teams == NULL || team_id == NULL)
        return FALSE;

    return g_hash_table_contains(self->collapsed_teams, team_id);
}

static void
on_team_header_toggled(GtkButton *button, gpointer user_data)
{
    ClawtWindow *self = user_data;
    const gchar *team_id = g_object_get_data(G_OBJECT(button), "team-id");

    if (team_id == NULL)
        return;

    if (self->collapsed_teams == NULL)
        self->collapsed_teams = g_hash_table_new_full(g_str_hash,
                                                      g_str_equal,
                                                      g_free, NULL);

    if (g_hash_table_contains(self->collapsed_teams, team_id))
        g_hash_table_remove(self->collapsed_teams, team_id);
    else
        g_hash_table_add(self->collapsed_teams, g_strdup(team_id));

    clawt_gtk_refresh_agents(self);
}

/*
 * The teams to choose from, as ids, with "" first for none.
 *
 * Whatever the agent already has is included even when the daemon does
 * not declare it, for the same reason the screen-size row includes an
 * unusual resolution: a combo box that cannot represent the current
 * value replaces it the moment somebody saves the page without touching
 * it.
 */
GtkStringList *
clawt_gtk_team_choices(ClawtWindow *self, const gchar *current, GStrv *out_ids)
{
    g_autoptr(JsonNode) reply = NULL;
    g_autoptr(GPtrArray) ids = g_ptr_array_new_with_free_func(g_free);
    g_autoptr(GPtrArray) labels = g_ptr_array_new_with_free_func(g_free);
    GtkStringList *model;
    gboolean known = FALSE;
    guint i;

    g_ptr_array_add(ids, g_strdup(""));
    g_ptr_array_add(labels, g_strdup("No team"));

    reply = clawt_window_request(self, "team.list", NULL);

    if (reply != NULL) {
        JsonArray *teams =
            json_object_get_array_member(clawt_payload_of(reply), "teams");

        for (i = 0; i < json_array_get_length(teams); i++) {
            JsonObject *team = json_array_get_object_element(teams, i);
            const gchar *id = clawt_json_string(team, "id", "");

            g_ptr_array_add(ids, g_strdup(id));
            g_ptr_array_add(labels,
                            g_strdup(clawt_json_string(team, "name", id)));

            if (g_strcmp0(id, current) == 0)
                known = TRUE;
        }
    }

    if (current != NULL && *current != '\0' && !known) {
        g_ptr_array_add(ids, g_strdup(current));
        g_ptr_array_add(labels,
                        g_strdup_printf("%s (not declared)", current));
    }

    g_ptr_array_add(ids, NULL);
    g_ptr_array_add(labels, NULL);

    model = gtk_string_list_new((const gchar *const *)labels->pdata);

    if (out_ids != NULL)
        *out_ids = (GStrv)g_ptr_array_free(g_steal_pointer(&ids), FALSE);

    return model;
}

/* Which entry in that model matches an agent's current team. */
guint
clawt_gtk_team_index_of(GStrv ids, const gchar *current)
{
    guint i;

    for (i = 0; ids != NULL && ids[i] != NULL; i++) {
        if (g_strcmp0(ids[i], current != NULL ? current : "") == 0)
            return i;
    }

    return 0;
}

/* Whether the fleet declares this team, as opposed to an agent naming it. */
static gboolean
team_is_declared(JsonArray *teams, const gchar *team_id)
{
    guint i;

    for (i = 0; teams != NULL && i < json_array_get_length(teams); i++) {
        JsonObject *team = json_array_get_object_element(teams, i);

        if (g_strcmp0(clawt_json_string(team, "id", ""), team_id) == 0)
            return TRUE;
    }

    return FALSE;
}

/* The team's display name from the team.list reply, or its id. */
static const gchar *
team_display_name(JsonArray *teams, const gchar *team_id)
{
    guint i;

    for (i = 0; teams != NULL && i < json_array_get_length(teams); i++) {
        JsonObject *team = json_array_get_object_element(teams, i);

        if (g_strcmp0(clawt_json_string(team, "id", ""), team_id) == 0)
            return clawt_json_string(team, "name", team_id);
    }

    /*
     * A team the daemon does not declare. The agent still shows, under
     * its own name, rather than vanishing into an "unknown" bucket --
     * the usual cause is a typo, and hiding it is how a typo survives.
     */
    return team_id;
}

static const gchar *
team_description(JsonArray *teams, const gchar *team_id)
{
    guint i;

    if (team_id == NULL)
        return NULL;

    for (i = 0; teams != NULL && i < json_array_get_length(teams); i++) {
        JsonObject *team = json_array_get_object_element(teams, i);

        if (g_strcmp0(clawt_json_string(team, "id", ""), team_id) == 0)
            return clawt_json_string(team, "description", NULL);
    }

    return NULL;
}

/* Defined with the rest of the drag handling, below. */
static gboolean on_team_header_drop(GtkDropTarget *target, const GValue *value,
                                    gdouble x, gdouble y, gpointer user_data);
static GdkDragAction on_drop_hover_enter(GtkDropTarget *target, gdouble x,
                                         gdouble y, gpointer user_data);
static void on_drop_hover_leave(GtkDropTarget *target, gpointer user_data);

/*
 * A team's header: its name, how many of it are running, and a twisty.
 *
 * A GtkButton rather than an activatable row, because the sidebar's rows
 * drive selection -- a header that could be "selected" would put an
 * agent's transcript on screen under a team's name, and there is no
 * agent to show.
 */
static GtkWidget *
team_header_row(ClawtWindow *self,
                const gchar *team_id,
                const gchar *name,
                const gchar *description,
                guint        running,
                guint        total,
                guint        busy,
                guint        waiting)
{
    GtkWidget *row = gtk_list_box_row_new();
    GtkWidget *button = gtk_button_new();
    gtk_widget_add_css_class(row, "clawt-team-header");
    GtkWidget *box = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
    GtkWidget *twisty;
    GtkWidget *label = gtk_label_new(name);
    g_autofree gchar *tally = NULL;
    gboolean collapsed = team_is_collapsed(self, team_id);

    twisty = gtk_image_new_from_icon_name(
        collapsed ? "pan-end-symbolic" : "pan-down-symbolic");

    gtk_widget_add_css_class(label, "heading");
    gtk_label_set_xalign(GTK_LABEL(label), 0.0);
    gtk_widget_set_hexpand(label, TRUE);

    gtk_box_append(GTK_BOX(box), twisty);
    gtk_box_append(GTK_BOX(box), label);

    /*
     * Its tags, small: they are what makes a team the office's custodians
     * or the home of ephemeral helpers, and a renamed team is otherwise
     * indistinguishable from any other in the list.
     */
    if (self->teams_seen != NULL && team_id != NULL) {
        JsonArray *teams = json_object_get_array_member(clawt_payload_of(self->teams_seen),
                                                        "teams");
        guint i;

        for (i = 0; teams != NULL && i < json_array_get_length(teams); i++) {
            JsonObject *team = json_array_get_object_element(teams, i);
            g_autofree gchar *tags = NULL;

            if (g_strcmp0(json_object_get_string_member_with_default(team, "id", ""),
                          team_id) != 0)
                continue;
            tags = clawt_team_tags_label(team);
            if (tags != NULL && *tags != '\0') {
                GtkWidget *mark = clawt_gtk_badge(tags, "dim", tags);

                /* one line in a fixed-width sidebar: shrink and ellipsize, never widen it */
                gtk_label_set_ellipsize(GTK_LABEL(mark), PANGO_ELLIPSIZE_END);
                gtk_widget_add_css_class(mark, "clawt-team-tags");
                gtk_box_append(GTK_BOX(box), mark);
            }
            break;
        }
    }

    /*
     * Running out of total, rather than a single number. "3" could be
     * either, and the question somebody scanning a sidebar is asking is
     * how much of this team is awake.
     */
    /*
     * A spinner when anybody on the team is mid-turn, matching the
     * agent rows underneath: a colour that means "busy" is a colour
     * somebody has to learn and movement is not.
     *
     * It matters most here.  A folded team hides exactly the rows that
     * would have shown it, so the one line standing in for them is the
     * only place left to say the team is working.
     */
    if (busy > 0) {
        GtkWidget *spinner = gtk_spinner_new();

        gtk_spinner_set_spinning(GTK_SPINNER(spinner), TRUE);
        /*
         * Named so `make parity` can see it.  A bare gtk_spinner_new()
         * is not a marker for this feature -- the agent rows have their
         * own spinners, so the check reported OK with the team one
         * removed.  Verified by removing it.
         */
        gtk_widget_add_css_class(spinner, "clawt-team-busy");
        gtk_widget_set_tooltip_text(spinner, "somebody here is taking a turn");
        gtk_box_append(GTK_BOX(box), spinner);
    }

    /*
     * Running out of total, rather than a single number. "3" could be
     * either, and the question somebody scanning a sidebar is asking is
     * how much of this team is awake.
     *
     * And how many of those are working, when any are.  One busy out of
     * seven is a different fleet state from seven out of seven, and a
     * bare spinner collapses the two; the number is left off entirely
     * when it is zero rather than drawn as "0 working", which is a
     * count nobody is looking for taking space on every idle heading.
     */
    /*
     * And waiting beside it (#198 #306), dots like the rows: a folded
     * team whose agents are all between turns on a gate is not an idle
     * team, and this line is the only one left to say so.
     */
    if (waiting > 0) {
        g_autofree gchar *tip = g_strdup_printf(
            waiting == 1 ? "%u agent here is waiting on work in flight"
                         : "%u agents here are waiting on work in flight",
            waiting);

        gtk_box_append(GTK_BOX(box),
                       clawt_gtk_roster_dots_new(self->roster_ticker,
                                                 "clawt-team-waiting", tip));
    }

    {
        g_autofree gchar *counts = clawt_roster_team_text(busy, waiting);

        tally = (counts != NULL)
                ? g_strdup_printf("%s \302\267 %u/%u", counts, running, total)
                : g_strdup_printf("%u/%u", running, total);
    }
    /*
     * One condition, not two.  busy is a subset of running -- the tally
     * enforces it -- so a `busy ? accent : running ? accent : dim` reads
     * as though the two cases differ and cannot.  The spinner above is
     * what says the team is working; this badge says whether it is up.
     */
    gtk_box_append(GTK_BOX(box),
                   clawt_gtk_badge(tally, (running > 0) ? "accent" : "dim",
                                   (busy > 0)
                             ? "agents running on this team, and how many"
                               " are taking a turn"
                             : (waiting > 0)
                             ? "agents running on this team, and how many"
                               " are waiting on work in flight"
                             : "agents running on this team"));

    gtk_button_set_child(GTK_BUTTON(button), box);
    gtk_widget_add_css_class(button, "flat");

    if (description != NULL && *description != '\0')
        gtk_widget_set_tooltip_text(button, description);

    g_object_set_data_full(G_OBJECT(button), "team-id", g_strdup(team_id),
                           g_free);
    g_signal_connect(button, "clicked",
                     G_CALLBACK(on_team_header_toggled), self);

    gtk_list_box_row_set_child(GTK_LIST_BOX_ROW(row), button);

    /*
     * Not selectable and not activatable: it is a heading with a button
     * in it, and arrow-key navigation should step over it to the next
     * agent rather than landing on something that shows nothing.
     */
    gtk_list_box_row_set_selectable(GTK_LIST_BOX_ROW(row), FALSE);
    gtk_list_box_row_set_activatable(GTK_LIST_BOX_ROW(row), FALSE);

    /*
     * And a drop target, so an agent can be dragged onto the team rather
     * than picked from a menu.  On the *row* rather than on the button:
     * the button fills the header, and a target on it would miss the
     * strip of row around it -- which is exactly where somebody aiming
     * at a heading lets go.
     */
    {
        GtkDropTarget *drop = gtk_drop_target_new(G_TYPE_STRING,
                                                  GDK_ACTION_MOVE);

        g_object_set_data(G_OBJECT(row), "window", self);
        g_object_set_data_full(G_OBJECT(row), "team-id", g_strdup(team_id),
                               g_free);
        g_object_set_data_full(G_OBJECT(row), "team-label", g_strdup(name),
                               g_free);

        g_signal_connect(drop, "drop", G_CALLBACK(on_team_header_drop), row);
        g_signal_connect(drop, "enter", G_CALLBACK(on_drop_hover_enter), row);
        g_signal_connect(drop, "leave", G_CALLBACK(on_drop_hover_leave), row);
        gtk_widget_add_controller(row, GTK_EVENT_CONTROLLER(drop));
    }

    return row;
}

/* ── Dragging a row to reorder the fleet, or to change its team ──── */

/*
 * Which team an agent is on, from the row the sidebar drew for it.
 *
 * By id rather than by pointer, for the same reason the drag carries an
 * id: a refresh arriving mid-drag rebuilds every row.  A row that is not
 * there returns NULL, which the caller reads as "we cannot tell" and
 * declines to guess -- a collapsed team's rows are absent, though the
 * row being *dragged* is on screen by definition.
 */
const gchar *
clawt_gtk_agent_row_data(ClawtWindow *self, const gchar *agent_id, const gchar *key)
{
    GtkWidget *child;

    for (child = gtk_widget_get_first_child(GTK_WIDGET(self->sidebar));
         child != NULL;
         child = gtk_widget_get_next_sibling(child)) {
        const gchar *id;

        if (!GTK_IS_LIST_BOX_ROW(child))
            continue;

        id = g_object_get_data(G_OBJECT(child), "agent-id");

        if (id != NULL && g_strcmp0(id, agent_id) == 0)
            return g_object_get_data(G_OBJECT(child), key);
    }

    return NULL;
}

static const gchar *
team_of_agent_row(ClawtWindow *self, const gchar *agent_id)
{
    return clawt_gtk_agent_row_data(self, agent_id, "agent-team");
}

/*
 * Puts @agent_id on @team, and says so.
 *
 * Shared by the header drop and the cross-team row drop, because they
 * are the same operation with different precision about where the agent
 * lands -- and two spellings of "move an agent to a team" would be two
 * behaviours, of which the less-used one would be the wrong one.
 *
 * Returns: %TRUE if the daemon accepted it
 */
/*
 * Which team's group a room row is currently under.
 *
 * By id rather than by widget pointer, for the same reason the agent
 * lookup is: a refresh can arrive from an idle mid-drag and destroy
 * every row.
 */
static const gchar *
team_of_room_row(ClawtWindow *self, const gchar *room_id)
{
    GtkWidget *child;

    for (child = gtk_widget_get_first_child(GTK_WIDGET(self->sidebar));
         child != NULL;
         child = gtk_widget_get_next_sibling(child)) {
        const gchar *id;

        if (!GTK_IS_LIST_BOX_ROW(child))
            continue;

        id = g_object_get_data(G_OBJECT(child), "room-id");

        if (g_strcmp0(id, room_id) == 0)
            return g_object_get_data(G_OBJECT(child), "room-team");
    }

    return NULL;
}

/*
 * Moves a room into a team's group, which is presentation and nothing
 * else: it changes neither who is in the room nor who a message
 * reaches.
 */
static gboolean
move_room_to_team(ClawtWindow *self, const gchar *room_id,
                  const gchar *team, const gchar *team_label)
{
    g_autoptr(JsonNode) reply = NULL;
    g_autofree gchar *message = NULL;

    reply = clawt_window_request(
        self, "room.set",
        clawt_build_payload("room", room_id, "team",
                            team != NULL ? team : "", NULL));

    if (reply == NULL)
        return FALSE;

    message = (team != NULL && *team != '\0')
              ? g_strdup_printf("%s moved to %s.", room_id,
                                team_label != NULL ? team_label : team)
              : g_strdup_printf("%s taken off its team.", room_id);

    clawt_window_toast(self, message);

    return TRUE;
}

static gboolean
move_agent_to_team(ClawtWindow *self, const gchar *agent_id,
                   const gchar *team, const gchar *team_label)
{
    g_autoptr(JsonNode) reply = NULL;
    g_autofree gchar *message = NULL;

    reply = clawt_window_request(
        self, "agent.set",
        clawt_build_payload("agent", agent_id, "key", "team",
                            "value", team != NULL ? team : "", NULL));

    if (reply == NULL)
        return FALSE;

    message = (team != NULL && *team != '\0')
              ? g_strdup_printf("%s moved to %s.", agent_id,
                                team_label != NULL ? team_label : team)
              : g_strdup_printf("%s taken off its team.", agent_id);

    clawt_window_toast(self, message);

    return TRUE;
}

/*
 * Dropping an agent on a team's header puts it on that team.
 *
 * The team only -- where it lands inside the team is left alone.  A
 * header names a group rather than a position, and the group may be
 * folded away, in which case there is no row to place it beside and
 * nothing on screen that would show where it went.  Dropping on a *row*
 * is the gesture that says exactly where.
 */
static gboolean
on_team_header_drop(GtkDropTarget *target, const GValue *value, gdouble x,
                    gdouble y, gpointer user_data)
{
    GtkWidget *header = user_data;
    ClawtWindow *self = g_object_get_data(G_OBJECT(header), "window");
    const gchar *token = g_value_get_string(value);
    const gchar *dragged;
    gboolean dragged_is_a_room;
    const gchar *team = g_object_get_data(G_OBJECT(header), "team-id");
    const gchar *label = g_object_get_data(G_OBJECT(header), "team-label");
    const gchar *was;

    (void)target;
    (void)x;
    (void)y;

    /*
     * Cleared here as well as on ::leave.  A drop does not promise a
     * leave after it, and a heading left lit under a row that has just
     * moved away reads as the drag still being in flight.
     */
    on_drop_hover_leave(NULL, header);

    if (token == NULL || team == NULL || self == NULL)
        return FALSE;

    /* Either kind of row can be dropped onto a heading. */
    dragged_is_a_room = g_str_has_prefix(token, "r:");
    dragged = g_str_has_prefix(token, "a:") || dragged_is_a_room
        ? token + 2 : token;

    /*
     * Already there.  Accepted rather than refused: the drag animating
     * back to where it started reads as "that did not work", and it did
     * work -- there was simply nothing to do.
     */
    was = dragged_is_a_room ? team_of_room_row(self, dragged)
                            : team_of_agent_row(self, dragged);

    if (g_strcmp0(was != NULL ? was : "", team) == 0)
        return TRUE;

    if (dragged_is_a_room) {
        if (!move_room_to_team(self, dragged, team, label))
            return FALSE;
    } else if (!move_agent_to_team(self, dragged, team, label)) {
        return FALSE;
    }

    clawt_gtk_refresh_agents(self);

    return TRUE;
}

/*
 * Highlights a row while something is being dragged over it.
 *
 * Dropping an agent onto a team heading is a gesture nothing else on
 * this screen suggests, so the heading has to say it will accept one.
 * Without it the only way to discover the feature is to try it and watch
 * the drag snap back -- which is also what "not a drop target" looks
 * like, so the two are indistinguishable to whoever tried.
 *
 * Through GtkListBox's own API rather than a class of our own.  It is
 * the styling every list in the desktop uses for this, and it carries
 * the theme with it -- a hand-rolled colour would be right in one theme
 * and wrong in the other, and the whole appearance system here exists
 * because people change theirs.
 */
static GdkDragAction
on_drop_hover_enter(GtkDropTarget *target, gdouble x, gdouble y,
                    gpointer user_data)
{
    GtkWidget *row = user_data;
    GtkWidget *box = gtk_widget_get_ancestor(row, GTK_TYPE_LIST_BOX);

    (void)target;
    (void)x;
    (void)y;

    if (box != NULL)
        gtk_list_box_drag_highlight_row(GTK_LIST_BOX(box),
                                        GTK_LIST_BOX_ROW(row));

    return GDK_ACTION_MOVE;
}

static void
on_drop_hover_leave(GtkDropTarget *target, gpointer user_data)
{
    GtkWidget *box = gtk_widget_get_ancestor(GTK_WIDGET(user_data),
                                             GTK_TYPE_LIST_BOX);

    (void)target;

    /*
     * The list box holds at most one highlight, so unhighlighting is
     * per-list rather than per-row -- and it must happen on leave as
     * well as on drop, or a drag abandoned over a heading leaves it lit
     * until the next one passes through.
     */
    if (box != NULL)
        gtk_list_box_drag_unhighlight_row(GTK_LIST_BOX(box));
}

/*
 * The id travels, not the widget.
 *
 * A row is rebuilt from the daemon's reply on every refresh -- and a
 * refresh can arrive mid-drag, because events are delivered from an idle
 * -- so a pointer to the row being dragged is a pointer that may not
 * exist by the time it is dropped. An id survives that.
 */
static GdkContentProvider *
on_row_drag_prepare(GtkDragSource *source, gdouble x, gdouble y,
                    gpointer user_data)
{
    GtkWidget *row = user_data;
    const gchar *agent_id = g_object_get_data(G_OBJECT(row), "agent-id");
    const gchar *room_id = g_object_get_data(G_OBJECT(row), "room-id");
    g_autofree gchar *token = NULL;

    (void)source;
    (void)x;
    (void)y;

    /*
     * The kind travels with the id, because the drop handler cannot
     * work it out from a bare string: it has to know whether to move a
     * room's team or an agent's, and a room read as an agent silently
     * reaches nobody.  Typing only the reorder frame would not have
     * been enough -- the handler decides that before it builds one.
     */
    if (agent_id != NULL)
        token = g_strconcat("a:", agent_id, NULL);
    else if (room_id != NULL)
        token = g_strconcat("r:", room_id, NULL);
    else
        return NULL;

    return gdk_content_provider_new_typed(G_TYPE_STRING, token);
}

static void
on_row_drag_begin(GtkDragSource *source, GdkDrag *drag, gpointer user_data)
{
    GtkWidget *row = user_data;

    (void)source;
    (void)drag;

    /* Faded, so it is obvious which row is in flight. */
    gtk_widget_set_opacity(row, 0.4);
}

static void
on_row_drag_end(GtkDragSource *source, GdkDrag *drag, gboolean delete,
                gpointer user_data)
{
    (void)source;
    (void)drag;
    (void)delete;

    gtk_widget_set_opacity(GTK_WIDGET(user_data), 1.0);
}

/*
 * Collect the ids in their new order and hand the whole list over.
 *
 * The whole list rather than "move this one here", because the daemon
 * numbers them from what it is given -- so one frame describes the
 * arrangement completely, and a client whose view was a moment stale
 * cannot produce a half-applied reorder.
 */
static gboolean
on_row_drop(GtkDropTarget *target, const GValue *value, gdouble x, gdouble y,
            gpointer user_data)
{
    GtkWidget *onto = user_data;
    ClawtWindow *self = g_object_get_data(G_OBJECT(onto), "window");
    const gchar *token = g_value_get_string(value);
    const gchar *dragged;
    gboolean dragged_is_a_room;
    const gchar *landed = g_object_get_data(G_OBJECT(onto), "agent-id");
    const gchar *onto_team = g_object_get_data(G_OBJECT(onto), "agent-team");
    const gchar *from_team;
    g_autoptr(GString) ids = NULL;
    g_autoptr(JsonNode) reply = NULL;
    GtkWidget *child;
    gint onto_index;
    gboolean after;

    (void)target;
    (void)x;

    on_drop_hover_leave(NULL, onto);

    if (token == NULL || self == NULL)
        return FALSE;

    dragged_is_a_room = g_str_has_prefix(token, "r:");
    dragged = g_str_has_prefix(token, "a:") || dragged_is_a_room
        ? token + 2 : token;

    /* The row it was dropped on is either kind too. */
    if (landed == NULL) {
        landed = g_object_get_data(G_OBJECT(onto), "room-id");
        onto_team = g_object_get_data(G_OBJECT(onto), "room-team");
    }

    if (landed == NULL)
        return FALSE;

    if (g_strcmp0(dragged, landed) == 0)
        return FALSE;

    /*
     * Dropped among another team's agents, so it joins that team.
     *
     * Without this the reorder alone is undone the moment the sidebar
     * redraws: the daemon returns the fleet grouped, so an agent placed
     * below one from another team is sorted straight back under its own
     * heading -- a drop that visibly worked and then reverted, which
     * reads as the sidebar being broken rather than as the drag meaning
     * something narrower than it looked.
     *
     * Read from the row rather than asked for, and before the reorder,
     * so a refusal leaves the arrangement untouched instead of half
     * applied.  The team is set first for the same reason: it is the
     * coarser of the two, and an agent in the right team at the wrong
     * position is a better failure than the reverse.
     */
    from_team = dragged_is_a_room ? team_of_room_row(self, dragged)
                                  : team_of_agent_row(self, dragged);

    if (g_strcmp0(from_team != NULL ? from_team : "",
                  onto_team != NULL ? onto_team : "") != 0) {
        const gchar *label = NULL;

        if (self->teams_seen != NULL && onto_team != NULL)
            label = team_display_name(
                json_object_get_array_member(
                    clawt_payload_of(self->teams_seen), "teams"),
                onto_team);

        if (dragged_is_a_room) {
            if (!move_room_to_team(self, dragged, onto_team, label))
                return FALSE;
        } else if (!move_agent_to_team(self, dragged, onto_team, label)) {
            return FALSE;
        }
    }

    /*
     * Above or below, decided by which half of the row was dropped on.
     * Without this a row can never be placed last, because every drop
     * would put it before something.
     */
    after = y > (gdouble)(gtk_widget_get_height(onto) / 2);

    onto_index = gtk_list_box_row_get_index(GTK_LIST_BOX_ROW(onto));
    ids = g_string_new(NULL);

    for (child = gtk_widget_get_first_child(GTK_WIDGET(self->sidebar));
         child != NULL;
         child = gtk_widget_get_next_sibling(child)) {
        const gchar *agent_id;
        const gchar *room_id;
        g_autofree gchar *entry = NULL;
        gint index;

        if (!GTK_IS_LIST_BOX_ROW(child))
            continue;

        agent_id = g_object_get_data(G_OBJECT(child), "agent-id");
        room_id = g_object_get_data(G_OBJECT(child), "room-id");

        /* A team heading is neither, and is not part of the order. */
        if (agent_id != NULL)
            entry = g_strconcat("a:", agent_id, NULL);
        else if (room_id != NULL)
            entry = g_strconcat("r:", room_id, NULL);
        else
            continue;

        index = gtk_list_box_row_get_index(GTK_LIST_BOX_ROW(child));

        /* Taken out of where it was... */
        if (g_strcmp0(agent_id != NULL ? agent_id : room_id, dragged) == 0)
            continue;

        if (index == onto_index && !after)
            g_string_append_printf(ids, "%s%s", ids->len > 0 ? "," : "",
                                   token);

        g_string_append_printf(ids, "%s%s", ids->len > 0 ? "," : "", entry);

        /* ...and put back beside the row it was dropped on. */
        if (index == onto_index && after)
            g_string_append_printf(ids, ",%s", token);
    }

    reply = clawt_window_request(
        self, "fleet.reorder",
        clawt_build_payload("entries", ids->str, NULL));

    if (reply == NULL)
        return FALSE;

    clawt_gtk_refresh_agents(self);

    return TRUE;
}

/*
 * Both halves on every row: anything can be picked up, and anything can
 * be dropped on.
 */
static void
make_row_draggable(ClawtWindow *self, GtkWidget *row)
{
    GtkDragSource *source = gtk_drag_source_new();
    GtkDropTarget *target = gtk_drop_target_new(G_TYPE_STRING,
                                                GDK_ACTION_MOVE);

    g_object_set_data(G_OBJECT(row), "window", self);

    gtk_drag_source_set_actions(source, GDK_ACTION_MOVE);
    g_signal_connect(source, "prepare", G_CALLBACK(on_row_drag_prepare), row);
    g_signal_connect(source, "drag-begin", G_CALLBACK(on_row_drag_begin), row);
    g_signal_connect(source, "drag-end", G_CALLBACK(on_row_drag_end), row);
    gtk_widget_add_controller(row, GTK_EVENT_CONTROLLER(source));

    g_signal_connect(target, "drop", G_CALLBACK(on_row_drop), row);
    g_signal_connect(target, "enter", G_CALLBACK(on_drop_hover_enter), row);
    g_signal_connect(target, "leave", G_CALLBACK(on_drop_hover_leave), row);
    gtk_widget_add_controller(row, GTK_EVENT_CONTROLLER(target));
}

/*
 * Selection, not activation, is what drives the view.
 *
 * AdwActionRow clears GtkListBoxRow:activatable unless an
 * activatable-widget is set, so ::row-activated never fires for these
 * rows at all -- clicking an agent moved the highlight and nothing else,
 * leaving the previous agent's transcript on screen under the new
 * agent's name.  ::row-selected also covers arrow-key navigation, which
 * activation never did.
 */
/* ── Making a room ───────────────────────────────────────────────── */

typedef struct {
    ClawtWindow *window;
    AdwDialog   *dialog;
    GtkWidget   *id_entry;
    GtkWidget   *name_entry;
    GPtrArray   *checks;   /* GtkCheckButton*, borrowed */
} NewRoomDialog;

static void
new_room_dialog_free(gpointer data, GClosure *closure)
{
    NewRoomDialog *dialog = data;

    (void)closure;

    g_clear_pointer(&dialog->checks, g_ptr_array_unref);
    g_free(dialog);
}

/*
 * Creates the room and, when it has more than two members, says how it
 * delivers.
 *
 * The second half is not decoration: a room of three reaches only the
 * members a message names, and somebody who made one and then typed a
 * greeting into it would otherwise conclude it was broken.
 */
static void
on_new_room_create(GtkButton *button, gpointer user_data)
{
    NewRoomDialog *dialog = user_data;
    ClawtWindow *self = dialog->window;
    const gchar *id = gtk_editable_get_text(GTK_EDITABLE(dialog->id_entry));
    const gchar *name =
        gtk_editable_get_text(GTK_EDITABLE(dialog->name_entry));
    g_autoptr(GString) members = g_string_new(NULL);
    g_autoptr(JsonNode) reply = NULL;
    guint chosen = 0;
    guint i;

    (void)button;

    if (id == NULL || *id == '\0') {
        clawt_window_toast(self, "A room needs a name to be addressed by.");
        return;
    }

    for (i = 0; i < dialog->checks->len; i++) {
        GtkWidget *check = g_ptr_array_index(dialog->checks, i);
        const gchar *agent_id;

        if (!gtk_check_button_get_active(GTK_CHECK_BUTTON(check)))
            continue;

        agent_id = g_object_get_data(G_OBJECT(check), "agent-id");

        if (members->len > 0)
            g_string_append_c(members, ',');

        g_string_append(members, agent_id);
        chosen++;
    }

    if (chosen < 2) {
        clawt_window_toast(self, "Pick at least two agents -- a room with "
                                 "one is the conversation you already have "
                                 "with it.");
        return;
    }

    reply = clawt_window_request(
        self, "room.create",
        clawt_build_payload("room", id, "name",
                            (name != NULL && *name != '\0') ? name : id,
                            "members", members->str, NULL));

    if (reply == NULL)
        return;

    /*
     * More than two members is a group, and a group delivers by
     * mention.  Said now rather than left in the sidebar's subtitle,
     * because this is the moment somebody is about to type in it.
     */
    if (chosen > 2)
        clawt_window_toast(self,
                           "Created. A message there reaches only the "
                           "members you name with @their-id -- everyone "
                           "can still read everything.");
    else
        clawt_window_toast(self, "Created.");

    clawt_gtk_close_dialog(dialog->dialog);
    clawt_gtk_refresh_agents(self);
}

void
clawt_gtk_on_new_room(GtkButton *button, gpointer user_data)
{
    ClawtWindow *self = user_data;
    NewRoomDialog *dialog = g_new0(NewRoomDialog, 1);
    AdwDialog *window = adw_dialog_new();
    GtkWidget *page = adw_preferences_page_new();
    GtkWidget *group = adw_preferences_group_new();
    GtkWidget *members = adw_preferences_group_new();
    GtkWidget *box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 12);
    GtkWidget *create = gtk_button_new_with_label("Create");
    g_autoptr(JsonNode) reply = NULL;
    JsonArray *agents;
    guint i;

    (void)button;

    dialog->window = self;
    dialog->dialog = window;
    dialog->checks = g_ptr_array_new();

    adw_dialog_set_title(window, "New room");
    adw_dialog_set_content_width(window, 460);

    dialog->id_entry = adw_entry_row_new();
    adw_preferences_row_set_use_markup(
        ADW_PREFERENCES_ROW(dialog->id_entry), FALSE);
    adw_preferences_row_set_title(ADW_PREFERENCES_ROW(dialog->id_entry),
                                  "Id");
    adw_preferences_group_add(ADW_PREFERENCES_GROUP(group),
                              dialog->id_entry);

    dialog->name_entry = adw_entry_row_new();
    adw_preferences_row_set_use_markup(
        ADW_PREFERENCES_ROW(dialog->name_entry), FALSE);
    adw_preferences_row_set_title(ADW_PREFERENCES_ROW(dialog->name_entry),
                                  "Name (optional)");
    adw_preferences_group_add(ADW_PREFERENCES_GROUP(group),
                              dialog->name_entry);

    adw_preferences_group_set_description(
        ADW_PREFERENCES_GROUP(members),
        "Everyone here can read everything said in the room. With more "
        "than two, a message is only delivered to the members it names "
        "with @their-id -- so being in a room does not mean answering "
        "everything in it.");

    reply = clawt_window_request(self, "agent.list", NULL);

    if (reply != NULL) {
        agents = json_object_get_array_member(clawt_payload_of(reply),
                                              "agents");

        for (i = 0; i < json_array_get_length(agents); i++) {
            JsonObject *agent = json_array_get_object_element(agents, i);
            const gchar *id = clawt_json_string(agent, "id", "");
            GtkWidget *row = adw_action_row_new();
            GtkWidget *check = gtk_check_button_new();

            clawt_gtk_set_row_text(row, clawt_json_string(agent, "name", id),
                                   id);
            g_object_set_data_full(G_OBJECT(check), "agent-id",
                                   g_strdup(id), g_free);

            /*
             * The switch is the activatable widget rather than the row
             * itself: adw_action_row_set_activatable_widget(row, row)
             * recurses to a segfault while looking exactly right.
             */
            adw_action_row_add_prefix(ADW_ACTION_ROW(row), check);
            adw_action_row_set_activatable_widget(ADW_ACTION_ROW(row),
                                                  check);

            adw_preferences_group_add(ADW_PREFERENCES_GROUP(members), row);
            g_ptr_array_add(dialog->checks, check);
        }
    }

    adw_preferences_page_add(ADW_PREFERENCES_PAGE(page),
                             ADW_PREFERENCES_GROUP(group));
    adw_preferences_page_add(ADW_PREFERENCES_PAGE(page),
                             ADW_PREFERENCES_GROUP(members));

    gtk_widget_add_css_class(create, "suggested-action");
    gtk_widget_set_halign(create, GTK_ALIGN_END);
    gtk_widget_set_margin_end(create, 12);
    gtk_widget_set_margin_bottom(create, 12);

    g_signal_connect_data(create, "clicked",
                          G_CALLBACK(on_new_room_create), dialog,
                          new_room_dialog_free, 0);

    gtk_widget_set_vexpand(page, TRUE);
    gtk_box_append(GTK_BOX(box), page);
    gtk_box_append(GTK_BOX(box), create);

    adw_dialog_set_child(window, box);
    clawt_gtk_present_dialog(window, GTK_WIDGET(self));
}

void
clawt_gtk_on_sidebar_pressed(GtkGestureClick *gesture, gint n_press,
                             gdouble x, gdouble y, gpointer user_data)
{
    ClawtWindow *self = user_data;
    GtkListBoxRow *row;
    const gchar *agent_id;

    (void)gesture;
    (void)x;

    /* Watched, never claimed: the list still selects and drags as before. */
    if (n_press != 1)
        return;

    row = gtk_list_box_get_row_at_y(self->sidebar, (gint)y);

    if (row == NULL || row != gtk_list_box_get_selected_row(self->sidebar))
        return;

    agent_id = g_object_get_data(G_OBJECT(row), "agent-id");

    if (agent_id != NULL && g_strcmp0(agent_id, self->selected_agent) == 0)
        clawt_gtk_reopen_agent(self);
}

void
clawt_gtk_on_row_selected(GtkListBox *box, GtkListBoxRow *row, gpointer user_data)
{
    ClawtWindow *self = user_data;
    const gchar *agent_id;
    const gchar *room_id;

    (void)box;

    /* Emptying the list to rebuild it unselects; that is not a choice. */
    if (row == NULL)
        return;

    agent_id = g_object_get_data(G_OBJECT(row), "agent-id");

    if (agent_id != NULL) {
        clawt_gtk_select_agent(self, agent_id);
        return;
    }

    /*
     * Or a room, which is a first-class entry rather than one of a
     * selected agent's conversations.  A row with neither key does
     * nothing and says nothing, which is how a new kind of row fails
     * invisibly -- so both are read here, in the one handler.
     */
    room_id = g_object_get_data(G_OBJECT(row), "room-id");

    if (room_id != NULL)
        clawt_gtk_select_room(self, room_id);
}

/*
 * One team's heading, remembered so it is never drawn twice.
 */
static void
append_team_header(ClawtWindow *self, JsonArray *teams, JsonArray *agents,
                   const gchar *team_id, GHashTable **emitted)
{
    const gchar *id = (team_id != NULL) ? team_id : "";
    guint running = 0;
    guint total = 0;
    guint busy = 0;
    guint working = 0;
    guint waiting = 0;

    if (g_hash_table_contains(*emitted, id))
        return;

    clawt_team_tally(agents, team_id, &total, &running, &busy);
    /* the library's counts, the same rule the rows draw with */
    clawt_roster_team_tally(agents, team_id, &working, &waiting);

    gtk_list_box_append(
        self->sidebar,
        team_header_row(self, id,
                        (*id != '\0') ? team_display_name(teams, id)
                                      : "No team",
                        team_description(teams, team_id),
                        running, total, working, waiting));

    g_hash_table_add(*emitted, g_strdup(id));
}

/*
 * The headings for every group that sorts before @next and has nobody in
 * it, so that an empty team is still somewhere an agent can be dropped.
 *
 * The order is the daemon's, not a second opinion about it: teamless
 * first, then the declared teams in the order team.list gives them,
 * which is the array `group_position()` indexes into.  Passing NULL for
 * @next means "everything that is left", which is how the teams nobody
 * is on reach the bottom of the list.
 *
 * The teamless group is spelled "", never NULL, and the caller has to
 * fold it: `clawt_json_string(agent, "team", NULL)` answers NULL for an
 * agent whose config has never had the key, so passing it straight
 * through read as "flush everything" and drew all four headings in a
 * row above the whole fleet.  Only for an agent that had never been on
 * a team -- one taken *off* one has `team: ""` and looked perfectly
 * correct, which is why the first probe run showed it in one line and
 * not the four below it.
 *
 * A team an agent names that nobody declared is not in that array at
 * all, and gets no heading from here -- it already gets one from the
 * agent standing in it, and inventing a position for something the
 * daemon sorts by a rule of its own is how the two orders drift apart.
 */
static void
emit_empty_headers_before(ClawtWindow *self, JsonArray *teams,
                          JsonArray *agents, const gchar *next,
                          GHashTable **emitted)
{
    const gchar *want = (next != NULL) ? next : "";
    gboolean to_the_end = (next == NULL);
    guint i;

    /*
     * Teamless comes first, and is emitted even when nobody is teamless
     * -- it is the only place to drop an agent that is being taken off
     * a team, and it disappears exactly when every agent has one, which
     * is when it is needed.
     */
    if (to_the_end || g_strcmp0(want, "") != 0)
        append_team_header(self, teams, agents, "", emitted);

    if (!to_the_end && g_strcmp0(want, "") == 0)
        return;

    for (i = 0; teams != NULL && i < json_array_get_length(teams); i++) {
        JsonObject *team = json_array_get_object_element(teams, i);
        const gchar *id = clawt_json_string(team, "id", "");

        if (!to_the_end && g_strcmp0(id, want) == 0)
            return;

        append_team_header(self, teams, agents, id, emitted);
    }
}

/*
 * Takes the keyboard focus off the rows a refresh is about to destroy.
 *
 * A GtkScrolledWindow scrolls whatever holds the focus into view, and
 * the sidebar is rebuilt from nothing on every daemon event.  Destroying
 * the focused row hands the focus to the list, whose own origin is the
 * first agent, and the fleet jumps to the top -- so somebody reading the
 * bottom of a long sidebar was pulled back to the start every time
 * anything in the fleet spoke.  Parking the focus on the scroller
 * instead moves nothing, because the scroller is not inside the area it
 * scrolls.
 *
 * Returns: (transfer full) (nullable): the agent whose new row should be
 *   given the focus back, or %NULL to leave it parked.  Only a row that
 *   is on screen right now earns that, because grabbing the focus
 *   scrolls the row into view and a refresh must not move the view.
 */
static gchar *
park_sidebar_focus(ClawtWindow *self)
{
    GtkRoot *root = gtk_widget_get_root(GTK_WIDGET(self->sidebar));
    GtkWidget *focus = root != NULL ? gtk_root_get_focus(root) : NULL;
    GtkWidget *row;
    graphene_rect_t bounds;
    const gchar *id;

    if (self->sidebar_scroll == NULL || focus == NULL ||
        !gtk_widget_is_ancestor(focus, GTK_WIDGET(self->sidebar)))
        return NULL;

    /*
     * The focus is on the row itself in practice, but a focusable widget
     * inside one would be a child of it -- so walk up rather than assume.
     */
    for (row = focus; row != NULL && !GTK_IS_LIST_BOX_ROW(row);
         row = gtk_widget_get_parent(row))
        ;

    id = row != NULL ? g_object_get_data(G_OBJECT(row), "agent-id") : NULL;

    /*
     * Read before the focus moves, because the answer is about where the
     * row is on screen and the grab below can scroll.
     */
    if (id != NULL &&
        (!gtk_widget_compute_bounds(row, self->sidebar_scroll, &bounds) ||
         bounds.origin.y + bounds.size.height <= 0.0f ||
         bounds.origin.y >=
             (gfloat)gtk_widget_get_height(self->sidebar_scroll)))
        id = NULL;

    gtk_widget_grab_focus(self->sidebar_scroll);

    return g_strdup(id);
}

/*
 * A room's label, from its members rather than its id.
 *
 * How a room is named is the daemon's business, and a client that takes
 * `dm:a:b` apart is a client that breaks when that changes.  A room
 * somebody named uses that name; one that has none is described by who
 * is in it, which is the only other true thing about it.
 *
 * Returns: (transfer full): the label
 */
static gchar *
room_label(JsonObject *room)
{
    const gchar *id = clawt_json_string(room, "id", "");
    const gchar *name = clawt_json_string(room, "name", NULL);
    JsonArray *members;
    g_autoptr(GString) out = NULL;
    guint i;

    if (name != NULL && *name != '\0' && g_strcmp0(name, id) != 0)
        return g_strdup(name);

    if (!json_object_has_member(room, "members"))
        return g_strdup(id);

    members = json_object_get_array_member(room, "members");
    out = g_string_new(NULL);

    for (i = 0; i < json_array_get_length(members); i++) {
        const gchar *member = json_array_get_string_element(members, i);

        if (g_strcmp0(member, "user") == 0)
            continue;

        if (out->len > 0)
            g_string_append(out, ", ");

        g_string_append(out, member);
    }

    if (out->len == 0)
        return g_strdup(id);

    return g_string_free(g_steal_pointer(&out), FALSE);
}

/*
 * One room in the sidebar, beside the agents.
 *
 * Carries `room-id` where an agent row carries `agent-id`, which is
 * also how every handler tells the two apart -- a row with neither does
 * nothing at all, silently, which is how a new row type fails
 * invisibly.
 */
static GtkWidget *
room_row(ClawtWindow *self, JsonObject *room, guint unread)
{
    GtkWidget *row = adw_action_row_new();
    const gchar *room_id = clawt_json_string(room, "id", "");
    g_autofree gchar *label = room_label(room);
    g_autofree gchar *subtitle = NULL;
    JsonArray *members = json_object_has_member(room, "members")
        ? json_object_get_array_member(room, "members") : NULL;
    guint count = (members != NULL) ? json_array_get_length(members) : 0;

    gtk_widget_add_css_class(row, "clawt-agent-row");

    /*
     * How many are in it, and whether being in it means answering
     * everything.  The second is the thing somebody actually needs to
     * know about a room before they type in it.
     */
    subtitle = clawt_room_sidebar_subtitle(
        room_id, count, clawt_json_boolean(room, "require_mention", FALSE));

    clawt_gtk_set_row_text(row, label, subtitle);

    if (unread > 0)
        adw_action_row_add_suffix(ADW_ACTION_ROW(row), unread_badge(unread));

    g_object_set_data_full(G_OBJECT(row), "room-id", g_strdup(room_id),
                           g_free);
    g_object_set_data_full(G_OBJECT(row), "room-team",
                           g_strdup(clawt_json_string(room, "team", "")),
                           g_free);

    (void)self;

    return row;
}

/*
 * Every room in @team's group, appended after that team's agents.
 *
 * Rooms sit with the agents they concern rather than in a section of
 * their own, which is what "move it wherever you like" has to mean if
 * a team's group is somewhere you can put one.  A room with no team
 * goes with the agents that have none.
 */
static void
append_rooms_for_team(ClawtWindow *self, JsonArray *rooms,
                      const gchar *team, GHashTable *emitted)
{
    guint i;

    if (rooms == NULL)
        return;

    /*
     * The collapse rule lives here rather than at each call site.
     *
     * Two of the three flushes checked it and the third -- the sweep for
     * teams that hold no agents -- did not, and a room skipped by a
     * collapsed team was never entered into @emitted.  So folding a team
     * *moved* its rooms to the bottom of the sidebar instead of hiding
     * them, under whatever heading happened to be last.  A rule applied
     * at two of three call sites is a rule about those two call sites.
     */
    if (team_is_collapsed(self, team != NULL ? team : ""))
        return;

    for (i = 0; i < json_array_get_length(rooms); i++) {
        JsonObject *room = json_array_get_object_element(rooms, i);
        const gchar *id = clawt_json_string(room, "id", "");
        const gchar *room_team = clawt_json_string(room, "team", "");
        GtkWidget *row;

        /*
         * Only rooms somebody made, and each team's "Problems to look
         * at".  A direct conversation is already the agent's own row,
         * and a routine's or a trigger's belongs to that routine or
         * trigger -- listing them here would be three more entries per
         * agent, none of which anybody chose.  The library decides
         * which, so the three clients list the same rooms.
         */
        if (!clawt_room_is_listed(id))
            continue;

        if (g_strcmp0(room_team, team != NULL ? team : "") != 0)
            continue;

        if (g_hash_table_contains(emitted, id))
            continue;

        g_hash_table_add(emitted, g_strdup(id));

        row = room_row(self, room, unread_for(self, id));
        gtk_list_box_append(self->sidebar, row);

        /*
         * An incidents room is placed by its team, not by hand: its
         * order is nowhere in clawtilla.yaml, so a drop would be
         * refused and toasted.
         */
        if (clawt_room_is_declared(id))
            make_row_draggable(self, row);

        if (g_strcmp0(id, self->selected_room_entry) == 0)
            gtk_list_box_select_row(self->sidebar, GTK_LIST_BOX_ROW(row));
    }
}

/* ── Linked fleets, after this one (docs/federation.org) ───────────── */

static void
on_fed_chip_toggled(GtkToggleButton *button, gpointer user_data)
{
    ClawtWindow *self = user_data;
    const gchar *term = g_object_get_data(G_OBJECT(button), "clawt-term");
    guint index;

    if (self->fed_filter == NULL)
        self->fed_filter = g_ptr_array_new_with_free_func(g_free);
    if (g_strcmp0(term, "hidden") == 0)
        self->fed_show_hidden = gtk_toggle_button_get_active(button);
    else if (g_strcmp0(term, "more") == 0)
        self->fed_more_filters = gtk_toggle_button_get_active(button);
    else if (gtk_toggle_button_get_active(button))
        g_ptr_array_add(self->fed_filter, g_strdup(term));
    else if (g_ptr_array_find_with_equal_func(self->fed_filter, term, g_str_equal, &index))
        g_ptr_array_remove_index(self->fed_filter, index);
    clawt_gtk_refresh_agents(self);
}

static gboolean
fed_chip_active(ClawtWindow *self, const gchar *term)
{
    return self->fed_filter != NULL
        && g_ptr_array_find_with_equal_func(self->fed_filter, term, g_str_equal, NULL);
}

/* A row that is part of the list but never selected or activated. */
static GtkWidget *
inert_row(GtkWidget *child)
{
    GtkWidget *row = gtk_list_box_row_new();

    gtk_list_box_row_set_child(GTK_LIST_BOX_ROW(row), child);
    gtk_list_box_row_set_selectable(GTK_LIST_BOX_ROW(row), FALSE);
    gtk_list_box_row_set_activatable(GTK_LIST_BOX_ROW(row), FALSE);
    return row;
}

static GtkWidget *
fed_chip(ClawtWindow *self, const gchar *label, const gchar *term, gboolean active)
{
    GtkWidget *chip = gtk_toggle_button_new_with_label(label);

    /* Small and as wide as its words, so several share a line. */
    gtk_widget_add_css_class(chip, "flat");
    gtk_widget_add_css_class(chip, "caption");
    gtk_widget_add_css_class(chip, "clawt-fed-chip");
    gtk_widget_set_halign(chip, GTK_ALIGN_START);
    gtk_widget_set_hexpand(chip, FALSE);
    gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(chip), active);
    g_object_set_data_full(G_OBJECT(chip), "clawt-term", g_strdup(term), g_free);
    g_signal_connect(chip, "toggled", G_CALLBACK(on_fed_chip_toggled), self);
    return chip;
}

/* One linked fleet's heading: dot, name, tier badge, owner, tags, fold. */
static GtkWidget *
fed_header(ClawtWindow *self, JsonObject *fleet, guint shown)
{
    const gchar *alias = clawt_json_string(fleet, "alias", "?");
    g_autofree gchar *key = g_strdup_printf("fleet:%s", alias);
    gboolean collapsed = team_is_collapsed(self, key);
    GtkWidget *box = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);
    GtkWidget *fold = gtk_button_new_from_icon_name(collapsed ? "pan-end-symbolic"
                                                              : "pan-down-symbolic");
    GtkWidget *dot = gtk_label_new(clawt_fed_health_glyph(clawt_json_string(fleet, "health", NULL)));
    GtkWidget *name = gtk_label_new(clawt_json_string(fleet, "label", alias));
    GtkWidget *tier = gtk_label_new(clawt_json_string(fleet, "tier", ""));
    GtkWidget *count;
    g_autofree gchar *tooltip = clawt_fed_peer_summary(fleet);
    g_autofree gchar *tally = g_strdup_printf("%u", shown);

    gtk_widget_add_css_class(fold, "flat");
    gtk_widget_add_css_class(fold, "circular");
    g_object_set_data_full(G_OBJECT(fold), "team-id", g_strdup(key), g_free);
    g_signal_connect(fold, "clicked", G_CALLBACK(on_team_header_toggled), self);
    gtk_box_append(GTK_BOX(box), fold);

    gtk_widget_add_css_class(dot, "clawt-fed-health");
    {
        const gchar *tone = clawt_json_string(fleet, "health_tone", "neutral");
        gtk_widget_add_css_class(dot, g_strcmp0(tone, "neutral") == 0 ? "dim-label" : tone);
    }
    gtk_box_append(GTK_BOX(box), dot);

    gtk_label_set_ellipsize(GTK_LABEL(name), PANGO_ELLIPSIZE_END);
    gtk_label_set_xalign(GTK_LABEL(name), 0);
    gtk_widget_set_hexpand(name, TRUE);
    gtk_widget_add_css_class(name, "heading");
    gtk_box_append(GTK_BOX(box), name);

    gtk_widget_add_css_class(tier, "caption");
    gtk_widget_add_css_class(tier, "clawt-fed-tier");
    {
        const gchar *tone = clawt_json_string(fleet, "tier_tone", "neutral");
        gtk_widget_add_css_class(tier, g_strcmp0(tone, "neutral") == 0 ? "dim-label" : tone);
    }
    gtk_box_append(GTK_BOX(box), tier);

    /* The link's weather (0.71.0): its traffic as a sparkline, the rest on hover. */
    {
        g_autofree gchar *spark = clawt_fed_traffic_spark(fleet);
        g_autofree gchar *weather = clawt_fed_weather_line(fleet);
        g_autofree gchar *full = *weather != '\0'
            ? g_strdup_printf("%s\n%s", tooltip, weather) : g_strdup(tooltip);

        if (*spark != '\0') {
            GtkWidget *bars = gtk_label_new(spark);
            gtk_widget_add_css_class(bars, "dim-label");
            gtk_widget_add_css_class(bars, "caption");
            gtk_widget_add_css_class(bars, "clawt-fed-weather");
            gtk_box_append(GTK_BOX(box), bars);
        }
        g_free(tooltip);
        tooltip = g_steal_pointer(&full);
    }

    count = gtk_label_new(tally);
    gtk_widget_add_css_class(count, "dim-label");
    gtk_widget_add_css_class(count, "caption");
    gtk_box_append(GTK_BOX(box), count);

    gtk_widget_set_tooltip_text(box, tooltip);
    gtk_widget_set_margin_top(box, 10);
    gtk_widget_set_margin_start(box, 6);
    gtk_widget_set_margin_end(box, 12);
    if (clawt_json_boolean(fleet, "muted", FALSE) || clawt_json_boolean(fleet, "hidden", FALSE))
        gtk_widget_add_css_class(box, "dim-label");
    gtk_widget_add_css_class(box, "clawt-fed-section");
    return inert_row(box);
}

/*
 * A remote agent clicked: the daemon makes (or finds) the conversation
 * with it -- a `fed:` room -- and it opens like any room.
 */
static void
on_fed_agent_pressed(GtkGestureClick *gesture, gint n_press, gdouble x, gdouble y,
                     gpointer user_data)
{
    ClawtWindow *self = user_data;
    GtkWidget *row = gtk_event_controller_get_widget(GTK_EVENT_CONTROLLER(gesture));
    const gchar *ref = g_object_get_data(G_OBJECT(row), "clawt-ref");
    g_autoptr(JsonBuilder) b = json_builder_new();
    g_autoptr(JsonNode) reply = NULL;
    const gchar *room;

    (void)n_press; (void)x; (void)y;
    if (ref == NULL)
        return;
    json_builder_begin_object(b);
    json_builder_set_member_name(b, "ref");
    json_builder_add_string_value(b, ref);
    json_builder_end_object(b);
    reply = clawt_window_request(self, "federation.open", json_builder_get_root(b));
    room = reply != NULL ? clawt_json_string(clawt_payload_of(reply), "room", NULL) : NULL;
    if (room != NULL)
        clawt_gtk_select_room(self, room);
}

static GtkWidget *
fed_agent_row(ClawtWindow *self, JsonObject *fleet, JsonObject *agent)
{
    const gchar *tone = NULL;
    const gchar *presence = clawt_fed_agent_presence(agent, &tone);
    GtkWidget *row = adw_action_row_new();
    GtkWidget *dot = gtk_label_new("\342\227\217");
    g_autofree gchar *subtitle = g_strdup_printf(
        "%s%s%s", presence,
        clawt_json_string(agent, "team", NULL) != NULL ? " \302\267 " : "",
        clawt_json_string(agent, "team", ""));
    g_autofree gchar *details = clawt_fed_agent_details(fleet, agent);
    g_autofree gchar *tip = g_strdup_printf(
        "%s%s%s, in %s. Click to write to them; their fleet's grant decides whether it lands.",
        details != NULL ? details : "", details != NULL ? "\n\n" : "",
        clawt_json_string(agent, "ref", "?"), clawt_json_string(fleet, "label", "?"));
    GtkGesture *click = gtk_gesture_click_new();

    adw_preferences_row_set_use_markup(ADW_PREFERENCES_ROW(row), FALSE);
    adw_preferences_row_set_title(ADW_PREFERENCES_ROW(row), clawt_json_string(agent, "name", "?"));
    adw_action_row_set_subtitle(ADW_ACTION_ROW(row), subtitle);
    /* "neutral" is the library's word and no libadwaita class: grey it */
    gtk_widget_add_css_class(dot, g_strcmp0(tone, "neutral") == 0 ? "dim-label" : tone);
    gtk_widget_add_css_class(dot, "caption");
    adw_action_row_add_prefix(ADW_ACTION_ROW(row), dot);
    /* Only an owned link names its leads (VENTURE #233); details are in the tooltip. */
    if (clawt_fed_agent_is_lead(fleet, agent))
        adw_action_row_add_suffix(ADW_ACTION_ROW(row),
                                  clawt_gtk_badge("LEAD", "success",
                                                  "leads its team in that fleet"));
    gtk_widget_set_tooltip_text(row, tip);
    gtk_list_box_row_set_selectable(GTK_LIST_BOX_ROW(row), FALSE);
    gtk_list_box_row_set_activatable(GTK_LIST_BOX_ROW(row), FALSE);
    gtk_widget_add_css_class(row, "clawt-fed-agent");
    g_object_set_data_full(G_OBJECT(row), "clawt-ref",
                           g_strdup(clawt_json_string(agent, "ref", "")), g_free);
    g_signal_connect(click, "pressed", G_CALLBACK(on_fed_agent_pressed), self);
    gtk_widget_add_controller(row, GTK_EVENT_CONTROLLER(click));
    return row;
}

/*
 * One task this fleet handed a linked fleet (VENTURE #233), listed under
 * it: its title, then its state and who has it.  Not a link of its own;
 * the task list is where it is opened.
 */
static GtkWidget *
fed_task_row(JsonObject *task)
{
    GtkWidget *row = adw_action_row_new();
    GtkWidget *glyph = gtk_label_new("\342\206\227");
    g_autofree gchar *subtitle = g_strdup_printf(
        "%s%s%s", clawt_json_string(task, "state", "unknown"),
        clawt_json_string(task, "assignee", NULL) != NULL ? " \302\267 " : "",
        clawt_json_string(task, "assignee", ""));
    g_autofree gchar *tip = g_strdup_printf("%s, handed to that fleet from here.",
                                            clawt_json_string(task, "id", "?"));
    const gchar *title = clawt_json_string(task, "title", NULL);

    adw_preferences_row_set_use_markup(ADW_PREFERENCES_ROW(row), FALSE);
    adw_preferences_row_set_title(ADW_PREFERENCES_ROW(row),
                                  title != NULL && *title != '\0'
                                  ? title : clawt_json_string(task, "id", "?"));
    adw_action_row_set_subtitle(ADW_ACTION_ROW(row), subtitle);
    gtk_widget_add_css_class(glyph, "dim-label");
    gtk_widget_add_css_class(glyph, "caption");
    adw_action_row_add_prefix(ADW_ACTION_ROW(row), glyph);
    gtk_widget_set_tooltip_text(row, tip);
    gtk_list_box_row_set_selectable(GTK_LIST_BOX_ROW(row), FALSE);
    gtk_list_box_row_set_activatable(GTK_LIST_BOX_ROW(row), FALSE);
    gtk_widget_add_css_class(row, "clawt-fed-task");
    return row;
}

/*
 * The linked fleets, one section each after this fleet's own: chips to
 * filter them (from clawt_fed_filter_chips(), so every client offers the
 * same), then each fleet that passes, with the agents it lets us see.
 */
static void
append_fleets(ClawtWindow *self, JsonArray *fleets)
{
    g_autoptr(GPtrArray) chips = NULL;
    g_autoptr(GPtrArray) terms = g_ptr_array_new();
    GtkWidget *bar;
    gboolean any_hidden = FALSE;
    guint i;

    /* Kept for the banner over a fed: conversation. */
    g_clear_pointer(&self->fed_fleets, json_array_unref);
    if (fleets != NULL)
        self->fed_fleets = json_array_ref(fleets);

    if (fleets == NULL || json_array_get_length(fleets) == 0)
        return;

    chips = clawt_fed_filter_chips(fleets);
    for (i = 0; self->fed_filter != NULL && i < self->fed_filter->len; i++)
        g_ptr_array_add(terms, g_ptr_array_index(self->fed_filter, i));
    g_ptr_array_add(terms, NULL);
    for (i = 0; i < json_array_get_length(fleets); i++)
        if (clawt_json_boolean(json_array_get_object_element(fleets, i), "hidden", FALSE))
            any_hidden = TRUE;

    {
        GtkWidget *title = gtk_label_new("Linked fleets");
        gtk_label_set_xalign(GTK_LABEL(title), 0);
        gtk_widget_add_css_class(title, "caption-heading");
        gtk_widget_add_css_class(title, "dim-label");
        gtk_widget_set_margin_top(title, 14);
        gtk_widget_set_margin_start(title, 12);
        gtk_list_box_append(self->sidebar, inert_row(title));
    }

    bar = gtk_flow_box_new();
    gtk_flow_box_set_selection_mode(GTK_FLOW_BOX(bar), GTK_SELECTION_NONE);
    gtk_flow_box_set_min_children_per_line(GTK_FLOW_BOX(bar), 3);
    gtk_flow_box_set_max_children_per_line(GTK_FLOW_BOX(bar), 12);
    gtk_flow_box_set_column_spacing(GTK_FLOW_BOX(bar), 4);
    gtk_flow_box_set_row_spacing(GTK_FLOW_BOX(bar), 4);
    gtk_widget_set_margin_start(bar, 8);
    gtk_widget_set_margin_end(bar, 8);
    gtk_widget_add_css_class(bar, "clawt-fed-chips");
    /*
     * Online and the tiers always; owners and tags behind "More", unless
     * one of them is switched on -- a filter in force is never hidden.
     */
    {
        gboolean extra = FALSE;
        for (i = 0; i < chips->len; i++) {
            ClawtFedChip *chip = g_ptr_array_index(chips, i);
            gboolean basic = g_strcmp0(chip->kind, "online") == 0
                || g_strcmp0(chip->kind, "tier") == 0;
            gboolean on = fed_chip_active(self, chip->term);
            if (!basic)
                extra = TRUE;
            if (!basic && !on && !self->fed_more_filters)
                continue;
            gtk_flow_box_append(GTK_FLOW_BOX(bar), fed_chip(self, chip->label, chip->term, on));
        }
        if (extra)
            gtk_flow_box_append(GTK_FLOW_BOX(bar),
                                fed_chip(self, self->fed_more_filters ? "Fewer" : "More\342\200\246",
                                         "more", self->fed_more_filters));
    }
    if (any_hidden)
        gtk_flow_box_append(GTK_FLOW_BOX(bar),
                            fed_chip(self, "Show hidden", "hidden", self->fed_show_hidden));
    gtk_list_box_append(self->sidebar, inert_row(bar));

    for (i = 0; i < json_array_get_length(fleets); i++) {
        JsonObject *fleet = json_array_get_object_element(fleets, i);
        JsonArray *agents = json_object_get_array_member(fleet, "agents");
        g_autofree gchar *key = g_strdup_printf("fleet:%s", clawt_json_string(fleet, "alias", ""));
        guint n = agents != NULL ? json_array_get_length(agents) : 0;
        guint j;

        if (!clawt_fed_filter_matches(fleet, (gchar **)terms->pdata, self->fed_show_hidden))
            continue;
        gtk_list_box_append(self->sidebar, fed_header(self, fleet, n));
        if (team_is_collapsed(self, key))
            continue;
        for (j = 0; j < n; j++)
            gtk_list_box_append(self->sidebar,
                                fed_agent_row(self, fleet, json_array_get_object_element(agents, j)));
        /* The work handed to it from here, under its people (VENTURE #233). */
        {
            g_autoptr(GPtrArray) handed = clawt_fed_fleet_tasks(fleet);

            for (j = 0; j < handed->len; j++)
                gtk_list_box_append(self->sidebar, fed_task_row(g_ptr_array_index(handed, j)));
        }
    }
}

static void
refresh_agents_once(ClawtWindow *self)
{
    g_autoptr(JsonNode) reply = NULL;
    JsonArray *agents;
    g_autoptr(JsonNode) team_reply = NULL;
    g_autofree gchar *shown_team = NULL;
    g_autofree gchar *refocus = NULL;
    JsonArray *teams = NULL;
    g_autoptr(JsonNode) room_reply = NULL;
    JsonArray *rooms = NULL;
    g_autoptr(GHashTable) emitted = g_hash_table_new_full(g_str_hash,
                                                          g_str_equal,
                                                          g_free, NULL);
    g_autoptr(GHashTable) rooms_emitted = g_hash_table_new_full(g_str_hash,
                                                                g_str_equal,
                                                                g_free, NULL);
    guint typing_edges;
    guint i;

    typing_edges = self->typing_edges;
    reply = clawt_window_request(self, "agent.list", NULL);

    if (reply == NULL)
        return;

    /*
     * The teams' names and descriptions, which the agent list does not
     * carry -- it names an agent's team by id and nothing more. A daemon
     * too old to know the frame simply answers nothing and the sidebar
     * falls back to ids, which is a worse label and not a broken window.
     */
    team_reply = clawt_window_request(self, "team.list", NULL);

    if (team_reply != NULL)
        teams = json_object_get_array_member(clawt_payload_of(team_reply),
                                             "teams");

    /*
     * And the rooms, already ordered by the daemon.  Sorting them here
     * would be a second answer to what order the sidebar is in, and the
     * two would differ exactly once.
     */
    room_reply = clawt_window_request(self, "room.list", NULL);

    if (room_reply != NULL)
        rooms = json_object_get_array_member(clawt_payload_of(room_reply),
                                             "rooms");

    /*
     * Kept for the context menu, which needs the same list and cannot
     * afford to fetch it.  A daemon that answered nothing leaves the
     * previous list in place rather than emptying it: a menu offering
     * only "No team" reads as a fleet with no teams, which is a
     * different and wrong statement from "we could not ask".
     */
    if (team_reply != NULL) {
        g_clear_pointer(&self->teams_seen, json_node_unref);
        self->teams_seen = json_node_ref(team_reply);
    }

    /*
     * Before anything is torn down, because it is about the row that has
     * the focus now.
     */
    refocus = park_sidebar_focus(self);

    clawt_gtk_clear_list(self->sidebar);

    agents = json_object_get_array_member(clawt_payload_of(reply), "agents");

    /*
     * Which room is whose conversation, from the daemon's own answer.
     *
     * Rebuilt on every listing rather than kept, so an agent added,
     * removed or renamed cannot leave a stale entry behind pointing an
     * arriving message at somebody who is not there.
     */
    g_hash_table_remove_all(self->dm_rooms);
    g_hash_table_remove_all(self->sidebar_rooms);
    clawt_gtk_forget_room_members(self);

    for (i = 0; i < json_array_get_length(agents); i++) {
        JsonObject *agent = json_array_get_object_element(agents, i);
        const gchar *dm = clawt_json_string(agent, "dm_room", NULL);

        if (dm != NULL) {
            g_hash_table_insert(self->dm_rooms, g_strdup(dm),
                                g_strdup(clawt_json_string(agent, "id", "")));
            g_hash_table_add(self->sidebar_rooms, g_strdup(dm));
        }
    }

    /*
     * And the declared rooms, which have rows of their own.  Rebuilt
     * from the listing every time rather than kept, so a room removed
     * cannot leave a countable key behind that nothing can clear.
     */
    for (i = 0; rooms != NULL && i < json_array_get_length(rooms); i++) {
        JsonObject *room = json_array_get_object_element(rooms, i);

        if (clawt_room_is_listed(clawt_json_string(room, "id", "")))
            g_hash_table_add(self->sidebar_rooms,
                             g_strdup(clawt_json_string(room, "id", "")));

        /*
         * Its roster, for the `@` completion.  Every room rather than
         * the open one: selecting a room does not fetch a listing, so a
         * roster kept only for the selection would arrive one unrelated
         * event too late and the completion would do nothing until
         * then.
         */
        clawt_gtk_note_room_members(self, clawt_json_string(room, "id", ""),
                                    json_object_get_member(room, "members"));
        clawt_gtk_note_room_mention_names(self, clawt_json_string(room, "id", ""),
                                          json_object_get_member(room, "mention_names"));
    }

    /*
     * The daemon's counts, which are the ones every client shares: a
     * conversation read in another window, or before a restart, is read
     * here too.  Taken on every listing rather than once at connect, so
     * an event this client missed cannot leave a pill wrong until the
     * next reconnect.  A daemon that holds no marks leaves the table to
     * the live count, as before.
     *
     * selection-now: the room on screen now is the one that is read.
     */
    clawt_unread_seed(self->unread, rooms, self->sidebar_rooms,
                      self->selected_room);

    /*
     * Anything the sidebar no longer draws stops being counted.  Without
     * this a removed agent's -- or a removed room's -- number stays in
     * the Chat tab total for ever, pointing at a row nobody can open.
     */
    {
        GHashTableIter iter;
        gpointer key;

        g_hash_table_iter_init(&iter, self->unread);

        while (g_hash_table_iter_next(&iter, &key, NULL)) {
            if (!g_hash_table_contains(self->sidebar_rooms, key))
                g_hash_table_iter_remove(&iter);
        }
    }

    clawt_gtk_update_unread_tab(self);

    /*
     * One ticker for every waiting row and header, and none at all
     * while nobody waits.  Decided from the listing being drawn, so it
     * follows the pushed events that asked for it.
     */
    clawt_roster_ticker_set_wanted(self->roster_ticker,
                                   clawt_roster_any_waiting(agents));

    if (json_array_get_length(agents) == 0) {
        GtkWidget *row = adw_action_row_new();

        clawt_gtk_set_row_text(row, "No agents yet", "Use the + button to add one");
        gtk_list_box_append(self->sidebar, row);

        /*
         * And any rooms, which the loop below never reaches because it
         * walks agents.  A fleet with no agents has no rooms worth
         * having either -- but a config declaring both, with the agents
         * removed, would otherwise show a sidebar that has silently
         * lost them.
         */
        append_rooms_for_team(self, rooms, "", rooms_emitted);
        if (json_object_has_member(clawt_payload_of(reply), "fleets"))
            append_fleets(self, json_object_get_array_member(clawt_payload_of(reply), "fleets"));
        return;
    }

    for (i = 0; i < json_array_get_length(agents); i++) {
        JsonObject *agent = json_array_get_object_element(agents, i);
        const gchar *team = clawt_json_string(agent, "team", NULL);
        GtkWidget *row;

        /*
         * A header whenever the team changes, which works because the
         * daemon returns agents grouped by team already. Doing the
         * grouping here as well would be a second answer to what order
         * the fleet is in.
         *
         * The headers a team with no agents would not get are filled in
         * around it, in the daemon's own group order.  They are not
         * decoration: a heading is what an agent is dragged onto, so
         * without them a team somebody has just created cannot be filled
         * -- which is precisely when they would reach for it -- and a
         * fleet where everyone has a team has nothing to drag back out
         * to.  A gesture that works in one direction only reads as
         * broken rather than as narrow.
         */
        if (g_strcmp0(team, shown_team) != 0 || i == 0) {
            /*
             * The outgoing team's rooms, before the next heading takes
             * the floor -- so a room sits under the team it was put in
             * rather than at the end of the list.
             */
            if (i > 0)
                append_rooms_for_team(self, rooms, shown_team,
                                      rooms_emitted);

            emit_empty_headers_before(self, teams, agents,
                                      team != NULL ? team : "", &emitted);
            append_team_header(self, teams, agents, team, &emitted);

            g_free(shown_team);
            shown_team = g_strdup(team);
        }

        /*
         * Folded away, but still counted -- the header's tally is what
         * makes collapsing safe, because it says what is behind it.
         */
        /*
         * The inspector's "On fallback" row, from the same listing, in
         * place -- before the fold below, which skips the row but not
         * the agent somebody has open.
         */
        if (g_strcmp0(clawt_json_string(agent, "id", ""),
                      self->selected_agent) == 0)
            clawt_gtk_inspector_sync_failover(self, agent);

        if (team_is_collapsed(self, team != NULL ? team : ""))
            continue;

        row = agent_row(self, agent,
                       unread_for(self,
                                  clawt_json_string(agent, "dm_room", "")));
        gtk_list_box_append(self->sidebar, row);

        /*
         * After the append, because a drop reads the row's index and a
         * row that is not in the list yet does not have one.
         */
        make_row_draggable(self, row);

        /*
         * The focus back onto the agent that had it, now that its row is
         * a different object.  park_sidebar_focus() has already decided
         * this is safe -- the row it names was on screen a moment ago,
         * so the scroll this grab asks for finds it already in view.
         */
        if (refocus != NULL &&
            g_strcmp0(clawt_json_string(agent, "id", ""), refocus) == 0)
            gtk_widget_grab_focus(row);

        /*
         * Keep the current selection across a refresh, and make the very
         * first refresh pick something.  Both go through
         * gtk_list_box_select_row() rather than select_agent() so the
         * highlight and self->selected_agent can never disagree -- they
         * did, and the sidebar showed no selection at all until the
         * second refresh.
         */
        if (g_strcmp0(clawt_json_string(agent, "id", ""),
                      self->selected_agent) == 0 ||
            (self->selected_agent == NULL &&
             self->selected_room_entry == NULL && i == 0))
            gtk_list_box_select_row(self->sidebar, GTK_LIST_BOX_ROW(row));

        /*
         * Stop follows the selected agent's own row.
         *
         * Done here as well as on the typing event, because a typing
         * frame only arrives on a transition: selecting an agent that is
         * already mid-turn, or reconnecting to a daemon that has been
         * working the whole time, produces no event at all and the
         * button would never appear.
         */
        if (g_strcmp0(clawt_json_string(agent, "id", ""),
                      self->selected_agent) == 0) {
            self->selected_can_interrupt =
                strstr(clawt_json_string(agent, "caps", ""),
                       "interrupt") != NULL;

            clawt_gtk_sync_stop_turn(self,
                                     clawt_json_boolean(agent, "busy", FALSE));

            /*
             * An agent that died mid-turn, or whose last frame was missed,
             * says so here and nowhere else, so its line goes too.  Not
             * "delivered -- waiting", which names no turn, and not on a
             * listing older than a frame that has come in since.
             */
            if (!clawt_json_boolean(agent, "busy", FALSE) &&
                typing_edges == self->typing_edges &&
                g_hash_table_size(self->typing_rooms) > 0) {
                g_hash_table_remove_all(self->typing_rooms);
                clawt_gtk_set_activity(self, NULL);
                clawt_gtk_steps_seal(self);
            }
        }
    }

    /* The last team's rooms, which no following header will flush. */
    append_rooms_for_team(self, rooms, shown_team, rooms_emitted);

    /* Whatever the fleet declares and nobody is on yet, at the bottom. */
    emit_empty_headers_before(self, teams, agents, NULL, &emitted);

    /*
     * And any room whose team holds no agents at all, which the loop
     * above never reaches: it walks agents, so a team with none of them
     * is a heading it never stands under.  A room that vanished because
     * the last agent left its team would read as a room that was
     * deleted.
     */
    if (rooms != NULL) {
        for (i = 0; i < json_array_get_length(rooms); i++) {
            JsonObject *room = json_array_get_object_element(rooms, i);

            append_rooms_for_team(self, rooms,
                                  clawt_json_string(room, "team", ""),
                                  rooms_emitted);
        }
    }

    /* Then every linked fleet, after this one's own. */
    if (json_object_has_member(clawt_payload_of(reply), "fleets"))
        append_fleets(self, json_object_get_array_member(clawt_payload_of(reply), "fleets"));
}

void
clawt_gtk_refresh_agents(ClawtWindow *self)
{
    if (!clawt_gtk_refresh_enter(self, CLAWT_REFRESH_AGENTS))
        return;

    do {
        refresh_agents_once(self);
    } while (clawt_gtk_refresh_repeat(self, CLAWT_REFRESH_AGENTS));
}

/* ── The sidebar's context menu ───────────────────────────────────── */

/*
 * Start, stop and restart without leaving the conversation.
 *
 * These live on the Agent tab too, but reaching for them meant leaving
 * the chat, acting, and coming back -- three navigations for the thing
 * you do most often to an agent.
 */
static void
on_menu_action(GSimpleAction *action, GVariant *parameter, gpointer user_data)
{
    ClawtWindow *self = user_data;
    const gchar *name = g_action_get_name(G_ACTION(action));
    /*
     * Copied before anything asks the daemon: the next right-click frees
     * the one the menu holds, and names another agent in its place.
     */
    g_autofree gchar *agent = g_strdup(self->menu_agent);

    (void)parameter;

    /*
     * Delete is the one item that does open the agent: its dialog is the
     * inspector's, which reads the machine it may also delete from the
     * agent on screen, and asking "delete this?" about an agent you are
     * not looking at is how the wrong one goes.
     */
    if (g_strcmp0(name, "delete") == 0) {
        if (agent == NULL)
            agent = g_strdup(self->selected_agent);

        if (agent != NULL && g_strcmp0(agent, self->selected_agent) != 0)
            clawt_gtk_select_agent(self, agent);

        /* named: another may have been chosen while that one was opened */
        clawt_gtk_delete_agent(self, agent);
        return;
    }

    /*
     * The Rehearse form on this agent (VENTURE #148).  It does not open
     * the agent: the form names it, and the copy is what does the work.
     */
    if (g_strcmp0(name, "rehearse") == 0) {
        clawt_gtk_open_rehearse_form(self, agent);
        return;
    }

    /* Silenced, or let through again, for every client. */
    if (g_strcmp0(name, "mute") == 0) {
        clawt_gtk_set_agent_muted(self, agent,
                                  !clawt_gtk_agent_muted(self, agent));
        return;
    }

    /*
     * The conversation the right-click was on, read for every client:
     * the pill here goes when the daemon's `room.read` event comes back,
     * the same path a read in any other client takes.
     */
    if (g_strcmp0(name, "mark-read") == 0) {
        if (self->menu_read_room != NULL &&
            g_hash_table_remove(self->unread, self->menu_read_room))
            clawt_gtk_update_unread_tab(self);

        clawt_gtk_mark_room_read(self, self->menu_read_room, NULL);
        return;
    }

    /* Every conversation at once, as `clawtilla room read --all` does. */
    if (g_strcmp0(name, "mark-all-read") == 0) {
        g_autoptr(JsonBuilder) builder = json_builder_new();

        if (self->client == NULL)
            return;

        json_builder_begin_object(builder);
        json_builder_set_member_name(builder, "all");
        json_builder_add_boolean_value(builder, TRUE);
        json_builder_end_object(builder);

        g_hash_table_remove_all(self->unread);
        clawt_gtk_update_unread_tab(self);
        clawt_client_request_async(self->client, "room.read",
                                   json_builder_get_root(builder), NULL,
                                   NULL, NULL);
        return;
    }

    {
        g_autofree gchar *kind = g_strconcat("agent.", name, NULL);

        clawt_gtk_agent_action_for(self, agent, kind);
    }
}

static void
enable_agent_action(ClawtWindow *self, const gchar *name, gboolean enabled)
{
    GAction *action = g_action_map_lookup_action(
        G_ACTION_MAP(self->agent_actions), name);

    if (action != NULL)
        g_simple_action_set_enabled(G_SIMPLE_ACTION(action), enabled);
}

/*
 * A menu that offers what would fail is worse than one that greys it
 * out, so the same rules the inspector's buttons use apply here.  A
 * shadow agent cannot run at all: its configuration did not parse, and
 * every lifecycle verb would be refused by the daemon.
 */
static void
set_agent_action_states(ClawtWindow *self, const gchar *state)
{
    gboolean shadow = g_strcmp0(state, "shadow") == 0;

    if (g_strcmp0(state, "external") == 0) {
        enable_agent_action(self, "start", FALSE);
        enable_agent_action(self, "stop", FALSE);
        enable_agent_action(self, "restart", FALSE);
        enable_agent_action(self, "rehearse", FALSE);
        enable_agent_action(self, "delete", FALSE);
        return;
    }

    enable_agent_action(self, "start",
                        !shadow && g_strcmp0(state, "running") != 0);
    enable_agent_action(self, "stop",
                        !shadow && g_strcmp0(state, "stopped") != 0);
    enable_agent_action(self, "restart", !shadow);
    /* a copy of an agent that cannot start cannot start either */
    enable_agent_action(self, "rehearse", !shadow);
    enable_agent_action(self, "delete", TRUE);
}

/*
 * Fills the Team submenu, ticking the team this agent is already on.
 *
 * The entries are radio items -- a stateful action taking the team id,
 * whose state is the current team -- so the menu answers "which team is
 * this on" as well as offering to change it.  A plain list of teams
 * would make somebody open the inspector to find out where they were
 * before deciding where to go.
 */
static void
fill_team_menu(ClawtWindow *self, const gchar *current)
{
    GAction *action;
    JsonArray *teams = NULL;
    guint i;

    if (self->agent_menu_teams == NULL)
        return;

    g_menu_remove_all(self->agent_menu_teams);

    if (self->teams_seen != NULL)
        teams = json_object_get_array_member(
            clawt_payload_of(self->teams_seen), "teams");

    /*
     * "No team" first, and always present.  It is how an agent comes off
     * a team, and it is where the chief of staff lives -- the same
     * reason the sidebar sorts the teamless agents above every team.
     */
    {
        g_autoptr(GMenuItem) item = g_menu_item_new("No team", NULL);

        g_menu_item_set_action_and_target_value(item, "agent.team",
                                                g_variant_new_string(""));
        g_menu_append_item(self->agent_menu_teams, item);
    }

    for (i = 0; teams != NULL && i < json_array_get_length(teams); i++) {
        JsonObject *team = json_array_get_object_element(teams, i);
        const gchar *id = clawt_json_string(team, "id", NULL);
        g_autoptr(GMenuItem) item = NULL;

        if (id == NULL || *id == '\0')
            continue;

        item = g_menu_item_new(clawt_json_string(team, "name", id), NULL);
        g_menu_item_set_action_and_target_value(item, "agent.team",
                                                g_variant_new_string(id));
        g_menu_append_item(self->agent_menu_teams, item);
    }

    /*
     * A team nobody declared still gets an entry, under the id the agent
     * named, so that the menu can show where this agent actually is.
     * Without it the tick lands on "No team" and moving the agent away
     * looks like it did nothing -- the typo in `agents.team` being
     * exactly what somebody opened this menu to fix.
     */
    if (current != NULL && *current != '\0' &&
        !team_is_declared(teams, current)) {
        g_autoptr(GMenuItem) item = g_menu_item_new(current, NULL);

        g_menu_item_set_action_and_target_value(item, "agent.team",
                                                g_variant_new_string(current));
        g_menu_append_item(self->agent_menu_teams, item);
    }

    action = g_action_map_lookup_action(G_ACTION_MAP(self->agent_actions),
                                        "team");

    if (action != NULL)
        g_simple_action_set_state(
            G_SIMPLE_ACTION(action),
            g_variant_new_string(current != NULL ? current : ""));
}

/*
 * Moves the right-clicked agent onto a team.
 */
static void
on_menu_team(GSimpleAction *action, GVariant *parameter, gpointer user_data)
{
    ClawtWindow *self = user_data;
    const gchar *team = g_variant_get_string(parameter, NULL);
    g_autoptr(GVariant) state = g_action_get_state(G_ACTION(action));
    /* another right-click during the save names another agent there */
    g_autofree gchar *agent = g_strdup(self->menu_agent);
    g_autofree gchar *message = NULL;

    if (agent == NULL)
        return;

    /*
     * Activating the item already ticked is an ordinary thing to do with
     * a radio menu, and writing the value back would render every agent,
     * emit a change and toast about a move that did not happen.
     */
    if (state != NULL &&
        g_strcmp0(g_variant_get_string(state, NULL), team) == 0)
        return;

    if (!clawt_gtk_apply_setting_for(self, agent, "team", team, NULL))
        return;

    /* the tick is about whoever the menu is on now */
    if (g_strcmp0(self->menu_agent, agent) == 0)
        g_simple_action_set_state(action, g_variant_new_string(team));

    message = (*team != '\0')
              ? g_strdup_printf("%s moved to %s.", agent, team)
              : g_strdup_printf("%s taken off its team.", agent);

    clawt_window_toast(self, message);

    /* The sidebar groups by team, so the row belongs somewhere else now. */
    clawt_gtk_refresh_agents(self);
}

/*
 * Powers @agent's machine on, off, or off and on, as the item called @name
 * says.
 *
 * The agent and its machine are different things and the menu says so:
 * these are under a Computer submenu, where the bare verbs are
 * unambiguous, rather than beside the agent's own Start and Stop, where
 * "Stop machine" and "Stop" would be a guess every time.
 */
static void
menu_computer(ClawtWindow *self, const gchar *agent, const gchar *name)
{
    const gchar *kind;
    g_autoptr(JsonNode) reply = NULL;
    g_autoptr(JsonBuilder) payload = json_builder_new();

    /*
     * Spelled out rather than assembled from the action name.  A kind
     * built with g_strconcat() is invisible to `make parity`, which
     * reads the frame kinds each client mentions -- so the check would
     * have reported OK with this feature present in one client and not
     * the other, which is the exact blind spot it exists to close.
     */
    if (g_strcmp0(name, "computer-start") == 0)
        kind = "computer.start";
    else if (g_strcmp0(name, "computer-stop") == 0)
        kind = "computer.stop";
    else
        kind = "computer.restart";

    /*
     * `remove` is a boolean and has to arrive as one: the daemon refuses
     * a stop that would destroy the machine unless it is told to go
     * ahead, and a string "true" reads as absent there.
     *
     * Sent from here rather than only when the daemon asks, because the
     * confirmation has already happened -- ask_before_removing_stop()
     * would not have called us otherwise.
     */
    json_builder_begin_object(payload);
    json_builder_set_member_name(payload, "agent");
    json_builder_add_string_value(payload, agent);
    json_builder_set_member_name(payload, "remove");
    json_builder_add_boolean_value(payload, TRUE);
    json_builder_end_object(payload);

    reply = clawt_window_request(self, kind,
                                 json_builder_get_root(payload));

    if (reply != NULL) {
        JsonObject *root = clawt_payload_of(reply);
        const gchar *state = clawt_json_string(root, "state", "?");
        g_autofree gchar *message = NULL;

        message = (json_object_has_member(root, "removes") &&
                   json_object_get_boolean_member(root, "removes"))
                  ? g_strdup_printf(
                        "%s: the machine is %s. It does not survive a stop, "
                        "so starting it builds a fresh one.",
                        agent, state)
                  : g_strdup_printf("%s: the machine is %s.",
                                    agent, state);

        clawt_window_toast(self, message);
    }

    /*
     * Refreshed whichever way it went, for the reason agent_action() is:
     * a stop that failed may still have left the machine somewhere new,
     * and a sidebar disagreeing with a toast is two answers on screen.
     */
    clawt_gtk_refresh_agents(self);
    clawt_gtk_refresh_selected(self);
}

/*
 * What was asked about.  The agent is the one the question names, not the
 * one the menu is on when it is answered: asked about one, right-clicked
 * another and answered, and the other's machine was the one that went.
 */
typedef struct {
    ClawtWindow   *window;
    gchar         *agent;
    gchar         *name;        /* the item: "computer-stop" */
} ComputerConfirm;

static void
on_removing_stop_confirmed(AdwAlertDialog *dialog, const gchar *response,
                           gpointer user_data)
{
    ComputerConfirm *confirm = user_data;

    (void)dialog;

    if (g_strcmp0(response, "stop") == 0)
        menu_computer(confirm->window, confirm->agent, confirm->name);

    g_free(confirm->agent);
    g_free(confirm->name);
    g_free(confirm);
}

/*
 * A container does not survive a stop unless computer.container.keep is
 * set, so Stop there is Stop-and-delete -- the contents are gone rather
 * than offline.  That is not a word anybody reads that way, so it is
 * asked before it is done.
 *
 * The daemon refuses it too, without the flag. Both, deliberately: the
 * fence is what protects a client that does not know to ask, and the
 * dialog is what stops the fence being an error message somebody has to
 * decode.
 */
static void
on_menu_computer_maybe_confirm(GSimpleAction *action, GVariant *parameter,
                               gpointer user_data)
{
    ClawtWindow *self = user_data;
    const gchar *name = g_action_get_name(G_ACTION(action));
    g_autofree gchar *agent = g_strdup(self->menu_agent);
    ComputerConfirm *confirm;
    AdwAlertDialog *ask;
    g_autofree gchar *body = NULL;

    (void)parameter;

    if (agent == NULL)
        return;

    if (!self->menu_stop_removes ||
        g_strcmp0(name, "computer-start") == 0) {
        menu_computer(self, agent, name);
        return;
    }

    body = g_strdup_printf(
        "%s does not keep its machine across a stop, so everything inside "
        "it goes -- anything the agent installed, and anything it wrote "
        "outside a shared folder.\n\n"
        "Set computer.container.keep to keep it instead.",
        agent);

    ask = ADW_ALERT_DIALOG(adw_alert_dialog_new(
        g_strcmp0(name, "computer-stop") == 0
        ? "Stop this machine, and lose it?"
        : "Restart this machine, and lose it?", body));

    adw_alert_dialog_add_responses(ask, "cancel", "Cancel", "stop",
                                   g_strcmp0(name, "computer-stop") == 0
                                   ? "Stop" : "Restart", NULL);
    adw_alert_dialog_set_response_appearance(ask, "stop",
                                             ADW_RESPONSE_DESTRUCTIVE);
    adw_alert_dialog_set_default_response(ask, "cancel");
    adw_alert_dialog_set_close_response(ask, "cancel");

    confirm = g_new0(ComputerConfirm, 1);
    confirm->window = self;
    confirm->agent = g_steal_pointer(&agent);
    confirm->name = g_strdup(name);

    g_signal_connect(ask, "response", G_CALLBACK(on_removing_stop_confirmed),
                     confirm);
    clawt_gtk_present_dialog(ADW_DIALOG(ask), GTK_WIDGET(self));
}

/*
 * Fills the Computer section, or empties it.
 *
 * Emptied rather than greyed out for an agent with no machine: a `none`
 * or `host` agent has nothing to power on, and three permanently dead
 * entries would be three things to read past on every right-click. An
 * empty section draws as nothing.
 *
 * Whether there is a machine comes from the daemon --
 * clawt_computer_type_has_machine() -- so a backend added later appears
 * here without this function being touched.
 */
static void
fill_computer_menu(ClawtWindow *self, gboolean machine, const gchar *type)
{
    g_autoptr(GMenu) verbs = NULL;
    g_autofree gchar *label = NULL;

    if (self->agent_menu_computer == NULL)
        return;

    g_menu_remove_all(self->agent_menu_computer);

    if (!machine)
        return;

    verbs = g_menu_new();
    g_menu_append(verbs, "Start", "agent.computer-start");
    g_menu_append(verbs, "Stop", "agent.computer-stop");
    g_menu_append(verbs, "Restart", "agent.computer-restart");

    /*
     * Named, so the submenu says which kind of machine it is about
     * without the entries having to.  "Container" and "VM" are what
     * somebody is thinking of; "Computer" alone reads as a category.
     */
    label = g_strdup_printf("Computer (%s)",
                            type != NULL ? type : "machine");

    g_menu_append_submenu(self->agent_menu_computer, label,
                          G_MENU_MODEL(verbs));
}

/*
 * Fills the notice section: "Mark as read" for the conversation that was
 * right-clicked, and "Mark all as read" for every one.
 *
 * Refilled per right-click because the label carries the count
 * (clawt_agent_menu_read_label(), the same words every client uses), and
 * each item is greyed out when there is nothing for it to clear -- a
 * menu that offers to do nothing is one people stop reading.  Mute
 * notifications / Unmute is the last item, so every notice action is in
 * one section.
 */
static void
fill_read_menu(ClawtWindow *self, guint unread, gboolean muted)
{
    g_autofree gchar *label = NULL;
    g_autofree gchar *mute = clawt_agent_menu_mute_label(muted);
    GHashTableIter iter;
    gpointer value;
    guint total = 0;

    if (self->agent_menu_read == NULL)
        return;

    g_menu_remove_all(self->agent_menu_read);

    g_hash_table_iter_init(&iter, self->unread);

    while (g_hash_table_iter_next(&iter, NULL, &value))
        total += GPOINTER_TO_UINT(value);

    label = clawt_agent_menu_read_label(unread);
    g_menu_append(self->agent_menu_read, label, "agent.mark-read");
    g_menu_append(self->agent_menu_read, "Mark all as read",
                  "agent.mark-all-read");

    /*
     * One item that flips, worded by clawt_agent_menu_mute_label() as
     * every client words it: a mute is a state, and the menu reads it
     * back as the thing it offers to undo.
     */
    g_menu_append(self->agent_menu_read, mute, "agent.mute");

    enable_agent_action(self, "mark-read", unread > 0);
    enable_agent_action(self, "mark-all-read", total > 0);
}

static void
popup_agent_menu(ClawtWindow *self, gdouble x, gdouble y)
{
    GtkListBoxRow *row = gtk_list_box_get_row_at_y(self->sidebar, (gint)y);
    g_autofree gchar *state = NULL;
    g_autofree gchar *team = NULL;
    g_autofree gchar *computer_type = NULL;
    const gchar *agent_id;
    GdkRectangle rect;
    graphene_point_t clicked;
    graphene_point_t at;
    gboolean machine;
    guint unread;

    if (row == NULL || self->agent_menu == NULL)
        return;

    agent_id = g_object_get_data(G_OBJECT(row), "agent-id");

    /* The "No agents yet" placeholder is a row like any other. */
    if (agent_id == NULL)
        return;

    /*
     * Copied off the row before anything else: a refresh rebuilds the
     * sidebar while the menu is open and frees this row underneath us.
     */
    state = g_strdup(g_object_get_data(G_OBJECT(row), "agent-state"));
    team = g_strdup(g_object_get_data(G_OBJECT(row), "agent-team"));
    machine = GPOINTER_TO_INT(g_object_get_data(G_OBJECT(row),
                                                "agent-machine"));
    computer_type = g_strdup(g_object_get_data(G_OBJECT(row),
                                               "agent-computer"));
    self->menu_stop_removes =
        GPOINTER_TO_INT(g_object_get_data(G_OBJECT(row),
                                          "agent-stop-removes"));

    /*
     * Act on what was right-clicked, not on what happened to be
     * selected -- and without selecting it.  Selecting opens the
     * conversation, and opening it reads it: the right-click used to
     * pull the operator into that chat and clear the very count "Mark as
     * read" was offering.  Every item reads `menu_agent` instead.
     */
    g_free(self->menu_agent);
    self->menu_agent = g_strdup(agent_id);
    g_free(self->menu_read_room);
    self->menu_read_room = clawt_room_manager_direct_id("user", agent_id);
    unread = unread_for(self, self->menu_read_room);

    set_agent_action_states(self, state);
    fill_read_menu(self, unread, clawt_gtk_agent_muted(self, agent_id));
    fill_team_menu(self, team);
    fill_computer_menu(self, machine, computer_type);

    /*
     * The gesture reports where in the *list* the click landed and the
     * menu hangs off the scroller around it, so the point has to cross
     * that boundary -- the two differ by however far the fleet is
     * scrolled, which is precisely the case this menu is used in.
     */
    clicked.x = (gfloat)x;
    clicked.y = (gfloat)y;
    at = clicked;

    if (self->sidebar_scroll != NULL &&
        !gtk_widget_compute_point(GTK_WIDGET(self->sidebar),
                                  self->sidebar_scroll, &clicked, &at))
        at = clicked;

    rect.x = (gint)at.x;
    rect.y = (gint)at.y;
    rect.width = 1;
    rect.height = 1;

    gtk_popover_set_pointing_to(GTK_POPOVER(self->agent_menu), &rect);
    gtk_popover_popup(GTK_POPOVER(self->agent_menu));
}

static void
on_sidebar_secondary_click(GtkGestureClick *gesture, gint n_press,
                           gdouble x, gdouble y, gpointer user_data)
{
    (void)gesture;
    (void)n_press;

    popup_agent_menu(user_data, x, y);
}

/* Touch has no second button; a long press is the same gesture there. */
static void
on_sidebar_long_press(GtkGestureLongPress *gesture, gdouble x, gdouble y,
                      gpointer user_data)
{
    (void)gesture;

    popup_agent_menu(user_data, x, y);
}

void
clawt_gtk_build_agent_menu(ClawtWindow *self)
{
    static const gchar *const names[] = { "start", "stop", "restart",
                                          "rehearse", "delete", "mark-read",
                                          "mark-all-read", "mute" };
    g_autoptr(GMenu) menu = g_menu_new();
    g_autoptr(GMenu) lifecycle = g_menu_new();
    g_autoptr(GMenu) grouping = g_menu_new();
    g_autoptr(GMenu) danger = g_menu_new();
    GtkGesture *click;
    GtkGesture *press;
    guint i;

    /*
     * Loudly, rather than falling back to the list: parenting the menu
     * there is the defect this arrangement exists to prevent, and a
     * quiet fallback would put it back the first time somebody moved
     * this call above the scroller's construction.
     */
    g_return_if_fail(self->sidebar_scroll != NULL);

    self->agent_actions = g_simple_action_group_new();

    for (i = 0; i < G_N_ELEMENTS(names); i++) {
        g_autoptr(GSimpleAction) action = g_simple_action_new(names[i], NULL);

        g_signal_connect(action, "activate", G_CALLBACK(on_menu_action), self);
        g_action_map_add_action(G_ACTION_MAP(self->agent_actions),
                                G_ACTION(action));
    }

    /*
     * The machine's own verbs.  Separate actions rather than a parameter
     * on the agent ones, because they act on a different thing: an agent
     * and the container it runs commands in are not the same object, and
     * a menu that blurred them would be a menu somebody misreads once
     * and then distrusts.
     */
    {
        static const gchar *const power[] = { "computer-start",
                                              "computer-stop",
                                              "computer-restart" };
        guint p;

        for (p = 0; p < G_N_ELEMENTS(power); p++) {
            g_autoptr(GSimpleAction) action =
                g_simple_action_new(power[p], NULL);

            g_signal_connect(action, "activate",
                             G_CALLBACK(on_menu_computer_maybe_confirm), self);
            g_action_map_add_action(G_ACTION_MAP(self->agent_actions),
                                    G_ACTION(action));
        }
    }

    /*
     * Stateful, and taking the team id as its parameter, so GTK draws
     * the entries as radio items with the current team ticked.
     */
    {
        g_autoptr(GSimpleAction) action = g_simple_action_new_stateful(
            "team", G_VARIANT_TYPE_STRING, g_variant_new_string(""));

        g_signal_connect(action, "activate", G_CALLBACK(on_menu_team), self);
        g_action_map_add_action(G_ACTION_MAP(self->agent_actions),
                                G_ACTION(action));
    }

    /*
     * The notice section first: reading what an agent said is the most
     * common thing done to it from here.  Filled per right-click by
     * fill_read_menu().
     */
    self->agent_menu_read = g_menu_new();
    g_menu_append_section(menu, NULL, G_MENU_MODEL(self->agent_menu_read));

    g_menu_append(lifecycle, "Start", "agent.start");
    g_menu_append(lifecycle, "Stop", "agent.stop");
    g_menu_append(lifecycle, "Restart", "agent.restart");
    g_menu_append(lifecycle, "Rehearse\342\200\246", "agent.rehearse");
    g_menu_append_section(menu, NULL, G_MENU_MODEL(lifecycle));

    /*
     * Its own section between the lifecycle verbs and Delete.  The
     * entries are filled in per right-click, from the fleet the sidebar
     * last saw -- an empty model here is what an unopened menu looks
     * like, not a fleet with no teams.
     */
    self->agent_menu_teams = g_menu_new();
    g_menu_append_submenu(grouping, "Team",
                          G_MENU_MODEL(self->agent_menu_teams));
    g_menu_append_section(menu, NULL, G_MENU_MODEL(grouping));

    /*
     * Its own section, filled per right-click.  An agent with no machine
     * leaves it empty, and an empty section draws as nothing -- so the
     * menu on a chat-only agent is exactly the menu it was before.
     */
    self->agent_menu_computer = g_menu_new();
    g_menu_append_section(menu, NULL,
                          G_MENU_MODEL(self->agent_menu_computer));

    /* Its own section, so Delete is never the neighbour of Restart. */
    g_menu_append(danger, "Delete\342\200\246", "agent.delete");
    g_menu_append_section(menu, NULL, G_MENU_MODEL(danger));

    gtk_widget_insert_action_group(GTK_WIDGET(self), "agent",
                                   G_ACTION_GROUP(self->agent_actions));

    self->agent_menu = gtk_popover_menu_new_from_model(G_MENU_MODEL(menu));
    gtk_popover_set_has_arrow(GTK_POPOVER(self->agent_menu), FALSE);
    gtk_widget_set_halign(self->agent_menu, GTK_ALIGN_START);

    /*
     * Parented to the scroller, not to the list it scrolls.
     *
     * A popover takes the keyboard focus when it opens and hands it back
     * to its parent when it closes, and a GtkScrolledWindow scrolls
     * whatever holds the focus into view.  The list's own origin is the
     * fleet's first agent, so with the menu parented there every
     * right-click scrolled the sidebar to the top before the menu was
     * even read -- measured at 600px to 0 in one frame, on a list of
     * sixty rows.  The scroller is outside the scrolling area, so
     * focusing it moves nothing.
     *
     * A row would be the natural parent and cannot be one: a refresh
     * rebuilds the sidebar while the menu is open and frees it.
     */
    gtk_widget_set_parent(self->agent_menu, self->sidebar_scroll);

    click = gtk_gesture_click_new();
    gtk_gesture_single_set_button(GTK_GESTURE_SINGLE(click),
                                  GDK_BUTTON_SECONDARY);
    g_signal_connect(click, "pressed",
                     G_CALLBACK(on_sidebar_secondary_click), self);
    gtk_widget_add_controller(GTK_WIDGET(self->sidebar),
                              GTK_EVENT_CONTROLLER(click));

    press = gtk_gesture_long_press_new();
    gtk_gesture_single_set_touch_only(GTK_GESTURE_SINGLE(press), TRUE);
    g_signal_connect(press, "pressed",
                     G_CALLBACK(on_sidebar_long_press), self);
    gtk_widget_add_controller(GTK_WIDGET(self->sidebar),
                              GTK_EVENT_CONTROLLER(press));
}
