/*
 * gtk-chat.c - The chat page
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * The transcript, the composer, what a message and a conversation can
 * be made to do, and the slash commands the entry answers.
 *
 * One of the pages split out of clawt-window.c.  Everything it needs
 * from the window -- the instance struct, and the helpers more than one
 * page uses -- comes from clawt-window-private.h.
 */

#include "clawt-window-private.h"

#include <glib/gstdio.h>
#include <unistd.h>

#include <string.h>

static void         on_send(GtkWidget *widget, gpointer user_data);
static void         session_show(ClawtWindow *self, JsonObject *row);
static const gchar *file_agent(ClawtWindow *self);

/* ── Chat ────────────────────────────────────────────────────────── */

/*
 * Shows or hides the activity line.
 *
 * The spinner is stopped when hidden rather than left running: a
 * GtkSpinner that is not visible still drives a frame clock, and there
 * is one per window for the life of the process.
 */
void
clawt_gtk_set_activity(ClawtWindow *self, const gchar *text)
{
    if (self->activity_bar == NULL)
        return;

    if (text == NULL) {
        gtk_spinner_stop(self->activity_spinner);
        gtk_widget_set_visible(self->activity_bar, FALSE);
        gtk_label_set_text(self->streaming, "");
        return;
    }

    gtk_label_set_text(self->streaming, text);
    gtk_widget_set_visible(self->activity_bar, TRUE);
    gtk_spinner_start(self->activity_spinner);
}

/*
 * One `agent.typing` frame of the agent on screen, or @doing %NULL for a
 * turn that ended.
 *
 * An agent takes a turn per room, so what the line says is a question
 * about all of them: the conversation on screen first, and any other the
 * agent is in when this one is idle.  Read as if the agent had one turn,
 * the end of a peer's took the line off a conversation still being
 * answered, and sealed its steps half way.
 */
void
clawt_gtk_note_typing(ClawtWindow *self, const gchar *room,
                      const gchar *doing)
{
    const gchar *key = room != NULL ? room : "";
    const gchar *shown = NULL;
    gboolean here = room == NULL ||
                    g_strcmp0(room, self->selected_room) == 0;
    gboolean was_shown = FALSE;

    self->typing_edges++;

    if (doing == NULL && self->streaming != NULL)
        was_shown = g_strcmp0(g_hash_table_lookup(self->typing_rooms, key),
                              gtk_label_get_text(self->streaming)) == 0;

    if (doing != NULL)
        g_hash_table_insert(self->typing_rooms, g_strdup(key),
                            g_strdup(doing));
    else
        g_hash_table_remove(self->typing_rooms, key);

    if (self->selected_room != NULL)
        shown = g_hash_table_lookup(self->typing_rooms, self->selected_room);

    if (shown == NULL) {
        GHashTableIter iter;
        gpointer value;

        g_hash_table_iter_init(&iter, self->typing_rooms);
        if (g_hash_table_iter_next(&iter, NULL, &value))
            shown = value;
    }

    /* "delivered -- waiting" is this room's, and another's end leaves it */
    if (shown != NULL || here || was_shown)
        clawt_gtk_set_activity(self, shown);

    /*
     * And the steps of the turn that just ended are sealed where they
     * are, not removed.
     *
     * They used to be removed, so a turn's tool calls vanished the
     * moment its answer appeared -- which took away the working and left
     * the conclusion, and read as text being deleted from a conversation
     * somebody was reading, because it was.  The next turn starts a
     * block of its own underneath.
     */
    if (doing == NULL && here)
        clawt_gtk_steps_seal(self);

    /*
     * And the button that ends it, which is about the agent: it stops
     * every turn it is running.  Whether it is still busy after one ends
     * is the listing's to say, and it is asked for right after this.
     */
    if (doing != NULL)
        clawt_gtk_sync_stop_turn(self, TRUE);
    else if (here && g_hash_table_size(self->typing_rooms) == 0)
        clawt_gtk_sync_stop_turn(self, FALSE);
}

/* ------------------------------------------------------------------ */
/* The live end of the transcript: what the agent is doing now          */
/* ------------------------------------------------------------------ */

/*
 * One row of the live block.
 *
 * A caption in the step's own tone, indented under the transcript's
 * left edge so a run of them reads as one thing happening rather than
 * as several messages.
 */
static GtkWidget *
step_row_new(const gchar *text, const gchar *tone, gboolean monospace)
{
    GtkWidget *label = gtk_label_new(text);

    gtk_label_set_xalign(GTK_LABEL(label), 0.0f);
    gtk_label_set_wrap(GTK_LABEL(label), TRUE);
    gtk_label_set_wrap_mode(GTK_LABEL(label), PANGO_WRAP_WORD_CHAR);

    /*
     * A wrapping label reports its *unwrapped* width as its natural
     * one, and the scroller above gives a child exactly that -- so one
     * long tool preview would make the whole page scroll sideways with
     * nothing ellipsised and nothing logged.  The max-width cap is what
     * makes the wrap actually happen.
     */
    gtk_label_set_max_width_chars(GTK_LABEL(label), 60);

    gtk_widget_add_css_class(label, "caption");
    gtk_widget_add_css_class(label, "dim-label");

    if (monospace)
        gtk_widget_add_css_class(label, "monospace");

    /*
     * Only a failure is coloured.  If every row carried a colour the
     * colour would stop meaning anything, which is the same argument
     * the alert tiers make.
     */
    if (g_strcmp0(tone, "bad") == 0)
        gtk_widget_add_css_class(label, "error");

    return label;
}

/*
 * A trimmed-result notice: the agent saw part of a tool's result, which
 * somebody reading the conversation needs to know before trusting what
 * it concluded.  Drawn in the warning colour, not dimmed, because it is
 * not backend chatter.
 */
static void
mark_trim_notice(GtkWidget *label)
{
    gtk_widget_remove_css_class(label, "dim-label");
    gtk_widget_add_css_class(label, "warning");
}

/*
 * Asks the daemon for the app before opening it: an app is swept after
 * thirty days while the step that names it can sit in a long-lived
 * window, and opening the browser on a page that only says "not found"
 * is a worse answer than the toast clawt_window_request() gives.  The
 * reply's address is the daemon's current connectors.apps_web_url, so
 * a corrected setting reaches a step drawn before it changed.
 */
static void
on_app_link_clicked(GtkButton *button, gpointer user_data)
{
    const gchar *app_id = user_data;
    const gchar *agent_id = g_object_get_data(G_OBJECT(button),
                                              "clawt-app-agent");
    GtkRoot *root = gtk_widget_get_root(GTK_WIDGET(button));
    g_autoptr(JsonNode) reply = NULL;
    g_autoptr(GtkUriLauncher) launcher = NULL;
    const gchar *url;

    if (!CLAWT_IS_WINDOW(root) || agent_id == NULL)
        return;

    reply = clawt_window_request(CLAWT_WINDOW(root), "connector.app_get",
                                 clawt_build_payload("agent", agent_id,
                                                     "app", app_id, NULL));

    if (reply == NULL || !JSON_NODE_HOLDS_OBJECT(reply))
        return;

    url = json_object_get_string_member_with_default(
        json_node_get_object(reply), "url", NULL);

    if (url == NULL)
        return;

    launcher = gtk_uri_launcher_new(url);
    gtk_uri_launcher_launch(launcher, GTK_WINDOW(root), NULL, NULL, NULL);
}

/*
 * The link out for an MCP app shown in the conversation.  This client
 * has no HTML engine, so it does not draw the app: it opens the web
 * client's sandboxed view of it, at the address the daemon worked out
 * from connectors.apps_web_url.  That is the recorded parity choice --
 * the web client renders, GTK and lrg link to it.
 */
static GtkWidget *
app_link_button(ClawtTurnStep *step)
{
    const gchar *url = clawt_turn_step_get_app_url(step);
    g_autofree gchar *label = clawt_mcp_app_link_label(
        clawt_turn_step_get_app_title(step));
    GtkWidget *button = gtk_button_new_with_label(label);

    gtk_widget_add_css_class(button, "flat");
    gtk_widget_add_css_class(button, "caption");
    gtk_widget_set_halign(button, GTK_ALIGN_START);

    if (url == NULL) {
        gtk_widget_set_sensitive(button, FALSE);
        gtk_widget_set_tooltip_text(button, "The daemon did not say where "
                                            "the web client is");
        return button;
    }

    gtk_widget_set_tooltip_text(button, url);
    g_object_set_data_full(G_OBJECT(button), "clawt-app-agent",
                           g_strdup(clawt_turn_step_get_agent_id(step)),
                           g_free);
    g_signal_connect_data(button, "clicked",
                          G_CALLBACK(on_app_link_clicked),
                          g_strdup(clawt_turn_step_get_app_id(step)),
                          (GClosureNotify)(void (*)(void))g_free, 0);

    return button;
}

/*
 * One collapsed run of tool calls, expandable to the commands in it.
 *
 * A turn makes tens of calls and a row each buries the prose between
 * them, which is the part somebody is reading -- but the commands are
 * exactly what you want when the answer looks wrong, and a tooltip is
 * a poor place to keep them: it cannot be selected, copied, or kept on
 * screen while you read the reply beside it.
 *
 * A GtkExpander rather than an AdwExpanderRow: this is a row in a plain
 * box, not a list, and AdwExpanderRow is not an AdwActionRow -- passing
 * one to adw_action_row_* compiles and then logs two criticals.
 */
static GtkWidget *
step_run_new(GPtrArray *steps, guint from, guint to, guint failed)
{
    GtkWidget *expander = gtk_expander_new(NULL);
    GtkWidget *label;
    GtkWidget *inner;
    g_autofree gchar *text = NULL;
    guint i;

    text = clawt_turn_step_run_summary(steps, from, to);
    label = step_row_new(text, failed > 0 ? "bad" : "good", FALSE);

    gtk_expander_set_label_widget(GTK_EXPANDER(expander), label);
    gtk_widget_add_css_class(expander, "clawt-turn-run");

    inner = gtk_box_new(GTK_ORIENTATION_VERTICAL, 2);
    gtk_widget_set_margin_start(inner, 12);
    gtk_widget_set_margin_top(inner, 4);
    gtk_widget_set_margin_bottom(inner, 4);

    for (i = from; i < to; i++) {
        ClawtTurnStep *step = g_ptr_array_index(steps, i);
        g_autofree gchar *line = NULL;
        GtkWidget *row;

        /*
         * Calls only.  The outcome marker that follows a failure has
         * no name and no arguments on at least one provider, so it
         * renders as a row reading "a tool" -- which says nothing and
         * reads as a bug.  It is counted, in the summary above; it is
         * not listed.
         */
        if (!clawt_turn_step_is_call(step))
            continue;

        line = clawt_turn_step_summary(step);

        /*
         * Monospace, because these are command lines and a proportional
         * font makes a path or a flag harder to read than it needs to
         * be.  Selectable, because the reason to open this is usually
         * to copy what ran.
         */
        row = step_row_new(line, clawt_turn_step_tone(step), TRUE);
        gtk_label_set_selectable(GTK_LABEL(row), TRUE);
        gtk_box_append(GTK_BOX(inner), row);
    }

    gtk_expander_set_child(GTK_EXPANDER(expander), inner);

    return expander;
}

/*
 * Draws @steps into @box: runs collapsed, prose as it was written.
 *
 * Shared by the live block and by a conversation being rebuilt from
 * history, because they are the same thing drawn at different times --
 * and two renderers for one kind of content drift, which is why the
 * fix for that here is always to delete one of them.
 */
static void
steps_fill_box(GtkWidget *box, GPtrArray *steps, guint from, guint end)
{
    guint i;

    for (i = from; i < end; ) {
        ClawtTurnStep *step = g_ptr_array_index(steps, i);

        if (clawt_turn_step_joins_run(step)) {
            guint run_start = i;
            guint failed = 0;

            i = clawt_turn_step_run_extent(steps, i, end, NULL, &failed);

            gtk_box_append(GTK_BOX(box),
                           step_run_new(steps, run_start, i, failed));
            continue;
        }

        {
            g_autofree gchar *text = clawt_turn_step_summary(step);
            GtkWidget *row;

            /*
             * Reasoning is marked, because it is explicitly not what
             * the agent is telling anybody -- presenting it in the same
             * voice as the answer is how a half-formed thought gets
             * quoted back as a decision.
             */
            if (clawt_turn_step_get_kind(step) == CLAWT_STEP_THINKING) {
                g_autofree gchar *marked = g_strdup_printf("thinking: %s",
                                                           text);

                row = step_row_new(marked, clawt_turn_step_tone(step), FALSE);
            } else {
                row = step_row_new(text, clawt_turn_step_tone(step), FALSE);
            }

            if (clawt_turn_step_get_kind(step) == CLAWT_STEP_STATUS &&
                clawt_mcp_result_is_notice(clawt_turn_step_get_text(step)))
                mark_trim_notice(row);

            gtk_box_append(GTK_BOX(box), row);

            if (clawt_turn_step_get_app_id(step) != NULL)
                gtk_box_append(GTK_BOX(box), app_link_button(step));

            i++;
        }
    }
}

/*
 * A container for one stretch of steps, styled and spaced.
 */
static GtkWidget *
steps_box_new(void)
{
    GtkWidget *box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 2);

    gtk_widget_set_margin_start(box, 12);
    gtk_widget_set_margin_top(box, 6);
    gtk_widget_set_margin_bottom(box, 6);
    gtk_widget_add_css_class(box, "clawt-turn-steps");

    return box;
}

void
clawt_gtk_steps_append_sealed(ClawtWindow *self, GPtrArray *steps,
                              guint from, guint end)
{
    GtkWidget *box;

    if (self->transcript == NULL || steps == NULL || end <= from)
        return;

    box = steps_box_new();
    steps_fill_box(box, steps, from, end);
    gtk_box_append(self->transcript, box);
}

/*
 * Redraws the live block from self->steps.
 *
 * Rebuilt wholesale rather than appended to, because a run of tool
 * calls collapses into one line whose text changes as the run grows --
 * "Ran 5 commands" becoming "Ran 6 commands" is an edit to an existing
 * row, not a new one, and tracking which row that was is more state
 * than redrawing a list that is bounded.
 */
static void
steps_rebuild(ClawtWindow *self)
{
    GtkWidget *box;

    if (self->transcript == NULL)
        return;

    if (self->steps_block != NULL) {
        gtk_box_remove(self->transcript, self->steps_block);
        self->steps_block = NULL;
    }

    if (self->steps == NULL || self->steps->len == 0)
        return;

    box = steps_box_new();
    steps_fill_box(box, self->steps, 0, self->steps->len);

    gtk_box_append(self->transcript, box);
    self->steps_block = box;
}

void
clawt_gtk_steps_seal(ClawtWindow *self)
{
    /*
     * The widget stays in the transcript; only our claim on it goes.
     *
     * This used to remove it, so the steps of a turn vanished the
     * instant its answer arrived -- which took away the working and
     * left the conclusion, and read as text being deleted out from
     * under the reader, because it was.  The next turn builds a block
     * of its own underneath.
     */
    self->steps_block = NULL;

    if (self->steps != NULL)
        g_ptr_array_set_size(self->steps, 0);
}

void
clawt_gtk_steps_clear(ClawtWindow *self)
{
    if (self->steps != NULL)
        g_ptr_array_set_size(self->steps, 0);

    steps_rebuild(self);
}

GPtrArray *
clawt_gtk_steps_fetch(ClawtWindow *self)
{
    g_autoptr(JsonNode) reply = NULL;
    GPtrArray  *steps;
    JsonObject *payload;
    JsonArray  *array;
    guint i;

    steps = g_ptr_array_new_with_free_func(
        (GDestroyNotify)clawt_turn_step_free);

    if (self->selected_room == NULL)
        return steps;

    /*
     * Returned rather than written into the window's own list.
     *
     * clawt_window_request() iterates the main context while it waits
     * and events are delivered from an idle, so a step -- or another
     * room switch -- can arrive *inside* this call.  A function that
     * cleared shared state and refilled it around that wait would have
     * the inner arrival land in a list the outer call then appends to,
     * which is how the chat came back showing two copies of its tail.
     * Handing the answer back leaves the caller to decide, once, what
     * to do with it.
     */
    reply = clawt_window_request(
        self, "room.steps",
        clawt_build_payload("room", self->selected_room, NULL));

    if (reply == NULL)
        return steps;

    /*
     * The payload is asked for as a pointer and checked as one.  A node
     * holding the object *type* with no object behind it answers
     * JSON_NODE_HOLDS_OBJECT() with TRUE and hands back NULL, which is
     * what every payload-less reply in this protocol used to be.
     */
    payload = clawt_payload_of(reply);

    if (payload == NULL || !json_object_has_member(payload, "steps"))
        return steps;

    array = json_object_get_array_member(payload, "steps");

    if (array == NULL)
        return steps;

    for (i = 0; i < json_array_get_length(array); i++) {
        JsonObject *entry = json_array_get_object_element(array, i);
        ClawtTurnStep *step;

        if (entry == NULL)
            continue;

        step = clawt_turn_step_new_from_object(
            entry, clawt_json_string(entry, "agent", NULL));

        if (step != NULL)
            g_ptr_array_add(steps, step);
    }

    return steps;
}

void
clawt_gtk_steps_add(ClawtWindow *self, ClawtTurnStep *step)
{
    if (self->steps == NULL)
        self->steps = g_ptr_array_new_with_free_func(
            (GDestroyNotify)clawt_turn_step_free);

    /*
     * Bounded here as well as in the daemon.  A client that stays open
     * across a very long turn must not grow a widget per tool call.
     */
    while (self->steps->len >= 200)
        g_ptr_array_remove_index(self->steps, 0);

    g_ptr_array_add(self->steps, clawt_turn_step_copy(step));

    steps_rebuild(self);
}

/*
 * Shows or hides Stop, and says why it is not offered.
 *
 * Visible only while there is a turn to stop.  A button that is present
 * whether or not it can do anything is one people stop reading, and the
 * question it answers -- "is something running that I can end?" -- is
 * exactly the one its presence already answers.
 *
 * @caps is the agent's own capability list rather than a guess from the
 * runtime type: an embedded agent takes its turn inside the daemon,
 * where the only process to signal is the daemon itself, so it declares
 * no `interrupt` and must not be offered a button that would refuse.
 */
void
clawt_gtk_sync_stop_turn(ClawtWindow *self, gboolean busy)
{
    if (self->stop_turn == NULL)
        return;

    gtk_widget_set_visible(self->stop_turn,
                           busy && self->selected_can_interrupt);
}

/*
 * Kills what the agent is doing, and leaves the agent running.
 *
 * Deliberately not `agent.stop`: that takes the agent down and needs a
 * start afterwards, along with its container or VM.  This ends the work
 * and leaves the conversation where it was, which is what somebody
 * watching an agent go the wrong way actually wants.
 */
static gchar *
interrupt_selected(ClawtWindow *self)
{
    g_autoptr(ClawtGtkPlace) place = clawt_gtk_place_new(self);
    g_autoptr(JsonNode) reply = NULL;

    if (self->selected_agent == NULL)
        return NULL;

    reply = clawt_window_request(
        self, "agent.interrupt",
        clawt_build_payload("agent", place->agent, NULL));

    if (reply == NULL)
        return NULL;

    /*
     * Hidden straight away rather than waiting for the next typing
     * frame.  The turn was just taken out from under the code that
     * lowers the indicator, so the frame may never come -- and a Stop
     * button still sitting there after a successful stop reads as the
     * press having failed.
     */
    if (clawt_gtk_place_agent_holds(place, self)) {
        clawt_gtk_sync_stop_turn(self, FALSE);
        g_hash_table_remove_all(self->typing_rooms);
        clawt_gtk_set_activity(self, NULL);
    }

    /*
     * The count is the answer.  "Stopped" over an agent that was between
     * turns claims something happened that did not, and the next thing
     * it says would then read as it ignoring the button.
     */
    {
        JsonObject *payload = clawt_payload_of(reply);
        gint64 killed = (payload != NULL &&
                         json_object_has_member(payload, "killed"))
                        ? json_object_get_int_member(payload, "killed") : 0;

        if (killed > 0)
            return g_strdup_printf("Stopped %s: %" G_GINT64_FORMAT
                                   " process(es) ended.",
                                   place->agent, killed);

        return g_strdup_printf("%s was between turns -- nothing was running "
                               "to stop.", place->agent);
    }
}

static void
on_stop_turn(GtkWidget *widget, gpointer user_data)
{
    ClawtWindow *self = user_data;
    g_autofree gchar *said = NULL;

    (void)widget;

    said = interrupt_selected(self);

    if (said != NULL)
        clawt_window_toast(self, said);
}

/*
 * Sets a label from markdown, falling back to plain text.
 *
 * Pango refuses unbalanced markup and a GtkLabel handed something it
 * cannot parse renders *nothing* -- a message that silently disappears
 * is far worse than one that renders without its bold. So the markup is
 * checked before it is used, and anything that fails goes up as the
 * text it came from.
 */

/* ── Context menus ───────────────────────────────────────────────── */

/*
 * Attaches a right-click menu to a widget.
 *
 * GtkPopoverMenu wants a GMenuModel and an action group, which is a lot
 * of ceremony for six entries whose targets change per widget. A
 * GtkListBox in a plain popover is less machinery and behaves the same
 * way to the person using it -- and a popover is fine here, unlike one
 * parented to a GtkEntry, because it hangs off a container.
 */
typedef struct {
    const gchar *label;
    const gchar *action;
} MenuEntry;

typedef void (*MenuChosen)(ClawtWindow *self, const gchar *action,
                           gpointer target);

typedef struct {
    ClawtWindow *window;
    GtkWidget   *popover;
    MenuChosen   chosen;
    gpointer     target;      /* borrowed; owned by the widget it hangs off */
} ContextMenu;

static void
context_menu_free(gpointer data)
{
    ContextMenu *menu = data;

    /*
     * The popover is usually already gone by the time this runs.
     *
     * It is a child of the widget this is attached to, and GTK
     * unparents a widget's children while destroying it -- which
     * happens before object data is released. So this ran on a pointer
     * to a finalized widget and asserted once per message, every time a
     * transcript was cleared: fourteen messages, fourteen criticals.
     *
     * The weak pointer is what makes "already gone" tell the truth
     * instead of dangling. The unparent is kept for the other way this
     * can be reached -- the data being replaced on a widget that is
     * still alive.
     */
    if (menu->popover != NULL) {
        g_object_remove_weak_pointer(G_OBJECT(menu->popover),
                                     (gpointer *)&menu->popover);

        if (gtk_widget_get_parent(menu->popover) != NULL)
            gtk_widget_unparent(menu->popover);
    }

    g_free(menu);
}

static void
on_context_chosen(GtkButton *button, gpointer user_data)
{
    ContextMenu *menu = user_data;
    const gchar *action = g_object_get_data(G_OBJECT(button), "action");

    gtk_popover_popdown(GTK_POPOVER(menu->popover));

    if (action != NULL)
        menu->chosen(menu->window, action, menu->target);
}

static void
on_context_pressed(GtkGestureClick *gesture, gint n_press, gdouble x,
                   gdouble y, gpointer user_data)
{
    ContextMenu *menu = user_data;
    GdkRectangle at;

    (void)gesture;
    (void)n_press;

    at.x = (gint)x;
    at.y = (gint)y;
    at.width = 1;
    at.height = 1;

    gtk_popover_set_pointing_to(GTK_POPOVER(menu->popover), &at);
    gtk_popover_popup(GTK_POPOVER(menu->popover));
}

/*
 * Takes the popover off its owner while the owner is still a widget.
 *
 * A popover given a parent by hand is a child that parent knows nothing
 * about, so nothing else will remove it.
 */
static void
on_menu_owner_destroyed(GtkWidget *widget, gpointer user_data)
{
    ContextMenu *menu = user_data;

    (void)widget;

    if (menu->popover != NULL &&
        gtk_widget_get_parent(menu->popover) != NULL)
        gtk_widget_unparent(menu->popover);
}

static void
add_context_menu(ClawtWindow *self, GtkWidget *widget,
                 const MenuEntry *entries, gsize n_entries,
                 MenuChosen chosen, gpointer target)
{
    ContextMenu *menu = g_new0(ContextMenu, 1);
    GtkWidget *box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
    GtkGesture *gesture;
    gsize i;

    menu->window = self;
    menu->chosen = chosen;
    menu->target = target;

    /*
     * Buttons rather than a GtkListBox.
     *
     * A list box selects a row when it takes focus, and a popover takes
     * focus the moment it opens -- so right-clicking a message ran the
     * first entry immediately and copied it without being asked. A
     * button does nothing until it is clicked, which is the entire
     * behaviour wanted here.
     */
    for (i = 0; i < n_entries; i++) {
        GtkWidget *item;

        /* A NULL label is a separator in the table. */
        if (entries[i].label == NULL) {
            item = gtk_separator_new(GTK_ORIENTATION_HORIZONTAL);
            gtk_widget_set_margin_top(item, 3);
            gtk_widget_set_margin_bottom(item, 3);
            gtk_box_append(GTK_BOX(box), item);
            continue;
        }

        item = gtk_button_new_with_label(entries[i].label);
        gtk_widget_add_css_class(item, "flat");
        gtk_button_set_has_frame(GTK_BUTTON(item), FALSE);
        gtk_widget_set_halign(item, GTK_ALIGN_FILL);

        /* Left-aligned, like every other menu on the desktop. */
        gtk_label_set_xalign(GTK_LABEL(gtk_button_get_child(GTK_BUTTON(item))),
                             0.0f);

        g_object_set_data_full(G_OBJECT(item), "action",
                               g_strdup(entries[i].action), g_free);
        g_signal_connect(item, "clicked", G_CALLBACK(on_context_chosen), menu);
        gtk_box_append(GTK_BOX(box), item);
    }

    menu->popover = gtk_popover_new();
    gtk_popover_set_has_arrow(GTK_POPOVER(menu->popover), FALSE);
    gtk_popover_set_child(GTK_POPOVER(menu->popover), box);
    gtk_widget_set_parent(menu->popover, widget);
    g_object_add_weak_pointer(G_OBJECT(menu->popover),
                              (gpointer *)&menu->popover);

    gesture = gtk_gesture_click_new();
    gtk_gesture_single_set_button(GTK_GESTURE_SINGLE(gesture),
                                  GDK_BUTTON_SECONDARY);
    g_signal_connect(gesture, "pressed", G_CALLBACK(on_context_pressed), menu);
    gtk_widget_add_controller(widget, GTK_EVENT_CONTROLLER(gesture));

    /*
     * Unparented from ::destroy, not from the object data's notify.
     *
     * qdata is cleared in finalize, and gtk_widget_finalize() checks for
     * leftover children *before* chaining up to it -- so the notify ran
     * too late and every chip in a cleared transcript warned "Finalizing
     * GtkButton, but it still has children left: GtkPopover". ::destroy
     * is emitted from dispose, which is early enough for the child to be
     * gone before anything counts them.
     */
    g_signal_connect(widget, "destroy", G_CALLBACK(on_menu_owner_destroyed),
                     menu);

    g_object_set_data_full(G_OBJECT(widget), "context-menu", menu,
                           context_menu_free);
}

/* ── What the menus do ───────────────────────────────────────────── */

static void
copy_text(ClawtWindow *self, const gchar *text, const gchar *what)
{
    g_autofree gchar *message = NULL;

    gdk_clipboard_set_text(gtk_widget_get_clipboard(GTK_WIDGET(self)),
                           text != NULL ? text : "");

    message = g_strdup_printf("%s copied.", what);
    clawt_window_toast(self, message);
}

/*
 * Converts and copies, saying so when the format is not available.
 *
 * Silently handing back markdown under an org label would be the worst
 * of the three possible answers.
 */
static void
copy_as(ClawtWindow *self, const gchar *markdown, ClawtExportFormat format,
        const gchar *what)
{
    g_autofree gchar *converted = NULL;
    g_autoptr(GError) error = NULL;

    converted = clawt_export_convert(markdown, format, &error);

    if (converted == NULL) {
        clawt_window_toast(self, error->message);
        return;
    }

    copy_text(self, converted, what);
}

/*
 * The whole conversation as a markdown document.
 *
 * Read back from the daemon rather than scraped off the widgets: the
 * transcript on screen is the last two hundred messages, and an export
 * that quietly stopped there would be a export of the window rather
 * than of the conversation.
 */
/*
 * What is selected, whichever kind it is.
 *
 * Used where the answer is a *label* -- an export filename, the name a
 * saved document is offered under -- rather than an agent to act on.
 * Those all read selected_agent, which a room selection deliberately
 * leaves NULL, so a group would have exported itself as "(null)".
 *
 * Returns: (nullable) (transfer none): the room or agent id
 */
static const gchar *
selected_label(ClawtWindow *self)
{
    return (self->selected_room_entry != NULL) ? self->selected_room_entry
                                               : self->selected_agent;
}

/*
 * The conversation on screen, as room.history is asked for it: a group
 * by its own id, a named session by its room (the operator is in it), a
 * peer conversation read as the agent, and otherwise the agent's direct
 * room with the operator, which the daemon resolves.
 *
 * One answer for the transcript and for everything that says it is about
 * the transcript.  Export kept a copy that knew two of the four, and
 * saved the main conversation while a session was open (VENTURE #1001).
 */
static void
viewed_conversation(ClawtWindow *self, const gchar **room, const gchar **as)
{
    *room = self->selected_agent;
    *as = "user";

    if (self->selected_room_entry != NULL) {
        *room = self->selected_room_entry;
    } else if (self->selected_session != NULL) {
        *room = self->selected_session;
    } else if (self->selected_conversation != NULL) {
        *room = self->selected_conversation;
        *as = self->selected_agent;
    }
}

/*
 * What an exported conversation is called: its heading and its file.
 *
 * Returns: (transfer full): the name, with nothing a path would split on
 */
static gchar *
export_label(ClawtWindow *self)
{
    gchar *label;

    if (self->selected_room_entry != NULL)
        label = g_strdup(self->selected_room_entry);
    else if (self->selected_session != NULL)
        label = g_strdup_printf("%s-%s", self->selected_agent,
                                self->selected_session_name != NULL
                                    ? self->selected_session_name : "session");
    else if (self->selected_conversation != NULL)
        label = g_strdup_printf("%s-with-%s", self->selected_agent,
                                self->selected_conversation);
    else
        label = g_strdup(self->selected_agent);

    return g_strdelimit(label, G_DIR_SEPARATOR_S, '-');
}

/*
 * The conversation on screen, all of it, read back from the daemon in as
 * many replies as it takes (ClawtHistoryPages); NULL when it cannot be.
 */
static ClawtHistoryPages *
export_history(ClawtWindow *self)
{
    g_autoptr(ClawtClient) client = NULL;
    g_autoptr(ClawtHistoryPages) pages = NULL;
    g_autofree gchar *caveat = NULL;
    const gchar *viewed;
    const gchar *viewer;
    JsonNode *payload;

    viewed_conversation(self, &viewed, &viewer);
    if (viewed == NULL || self->client == NULL)
        return NULL;

    /* one conversation of one daemon, whatever is opened meanwhile */
    pages = clawt_history_pages_new(viewed, viewer);
    client = g_object_ref(self->client);

    while ((payload = clawt_history_pages_next(pages)) != NULL) {
        g_autoptr(GError) error = NULL;
        g_autoptr(JsonNode) reply = clawt_gtk_request(client, "room.history",
                                                      payload, &error);

        if (!clawt_history_pages_take(pages, reply, error)) {
            g_autofree gchar *why = clawt_ipc_reply_toast_text(error, NULL);

            if (why != NULL)
                clawt_window_toast(self, why);
            return NULL;
        }
    }

    caveat = clawt_history_pages_dup_caveat(pages);
    if (caveat != NULL)
        clawt_window_toast(self, caveat);

    return g_steal_pointer(&pages);
}

static gchar *
conversation_markdown(ClawtWindow *self, const gchar *label)
{
    g_autoptr(ClawtHistoryPages) pages = export_history(self);

    if (pages == NULL)
        return NULL;

    return clawt_export_transcript(label,
                                   clawt_history_pages_get_messages(pages),
                                   CLAWT_EXPORT_MARKDOWN, NULL);
}

static ClawtExportFormat
format_from_action(const gchar *action)
{
    if (g_str_has_suffix(action, "org"))
        return CLAWT_EXPORT_ORG;

    if (g_str_has_suffix(action, "text"))
        return CLAWT_EXPORT_PLAIN;

    return CLAWT_EXPORT_MARKDOWN;
}

static void
on_conversation_saved(GObject *source, GAsyncResult *result, gpointer data)
{
    /* borrowed: the dialog holds the window, and lets it go itself */
    ClawtWindow *self = g_object_get_data(source, "window");
    g_autoptr(GFile) file = NULL;
    g_autoptr(GError) error = NULL;
    g_autofree gchar *contents = data;

    file = gtk_file_dialog_save_finish(GTK_FILE_DIALOG(source), result,
                                       &error);

    if (file == NULL) {
        if (error != NULL &&
            !g_error_matches(error, GTK_DIALOG_ERROR,
                             GTK_DIALOG_ERROR_DISMISSED))
            clawt_window_toast(self, error->message);

        return;
    }

    if (!g_file_replace_contents(file, contents, strlen(contents), NULL,
                                 FALSE, G_FILE_CREATE_NONE, NULL, NULL,
                                 &error))
        clawt_window_toast(self, error->message);
    else
        clawt_window_toast(self, "Saved.");
}

static void
save_document(ClawtWindow *self, const gchar *contents, const gchar *basename,
              ClawtExportFormat format)
{
    GtkFileDialog *dialog = gtk_file_dialog_new();
    g_autofree gchar *suggested = g_strconcat(
        basename, clawt_export_format_extension(format), NULL);

    gtk_file_dialog_set_title(dialog, "Save");
    gtk_file_dialog_set_initial_name(dialog, suggested);

    /*
     * The contents travel with the dialog rather than being re-derived
     * in the callback: by the time somebody has picked a filename the
     * conversation may have moved on, and saving something other than
     * what they asked for is worse than not saving.
     */
    g_object_set_data_full(G_OBJECT(dialog), "window", g_object_ref(self),
                           g_object_unref);
    gtk_file_dialog_save(dialog, GTK_WINDOW(self), NULL, on_conversation_saved,
                         g_strdup(contents));
    g_object_unref(dialog);
}

static void
open_document_in_editor(ClawtWindow *self, const gchar *contents,
                        const gchar *basename, ClawtExportFormat format)
{
    g_autofree gchar *template = NULL;
    g_autofree gchar *path = NULL;
    g_autoptr(GError) error = NULL;
    gint fd;

    template = g_strdup_printf("%s-XXXXXX%s", basename,
                               clawt_export_format_extension(format));
    fd = g_file_open_tmp(template, &path, &error);

    if (fd < 0) {
        clawt_window_toast(self, error->message);
        return;
    }

    close(fd);

    if (!g_file_set_contents(path, contents, -1, &error)) {
        clawt_window_toast(self, error->message);
        g_unlink(path);
        return;
    }

    /*
     * Not deleted afterwards, unlike the message composer's scratch
     * file: this is somebody taking a conversation away to keep, and
     * removing it the moment their editor exits would throw away what
     * they went to get.
     */
    clawt_gtk_open_path_in_editor(self, path, basename);
}

static void
on_conversation_action(ClawtWindow *self, const gchar *action, gpointer target)
{
    /* named before the request, which somebody may select elsewhere in */
    g_autofree gchar *label = export_label(self);
    g_autofree gchar *markdown = NULL;
    g_autofree gchar *converted = NULL;
    g_autoptr(GError) error = NULL;
    ClawtExportFormat format = format_from_action(action);

    (void)target;

    markdown = conversation_markdown(self, label);

    if (markdown == NULL) {
        clawt_window_toast(self, "there is no conversation to export");
        return;
    }

    converted = clawt_export_convert(markdown, format, &error);

    if (converted == NULL) {
        clawt_window_toast(self, error->message);
        return;
    }

    if (g_str_has_prefix(action, "copy"))
        copy_text(self, converted, "Conversation");
    else if (g_str_has_prefix(action, "edit"))
        open_document_in_editor(self, converted, label, format);
    else if (g_str_has_prefix(action, "save"))
        save_document(self, converted, label, format);
}

/* ── Reactions (0.83.0) ───────────────────────────────────────────── */

/*
 * Puts the operator's reaction on a message, or takes it back.  Fire and
 * forget: `message.reaction` comes back to every client, this one too,
 * and the transcript is redrawn from it.
 */
static void
send_reaction(ClawtWindow *self, const gchar *kind, const gchar *room,
              const gchar *message_id, const gchar *emoji)
{
    if (self->client == NULL || room == NULL || message_id == NULL ||
        emoji == NULL)
        return;

    clawt_client_request_async(self->client, kind,
                               clawt_ipc_payload_new("room", room,
                                                     "message", message_id,
                                                     "emoji", emoji, NULL),
                               NULL, NULL, NULL);
}

/* A chip: the operator's own reaction comes off, anybody else's is joined. */
static void
on_reaction_chip_clicked(GtkButton *button, gpointer user_data)
{
    ClawtWindow *self = user_data;
    gboolean mine = GPOINTER_TO_INT(g_object_get_data(G_OBJECT(button),
                                                      "react-mine"));

    send_reaction(self, mine ? "message.unreact" : "message.react",
                  g_object_get_data(G_OBJECT(button), "react-room"),
                  g_object_get_data(G_OBJECT(button), "react-message"),
                  g_object_get_data(G_OBJECT(button), "react-emoji"));
}

/*
 * The chips under a message: one per emoji, in the order each was first
 * put on, labelled with the emoji and its count, the tooltip naming who.
 * The operator's own is drawn raised (not flat) and clicking it takes it
 * back.  NULL when the message has no reactions.
 */
static GtkWidget *
reactions_bar_new(ClawtWindow *self, const gchar *room,
                  const gchar *message_id, JsonNode *reactions_node,
                  gboolean from_user)
{
    g_autoptr(GPtrArray) reactions = clawt_reactions_from_json(reactions_node);
    g_autoptr(GPtrArray) order = g_ptr_array_new();
    GtkWidget *bar;
    guint i;

    if (reactions->len == 0)
        return NULL;

    for (i = 0; i < reactions->len; i++) {
        const gchar *emoji = clawt_reaction_get_emoji(
            g_ptr_array_index(reactions, i));
        guint j;
        gboolean seen = FALSE;

        for (j = 0; j < order->len; j++)
            if (g_strcmp0(g_ptr_array_index(order, j), emoji) == 0)
                seen = TRUE;
        if (!seen)
            g_ptr_array_add(order, (gpointer)emoji);
    }

    bar = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 4);
    gtk_widget_add_css_class(bar, "clawt-reactions");
    gtk_widget_set_halign(bar, from_user ? GTK_ALIGN_END : GTK_ALIGN_START);

    for (i = 0; i < order->len; i++) {
        const gchar *emoji = g_ptr_array_index(order, i);
        g_autoptr(GString) who = g_string_new(NULL);
        g_autofree gchar *label = NULL;
        g_autofree gchar *names = clawt_emoji_describe(emoji);
        g_autofree gchar *tip = NULL;
        guint count = 0;
        gboolean mine = FALSE;
        GtkWidget *chip;
        guint j;

        for (j = 0; j < reactions->len; j++) {
            ClawtReaction *r = g_ptr_array_index(reactions, j);

            if (g_strcmp0(clawt_reaction_get_emoji(r), emoji) != 0)
                continue;
            if (who->len > 0)
                g_string_append(who, ", ");
            g_string_append(who, clawt_reaction_get_sender_name(r));
            mine = mine || g_strcmp0(clawt_reaction_get_sender_id(r), "user") == 0;
            count++;
        }

        label = g_strdup_printf("%s %u", emoji, count);
        tip = g_strdup_printf("%s%s%s\n%s", who->str,
                              names != NULL ? " \xe2\x80\x94 " : "",
                              names != NULL ? names : "",
                              mine ? "Click to take yours back."
                                   : "Click to add yours.");
        chip = gtk_button_new_with_label(label);
        gtk_widget_add_css_class(chip, "clawt-reaction");
        if (!mine)
            gtk_widget_add_css_class(chip, "flat");
        else
            gtk_widget_add_css_class(chip, "clawt-reaction-mine");
        gtk_widget_set_tooltip_text(chip, tip);
        g_object_set_data_full(G_OBJECT(chip), "react-room", g_strdup(room),
                               g_free);
        g_object_set_data_full(G_OBJECT(chip), "react-message",
                               g_strdup(message_id), g_free);
        g_object_set_data_full(G_OBJECT(chip), "react-emoji", g_strdup(emoji),
                               g_free);
        g_object_set_data(G_OBJECT(chip), "react-mine", GINT_TO_POINTER(mine));
        g_signal_connect(chip, "clicked", G_CALLBACK(on_reaction_chip_clicked),
                         self);
        gtk_box_append(GTK_BOX(bar), chip);
    }

    return bar;
}

/* GtkEmojiChooser picked one: react with it to the row's message. */
static void
on_emoji_picked(GtkEmojiChooser *chooser, const gchar *text,
                gpointer user_data)
{
    ClawtWindow *self = user_data;

    send_reaction(self, "message.react",
                  g_object_get_data(G_OBJECT(chooser), "react-room"),
                  g_object_get_data(G_OBJECT(chooser), "react-message"),
                  text);
}

/* The chooser's parent is going: unparent it so it is freed with it. */
static void
on_react_owner_destroyed(GtkWidget *widget, gpointer user_data)
{
    ClawtWindow *self = user_data;

    (void)widget;

    if (self->react_chooser != NULL &&
        gtk_widget_get_parent(self->react_chooser) != NULL)
        gtk_widget_unparent(self->react_chooser);

    self->react_chooser = NULL;
}

/*
 * "Add reaction…": GTK's own emoji chooser, pointing at the row.  One
 * chooser, parented to the transcript's scroller (as the fork popover
 * is), retargeted each time.
 */
static void
react_popup(ClawtWindow *self, GtkWidget *row)
{
    GtkWidget *anchor = gtk_widget_get_ancestor(GTK_WIDGET(self->transcript),
                                                GTK_TYPE_SCROLLED_WINDOW);
    graphene_point_t at;
    GdkRectangle rect = { 0, 0, 1, 1 };

    if (anchor == NULL)
        anchor = GTK_WIDGET(self->transcript);

    if (self->react_chooser == NULL) {
        self->react_chooser = gtk_emoji_chooser_new();
        gtk_widget_set_parent(self->react_chooser, anchor);
        g_signal_connect(self->react_chooser, "emoji-picked",
                         G_CALLBACK(on_emoji_picked), self);
        g_signal_connect(anchor, "destroy",
                         G_CALLBACK(on_react_owner_destroyed), self);
    }

    g_object_set_data_full(G_OBJECT(self->react_chooser), "react-room",
                           g_strdup(g_object_get_data(G_OBJECT(row),
                                                      "react-room")), g_free);
    g_object_set_data_full(G_OBJECT(self->react_chooser), "react-message",
                           g_strdup(g_object_get_data(G_OBJECT(row),
                                                      "react-message")), g_free);

    if (gtk_widget_compute_point(row, anchor, &GRAPHENE_POINT_INIT(0, 0), &at)) {
        rect.x = (gint)at.x;
        rect.y = (gint)at.y;
    }
    gtk_popover_set_pointing_to(GTK_POPOVER(self->react_chooser), &rect);
    gtk_popover_popup(GTK_POPOVER(self->react_chooser));
}

static void
on_message_action(ClawtWindow *self, const gchar *action, gpointer target)
{
    GtkWidget *row = target;
    const gchar *body = g_object_get_data(G_OBJECT(row), "body");

    if (g_strcmp0(action, "fork") == 0) {
        clawt_gtk_fork_popup(self, row);
        return;
    }

    if (g_strcmp0(action, "react") == 0) {
        react_popup(self, row);
        return;
    }

    if (g_strcmp0(action, "copy-markdown") == 0) {
        copy_text(self, body, "Message");
        return;
    }

    copy_as(self, body, format_from_action(action), "Message");
}

/* ── Attachment previews in the transcript ───────────────────────── */

/*
 * The marker body_with_attachments() writes.
 *
 * The transcript is rebuilt from what the daemon stored, so the only
 * way back to "this message had a picture on it" is to recognise the
 * line we wrote. Matched on the prefix rather than the whole sentence,
 * so rewording the guidance does not silently turn previews off.
 */
#define ATTACHMENT_MARKER CLAWT_ATTACHMENT_MARKER

/*
 * A file that did not travel, said as clawt_window_request() says any
 * failure: by the shared rule, which keeps quiet about a lost connection
 * because the banner is already up.
 */
static void
toast_transfer_error(ClawtWindow *self, const GError *error)
{
    g_autofree gchar *text = clawt_ipc_reply_toast_text(error, NULL);

    if (text != NULL)
        clawt_window_toast(self, text);
}

/*
 * Brings an agent-sent file to this machine, once.
 *
 * An attachment the *operator* sent is a path on this host, because the
 * client put it there.  One an *agent* sent is a `clawt:<id>` naming a
 * copy the daemon took at send time -- and the daemon may be on another
 * machine, which is the whole reason the bytes travel rather than the
 * path.  Cached under the user's cache directory so a transcript
 * redrawn on every fleet event does not re-fetch every picture in it.
 *
 * Returns: (transfer full) (nullable): a local path, or %NULL
 */
static gchar *
fetch_attachment(ClawtWindow *self, const gchar *id)
{
    g_autofree gchar *dir = NULL;
    g_autofree gchar *path = NULL;
    g_autoptr(GBytes) file = NULL;
    g_autoptr(GError) error = NULL;
    const gchar *data;
    gsize length = 0;

    if (id == NULL || *id == '\0')
        return NULL;

    dir = g_build_filename(g_get_user_cache_dir(), "clawtilla",
                           "attachments", NULL);
    path = g_build_filename(dir, id, NULL);

    if (g_file_test(path, G_FILE_TEST_EXISTS))
        return g_steal_pointer(&path);

    /* In pieces when it is large: a reply holds 8 MiB (VENTURE #976). */
    clawt_gtk_wait_begin(self->client);
    file = clawt_client_get_attachment(self->client, id, NULL, &error);
    clawt_gtk_wait_end(self->client);

    if (file == NULL) {
        toast_transfer_error(self, error);
        return NULL;
    }

    if (g_mkdir_with_parents(dir, 0700) != 0)
        return NULL;

    data = g_bytes_get_data(file, &length);

    if (!g_file_set_contents(path, data != NULL ? data : "", (gssize)length,
                             NULL))
        return NULL;

    return g_steal_pointer(&path);
}

static gboolean
looks_like_an_image(const gchar *path)
{
    static const gchar *extensions[] = {
        ".png", ".jpg", ".jpeg", ".gif", ".webp", ".bmp", ".svg", NULL
    };
    g_autofree gchar *lowered = g_ascii_strdown(path, -1);
    gsize i;

    for (i = 0; extensions[i] != NULL; i++) {
        if (g_str_has_suffix(lowered, extensions[i]))
            return TRUE;
    }

    return FALSE;
}

static gboolean
on_preview_key(GtkEventControllerKey *controller, guint keyval, guint keycode,
               GdkModifierType state, gpointer user_data)
{
    (void)controller;
    (void)keycode;
    (void)state;

    if (keyval != GDK_KEY_Escape)
        return GDK_EVENT_PROPAGATE;

    gtk_window_destroy(GTK_WINDOW(user_data));
    return GDK_EVENT_STOP;
}

/*
 * Hands a file to the desktop -- xdg-open's job.
 *
 * GtkFileLauncher rather than a spawn, so this goes through the
 * portal when there is one and through the mime handler when there is
 * not, which is what a person means by "open it".
 */
static void
open_with_desktop(ClawtWindow *self, const gchar *path)
{
    g_autoptr(GFile) file = g_file_new_for_path(path);
    g_autoptr(GtkFileLauncher) launcher = gtk_file_launcher_new(file);

    gtk_file_launcher_launch(launcher, GTK_WINDOW(self), NULL, NULL, NULL);
}

static void
on_attachment_saved(GObject *source, GAsyncResult *result, gpointer data)
{
    /* borrowed, as on_conversation_saved()'s is */
    ClawtWindow *self = g_object_get_data(source, "window");
    g_autoptr(GFile) target = NULL;
    g_autoptr(GFile) from = g_file_new_for_path(data);
    g_autoptr(GError) error = NULL;

    g_free(data);

    target = gtk_file_dialog_save_finish(GTK_FILE_DIALOG(source), result,
                                         &error);

    if (target == NULL) {
        if (error != NULL &&
            !g_error_matches(error, GTK_DIALOG_ERROR,
                             GTK_DIALOG_ERROR_DISMISSED))
            clawt_window_toast(self, error->message);

        return;
    }

    if (!g_file_copy(from, target, G_FILE_COPY_OVERWRITE, NULL, NULL, NULL,
                     &error))
        clawt_window_toast(self, error->message);
    else
        clawt_window_toast(self, "Saved.");
}

/*
 * Whose exchange directory the file at @path is in.
 *
 * The agent on screen.  In a group there is none: the path says it when
 * the file is one a member put there (.../<agent>/<file>), and otherwise
 * it is the one agent files sent here go to.
 *
 * Returns: (transfer none) (nullable): the agent, or %NULL in a room of
 *   several when nothing says which
 */
static const gchar *
attachment_owner(ClawtWindow *self, const gchar *path)
{
    g_autofree gchar *dir = g_path_get_dirname(path);
    g_autofree gchar *holder = g_path_get_basename(dir);
    GPtrArray *roster;
    guint i;

    if (self->selected_room_entry == NULL)
        return self->selected_agent;

    roster = g_hash_table_lookup(self->room_rosters,
                                 self->selected_room_entry);

    for (i = 0; roster != NULL && i < roster->len; i++) {
        const gchar *member = g_ptr_array_index(roster, i);

        if (g_strcmp0(member, holder) == 0 &&
            g_strcmp0(member, "user") != 0)
            return member;
    }

    return file_agent(self);
}

static void
on_attachment_delete_confirmed(AdwAlertDialog *dialog, const gchar *response,
                               gpointer user_data)
{
    ClawtWindow *self = user_data;
    const gchar *path = g_object_get_data(G_OBJECT(dialog), "path");
    const gchar *agent = g_object_get_data(G_OBJECT(dialog), "agent");
    g_autofree gchar *name = NULL;
    g_autoptr(JsonNode) reply = NULL;

    if (g_strcmp0(response, "delete") != 0)
        return;

    name = g_path_get_basename(path);

    /*
     * Through the daemon, which owns the exchange directory and checks
     * the name, rather than unlinking from here -- a client that
     * deletes by path is a client that can be asked to delete any path.
     */
    reply = clawt_window_request(
        self, "attachment.remove",
        clawt_build_payload("agent", agent, "name", name, NULL));

    if (reply == NULL)
        return;

    /* And this machine's own copy, or the chat goes on showing it. */
    {
        g_autofree gchar *cache = g_build_filename(
            g_get_user_cache_dir(), "clawtilla", "attachments", NULL);
        g_autofree gchar *dir = g_path_get_dirname(path);

        if (g_strcmp0(dir, cache) == 0)
            g_unlink(path);
    }

    clawt_window_toast(self, "Deleted. The message still names it.");
    clawt_gtk_load_history(self);
}

static void
on_attachment_action(ClawtWindow *self, const gchar *action, gpointer target)
{
    const gchar *path = target;

    if (g_strcmp0(action, "open") == 0) {
        open_with_desktop(self, path);
        return;
    }

    if (g_strcmp0(action, "copy-path") == 0) {
        copy_text(self, path, "Path");
        return;
    }

    if (g_strcmp0(action, "save") == 0) {
        GtkFileDialog *dialog = gtk_file_dialog_new();
        g_autofree gchar *name = g_path_get_basename(path);

        gtk_file_dialog_set_title(dialog, "Save a copy");
        gtk_file_dialog_set_initial_name(dialog, name);
        g_object_set_data_full(G_OBJECT(dialog), "window",
                               g_object_ref(self), g_object_unref);
        gtk_file_dialog_save(dialog, GTK_WINDOW(self), NULL,
                             on_attachment_saved, g_strdup(path));
        g_object_unref(dialog);
        return;
    }

    if (g_strcmp0(action, "delete") == 0) {
        AdwAlertDialog *dialog;
        const gchar *agent = attachment_owner(self, path);
        g_autofree gchar *name = g_path_get_basename(path);
        g_autofree gchar *body = NULL;

        if (agent == NULL) {
            clawt_window_toast(self,
                               "This room has several agents, and the "
                               "message does not say whose file this is. "
                               "Delete it from the agent's own chat.");
            return;
        }

        body = g_strdup_printf(
            "\xe2\x80\x9c%s\xe2\x80\x9d will be deleted from %s's exchange "
            "directory, with the daemon's own copy. This cannot be undone, and the message will still "
            "name the file.", name, agent);

        dialog = ADW_ALERT_DIALOG(
            adw_alert_dialog_new("Delete this file?", body));
        adw_alert_dialog_add_responses(dialog, "cancel", "Cancel",
                                       "delete", "Delete", NULL);
        adw_alert_dialog_set_response_appearance(dialog, "delete",
                                                 ADW_RESPONSE_DESTRUCTIVE);
        adw_alert_dialog_set_default_response(dialog, "cancel");
        g_object_set_data_full(G_OBJECT(dialog), "path", g_strdup(path),
                               g_free);
        /* the one the question named, whatever is on screen at the answer */
        g_object_set_data_full(G_OBJECT(dialog), "agent", g_strdup(agent),
                               g_free);
        g_signal_connect(dialog, "response",
                         G_CALLBACK(on_attachment_delete_confirmed), self);
        clawt_gtk_present_dialog(ADW_DIALOG(dialog), GTK_WIDGET(self));
    }
}

static const MenuEntry attachment_menu[] = {
    { "Open",              "open" },
    { "Save a copy\xe2\x80\xa6", "save" },
    { "Copy path",         "copy-path" },
    { NULL,                NULL },
    { "Delete permanently", "delete" }
};

/*
 * Opens one attachment full size.
 *
 * A window rather than a dialog: this is something to look at beside
 * the conversation, and a modal one would stop you reading the message
 * it came with.
 */
static void
on_preview_clicked(GtkButton *button, gpointer user_data)
{
    ClawtWindow *self = user_data;
    const gchar *path = g_object_get_data(G_OBJECT(button), "path");
    GtkWidget *window;
    GtkWidget *scroll;
    GtkWidget *picture;
    GtkEventController *keys;
    g_autofree gchar *title = NULL;

    if (path == NULL)
        return;

    title = g_path_get_basename(path);

    window = gtk_window_new();
    gtk_window_set_title(GTK_WINDOW(window), title);
    gtk_window_set_transient_for(GTK_WINDOW(window), GTK_WINDOW(self));
    gtk_window_set_default_size(GTK_WINDOW(window), 900, 700);

    picture = gtk_picture_new_for_filename(path);
    gtk_picture_set_can_shrink(GTK_PICTURE(picture), TRUE);

    /*
     * SCALE_DOWN, not CONTAIN: a big screenshot shrinks to fit, and a
     * small image is shown at its own size rather than blown up to fill
     * the window, which is what CONTAIN does and it looks like a
     * mistake.
     */
    gtk_picture_set_content_fit(GTK_PICTURE(picture),
                                GTK_CONTENT_FIT_SCALE_DOWN);

    scroll = gtk_scrolled_window_new();
    gtk_scrolled_window_set_child(GTK_SCROLLED_WINDOW(scroll), picture);
    gtk_window_set_child(GTK_WINDOW(window), scroll);

    keys = gtk_event_controller_key_new();
    g_signal_connect(keys, "key-pressed", G_CALLBACK(on_preview_key), window);
    gtk_widget_add_controller(window, keys);

    gtk_window_present(GTK_WINDOW(window));
}

/*
 * Opens an agent's profile picture full size.
 *
 * The same window as an attachment's, and deliberately not the same
 * function: that one takes a *path*, which only ever works when the
 * client and the daemon share a filesystem, and an avatar's bytes come
 * over IPC precisely because they often do not.  What is shared is the
 * shape -- a plain window, not a modal dialog, so the conversation
 * stays readable beside it, and Escape closes it.
 *
 * Fetched here rather than reusing the cached row texture: that one is
 * decoded at %CLAWT_AVATAR_DECODE_SIZE for a 48px slot, and blowing it
 * up to fill a window is exactly the "larger" that is not larger.
 */
static void
on_avatar_preview_clicked(GtkButton *button, gpointer user_data)
{
    ClawtWindow *self = user_data;
    const gchar *agent_id = g_object_get_data(G_OBJECT(button), "agent-id");
    const gchar *name = g_object_get_data(G_OBJECT(button), "agent-name");
    g_autoptr(GdkTexture) texture = NULL;
    GtkWidget *window;
    GtkWidget *scroll;
    GtkWidget *picture;
    GtkEventController *keys;

    if (agent_id == NULL)
        return;

    texture = clawt_gtk_avatar_preview_texture(self->client, agent_id);

    /*
     * A picture that has gone since the row was drawn.  Said out loud
     * rather than opening an empty window: `has_avatar` was true when
     * the transcript was built, so silence here reads as the click not
     * having registered.
     */
    if (texture == NULL) {
        clawt_window_toast(self, "That picture is no longer there.");
        return;
    }

    window = gtk_window_new();
    gtk_window_set_title(GTK_WINDOW(window),
                         name != NULL ? name : agent_id);
    gtk_window_set_transient_for(GTK_WINDOW(window), GTK_WINDOW(self));
    gtk_window_set_default_size(GTK_WINDOW(window), 640, 640);

    picture = gtk_picture_new_for_paintable(GDK_PAINTABLE(texture));
    gtk_picture_set_can_shrink(GTK_PICTURE(picture), TRUE);

    /*
     * SCALE_DOWN, not CONTAIN, for the reason the attachment window
     * records: a small picture is shown at its own size rather than
     * blown up to fill the window, which looks like a mistake.
     */
    gtk_picture_set_content_fit(GTK_PICTURE(picture),
                                GTK_CONTENT_FIT_SCALE_DOWN);

    scroll = gtk_scrolled_window_new();
    gtk_scrolled_window_set_child(GTK_SCROLLED_WINDOW(scroll), picture);
    gtk_window_set_child(GTK_WINDOW(window), scroll);

    keys = gtk_event_controller_key_new();
    g_signal_connect(keys, "key-pressed", G_CALLBACK(on_preview_key), window);
    gtk_widget_add_controller(window, keys);

    gtk_window_present(GTK_WINDOW(window));
}

/*
 * A file that is not an image: a name, a size, and the same menu.
 *
 * Clicking opens it with the desktop's handler, which is what makes a
 * PDF in a conversation something you can read rather than a path you
 * have to go and find.
 */
static void
on_file_chip_clicked(GtkButton *button, gpointer user_data)
{
    open_with_desktop(user_data, g_object_get_data(G_OBJECT(button), "path"));
}

static void
append_file_chip(ClawtWindow *self, GtkWidget *row, const gchar *path,
                 gboolean from_user)
{
    g_autoptr(GFile) file = g_file_new_for_path(path);
    g_autoptr(GFileInfo) info = NULL;
    g_autofree gchar *name = g_path_get_basename(path);
    g_autofree gchar *label = NULL;
    GtkWidget *button;
    GtkWidget *box;
    GtkWidget *icon;

    info = g_file_query_info(file,
                             G_FILE_ATTRIBUTE_STANDARD_SIZE ","
                             G_FILE_ATTRIBUTE_STANDARD_ICON,
                             G_FILE_QUERY_INFO_NONE, NULL, NULL);

    if (info != NULL) {
        g_autofree gchar *size = g_format_size(
            (guint64)g_file_info_get_size(info));

        label = g_strdup_printf("%s  \xc2\xb7  %s", name, size);
    } else {
        label = g_strdup(name);
    }

    box = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);

    /*
     * The icon the desktop would use for this type, so a PDF looks like
     * a PDF rather than like every other attachment.
     */
    icon = (info != NULL && g_file_info_get_icon(info) != NULL)
           ? gtk_image_new_from_gicon(g_file_info_get_icon(info))
           : gtk_image_new_from_icon_name("text-x-generic-symbolic");

    gtk_box_append(GTK_BOX(box), icon);
    gtk_box_append(GTK_BOX(box), gtk_label_new(label));

    button = gtk_button_new();
    gtk_button_set_child(GTK_BUTTON(button), box);
    gtk_widget_add_css_class(button, "card");
    gtk_widget_set_halign(button,
                          from_user ? GTK_ALIGN_END : GTK_ALIGN_START);
    gtk_widget_set_tooltip_text(button, path);
    g_object_set_data_full(G_OBJECT(button), "path", g_strdup(path), g_free);
    g_signal_connect(button, "clicked", G_CALLBACK(on_file_chip_clicked),
                     self);

    add_context_menu(self, button, attachment_menu,
                     G_N_ELEMENTS(attachment_menu), on_attachment_action,
                     g_object_get_data(G_OBJECT(button), "path"));

    gtk_box_append(GTK_BOX(row), button);
}

/*
 * A thumbnail under any message that carried a picture.
 *
 * So the conversation still shows what was sent when you scroll back to
 * it -- a path in a body is a thing nobody remembers the content of ten
 * minutes later.
 */
static void
append_attachment_previews(ClawtWindow *self, GtkWidget *row,
                           const gchar *body, gboolean from_user)
{
    g_auto(GStrv) lines = NULL;
    gboolean in_block = FALSE;
    gboolean item_shown = FALSE;
    gsize i;

    if (body == NULL || strstr(body, ATTACHMENT_MARKER) == NULL)
        return;

    lines = g_strsplit(body, "\n", -1);

    for (i = 0; lines[i] != NULL; i++) {
        g_autofree gchar *candidate = NULL;
        const gchar *start;
        GtkWidget *button;
        GtkWidget *picture;

        if (strstr(lines[i], ATTACHMENT_MARKER) != NULL) {
            in_block = TRUE;
            continue;
        }

        if (!in_block)
            continue;

        /*
         * The block is its list items and their indented continuation
         * lines. Anything at the left margin ends it, so a path an
         * agent quotes further down the message does not sprout a
         * preview of its own.
         *
         * Leaving on "no slash on this line" was wrong and cost the
         * first preview: every entry starts with a name line, which has
         * no slash, and that ended the block before the path beneath it
         * was ever looked at.
         */
        if (lines[i][0] != '\0' && lines[i][0] != ' ' &&
            lines[i][0] != '-' && lines[i][0] != '\t') {
            in_block = FALSE;
            continue;
        }

        /*
         * One preview per item.  An operator's file is named twice -- by
         * its host path, for the agent, and by `clawt:<id>`, for clients
         * that cannot open that path -- and whichever is found first
         * draws it.
         */
        if (lines[i][0] == '-')
            item_shown = FALSE;

        if (item_shown)
            continue;

        /*
         * An agent's attachment is `clawt:<id>`, not a path: the file
         * lives in the daemon's keeping and may be on another machine.
         * Fetched to a local cache and then treated exactly like one the
         * operator attached, so there is one preview path rather than
         * two to disagree.
         */
        start = strstr(lines[i], "clawt:");

        if (start != NULL) {
            g_autofree gchar *id = g_strdup(start + strlen("clawt:"));

            g_strchomp(id);
            candidate = fetch_attachment(self, id);

            if (candidate == NULL)
                continue;
        } else {
            start = strchr(lines[i], '/');

            if (start == NULL)
                continue;

            candidate = g_strdup(start);
            g_strchomp(candidate);
        }

        /* The container path is in brackets; the host one is not. */
        if (g_str_has_suffix(candidate, ")"))
            continue;

        if (!g_file_test(candidate, G_FILE_TEST_EXISTS))
            continue;

        /*
         * Anything that is not an image gets a chip instead of a
         * thumbnail: a name, a size and the same menu. A PDF in a
         * conversation was previously a path and nothing else.
         */
        item_shown = TRUE;

        if (!looks_like_an_image(candidate)) {
            append_file_chip(self, row, candidate, from_user);
            continue;
        }

        /*
         * Scaled on load rather than shrunk in the widget.
         *
         * A size request is a *minimum*: asking for 160 high and
         * handing GtkPicture a 2000-pixel screenshot gets a 2000-pixel
         * screenshot. Decoding straight to thumbnail size also means a
         * transcript full of images does not hold every one of them in
         * memory at full resolution.
         */
        /*
         * Scaled during the decode, not by the widget.
         *
         * GTK has no maximum-size property: a size request is a
         * *minimum*, and a GtkPicture takes its natural size from the
         * paintable, so handing it a full screenshot gives a full-size
         * thumbnail however the widget is configured. Decoding straight
         * to thumbnail size settles it, and a transcript full of images
         * then does not hold every one at full resolution either.
         */
        {
            g_autoptr(GdkPixbuf) scaled = NULL;
            g_autoptr(GdkTexture) texture = NULL;
            g_autoptr(GBytes) pixels = NULL;
            g_autoptr(GError) error = NULL;

            /*
             * Big enough to actually see, the way a chat client shows
             * one. A hundred and sixty pixels was a postage stamp.
             */
            scaled = gdk_pixbuf_new_from_file_at_scale(candidate, 460, 320,
                                                        TRUE, &error);

            if (scaled == NULL) {
                /* Not an image after all, or one we cannot decode. */
                g_info("no preview for %s: %s", candidate, error->message);
                continue;
            }

            /*
             * A memory texture from the pixbuf's own pixels.
             * gdk_texture_new_for_pixbuf() would say this in one line
             * and is deprecated.
             */
            pixels = g_bytes_new(gdk_pixbuf_get_pixels(scaled),
                                 gdk_pixbuf_get_byte_length(scaled));
            texture = gdk_memory_texture_new(
                gdk_pixbuf_get_width(scaled),
                gdk_pixbuf_get_height(scaled),
                gdk_pixbuf_get_has_alpha(scaled)
                    ? GDK_MEMORY_R8G8B8A8 : GDK_MEMORY_R8G8B8,
                pixels, (gsize)gdk_pixbuf_get_rowstride(scaled));

            picture = gtk_picture_new_for_paintable(GDK_PAINTABLE(texture));
        }

        /*
         * can-shrink off.
         *
         * It defaults on, which makes a GtkPicture's *minimum* width
         * zero -- so anything in the ancestry doing a height-for-width
         * pass is free to squeeze it to nothing, and it did: the
         * thumbnail rendered a few dozen pixels wide. The texture is
         * already exactly the size it should be drawn at, so shrinking
         * it is never the right answer.
         */
        gtk_picture_set_can_shrink(GTK_PICTURE(picture), FALSE);
        gtk_widget_set_valign(picture, GTK_ALIGN_START);

        gtk_widget_set_halign(picture,
                              from_user ? GTK_ALIGN_END : GTK_ALIGN_START);

        button = gtk_button_new();
        gtk_button_set_child(GTK_BUTTON(button), picture);
        gtk_widget_add_css_class(button, "flat");
        gtk_widget_set_halign(button,
                              from_user ? GTK_ALIGN_END : GTK_ALIGN_START);
        gtk_widget_set_tooltip_text(button, "Click to see it full size");
        g_object_set_data_full(G_OBJECT(button), "path",
                               g_strdup(candidate), g_free);
        g_signal_connect(button, "clicked", G_CALLBACK(on_preview_clicked),
                         self);

        add_context_menu(self, button, attachment_menu,
                         G_N_ELEMENTS(attachment_menu),
                         on_attachment_action,
                         g_object_get_data(G_OBJECT(button), "path"));

        gtk_box_append(GTK_BOX(row), button);
    }
}

/* ── A conversation's files ──────────────────────────────────────── */

/*
 * How many tiles decode a picture.  Each is an attachment.get (an image)
 * or an attachment.thumbnail (a PDF) made while the dialog opens, on the
 * thread drawing the window, so a conversation with hundreds of files
 * shows the rest as icons rather than freezing for every one.
 */
#define GALLERY_PICTURES 60

/* The edge of a tile's picture, in pixels. */
#define GALLERY_THUMB 160

/*
 * Where a tile's file is on this machine: the daemon's copy, fetched to
 * the cache once, or an old message's host path when this machine can
 * open it.
 *
 * Returns: (transfer full) (nullable): a local path
 */
static gchar *
gallery_local_path(ClawtWindow *self, const gchar *target)
{
    if (target == NULL)
        return NULL;

    if (target[0] == '/')
        return g_file_test(target, G_FILE_TEST_IS_REGULAR)
            ? g_strdup(target) : NULL;

    return fetch_attachment(self, target);
}

/*
 * A tile's menu: the transcript's own actions, run on the file once it
 * is on this machine.  Delete is not offered -- it removes a file from
 * an agent's exchange, which is not where a gallery tile's bytes are.
 */
static void
on_gallery_action(ClawtWindow *self, const gchar *action, gpointer target)
{
    g_autofree gchar *path = gallery_local_path(self, target);

    if (path == NULL) {
        clawt_window_toast(self, "That file is not available here.");
        return;
    }

    on_attachment_action(self, action, path);
}

static const MenuEntry gallery_menu[] = {
    { "Open",                   "open" },
    { "Save a copy\xe2\x80\xa6", "save" },
    { "Copy path",              "copy-path" }
};

static void
on_gallery_tile_clicked(GtkButton *button, gpointer user_data)
{
    ClawtWindow *self = user_data;
    g_autofree gchar *path = gallery_local_path(
        self, g_object_get_data(G_OBJECT(button), "target"));

    if (path == NULL) {
        clawt_window_toast(self, "That file is not available here.");
        return;
    }

    open_with_desktop(self, path);
}

/* A texture from decoded pixels, as the transcript previews make one. */
static GdkTexture *
gallery_texture_from_pixbuf(GdkPixbuf *pixbuf)
{
    g_autoptr(GBytes) pixels = g_bytes_new(
        gdk_pixbuf_get_pixels(pixbuf), gdk_pixbuf_get_byte_length(pixbuf));

    return gdk_memory_texture_new(
        gdk_pixbuf_get_width(pixbuf), gdk_pixbuf_get_height(pixbuf),
        gdk_pixbuf_get_has_alpha(pixbuf) ? GDK_MEMORY_R8G8B8A8
                                         : GDK_MEMORY_R8G8B8,
        pixels, (gsize)gdk_pixbuf_get_rowstride(pixbuf));
}

/*
 * A tile's picture: an image decoded at tile size, a PDF's first page
 * from attachment.thumbnail, a text file's first lines, or an icon.
 */
static GtkWidget *
gallery_preview(ClawtWindow *self, JsonObject *item, gboolean decode)
{
    const gchar *id = clawt_json_string(item, "id", NULL);
    const gchar *kind = clawt_json_string(item, "kind", "other");
    gboolean exists = json_object_get_boolean_member_with_default(
        item, "exists", FALSE);
    g_autoptr(GdkTexture) texture = NULL;
    GtkWidget *widget;

    if (exists && decode && id != NULL && g_strcmp0(kind, "image") == 0) {
        g_autofree gchar *path = fetch_attachment(self, id);
        g_autoptr(GdkPixbuf) scaled = NULL;

        if (path != NULL)
            scaled = gdk_pixbuf_new_from_file_at_scale(
                path, GALLERY_THUMB, GALLERY_THUMB, TRUE, NULL);

        if (scaled != NULL)
            texture = gallery_texture_from_pixbuf(scaled);
    }

    if (exists && decode && id != NULL &&
        (g_strcmp0(kind, "pdf") == 0 || g_strcmp0(kind, "text") == 0)) {
        g_autoptr(JsonNode) reply = NULL;
        JsonNode *payload = clawt_build_payload("id", id, NULL);
        JsonObject *result;

        /* an integer, which attachment.thumbnail reads `size` as */
        json_object_set_int_member(json_node_get_object(payload), "size",
                                   GALLERY_THUMB);

        /*
         * Quiet: a build without poppler answers "no PDF renderer", and
         * a toast per tile for that would bury the dialog.  The tile
         * falls back to an icon, which says the same thing.
         */
        reply = clawt_window_request_quiet(self, "attachment.thumbnail",
                                           payload);
        result = clawt_payload_of(reply);

        if (clawt_json_string(result, "text", NULL) != NULL) {
            widget = gtk_label_new(clawt_json_string(result, "text", ""));
            gtk_label_set_xalign(GTK_LABEL(widget), 0.0f);
            gtk_label_set_yalign(GTK_LABEL(widget), 0.0f);
            gtk_label_set_ellipsize(GTK_LABEL(widget), PANGO_ELLIPSIZE_END);
            gtk_widget_add_css_class(widget, "monospace");
            gtk_widget_add_css_class(widget, "caption");
            gtk_widget_set_size_request(widget, GALLERY_THUMB, GALLERY_THUMB);
            gtk_widget_set_overflow(widget, GTK_OVERFLOW_HIDDEN);

            return widget;
        }

        if (clawt_json_string(result, "base64", NULL) != NULL) {
            gsize length = 0;
            guchar *raw = g_base64_decode(
                clawt_json_string(result, "base64", ""), &length);
            g_autoptr(GBytes) bytes = g_bytes_new_take(raw, length);

            texture = gdk_texture_new_from_bytes(bytes, NULL);
        }
    }

    if (texture != NULL) {
        widget = gtk_picture_new_for_paintable(GDK_PAINTABLE(texture));
        gtk_picture_set_content_fit(GTK_PICTURE(widget),
                                    GTK_CONTENT_FIT_CONTAIN);
        gtk_widget_set_size_request(widget, GALLERY_THUMB, GALLERY_THUMB);

        return widget;
    }

    /*
     * The icon the desktop uses for that kind of file, so a tile with
     * no picture still says what it is -- and a file that is gone says
     * that instead.
     */
    widget = gtk_image_new_from_icon_name(
        !exists ? "action-unavailable-symbolic"
        : g_strcmp0(kind, "image") == 0 ? "image-x-generic-symbolic"
        : g_strcmp0(kind, "pdf") == 0 ? "x-office-document-symbolic"
        : g_strcmp0(kind, "text") == 0 ? "text-x-generic-symbolic"
        : "folder-documents-symbolic");
    gtk_image_set_pixel_size(GTK_IMAGE(widget), 48);
    gtk_widget_set_size_request(widget, GALLERY_THUMB, GALLERY_THUMB);
    gtk_widget_add_css_class(widget, "dim-label");

    return widget;
}

/* "you · 2026-11-18 14:02" for under a tile's name. */
static gchar *
gallery_meta(JsonObject *item)
{
    const gchar *sender = clawt_json_string(item, "sender", "");
    gint64 ts = clawt_json_int(item, "ts", 0);
    g_autoptr(GDateTime) when = ts > 0
        ? g_date_time_new_from_unix_local(ts) : NULL;
    g_autofree gchar *date = when != NULL
        ? g_date_time_format(when, "%Y-%m-%d %H:%M") : NULL;

    return g_strdup_printf("%s%s%s",
                           g_strcmp0(sender, "user") == 0 ? "you" : sender,
                           date != NULL ? " \xc2\xb7 " : "",
                           date != NULL ? date : "");
}

/*
 * Every file this conversation carried, as a grid.
 *
 * attachment.list reads the room's whole history for attachment blocks,
 * so this shows exactly the files the transcript names -- newest first,
 * the ones sent from any client, and the ones that have since been
 * deleted, marked as gone.
 */
void
clawt_gtk_show_conversation_files(ClawtWindow *self)
{
    g_autoptr(JsonNode) reply = NULL;
    AdwDialog *dialog;
    GtkWidget *toolbar;
    GtkWidget *scroll;
    GtkWidget *flow;
    JsonArray *items = NULL;
    guint i;

    /*
     * The room on screen, whatever kind: an agent's direct room, a
     * group, or a peer exchange.  attachment.list takes a room id
     * directly, and falls back to an agent's direct room.
     */
    if (self->selected_room != NULL)
        reply = clawt_window_request(
            self, "attachment.list",
            clawt_build_payload("room", self->selected_room, NULL));
    else if (self->selected_agent != NULL)
        reply = clawt_window_request(
            self, "attachment.list",
            clawt_build_payload("agent", self->selected_agent, NULL));
    else
        return;

    if (reply == NULL)
        return;

    if (json_object_has_member(clawt_payload_of(reply), "items"))
        items = json_object_get_array_member(clawt_payload_of(reply),
                                             "items");

    dialog = adw_dialog_new();
    adw_dialog_set_title(dialog, "Files in this conversation");
    adw_dialog_set_content_width(dialog, 760);
    adw_dialog_set_content_height(dialog, 560);

    toolbar = adw_toolbar_view_new();
    adw_toolbar_view_add_top_bar(ADW_TOOLBAR_VIEW(toolbar),
                                 adw_header_bar_new());

    if (items == NULL || json_array_get_length(items) == 0) {
        GtkWidget *empty = adw_status_page_new();

        adw_status_page_set_icon_name(ADW_STATUS_PAGE(empty),
                                      "folder-documents-symbolic");
        adw_status_page_set_title(ADW_STATUS_PAGE(empty), "No files yet");
        adw_status_page_set_description(
            ADW_STATUS_PAGE(empty),
            "Files sent in this conversation, by you or the agent, "
            "appear here.");
        adw_toolbar_view_set_content(ADW_TOOLBAR_VIEW(toolbar), empty);
        adw_dialog_set_child(dialog, toolbar);
        clawt_gtk_present_dialog(dialog, GTK_WIDGET(self));
        return;
    }

    flow = gtk_flow_box_new();
    gtk_flow_box_set_selection_mode(GTK_FLOW_BOX(flow), GTK_SELECTION_NONE);
    gtk_flow_box_set_homogeneous(GTK_FLOW_BOX(flow), TRUE);
    gtk_flow_box_set_max_children_per_line(GTK_FLOW_BOX(flow), 8);
    gtk_flow_box_set_column_spacing(GTK_FLOW_BOX(flow), 12);
    gtk_flow_box_set_row_spacing(GTK_FLOW_BOX(flow), 12);
    gtk_widget_set_valign(flow, GTK_ALIGN_START);
    gtk_widget_set_margin_top(flow, 12);
    gtk_widget_set_margin_bottom(flow, 12);
    gtk_widget_set_margin_start(flow, 12);
    gtk_widget_set_margin_end(flow, 12);

    for (i = 0; i < json_array_get_length(items); i++) {
        JsonObject *item = json_array_get_object_element(items, i);
        const gchar *id = clawt_json_string(item, "id", NULL);
        const gchar *path = clawt_json_string(item, "path", NULL);
        const gchar *name = clawt_json_string(item, "name", "file");
        gboolean exists = json_object_get_boolean_member_with_default(
            item, "exists", FALSE);
        g_autofree gchar *meta = gallery_meta(item);
        GtkWidget *box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 4);
        GtkWidget *label = gtk_label_new(name);
        GtkWidget *sub = gtk_label_new(meta);
        GtkWidget *button = gtk_button_new();

        gtk_box_append(GTK_BOX(box),
                       gallery_preview(self, item, i < GALLERY_PICTURES));

        gtk_label_set_ellipsize(GTK_LABEL(label), PANGO_ELLIPSIZE_MIDDLE);
        gtk_label_set_max_width_chars(GTK_LABEL(label), 20);
        gtk_label_set_ellipsize(GTK_LABEL(sub), PANGO_ELLIPSIZE_END);
        gtk_label_set_max_width_chars(GTK_LABEL(sub), 24);
        gtk_widget_add_css_class(sub, "dim-label");
        gtk_widget_add_css_class(sub, "caption");
        gtk_box_append(GTK_BOX(box), label);
        gtk_box_append(GTK_BOX(box), sub);

        gtk_button_set_child(GTK_BUTTON(button), box);
        gtk_widget_add_css_class(button, "flat");
        gtk_widget_set_tooltip_text(button, path != NULL ? path : name);

        /*
         * The target is the id, or an old message's host path; it is
         * resolved to a local file only when somebody clicks, so opening
         * the dialog fetches no more than the pictures it draws.
         */
        g_object_set_data_full(G_OBJECT(button), "target",
                               g_strdup(id != NULL ? id : path), g_free);
        gtk_widget_set_sensitive(button, exists);
        g_signal_connect(button, "clicked",
                         G_CALLBACK(on_gallery_tile_clicked), self);
        add_context_menu(self, button, gallery_menu,
                         G_N_ELEMENTS(gallery_menu), on_gallery_action,
                         g_object_get_data(G_OBJECT(button), "target"));

        gtk_flow_box_append(GTK_FLOW_BOX(flow), button);
    }

    scroll = gtk_scrolled_window_new();
    gtk_scrolled_window_set_child(GTK_SCROLLED_WINDOW(scroll), flow);
    gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(scroll),
                                   GTK_POLICY_NEVER, GTK_POLICY_AUTOMATIC);
    gtk_widget_set_vexpand(scroll, TRUE);

    adw_toolbar_view_set_content(ADW_TOOLBAR_VIEW(toolbar), scroll);
    adw_dialog_set_child(dialog, toolbar);
    clawt_gtk_present_dialog(dialog, GTK_WIDGET(self));
}

static void
on_files_clicked(GtkButton *button, gpointer user_data)
{
    (void)button;

    clawt_gtk_show_conversation_files(user_data);
}

/*
 * The chat column's geometry, in one place.
 *
 * Every row in the transcript is inset from the clamp by CHAT_ROW_MARGIN
 * on both sides, and an agent's body is indented past its avatar by a
 * further CHAT_GUTTER.  CHAT_BODY_INSET is where a body therefore
 * starts, and the composer below uses it so that the entry's frame and
 * the text above it stand on the same line.
 *
 * They are constants rather than three literals because the composer is
 * the only thing here that has to agree with a number it does not draw:
 * a literal 56 would be a number nobody could trace back to the two it
 * came from, and it would go stale the first time either changed.
 */
#define CHAT_ROW_MARGIN  12
/*
 * Half again the 32px it was.  A face in a transcript is the one place
 * an avatar is *looked at* rather than scanned past -- the sidebar's is
 * a locator in a list and stays at 32 -- and at 32 a photograph in a
 * circle is small enough that it reads as a coloured dot with something
 * in it.
 *
 * The gutter follows it, which is what makes this one number rather
 * than three: bodies indent past the face, the composer stands on the
 * same line through CHAT_BODY_INSET, and the continuation times sit in
 * the slot the face left.  Those times gained room rather than losing
 * it -- 31 to 34px of caption measured, in what is now a 60px slot.
 */
#define CHAT_AVATAR      48
#define CHAT_GUTTER      (CHAT_AVATAR + CHAT_ROW_MARGIN)

/*
 * The three breaks a reader sees, in one unit and in the right order.
 *
 * Measured against real GTK4 at the default font: a line is 18px, and a
 * markdown paragraph break is one blank line, so 18px of clear space.
 * A new message inside a run used to get 6, which put it at a third of
 * a paragraph -- so three consecutive turns read as one message with
 * unusually tight paragraphs, and the grouping said the opposite of
 * what it meant.
 *
 *   paragraph inside a message   18   (markdown's, not ours)
 *   a new message inside a run   24
 *   a new run                    30
 *
 * Even 6px steps, and 6 is a third of a line and the number the file
 * already used.  The window was 19 to 29: below 19 a message reads as a
 * paragraph, at 30 it reads as a new run and the grouping carries no
 * information at all.
 *
 * Space alone is not enough to carry it -- 6px between two of these
 * steps is perceptible but not *nameable* -- so a continuation row also
 * puts its time in the gutter, which is otherwise empty on those rows.
 * That is the signal that says "new message" rather than "new
 * paragraph", and it costs nothing: the gutter is 44px and a caption
 * time measures 31 to 34.
 */
#define CHAT_PARAGRAPH_SPACING 18
#define CHAT_MESSAGE_SPACING   24
#define CHAT_RUN_SPACING       30

/*
 * The two chat measurements a person may set, resolved against what the
 * client ships.
 *
 * Zero on the appearance means defer, exactly as an unset font does --
 * so the shipped value lives here and in clawt-chat-layout.h rather
 * than being written into anybody's appearance file, where it would
 * freeze the moment they opened the dialog.
 *
 * AdwClamp takes a property rather than a stylesheet, which is why this
 * reads the value instead of letting CSS do it. The web client reads
 * the same field and renders it as a custom property; the number is
 * shared and the mechanism is not, like the palette.
 */
/*
 * The rendered width of one character, for a measure counted in them.
 *
 * Taken from the transcript's own Pango context rather than from a
 * constant, so a reader who asks for 80 characters and then changes
 * their font size still gets 80 -- which is the whole reason a
 * character count is worth offering beside a pixel width.
 *
 * It measures the digit zero, because that is what CSS defines `ch` as
 * and `ch` is what the web client renders a character count with.  The
 * obvious alternative, pango_font_metrics_get_approximate_char_width(),
 * is an *average* over the font, and measured here against real GTK4 in
 * Adwaita Sans the two differ by 29%: 7.156px against 9.253px, so "80
 * characters a line" would have been 572px in this client and 742px in
 * the browser.  One setting, two clients, two different columns, and
 * nothing anywhere to say so -- which is the drift `make parity`
 * exists for, at a layer no check of it can see.
 *
 * The unrounded logical extent, not pango_layout_get_pixel_size():
 * that rounds 9.253 to 10, which is 8% per character and about sixty
 * pixels across a column.
 *
 * Zero when there is no context yet; clawt_measure_resolve_px() floors
 * it, so a clamp built before realisation holds something sensible.
 */
static gdouble
chat_char_width(ClawtWindow *self)
{
    PangoContext *context;
    g_autoptr(PangoLayout) layout = NULL;
    PangoRectangle logical;

    if (self == NULL || self->transcript == NULL)
        return 0.0;

    context = gtk_widget_get_pango_context(GTK_WIDGET(self->transcript));

    if (context == NULL)
        return 0.0;

    layout = pango_layout_new(context);
    pango_layout_set_text(layout, "0", -1);
    pango_layout_get_extents(layout, NULL, &logical);

    return logical.width / (gdouble)PANGO_SCALE;
}

/*
 * How wide a scrolled window's viewport is, from its own adjustment.
 *
 * Zero for a page the stack has never shown, which
 * clawt_measure_resolve_px() answers with the reference column -- and
 * the adjustment notifies the moment that page is allocated, so the
 * real number arrives before anybody looks at it.
 */
static gint
viewport_width(GtkWidget *scroll)
{
    GtkAdjustment *adjustment;

    if (scroll == NULL)
        return 0;

    adjustment = gtk_scrolled_window_get_hadjustment(
        GTK_SCROLLED_WINDOW(scroll));

    return adjustment != NULL
           ? (gint)gtk_adjustment_get_page_size(adjustment) : 0;
}

static gint
chat_measure_for(ClawtWindow *self, gint available)
{
    ClawtMeasureUnit unit = CLAWT_MEASURE_DEFAULT;
    gint amount = 0;

    if (self != NULL && self->appearance != NULL) {
        unit = clawt_appearance_get_measure_unit(self->appearance);
        amount = clawt_appearance_get_measure_amount(self->appearance);
    }

    /*
     * The inset is the transcript's, not the composer's, even though
     * both clamps take this number: a character count is about the
     * words, and the words start past the avatar gutter.  The composer
     * is already inset by the same amount for the same reason, so one
     * answer keeps the two columns on one line.
     */
    return clawt_measure_resolve_px(
        unit, amount, available, chat_char_width(self),
        clawt_chat_body_inset(CHAT_ROW_MARGIN, CHAT_GUTTER)
            + CHAT_ROW_MARGIN);
}

gint
clawt_gtk_chat_measure(ClawtWindow *self)
{
    return chat_measure_for(self,
                            viewport_width(self != NULL ? self->chat_scroll
                                                        : NULL));
}

static void
apply_measure(GtkWidget *clamp, gint measure)
{
    /*
     * Setting the same value again is skipped: a clamp's maximum-size
     * is a layout input, and writing one that did not change would queue
     * a resize -- another layout pass -- for no change on screen.
     */
    if (clamp == NULL)
        return;

    if (adw_clamp_get_maximum_size(ADW_CLAMP(clamp)) == measure)
        return;

    adw_clamp_set_maximum_size(ADW_CLAMP(clamp), measure);
}

/*
 * Pushes the resolved measure onto every clamp that carries it.
 *
 * Called from the settings page, and -- by way of
 * clawt_gtk_queue_chat_measure(), never directly -- from each scrolled
 * window's own adjustment, because a share of the window has to be
 * recomputed when the window changes and AdwClamp takes a property
 * rather than a stylesheet -- so nothing recomputes it on its own.  The
 * adjustment notifies from inside an allocation, which is no place for
 * this write; see clawt_gtk_queue_chat_measure().
 *
 * Flow resolves against its own viewport rather than the chat's.  They
 * are pages of one stack and so are almost always the same width, but
 * an unshown page is allocated nothing at all -- so sharing a number
 * would mean whichever page somebody opened first decided the column
 * for the other.
 */
void
clawt_gtk_push_chat_measure(ClawtWindow *self)
{
    gint measure;

    if (self == NULL)
        return;

    measure = clawt_gtk_chat_measure(self);
    apply_measure(self->transcript_clamp, measure);
    apply_measure(self->composer_clamp, measure);

    if (self->flow_clamp != NULL)
        apply_measure(self->flow_clamp,
                      chat_measure_for(
                          self,
                          viewport_width(GTK_WIDGET(self->flow_scroll))));

    if (self->decision_clamp != NULL)
        apply_measure(self->decision_clamp,
                      chat_measure_for(
                          self,
                          viewport_width(
                              GTK_WIDGET(self->decision_scroll))));
}

/*
 * The owed push, run from the frame clock's ::layout after GTK's own
 * handler has allocated the window.
 *
 * One-shot: the handler is taken off before the push, so a push that
 * moves a clamp -- and so asks for the layout phase again -- is not
 * re-entered by the pass it asked for, and the next width change arms a
 * fresh one.
 */
static void
on_measure_layout(GdkFrameClock *clock, gpointer user_data)
{
    ClawtWindow *self = CLAWT_WINDOW(user_data);

    (void)clock;

    clawt_gtk_cancel_chat_measure(self);
    clawt_gtk_push_chat_measure(self);
}

/**
 * clawt_gtk_queue_chat_measure:
 * @self: the window
 *
 * Owes the clamps a measure push, to be made once the layout pass that
 * is running now has finished, and in the same frame (#479).
 *
 * The width notify that calls this is emitted from inside a scrolled
 * window's size_allocate, after the viewport has already placed the
 * clamp for this pass.  Writing maximum-size there queues a resize on a
 * widget whose ancestors are mid-allocation, and whether that resize
 * survives to be acted on before the frame is painted depends on what
 * else the pass happens to be doing; when it does not, the clamp is
 * left needing an allocation that nothing asks for, and GTK draws the
 * frame without it ("Trying to snapshot AdwClamp ... without a current
 * allocation") -- the blank column a reader sees until a scroll or a
 * keystroke asks for another frame.
 *
 * So the push is owed rather than made: one handler on ::layout,
 * connected after GTK's, and an explicit request for the layout phase.
 * GdkFrameClock repeats the layout phase while it is requested, so the
 * push runs after this allocation and its own resize is laid out before
 * the paint -- the same frame, with no write inside anybody's
 * allocation.  Calling this again while a push is owed does nothing,
 * which is what keeps a drag at one owed push however many widths it
 * goes through.
 *
 * Without a frame clock there is no layout pass running, and the push is
 * made at once.
 */
void
clawt_gtk_queue_chat_measure(ClawtWindow *self)
{
    GdkFrameClock *clock;

    if (self == NULL)
        return;

    clock = gtk_widget_get_frame_clock(GTK_WIDGET(self));

    /*
     * Already owed on this clock: the push it will make reads the width
     * as it is then, so there is nothing to add.  Owed on another clock
     * (the window was unrealized and realized again) it would wait for a
     * layout that never comes, so it is dropped and armed afresh.
     */
    if (self->measure_layout_id != 0) {
        if (self->measure_clock == clock)
            return;
        clawt_gtk_cancel_chat_measure(self);
    }

    if (clock == NULL) {
        clawt_gtk_push_chat_measure(self);
        return;
    }

    /*
     * g_signal_connect_object() as well as the held id: the handler can
     * never outlive the window, and dispose takes it off explicitly so
     * the clock is not held past the window either.
     */
    self->measure_clock = g_object_ref(clock);
    self->measure_layout_id = g_signal_connect_object(
        clock, "layout", G_CALLBACK(on_measure_layout), self,
        G_CONNECT_AFTER);
    gdk_frame_clock_request_phase(clock, GDK_FRAME_CLOCK_PHASE_LAYOUT);
}

/**
 * clawt_gtk_cancel_chat_measure:
 * @self: the window
 *
 * Drops an owed measure push, if there is one, and lets go of the frame
 * clock it was waiting on.  Safe to call when nothing is owed; the
 * window's dispose calls it so a push owed when the window closes is
 * never made.
 */
void
clawt_gtk_cancel_chat_measure(ClawtWindow *self)
{
    if (self == NULL)
        return;

    /*
     * Asked rather than assumed: a closing window's frame clock is
     * disposed with its surface, which takes every handler off it, so
     * by the time dispose gets here this one may already be gone -- and
     * disconnecting an id that is gone is a critical.
     */
    if (self->measure_clock != NULL && self->measure_layout_id != 0
        && g_signal_handler_is_connected(self->measure_clock,
                                         self->measure_layout_id))
        g_signal_handler_disconnect(self->measure_clock,
                                    self->measure_layout_id);
    self->measure_layout_id = 0;
    g_clear_object(&self->measure_clock);
}

static void
on_viewport_width(GObject *adjustment, GParamSpec *spec, gpointer user_data)
{
    (void)adjustment;
    (void)spec;

    clawt_gtk_queue_chat_measure(user_data);
}

/*
 * Follows a scrolled window's width for as long as it exists.
 *
 * The adjustment is fetched once and connected to; GtkScrolledWindow
 * only replaces it if somebody calls set_hadjustment, which nothing
 * here does.
 */
void
clawt_gtk_follow_viewport_width(ClawtWindow *self, GtkWidget *scroll)
{
    GtkAdjustment *adjustment = gtk_scrolled_window_get_hadjustment(
        GTK_SCROLLED_WINDOW(scroll));

    if (adjustment == NULL)
        return;

    g_signal_connect_object(adjustment, "notify::page-size",
                            G_CALLBACK(on_viewport_width), self, 0);
}

static gint
chat_run_spacing(ClawtWindow *self)
{
    gint set = (self != NULL && self->appearance != NULL)
               ? clawt_appearance_get_run_spacing(self->appearance) : 0;

    return set > 0 ? set : CHAT_RUN_SPACING;
}

/*
 * A new message inside a run: a third of a line below the run gap, and
 * never at or below a paragraph.
 *
 * Derived rather than a second setting, so a reader who changes the run
 * gap keeps the ordering.  Setting it to 20 with a fixed message gap of
 * 24 would put a new message *further* apart than a new run, which is
 * the same inversion this fixes, arrived at from the other side.
 */
static gint
chat_message_spacing(ClawtWindow *self)
{
    gint run = chat_run_spacing(self);
    gint step = CHAT_RUN_SPACING - CHAT_MESSAGE_SPACING;
    gint gap = run - step;

    if (gap <= CHAT_PARAGRAPH_SPACING)
        gap = CHAT_PARAGRAPH_SPACING + 1;

    return MIN(gap, run);
}
#define CHAT_BODY_INSET  clawt_chat_body_inset(CHAT_ROW_MARGIN, CHAT_GUTTER)

/*
 * "Today", "Yesterday", or "Wednesday 25 August".
 *
 * A date change is a bigger break than a speaker change, so it gets more
 * room than the gap it sits among: 24 above, and the run header below it
 * drops to 6 so the divider belongs to the block it labels.
 */
static GtkWidget *
day_divider(GDateTime *when)
{
    GtkWidget *row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 12);
    GtkWidget *left = gtk_separator_new(GTK_ORIENTATION_HORIZONTAL);
    gtk_widget_add_css_class(row, "clawt-day-divider");
    GtkWidget *right = gtk_separator_new(GTK_ORIENTATION_HORIZONTAL);
    GtkWidget *label;
    g_autofree gchar *text = clawt_chat_day_label(when, NULL);

    label = gtk_label_new(text);
    gtk_widget_add_css_class(label, "caption");
    gtk_widget_add_css_class(label, "dim-label");

    gtk_widget_set_valign(left, GTK_ALIGN_CENTER);
    gtk_widget_set_valign(right, GTK_ALIGN_CENTER);
    gtk_widget_set_hexpand(left, TRUE);
    gtk_widget_set_hexpand(right, TRUE);

    gtk_box_append(GTK_BOX(row), left);
    gtk_box_append(GTK_BOX(row), label);
    gtk_box_append(GTK_BOX(row), right);

    gtk_widget_set_margin_start(row, CHAT_ROW_MARGIN);
    gtk_widget_set_margin_end(row, CHAT_ROW_MARGIN);
    gtk_widget_set_margin_top(row, 24);

    return row;
}

/*
 * The task and the hop count, which belong to a message rather than to a
 * run.
 *
 * The Flow tab has had both since it was written and the chat has had
 * neither, which is backwards: a delegated reply arriving in your own
 * chat is exactly the one you want to know was delegated, and a hop
 * count climbing towards max_hops is the only thing on screen that
 * distinguishes a loop from a conversation.  The web client already
 * drew both in its chat, so this also closes an asymmetry between the
 * two clients that `make parity` cannot see.
 */
static void
append_message_chips(ClawtWindow *self, GtkWidget *into, const gchar *task,
                     gint64 depth)
{
    if (task != NULL) {
        g_autofree gchar *chip = g_strdup_printf("task %.8s", task);
        GtkWidget *button = gtk_button_new_with_label(chip);

        gtk_widget_add_css_class(button, "flat");
        gtk_widget_add_css_class(button, "caption");
        gtk_widget_set_valign(button, GTK_ALIGN_CENTER);
        gtk_widget_set_margin_start(button, 8);
        gtk_widget_set_tooltip_text(button, task);
        g_signal_connect(button, "clicked", G_CALLBACK(clawt_gtk_on_flow_task_clicked),
                         self);
        gtk_box_append(GTK_BOX(into), button);
    }

    /*
     * From the second hop on.  Every ordinary message is one hop, and a
     * "hop 1" on all of them would make the number stop being read.
     */
    if (depth > 1) {
        g_autofree gchar *hops = g_strdup_printf("hop %" G_GINT64_FORMAT,
                                                 depth);
        GtkWidget *chip = gtk_label_new(hops);

        gtk_widget_add_css_class(chip, "caption");
        gtk_widget_add_css_class(chip, "dim-label");
        /*
         * Its own gap: an agent's header box has no spacing, so the
         * chip ran into the time before it -- "20:22hop 2".
         */
        gtk_widget_set_margin_start(chip, 8);
        gtk_widget_set_tooltip_text(
            chip,
            "How far this is from the request that started it. "
            "A count that keeps climbing is a loop; "
            "orchestration.max_hops is where it stops.");
        gtk_box_append(GTK_BOX(into), chip);
    }
}

/*
 * A merged delivery's note, drawn as what it is: one block per result,
 * its label as a small heading and the result's first line beneath.
 * The sections come from clawt_merge_split(), the reader of the one
 * format the router writes, so this and the other two clients cannot
 * split the same note differently.
 */
static GtkWidget *
merge_sections_new(gchar **labels, gchar **texts, gboolean from_user)
{
    GtkWidget *box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 6);
    guint i;

    gtk_widget_add_css_class(box, "clawt-merge-sections");
    gtk_widget_set_margin_top(box, 6);
    if (!from_user)
        gtk_widget_set_margin_start(box, CHAT_GUTTER);

    for (i = 0; labels != NULL && labels[i] != NULL; i++) {
        GtkWidget *section = gtk_box_new(GTK_ORIENTATION_VERTICAL, 2);
        GtkWidget *heading = gtk_label_new(labels[i]);
        GtkWidget *text = gtk_label_new(NULL);

        gtk_widget_add_css_class(heading, "caption-heading");
        gtk_label_set_xalign(GTK_LABEL(heading), 0.0f);
        gtk_label_set_wrap(GTK_LABEL(heading), TRUE);

        clawt_gtk_set_label_markdown(GTK_LABEL(text),
                                     texts != NULL && texts[i] != NULL
                                         ? texts[i] : "");
        gtk_label_set_wrap(GTK_LABEL(text), TRUE);
        gtk_label_set_selectable(GTK_LABEL(text), TRUE);
        gtk_label_set_xalign(GTK_LABEL(text), 0.0f);
        gtk_widget_add_css_class(text, "body");

        gtk_box_append(GTK_BOX(section), heading);
        gtk_box_append(GTK_BOX(section), text);
        gtk_widget_add_css_class(section, "card");
        gtk_widget_set_margin_bottom(section, 2);
        gtk_box_append(GTK_BOX(box), section);
    }

    return box;
}

/*
 * The mark on an answer that was recorded without waking the agent it
 * answers.  On every such message rather than on a run header, because
 * it is a fact about that one message: unmarked, an answer the asker
 * never took a turn on reads as having been ignored.
 */
/*
 * A consultation's question or answer says so under the message: the
 * agent that wrote the answer had no tool that acts, which is what a
 * reader needs to know before taking it as a report of work done.
 */
static GtkWidget *
consult_chip_new(gint64 consult, gboolean from_user)
{
    const gchar *label = clawt_message_consult_label((gint)consult);
    GtkWidget *chip;

    if (label == NULL)
        return NULL;

    chip = gtk_label_new(label);
    gtk_widget_add_css_class(chip, "caption");
    gtk_widget_add_css_class(chip, "dim-label");
    gtk_widget_set_tooltip_text(chip, clawt_message_consult_tooltip());
    gtk_widget_set_halign(chip, from_user ? GTK_ALIGN_END : GTK_ALIGN_START);
    gtk_widget_set_margin_top(chip, 2);
    if (!from_user)
        gtk_widget_set_margin_start(chip, CHAT_GUTTER);

    return chip;
}

static GtkWidget *
ack_chip_new(gboolean from_user)
{
    GtkWidget *chip = gtk_label_new(clawt_message_ack_label());

    gtk_widget_add_css_class(chip, "caption");
    gtk_widget_add_css_class(chip, "dim-label");
    gtk_widget_set_tooltip_text(chip, clawt_message_ack_tooltip());
    gtk_widget_set_halign(chip, from_user ? GTK_ALIGN_END : GTK_ALIGN_START);
    gtk_widget_set_margin_top(chip, 2);
    if (!from_user)
        gtk_widget_set_margin_start(chip, CHAT_GUTTER);

    return chip;
}

/*
 * The mark on the daemon's notice that a turn was cut short and will
 * not be resumed.  A warning colour, not a dim one: it says the request
 * above it was not finished, which is the one thing about it somebody
 * scrolling past must not miss.
 */
static GtkWidget *
interrupted_chip_new(gboolean from_user)
{
    GtkWidget *chip = gtk_label_new(clawt_message_interrupted_label());

    gtk_widget_add_css_class(chip, "caption-heading");
    gtk_widget_add_css_class(chip, "warning");
    gtk_widget_set_tooltip_text(chip, clawt_message_interrupted_tooltip());
    gtk_widget_set_halign(chip, from_user ? GTK_ALIGN_END : GTK_ALIGN_START);
    gtk_widget_set_margin_top(chip, 2);
    if (!from_user)
        gtk_widget_set_margin_start(chip, CHAT_GUTTER);

    return chip;
}

/*
 * The mark on a message steered into a running turn
 * (clawt_message_steered_label()).  Dim, not a warning: nothing went
 * wrong, the message simply did not wait.
 */
static GtkWidget *
steered_chip_new(const gchar *outcome, gboolean from_user)
{
    GtkWidget *chip = gtk_label_new(clawt_message_steered_label());

    gtk_widget_add_css_class(chip, "caption");
    gtk_widget_add_css_class(chip, "dim-label");
    gtk_widget_set_tooltip_text(chip, clawt_message_steered_tooltip(outcome));
    gtk_widget_set_halign(chip, from_user ? GTK_ALIGN_END : GTK_ALIGN_START);
    gtk_widget_set_margin_top(chip, 2);
    if (!from_user)
        gtk_widget_set_margin_start(chip, CHAT_GUTTER);

    return chip;
}

/* ── Cross-talk summaries ──────────────────────────────────────── */

static void
on_crosstalk_flow_clicked(GtkButton *button, gpointer user_data)
{
    ClawtWindow *self = user_data;

    clawt_gtk_open_flow_room(self,
        g_object_get_data(G_OBJECT(button), "room"));
}

/*
 * The daemon's summary of a conversation this agent had with another
 * agent or a bot (orchestration.crosstalk_summary): the message just
 * appended is marked, and under it go libclawt's badge and one "View in
 * Flow" button per exchange it summarises, each opening that
 * conversation on the Flow page.  Called after the row is appended, so
 * the row is the transcript's last child.
 */
void
clawt_gtk_mark_crosstalk(ClawtWindow *self, const gchar *rooms,
                         const gchar *answer_from)
{
    g_auto(GStrv) targets = clawt_crosstalk_split_targets(rooms);
    g_autofree gchar *answer = NULL;
    GtkWidget *row;
    GtkWidget *actions;
    GtkWidget *chip;
    guint n = g_strv_length(targets);
    guint i;

    row = gtk_widget_get_last_child(GTK_WIDGET(self->transcript));

    if (n == 0 || row == NULL || !GTK_IS_BOX(row))
        return;

    gtk_widget_add_css_class(row, "clawt-crosstalk");

    actions = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);
    gtk_widget_set_margin_start(actions, CHAT_GUTTER);
    gtk_widget_set_margin_top(actions, 4);

    /*
     * A teammate's answer handed back to this conversation (`answer_from`,
     * since 0.34.2) is not a summary: it says whose answer it is, and its
     * button opens the exchange the answer came out of.
     */
    if (answer_from != NULL && *answer_from != '\0')
        answer = clawt_message_answer_label(answer_from);

    chip = gtk_label_new(answer != NULL ? answer
                                        : clawt_crosstalk_mark_label());
    gtk_widget_add_css_class(chip, "caption-heading");
    gtk_widget_add_css_class(chip, "accent");

    if (answer == NULL)
        gtk_widget_set_tooltip_text(chip, clawt_crosstalk_mark_tooltip());
    gtk_widget_set_valign(chip, GTK_ALIGN_CENTER);
    gtk_box_append(GTK_BOX(actions), chip);

    for (i = 0; i < n; i++) {
        g_autofree gchar *label = clawt_crosstalk_flow_label(i, n);
        GtkWidget *button = gtk_button_new_with_label(label);

        gtk_widget_add_css_class(button, "flat");
        gtk_widget_add_css_class(button, "caption");
        gtk_widget_set_tooltip_text(button, targets[i]);
        g_object_set_data_full(G_OBJECT(button), "room",
                               g_strdup(targets[i]), g_free);
        g_signal_connect(button, "clicked",
                         G_CALLBACK(on_crosstalk_flow_clicked), self);
        gtk_box_append(GTK_BOX(actions), button);
    }

    gtk_box_append(GTK_BOX(row), actions);
}

/*
 * What an agent wrote at the end of a turn that asked a teammate
 * something (`waiting_on`, since 0.34.2).  An AI CLI cannot end a turn
 * without writing, so every such turn leaves "I have asked, waiting" in
 * the chat, and the answer that follows makes it old news.  Drawn
 * quietly, with libclawt's line under it saying what is being waited
 * for.  Called after the row is appended, as clawt_gtk_mark_crosstalk()
 * is.
 */
void
clawt_gtk_mark_waiting(ClawtWindow *self, const gchar *waiting_on)
{
    g_autofree gchar *note = NULL;
    GtkWidget *row;
    GtkWidget *label;

    if (waiting_on == NULL || *waiting_on == '\0')
        return;

    row = gtk_widget_get_last_child(GTK_WIDGET(self->transcript));

    if (row != NULL) {
        gtk_widget_add_css_class(row, "clawt-interim");
        gtk_widget_set_opacity(row, 0.6);
    }

    note = clawt_message_waiting_note(waiting_on);
    label = gtk_label_new(note);
    gtk_widget_add_css_class(label, "caption");
    gtk_widget_add_css_class(label, "dim-label");
    gtk_widget_add_css_class(label, "clawt-waiting-note");
    gtk_label_set_wrap(GTK_LABEL(label), TRUE);
    gtk_label_set_xalign(GTK_LABEL(label), 0.0f);
    gtk_widget_set_halign(label, GTK_ALIGN_START);
    gtk_widget_set_tooltip_text(label, clawt_message_waiting_tooltip());
    gtk_widget_set_margin_start(label, CHAT_ROW_MARGIN + CHAT_GUTTER);
    gtk_widget_set_margin_end(label, CHAT_ROW_MARGIN);
    gtk_widget_set_margin_top(label, 2);
    gtk_box_append(self->transcript, label);
}

/*
 * A change note: an agent's configuration changed by somebody else,
 * drawn as one quiet row -- the kind's icon, then the note's own lines
 * ("Disabled routine Bass Pro watch", "by oxpecker") -- rather than as a
 * message, because nobody said it.  The icon is libclawt's, so every
 * client draws the same one.
 */
void
clawt_gtk_append_change_note(ClawtWindow *self, const gchar *change,
                             const gchar *body)
{
    ClawtChangeKind kind = CLAWT_CHANGE_SETTING;
    GtkWidget *row;
    GtkWidget *icon;
    GtkWidget *label;

    (void)clawt_change_kind_from_nick(change, &kind);

    row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
    gtk_widget_add_css_class(row, "clawt-change-note");
    gtk_widget_set_margin_start(row, CHAT_ROW_MARGIN + CHAT_GUTTER);
    gtk_widget_set_margin_end(row, CHAT_ROW_MARGIN);
    gtk_widget_set_margin_top(row, 4);
    gtk_widget_set_margin_bottom(row, 4);

    icon = gtk_label_new(clawt_change_kind_icon(kind));
    gtk_widget_set_valign(icon, GTK_ALIGN_START);
    gtk_widget_set_tooltip_text(icon, clawt_change_kind_label(kind));
    gtk_box_append(GTK_BOX(row), icon);

    label = gtk_label_new(body != NULL ? body : "");
    gtk_widget_add_css_class(label, "caption");
    gtk_widget_add_css_class(label, "dim-label");
    gtk_label_set_wrap(GTK_LABEL(label), TRUE);
    gtk_label_set_xalign(GTK_LABEL(label), 0.0f);
    gtk_label_set_selectable(GTK_LABEL(label), TRUE);
    gtk_widget_set_hexpand(label, TRUE);
    gtk_box_append(GTK_BOX(row), label);

    gtk_box_append(self->transcript, row);
}

/* A message's tick in a conversation with another fleet (0.73.0). */
void
clawt_gtk_mark_delivery(ClawtWindow *self, const gchar *state, const gchar *detail)
{
    const gchar *tick = clawt_fed_delivery_label(state);
    GtkWidget *label;

    if (tick == NULL)
        return;
    label = gtk_label_new(tick);
    gtk_widget_add_css_class(label, "caption");
    gtk_widget_add_css_class(label, "dim-label");
    gtk_widget_add_css_class(label, "clawt-fed-delivery");
    gtk_widget_set_halign(label, GTK_ALIGN_END);
    if (detail != NULL)
        gtk_widget_set_tooltip_text(label, detail);
    gtk_widget_set_margin_end(label, CHAT_ROW_MARGIN);
    gtk_box_append(self->transcript, label);
}

/* ── Folding a long request from another agent ─────────────────── */

static void
on_fold_open(GtkButton *button, gpointer user_data)
{
    GtkWidget *opened = user_data;

    gtk_widget_set_visible(GTK_WIDGET(button), FALSE);
    gtk_widget_set_visible(opened, TRUE);
}

static void
on_fold_less(GtkButton *button, gpointer user_data)
{
    GtkWidget *folded = user_data;
    GtkWidget *opened = g_object_get_data(G_OBJECT(button), "opened");

    gtk_widget_set_visible(opened, FALSE);
    gtk_widget_set_visible(folded, TRUE);
}

static void
on_view_exchange(GtkButton *button, gpointer user_data)
{
    ClawtWindow *self = user_data;

    clawt_gtk_show_exchange(self,
                            g_object_get_data(G_OBJECT(button), "agent"),
                            g_object_get_data(G_OBJECT(button), "peer"));
}

/*
 * The folded form of a message and its opened form, one of them visible.
 *
 * Folded is a flat button holding the first line, because a button is
 * what the keyboard and a screen reader can reach; a click gesture on a
 * label is neither.  Opened is the body the transcript would have drawn
 * anyway, with "Show less" and "View exchange" under it -- the same
 * label widget, so selection, markdown and the measure behave as on any
 * other message.
 */
static GtkWidget *
fold_box_new(ClawtWindow *self, GtkWidget *text, const gchar *sender,
             const gchar *viewer, const gchar *body)
{
    GtkWidget *box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
    GtkWidget *folded = gtk_button_new();
    GtkWidget *line = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);
    GtkWidget *preview_label;
    GtkWidget *opened = gtk_box_new(GTK_ORIENTATION_VERTICAL, 4);
    GtkWidget *actions = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);
    GtkWidget *less = gtk_button_new_with_label(
        clawt_chat_fold_show_less_label());
    GtkWidget *exchange = gtk_button_new_with_label(
        clawt_chat_fold_view_exchange_label());
    g_autofree gchar *preview = clawt_chat_fold_preview(body);

    /* plain text: the preview is the body with its markdown left in */
    preview_label = gtk_label_new(preview);
    gtk_label_set_ellipsize(GTK_LABEL(preview_label), PANGO_ELLIPSIZE_END);
    gtk_label_set_single_line_mode(GTK_LABEL(preview_label), TRUE);
    gtk_label_set_xalign(GTK_LABEL(preview_label), 0.0f);
    gtk_widget_set_hexpand(preview_label, TRUE);
    gtk_widget_add_css_class(preview_label, "dim-label");

    gtk_box_append(GTK_BOX(line), gtk_image_new_from_icon_name(
                                      "pan-end-symbolic"));
    gtk_box_append(GTK_BOX(line), preview_label);
    gtk_button_set_child(GTK_BUTTON(folded), line);
    gtk_widget_add_css_class(folded, "flat");
    gtk_widget_add_css_class(folded, "clawt-fold-line");
    gtk_widget_set_tooltip_text(folded, "Show the whole request");

    gtk_widget_add_css_class(less, "flat");
    gtk_widget_add_css_class(exchange, "flat");
    gtk_widget_set_tooltip_text(exchange,
        "Every request from this agent and the written answers to it, "
        "without the tool steps");
    g_object_set_data_full(G_OBJECT(exchange), "agent", g_strdup(viewer),
                           g_free);
    g_object_set_data_full(G_OBJECT(exchange), "peer", g_strdup(sender),
                           g_free);
    g_object_set_data(G_OBJECT(less), "opened", opened);
    gtk_box_append(GTK_BOX(actions), less);
    gtk_box_append(GTK_BOX(actions), exchange);

    gtk_box_append(GTK_BOX(opened), text);
    gtk_box_append(GTK_BOX(opened), actions);
    gtk_widget_set_visible(opened, FALSE);

    /*
     * Both widgets are children of @box, which outlives either signal,
     * so handing each a borrowed pointer to its sibling is safe.
     */
    g_signal_connect(folded, "clicked", G_CALLBACK(on_fold_open), opened);
    g_signal_connect(less, "clicked", G_CALLBACK(on_fold_less), folded);
    g_signal_connect(exchange, "clicked", G_CALLBACK(on_view_exchange), self);

    gtk_box_append(GTK_BOX(box), folded);
    gtk_box_append(GTK_BOX(box), opened);

    return box;
}

/*
 * Drawing a message waits: for the sender's picture the first time, and
 * for each file it carries.  So what is borrowed from the window is
 * copied before that, and a conversation opened in the meantime is not
 * handed this one's message.
 *
 * Returns: %FALSE if the view was taken over while it was being drawn
 */
gboolean
clawt_gtk_append_message_to(ClawtWindow *self, const TranscriptView *view,
                            const gchar *sender, const gchar *body, gboolean from_user,
                            gint64 ts, const gchar *task, gint64 depth,
                            gboolean acknowledged, gint64 merged,
                            gint64 consult, gboolean interrupted,
                            const gchar *steered)
{
    g_autofree gchar *merge_preface = NULL;
    g_auto(GStrv) merge_labels = NULL;
    g_auto(GStrv) merge_texts = NULL;
    guint n_sections = 0;
    static const MenuEntry message_menu[] = {
        { "Copy",             "copy-markdown" },
        { "Copy as text",     "copy-text" },
        { "Copy as org",      "copy-org" }
    };
    /* A message with an id, which can take a reaction (0.83.0). */
    static const MenuEntry message_menu_react[] = {
        { "Copy",             "copy-markdown" },
        { "Copy as text",     "copy-text" },
        { "Copy as org",      "copy-org" },
        { NULL, NULL },
        { "Add reaction\xe2\x80\xa6", "react" }
    };
    /* The same, in a conversation that can be forked (#152). */
    static const MenuEntry message_menu_fork[] = {
        { "Copy",             "copy-markdown" },
        { "Copy as text",     "copy-text" },
        { "Copy as org",      "copy-org" },
        { NULL, NULL },
        { "Add reaction\xe2\x80\xa6", "react" },
        { "Fork from here\xe2\x80\xa6", "fork" }
    };
    g_autofree gchar *fork_room = NULL;
    g_autofree gchar *view_agent = g_strdup(view->agent_id);
    g_autofree gchar *view_color = g_strdup(view->color);
    g_autofree gchar *fold_viewer = g_strdup(view->fold_viewer);
    g_autofree gchar *message_id = NULL;
    g_autoptr(JsonNode) reactions = NULL;
    /* the sender's own face, not that of the agent whose view this is */
    gboolean own = view_agent != NULL && g_strcmp0(sender, view_agent) == 0;
    gboolean face_picture = own ? view->has_avatar
        : g_strcmp0(clawt_gtk_agent_row_data(self, sender,
                                             "agent-has-avatar"), "1") == 0;
    g_autoptr(GdkTexture) picture = NULL;
    guint generation = *view->generation;

    if (view->into == self->transcript) {
        message_id = g_strdup(self->appending_message_id);
        if (self->appending_reactions != NULL)
            reactions = json_node_ref(self->appending_reactions);
    }

    /* asked for before the view's place in the run is touched */
    if (!from_user && face_picture) {
        picture = clawt_gtk_avatar_texture(self->client, sender);
        if (generation != *view->generation)
            return FALSE;
    }

    g_autoptr(GtkWidget) row =
        g_object_ref_sink(gtk_box_new(GTK_ORIENTATION_VERTICAL, 0));
    GtkWidget *text = gtk_label_new(NULL);
    gtk_widget_add_css_class(row, "clawt-chat-run");
    g_autoptr(GDateTime) when = (ts > 0)
        ? g_date_time_new_from_unix_local(ts)
        : g_date_time_new_now_local();
    g_autofree gchar *day = g_date_time_format(when, "%Y-%m-%d");
    /*
     * The stamp comes from the *message's* time, so a message that
     * arrived without one carries no time rather than the moment it
     * happened to be drawn.  @when falls back to now because the run
     * grouping needs a day either way, and inheriting that fallback here
     * would put a plausible wrong time on a record.  A NULL renders as
     * an empty label, which is what the continuation row already tests
     * for.
     */
    g_autofree gchar *stamp = (ts > 0) ? clawt_chat_time_label(when) : NULL;
    gboolean new_day;
    gboolean run_start = clawt_chat_run_is_start(*view->run_sender,
                                                 *view->run_day, sender, day,
                                                 &new_day);

    if (new_day)
        gtk_box_append(view->into, day_divider(when));

    g_free(*view->run_day);
    *view->run_day = g_steal_pointer(&day);
    g_free(*view->run_sender);
    *view->run_sender = g_strdup(sender);

    /*
     * Rendered from markdown, never *as* markup.
     *
     * clawt_markdown_to_pango() emits markup only for the structure
     * cmark identified and escapes every literal on the way out, so an
     * agent writing "<span foreground=...>" gets those characters on
     * screen rather than a message that repaints the interface around
     * it.
     */
    if (merged > 0)
        n_sections = clawt_merge_split(body, &merge_preface, &merge_labels,
                                       &merge_texts);

    clawt_gtk_set_label_markdown(GTK_LABEL(text),
                                 n_sections == 0 ? body
                                 : merge_preface != NULL ? merge_preface : "");
    gtk_label_set_wrap(GTK_LABEL(text), TRUE);
    gtk_label_set_selectable(GTK_LABEL(text), TRUE);
    gtk_label_set_xalign(GTK_LABEL(text), 0.0f);
    gtk_widget_set_halign(text, GTK_ALIGN_START);

    /*
     * Full contrast for both speakers.
     *
     * `accent` on the operator's body measured 5.82:1 against the
     * background where the agent's `body` measured 12.22:1 -- so the
     * operator's own words were rendered at less than half the contrast
     * of everything they were reading, all day.  It clears WCAG AA, so
     * this is not an accessibility failure; it is simply the wrong text
     * to make harder to read.
     */
    gtk_widget_add_css_class(text, "body");
    gtk_widget_add_css_class(text, "clawt-chat-body");

    if (from_user) {
        /*
         * The operator's turns are bubbles, and only the operator's.
         *
         * An agent's turn runs to dozens of lines with headings, lists
         * and code blocks.  A container that long stops reading as a
         * message and starts reading as a panel, and a bubble wide
         * enough to read as a bubble is too wide to have a measure --
         * the two constraints pull opposite ways and only one side of
         * this conversation is short enough to satisfy both.  So the
         * bubble goes where it works, and the asymmetry is the thing
         * that says who is speaking at a glance.
         *
         * This is also why an earlier attempt at right alignment did
         * nothing: a bare wrapping label is allocated its natural width,
         * so GTK_ALIGN_END moved no body long enough to fill the column.
         * A bubble has a width of its own to be aligned.
         */
        GtkWidget *bubble = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);

        gtk_label_set_max_width_chars(GTK_LABEL(text), 59);
        gtk_box_append(GTK_BOX(bubble), text);
        gtk_widget_add_css_class(bubble, "clawt-bubble");
        gtk_widget_set_halign(bubble, GTK_ALIGN_END);

        /*
         * Within a run the second and later bubbles drop their top-right
         * corner, which is what makes a run read as one utterance rather
         * than a stack.
         */
        gtk_widget_add_css_class(bubble,
                                 run_start ? "clawt-bubble-start"
                                           : "clawt-bubble-cont");

        if (run_start) {
            /*
             * The time once, above the first bubble.  No name and no
             * avatar: it is always the same person, the alignment
             * already said so, and a face on every one of your own
             * messages carries no information while costing the side
             * that can least afford it.
             */
            GtkWidget *line = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);
            GtkWidget *at = gtk_label_new(stamp);

            gtk_widget_add_css_class(line, "clawt-run-header");

            gtk_widget_add_css_class(at, "caption");
            gtk_widget_add_css_class(at, "dim-label");
            gtk_widget_set_halign(line, GTK_ALIGN_END);
            gtk_widget_set_margin_bottom(line, 2);
            append_message_chips(self, line, task, depth);
            gtk_box_append(GTK_BOX(line), at);
            gtk_box_append(GTK_BOX(row), line);
        }

        gtk_box_append(GTK_BOX(row), bubble);
    } else {
        /*
         * The agent's side: one header per run, and every body in the
         * run indented to the same 44px so the left edge of the text is
         * unbroken down it.
         */
        GtkWidget *line = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 0);
        GtkWidget *gutter = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 0);

        if (run_start) {
            GtkWidget *header = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 0);
            /* another fleet's agent reads as atlas@lab, not its sender id */
            g_autofree gchar *who_text = clawt_fed_sender_label(sender);
            GtkWidget *who = gtk_label_new(who_text);
            GtkWidget *at = gtk_label_new(stamp);
            /*
             * The sender's own face.  The view's agent is whose
             * conversation this is, and in a group room -- or for
             * clawtilla's own notices in a direct one -- the sender is
             * somebody else, whose picture and colour are on its
             * sidebar row.  Keyed on the sender's id either way, which
             * is what the sidebar keys the derived colour on too
             * (clawt_avatar_tone()): the face was hashed from the
             * sender here and from the display name there, so one
             * agent was two colours on one screen.
             */
            const gchar *face_color = own ? view_color
                : clawt_gtk_agent_row_data(self, sender, "agent-color");
            GtkWidget *avatar = clawt_gtk_build_avatar_from(
                picture, sender, sender, face_color, CHAT_AVATAR);

            gtk_widget_add_css_class(header, "clawt-run-header");

            /*
             * `heading` rather than `caption-heading`: shrinking the
             * name to caption size makes every turn look like metadata
             * about a message rather than a person saying something.
             */
            gtk_widget_add_css_class(who, "heading");
            gtk_widget_set_margin_start(who, 12);

            gtk_widget_add_css_class(at, "caption");
            gtk_widget_add_css_class(at, "dim-label");
            gtk_widget_set_margin_start(at, 8);

            gtk_widget_set_valign(avatar, GTK_ALIGN_CENTER);

            /*
             * Clickable, but only when there is a picture behind it.
             *
             * An agent with no picture draws its initials, and a button
             * around those would offer to enlarge a letter -- an
             * affordance that answers nothing, on the majority of
             * agents, which is how a control teaches people not to
             * press it.  So the face stays a bare AdwAvatar there and
             * becomes a button only when clawt_gtk_build_avatar() had
             * real bytes to draw.
             *
             * A GtkButton rather than a click gesture: a gesture is
             * invisible to the keyboard and to a screen reader, and
             * this is the same "open it full size" the attachment
             * thumbnails already offer as buttons.
             */
            if (face_picture) {
                GtkWidget *open = gtk_button_new();

                gtk_button_set_child(GTK_BUTTON(open), avatar);
                gtk_widget_add_css_class(open, "flat");
                gtk_widget_add_css_class(open, "clawt-avatar-button");
                gtk_widget_set_valign(open, GTK_ALIGN_CENTER);
                gtk_widget_set_tooltip_text(open, "See this picture larger");
                g_object_set_data_full(G_OBJECT(open), "agent-id",
                                       g_strdup(sender), g_free);
                g_object_set_data_full(G_OBJECT(open), "agent-name",
                                       g_strdup(sender), g_free);
                g_signal_connect(open, "clicked",
                                 G_CALLBACK(on_avatar_preview_clicked), self);
                avatar = open;
            }

            gtk_box_append(GTK_BOX(header), avatar);
            gtk_box_append(GTK_BOX(header), who);
            gtk_box_append(GTK_BOX(header), at);
            append_message_chips(self, header, task, depth);
            gtk_widget_set_margin_bottom(header, 2);
            gtk_box_append(GTK_BOX(row), header);
        }

        /*
         * A real 44px slot rather than a margin on the label.  Avatar
         * plus its 12px gap; a widget is something a narrow layout could
         * collapse, and a margin set from C is not.
         */
        gtk_widget_set_size_request(gutter, CHAT_GUTTER, -1);

        /*
         * A continuation row puts its time here, where the avatar sits
         * on the first row of a run and nothing sits on the rest.
         *
         * This is the half of the message boundary that space cannot
         * carry.  Six pixels more than a paragraph is perceptible and
         * not nameable; a time is unambiguous, it is information rather
         * than decoration, and it costs no width that was not already
         * reserved -- 31 to 34px of caption in a 44px slot, measured.
         *
         * Dimmed and caption-sized so a column of them reads as a
         * margin rather than as a second column of content.
         */
        if (!run_start && stamp != NULL) {
            GtkWidget *at = gtk_label_new(stamp);

            gtk_widget_add_css_class(at, "caption");
            gtk_widget_add_css_class(at, "dim-label");
            gtk_widget_add_css_class(at, "clawt-message-time");
            gtk_widget_set_valign(at, GTK_ALIGN_START);

            /*
             * Right-aligned against the avatar's edge, so the times
             * under one avatar read as a column rather than as ragged
             * text in a margin.
             *
             * Overlaid rather than packed, and that is the load-bearing
             * part.  A GtkBox is measured from its children, so a time
             * placed *in* the gutter sets the gutter's width -- and
             * `gtk_widget_set_size_request()` is a floor, not a cap, so
             * a time wider than CHAT_AVATAR widens the gutter and takes
             * the body column with it.  Measured against real GTK 4.22
             * at the default interface font, an `HH:MM` caption is 35px
             * against the 32 the arithmetic assumes, and the bodies of a
             * run then start at 47 while their own run header starts at
             * 44.  Which is the exact invariant the gutter exists for --
             * "every body in the run indented to the same 44px" is three
             * comments above this one.
             *
             * An overlay child does not contribute to the measurement
             * (`measure-overlay` is FALSE by default), so the time costs
             * no width at all: it is aligned inside a slot the gutter
             * already reserves, and a time too wide for it overhangs
             * into the row margin instead of moving anything.  The web
             * client reached the same place from CSS and says so in the
             * same words -- `position: absolute` "so it costs no width
             * that was not already reserved".
             *
             * CHAT_GUTTER - CHAT_AVATAR is the gap beside the avatar, so
             * the time ends where the avatar ends by arithmetic rather
             * than by a 12 that happens to match.
             *
             * Measured, three variants, ink right edges of 00:00 / 23:14
             * / 11:11 / 18:48 and where the body column lands:
             *
             *   packed, left-aligned    34 31 22 31   body 44
             *   packed, right-aligned   34 34 34 34   body 47  <- moves
             *   overlaid                31 31 31 31   body 44
             */
            {
                GtkWidget *slot = gtk_overlay_new();

                /*
                 * The gutter box itself becomes what the overlay
                 * measures -- it already carries the CHAT_GUTTER size
                 * request, and building a second empty widget for the
                 * job would leave the first one floating and unparented.
                 */
                gtk_overlay_set_child(GTK_OVERLAY(slot), gutter);

                gtk_widget_set_halign(at, GTK_ALIGN_END);
                gtk_widget_set_margin_end(at, CHAT_GUTTER - CHAT_AVATAR);
                gtk_overlay_add_overlay(GTK_OVERLAY(slot), at);

                gutter = slot;
            }
        }

        gtk_box_append(GTK_BOX(line), gutter);

        /*
         * Another agent's long request to this one is one line until
         * somebody opens it (clawt_chat_should_fold()); a merged
         * delivery already draws as sections and is left alone.
         */
        if (n_sections == 0 &&
            clawt_chat_should_fold(sender, fold_viewer, body)) {
            GtkWidget *folded = fold_box_new(self, text, sender,
                                             fold_viewer, body);

            gtk_box_append(GTK_BOX(line), folded);
            gtk_widget_set_hexpand(folded, TRUE);
        } else {
            gtk_box_append(GTK_BOX(line), text);
        }

        gtk_widget_set_hexpand(text, TRUE);

        /*
         * FILL, not START, and this is the whole of #18.
         *
         * hexpand gives the label the column; halign decides what it
         * does with it.  A wrapping GtkLabel at START is allocated its
         * *natural* width and aligns that inside the space, so the body
         * asked for about 66 characters and stopped while the clamp
         * stood ready to give it 82 -- a narrow ribbon with a wide
         * empty band either side, which is exactly what was reported.
         *
         * The issue blamed the 59-character cap a few lines up.  That
         * cap is inside the operator's branch and never touches an
         * agent's body; it bounds a bubble, which needs a width of its
         * own to be right-aligned at all.  Two plausible causes, and
         * the measurable one is this.
         */
        gtk_widget_set_halign(text, GTK_ALIGN_FILL);
        gtk_box_append(GTK_BOX(row), line);
    }

    if (n_sections > 0)
        gtk_box_append(GTK_BOX(row),
                       merge_sections_new(merge_labels, merge_texts, from_user));

    if (acknowledged)
        gtk_box_append(GTK_BOX(row), ack_chip_new(from_user));

    {
        GtkWidget *chip = consult_chip_new(consult, from_user);

        if (chip != NULL)
            gtk_box_append(GTK_BOX(row), chip);
    }

    /*
     * The notice itself is drawn in a card under the chip, so it reads
     * as the system's statement about the conversation rather than as
     * one more line of it.
     */
    if (interrupted) {
        gtk_box_append(GTK_BOX(row), interrupted_chip_new(from_user));
        gtk_widget_add_css_class(text, "card");
        gtk_widget_add_css_class(row, "clawt-interrupted");
    }

    /*
     * Steered into the turn that was already running: said under the
     * message, so it does not read as one still waiting for a turn of
     * its own -- the turn's next answer answers it.
     */
    if (steered != NULL)
        gtk_box_append(GTK_BOX(row), steered_chip_new(steered, from_user));

    /*
     * Its reactions (0.83.0): one chip per emoji under the message, and
     * the row remembers which message it is so "Add reaction" and a chip
     * click know what to react to.
     */
    if (message_id != NULL && self->selected_room != NULL) {
        GtkWidget *bar = reactions_bar_new(self, self->selected_room,
                                           message_id, reactions, from_user);

        g_object_set_data_full(G_OBJECT(row), "react-message",
                               g_strdup(message_id), g_free);
        g_object_set_data_full(G_OBJECT(row), "react-room",
                               g_strdup(self->selected_room), g_free);
        if (bar != NULL)
            gtk_box_append(GTK_BOX(row), bar);
    }

    append_attachment_previews(self, row, body, from_user);
    if (generation != *view->generation)
        return FALSE;

    /*
     * The body travels with the row, so the menu can copy what was
     * actually said rather than what the label happens to render.
     */
    g_object_set_data_full(G_OBJECT(row), "body", g_strdup(body), g_free);

    /*
     * A message of the chat transcript, with an id, in a conversation
     * with one agent can be forked: its row keeps the id and the room.
     */
    if (message_id != NULL)
        fork_room = clawt_gtk_fork_room(self);

    if (fork_room != NULL) {
        g_object_set_data_full(G_OBJECT(row), "message-id",
                               g_strdup(message_id), g_free);
        g_object_set_data_full(G_OBJECT(row), "room",
                               g_steal_pointer(&fork_room), g_free);
        add_context_menu(self, row, message_menu_fork,
                         G_N_ELEMENTS(message_menu_fork), on_message_action,
                         row);
    } else if (g_object_get_data(G_OBJECT(row), "react-message") != NULL) {
        add_context_menu(self, row, message_menu_react,
                         G_N_ELEMENTS(message_menu_react), on_message_action,
                         row);
    } else {
        add_context_menu(self, row, message_menu, G_N_ELEMENTS(message_menu),
                         on_message_action, row);
    }
    gtk_widget_set_margin_start(row, CHAT_ROW_MARGIN);
    gtk_widget_set_margin_end(row, CHAT_ROW_MARGIN);

    /*
     * Turns have to be further apart than the paragraphs inside one.
     *
     * They were not, and that -- not the 6px -- is why the transcript
     * read as a single wall.  A message's own paragraph break is a
     * literal blank line: clawt_markdown_to_pango() separates blocks
     * with \n\n (src/chat/clawt-markdown.c), and a blank line costs a
     * whole line height.  Measured off a rendered window at 1280px, ink
     * to ink: 11px between lines of one paragraph, 27px between two
     * paragraphs of one message, and 21px between two speakers.
     * Proximity was inverted -- one person's paragraphs sat further
     * apart than two different people's turns did.
     *
     * 30 is the smallest step on the HIG's 6px grid that beats that
     * 27px, and it was measured rather than derived: 18 was tried first,
     * because it is the HIG's own step for separating groups, and it
     * still lost.  The run redesign specified 18 again for run-to-run;
     * the measurement has not changed and neither has the paragraph gap,
     * so the measured number stands.
     *
     * Inside a run it is 6, and after a day divider 6 as well -- the
     * divider already carries 24 above it, and a run header adding 30 to
     * that would put the date adrift between two blocks instead of
     * belonging to the one beneath it.
     */
    /*
     * A day divider carries 24 of its own above it, so a run header
     * adding the run gap on top would set the date adrift between two
     * blocks instead of belonging to the one beneath it.
     */
    gtk_widget_set_margin_top(
        row, !run_start ? chat_message_spacing(self)
                        : (new_day ? 6 : chat_run_spacing(self)));

    gtk_box_append(view->into, row);

    return TRUE;
}

/*
 * The chat transcript, which is the common case.
 */
void
clawt_gtk_append_message(ClawtWindow *self, const gchar *sender, const gchar *body,
                         gboolean from_user, gint64 ts)
{
    TranscriptView view = { self->transcript, &self->run_sender,
                            &self->run_day, self->selected_agent,
                            self->selected_has_avatar,
                            self->selected_color,
                            /* a group room has no agent and folds nothing */
                            self->selected_room_entry == NULL
                                ? self->selected_agent : NULL,
                            &self->history_generation };

    clawt_gtk_append_message_to(self, &view, sender, body, from_user, ts, NULL, 0,
                                FALSE, 0, 0, FALSE, NULL);
}

/*
 * The chat transcript with a message's marks: acknowledged without a
 * wake, or the note of a merged delivery.  Both the history and the
 * live event path come through here, so a mark seen on reopening a
 * conversation is the mark seen when it arrived.
 */
gboolean
clawt_gtk_append_message_marked(ClawtWindow *self, const gchar *sender,
                                const gchar *body, gboolean from_user,
                                gint64 ts, gboolean acknowledged,
                                gint64 merged, gint64 consult,
                                gboolean interrupted, const gchar *steered)
{
    TranscriptView view = { self->transcript, &self->run_sender,
                            &self->run_day, self->selected_agent,
                            self->selected_has_avatar,
                            self->selected_color,
                            /* a group room has no agent and folds nothing */
                            self->selected_room_entry == NULL
                                ? self->selected_agent : NULL,
                            &self->history_generation };

    return clawt_gtk_append_message_to(self, &view, sender, body, from_user, ts,
                                       NULL, 0, acknowledged, merged, consult,
                                       interrupted, steered);
}

/*
 * Where a round of a group room begins: a divider like the day's, with
 * clawt_round_label() in it, so a standup reads as the rounds it was
 * rather than one undifferentiated scroll.
 */
static GtkWidget *
round_divider(guint round)
{
    GtkWidget *row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 12);
    GtkWidget *left = gtk_separator_new(GTK_ORIENTATION_HORIZONTAL);
    GtkWidget *right = gtk_separator_new(GTK_ORIENTATION_HORIZONTAL);
    g_autofree gchar *text = clawt_round_label(round);
    GtkWidget *label = gtk_label_new(text);

    gtk_widget_add_css_class(row, "clawt-round-divider");
    gtk_widget_add_css_class(label, "caption");
    gtk_widget_add_css_class(label, "dim-label");
    gtk_widget_set_tooltip_text(label,
        "A round starts at each message from a person, a routine or a "
        "trigger. Within one thread of replies a member answers once.");

    gtk_widget_set_valign(left, GTK_ALIGN_CENTER);
    gtk_widget_set_valign(right, GTK_ALIGN_CENTER);
    gtk_widget_set_hexpand(left, TRUE);
    gtk_widget_set_hexpand(right, TRUE);

    gtk_box_append(GTK_BOX(row), left);
    gtk_box_append(GTK_BOX(row), label);
    gtk_box_append(GTK_BOX(row), right);

    gtk_widget_set_margin_start(row, CHAT_ROW_MARGIN);
    gtk_widget_set_margin_end(row, CHAT_ROW_MARGIN);
    gtk_widget_set_margin_top(row, 18);

    return row;
}

/*
 * A group room's marks around one message: the round divider before it
 * when the round changes (@before), and after it the note naming any
 * mention that was recorded and not delivered, with the reason.  Both
 * the history and the live event path call this on either side of
 * clawt_gtk_append_message_marked(), so reopening a room shows what
 * watching it showed.
 *
 * The note is its own dim line under the message rather than a chip,
 * because it is a sentence: "Not delivered to @bob -- they have already
 * answered in this thread of replies (round 4)" is the whole answer to
 * "why did bob never reply", and a chip would cut it to a word.
 */
void
clawt_gtk_append_round_marks(ClawtWindow *self, gint64 round,
                             const gchar *skipped, const gchar *skip_reason,
                             gboolean before)
{
    g_autofree gchar *note = NULL;
    GtkWidget *label;

    if (before) {
        if (round > 0 && (guint)round != self->run_round) {
            gtk_box_append(self->transcript, round_divider((guint)round));
            self->run_round = (guint)round;

            /* A new round starts a new run, so the sender is named. */
            g_clear_pointer(&self->run_sender, g_free);
        }
        return;
    }

    note = clawt_round_skip_note(skipped, skip_reason);

    if (note == NULL)
        return;

    label = gtk_label_new(note);
    gtk_widget_add_css_class(label, "caption");
    gtk_widget_add_css_class(label, "dim-label");
    gtk_widget_add_css_class(label, "clawt-skip-note");
    gtk_label_set_wrap(GTK_LABEL(label), TRUE);
    gtk_label_set_xalign(GTK_LABEL(label), 0.0f);
    gtk_widget_set_halign(label, GTK_ALIGN_START);
    gtk_widget_set_tooltip_text(label, clawt_round_skip_tooltip());
    gtk_widget_set_margin_start(label, CHAT_ROW_MARGIN + CHAT_GUTTER);
    gtk_widget_set_margin_end(label, CHAT_ROW_MARGIN);
    gtk_widget_set_margin_top(label, 2);
    gtk_box_append(self->transcript, label);
}

/*
 * Both live in gtk-follow.c now, because the Flow tab needs exactly the
 * same behaviour and had none of it -- see ClawtGtkFollow.  This stays
 * as the chat's own spelling so its call sites read as before.
 */
void
clawt_gtk_queue_scroll(ClawtWindow *self)
{
    clawt_gtk_follow_queue(&self->chat_follow);
}

/*
 * What the chat draws about not following, cleared on the way back.
 *
 * `following` false means the reader is deliberately somewhere above the
 * live edge, and the client already refuses to move the view for them.
 * That refusal is right; saying nothing about it was not.  Two things
 * say it: a pill floating over the transcript, and a rule drawn in the
 * transcript at the point reading stopped.
 *
 * Both are cleared by the same false -> true edge, so every path that
 * already re-arms following clears them with no new cases: reaching the
 * bottom by hand, sending a message, switching agent, /clear, and the
 * pill's own click.  Handed to the follower as its `armed` hook, so
 * there is still exactly one place this happens.
 */
static void
chat_armed(ClawtWindow *self)
{
    if (self->unread_marker != NULL) {
        gtk_box_remove(self->transcript, self->unread_marker);
        self->unread_marker = NULL;
    }

    if (self->jump_revealer != NULL) {
        gtk_revealer_set_reveal_child(self->jump_revealer, FALSE);

        /*
         * A GtkRevealer keeps its allocation while its child is hidden,
         * so an overlay child that is merely not revealed can still take
         * the clicks meant for the transcript underneath it.  Dropping
         * can-target with the reveal removes that without having to
         * reason about which transition does what.
         */
        gtk_widget_set_can_target(GTK_WIDGET(self->jump_revealer), FALSE);
    }
}

void
clawt_gtk_set_following(ClawtWindow *self, gboolean following)
{
    clawt_gtk_follow_set(&self->chat_follow, following);
}

/*
 * The rule drawn where reading stopped.
 *
 *   ---------------------  New messages  ---------------------
 *
 * Drawn in two places.  Live, it says "these arrived while you were up
 * there" and is exactly as durable as `following`.  On opening a
 * conversation, it says "this is where you left off", from the read
 * mark the daemon holds (`read_upto`, placed by clawt_unread_rule_index())
 * -- which is the state across restarts that promise needs, kept once
 * for every client rather than in this one.
 *
 * `accent` on the label rather than a colour, so the palette work
 * redefines it for free; the separators keep the platform colour,
 * because the label is the message and the rules are only the ruling.
 */
static GtkWidget *
unread_marker_new(void)
{
    GtkWidget *row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 12);
    GtkWidget *before = gtk_separator_new(GTK_ORIENTATION_HORIZONTAL);
    GtkWidget *label = gtk_label_new("New messages");
    GtkWidget *after = gtk_separator_new(GTK_ORIENTATION_HORIZONTAL);

    gtk_widget_set_hexpand(before, TRUE);
    gtk_widget_set_valign(before, GTK_ALIGN_CENTER);
    gtk_widget_set_hexpand(after, TRUE);
    gtk_widget_set_valign(after, GTK_ALIGN_CENTER);

    gtk_widget_add_css_class(label, "caption-heading");
    gtk_widget_add_css_class(label, "accent");

    gtk_box_append(GTK_BOX(row), before);
    gtk_box_append(GTK_BOX(row), label);
    gtk_box_append(GTK_BOX(row), after);

    gtk_widget_set_margin_start(row, CHAT_ROW_MARGIN);
    gtk_widget_set_margin_end(row, CHAT_ROW_MARGIN);

    /*
     * Closer to the message below than to the one above, on purpose: the
     * marker labels the block underneath it, so it should belong to it.
     */
    gtk_widget_set_margin_top(row, 18);

    return row;
}

/*
 * Something arrived that the reader is not looking at.
 *
 * Called only from the event path, so replayed history and the client's
 * own local output can never trip it -- neither of those is an arrival.
 * At most one marker is ever alive, because the second arrival in a run
 * belongs under the same rule as the first.
 */
void
clawt_gtk_note_arrival(ClawtWindow *self)
{
    if (clawt_gtk_follow_active(&self->chat_follow) ||
        self->unread_marker != NULL)
        return;

    self->unread_marker = unread_marker_new();
    gtk_box_append(self->transcript, self->unread_marker);

    if (self->jump_revealer != NULL) {
        gtk_widget_set_can_target(GTK_WIDGET(self->jump_revealer), TRUE);
        gtk_revealer_set_reveal_child(self->jump_revealer, TRUE);
    }
}

/*
 * Emptying the transcript, rather than clear_box() on its own.
 *
 * The marker is a borrowed pointer into that box, so clearing the box
 * behind its back leaves it dangling and the next false -> true edge
 * removes a widget that is already gone.  Re-arming here is also what
 * keeps load_history()'s replay from drawing a "New messages" rule at
 * the top of a freshly loaded transcript.
 *
 * The live step block is a borrowed pointer into the same box and is
 * dropped here for exactly the same reason -- one function, so the next
 * borrowed pointer somebody adds has an obvious place to be forgotten
 * in rather than a second one to be forgotten from.
 */
void
clawt_gtk_reset_transcript(ClawtWindow *self)
{
    self->unread_marker = NULL;
    self->steps_block   = NULL;

    if (self->inline_decisions != NULL)
        g_hash_table_remove_all(self->inline_decisions);

    if (self->steps != NULL)
        g_ptr_array_set_size(self->steps, 0);

    g_clear_pointer(&self->run_sender, g_free);
    g_clear_pointer(&self->run_day, g_free);
    self->run_round = 0;
    clawt_gtk_clear_box(self->transcript);
    clawt_gtk_set_following(self, TRUE);
}

static void
on_jump_to_latest(GtkButton *button, gpointer user_data)
{
    ClawtWindow *self = user_data;

    (void)button;

    /*
     * Jump, do not animate.  GTK4 has no adjustment animation, and a
     * scroll through several screens of text disorients rather than
     * orients.  set_following() removes the marker, which shrinks the
     * content, so the scroll is queued rather than computed here --
     * the follower lands it on the real bottom afterwards.
     */
    clawt_gtk_set_following(self, TRUE);
    clawt_gtk_queue_scroll(self);
}

/*
 * Whether this message is already on screen, remembering it if not.
 *
 * Answers the replay case: a client that has just connected is sent the
 * recent events as well as loading the history they are already in.
 */
gboolean
clawt_gtk_already_shown(ClawtWindow *self, const gchar *id)
{
    if (id == NULL)
        return FALSE;

    if (g_hash_table_contains(self->shown, id))
        return TRUE;

    g_hash_table_add(self->shown, g_strdup(id));
    return FALSE;
}

/*
 * The message being composed.
 *
 * A GtkTextView rather than a GtkEntry, because Ctrl+G hands the box
 * whatever came back from $EDITOR and that is usually several
 * paragraphs -- an entry is single-line and draws every newline as a
 * control picture, so the one feature that exists to write something
 * long made it unreadable.
 */
gchar *
clawt_gtk_entry_text(ClawtWindow *self)
{
    GtkTextBuffer *buffer = gtk_text_view_get_buffer(self->entry);
    GtkTextIter start;
    GtkTextIter end;

    gtk_text_buffer_get_bounds(buffer, &start, &end);

    return gtk_text_buffer_get_text(buffer, &start, &end, FALSE);
}

void
clawt_gtk_entry_set_text(ClawtWindow *self, const gchar *text)
{
    gtk_text_buffer_set_text(gtk_text_view_get_buffer(self->entry),
                             text != NULL ? text : "", -1);
}

static void
entry_focus_end(ClawtWindow *self)
{
    GtkTextBuffer *buffer = gtk_text_view_get_buffer(self->entry);
    GtkTextIter end;

    gtk_text_buffer_get_end_iter(buffer, &end);
    gtk_text_buffer_place_cursor(buffer, &end);
    gtk_widget_grab_focus(GTK_WIDGET(self->entry));
}

/* ── Attachments ─────────────────────────────────────────────────── */

void
clawt_gtk_attachment_free(Attachment *attachment)
{
    if (attachment == NULL)
        return;

    g_free(attachment->name);
    g_clear_pointer(&attachment->bytes, g_bytes_unref);
    g_free(attachment);
}

static void refresh_attachment_strip(ClawtWindow *self);

/* A file goes to one agent, so a room of several has nowhere to put it. */
#define NO_FILE_AGENT \
    "Files can be sent to a room only when it has exactly one agent"

static void
on_drop_attachment(GtkButton *button, gpointer user_data)
{
    ClawtWindow *self = user_data;
    Attachment *attachment = g_object_get_data(G_OBJECT(button), "attachment");

    g_ptr_array_remove(self->pending, attachment);
    refresh_attachment_strip(self);
}

/* A row of chips above the entry, one per queued file. */
static void
refresh_attachment_strip(ClawtWindow *self)
{
    GtkWidget *child;
    guint i;

    while ((child = gtk_widget_get_first_child(self->attachments)) != NULL)
        gtk_box_remove(GTK_BOX(self->attachments), child);

    gtk_widget_set_visible(self->attachments, self->pending->len > 0);

    for (i = 0; i < self->pending->len; i++) {
        Attachment *attachment = g_ptr_array_index(self->pending, i);
        GtkWidget *chip = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 4);
        GtkWidget *label;
        GtkWidget *drop;
        g_autofree gchar *text = g_strdup_printf(
            "%s (%" G_GSIZE_FORMAT " KB)", attachment->name,
            (g_bytes_get_size(attachment->bytes) + 1023) / 1024);

        label = gtk_label_new(text);
        gtk_widget_add_css_class(label, "caption");
        gtk_label_set_ellipsize(GTK_LABEL(label), PANGO_ELLIPSIZE_MIDDLE);
        gtk_label_set_max_width_chars(GTK_LABEL(label), 28);

        drop = gtk_button_new_from_icon_name("window-close-symbolic");
        gtk_widget_add_css_class(drop, "flat");
        gtk_widget_add_css_class(drop, "circular");
        gtk_widget_set_tooltip_text(drop, "Do not send this one");
        g_object_set_data(G_OBJECT(drop), "attachment", attachment);
        g_signal_connect(drop, "clicked", G_CALLBACK(on_drop_attachment),
                         self);

        gtk_widget_add_css_class(chip, "card");
        gtk_box_append(GTK_BOX(chip), label);
        gtk_box_append(GTK_BOX(chip), drop);
        gtk_box_append(GTK_BOX(self->attachments), chip);
    }
}

/*
 * Whose exchange directory a file sent here goes in: the agent on
 * screen, or a group's one agent member.
 *
 * Returns: (transfer none) (nullable): the agent, or %NULL in a room
 *   with none or with several, where nobody could open it or only one
 *   of them could
 */
static const gchar *
file_agent(ClawtWindow *self)
{
    if (self->selected_room_entry != NULL)
        return g_hash_table_lookup(self->room_file_agents,
                                   self->selected_room_entry);

    return self->selected_agent;
}

void
clawt_gtk_sync_attach(ClawtWindow *self)
{
    if (self->attach_button != NULL)
        gtk_widget_set_visible(self->attach_button,
                               self->selected_room_entry == NULL ||
                               file_agent(self) != NULL);
}

void
clawt_gtk_drop_attachments(ClawtWindow *self)
{
    g_ptr_array_set_size(self->pending, 0);
    g_hash_table_remove_all(self->returned);

    if (self->attachments != NULL)
        refresh_attachment_strip(self);
}

static void
queue_attachment(ClawtWindow *self, const gchar *name, GBytes *bytes)
{
    Attachment *attachment;
    g_autoptr(GError) error = NULL;

    if (bytes == NULL || g_bytes_get_size(bytes) == 0)
        return;

    /* A paste gets here with no button to hide. */
    if (self->selected_room_entry != NULL && file_agent(self) == NULL) {
        clawt_window_toast(self, NO_FILE_AGENT);
        return;
    }

    /* The one limit, for a pasted picture too; a picked file met it first. */
    if (!clawt_attachment_check_size(name, g_bytes_get_size(bytes), &error)) {
        clawt_window_toast(self, error->message);
        return;
    }

    attachment = g_new0(Attachment, 1);
    attachment->name = g_strdup(name);
    attachment->bytes = g_bytes_ref(bytes);

    g_ptr_array_add(self->pending, attachment);
    refresh_attachment_strip(self);
}

/* A picture or files on their way to the message being written. */
typedef struct {
    ClawtWindow   *window;      /* held */
    ClawtGtkPlace *place;
} FileJob;

static FileJob *
file_job_new(ClawtWindow *self)
{
    FileJob *job = g_new0(FileJob, 1);

    job->window = g_object_ref(self);
    job->place = clawt_gtk_place_new(self);

    return job;
}

static void
file_job_free(FileJob *job)
{
    g_object_unref(job->window);
    clawt_gtk_place_free(job->place);
    g_free(job);
}

G_DEFINE_AUTOPTR_CLEANUP_FUNC(FileJob, file_job_free)

/*
 * Whether the message they were picked for is still the one on screen.
 * Said when it is not: a file that is neither sent nor queued reads as
 * one that was attached.
 */
static gboolean
file_job_holds(FileJob *job)
{
    if (clawt_gtk_place_agent_holds(job->place, job->window))
        return TRUE;

    clawt_window_toast(job->window, "Not attached: another conversation has "
                                    "been opened since.");
    return FALSE;
}

static void
on_texture_pasted(GObject *source, GAsyncResult *result, gpointer user_data)
{
    /*
     * Ours on every way out.  The way out of a picture that cannot be
     * read kept it, and a window with a reference left over is never
     * disposed of: closed, it went on handling every event.
     */
    g_autoptr(FileJob) job = user_data;
    ClawtWindow *self = job->window;
    g_autoptr(GdkTexture) texture = NULL;
    g_autoptr(GBytes) png = NULL;
    g_autoptr(GError) error = NULL;
    g_autofree gchar *name = NULL;

    texture = gdk_clipboard_read_texture_finish(GDK_CLIPBOARD(source), result,
                                                &error);

    if (texture == NULL) {
        if (error != NULL &&
            !g_error_matches(error, G_IO_ERROR, G_IO_ERROR_CANCELLED))
            clawt_window_toast(self, error->message);

        return;
    }

    /*
     * PNG, because a pasted screenshot is a texture with no file behind
     * it and every model that reads images reads PNG.
     */
    if (!file_job_holds(job))
        return;

    png = gdk_texture_save_to_png_bytes(texture);

    name = g_strdup_printf("pasted-%" G_GINT64_FORMAT ".png",
                           g_get_real_time() / G_USEC_PER_SEC);

    queue_attachment(self, name, png);
}

/*
 * Whether the clipboard has an image, and if so take it.
 *
 * Returns %TRUE when the paste was handled here, so the entry does not
 * also paste whatever text representation the source offered -- an
 * image copied from a browser usually carries a URL alongside it, and
 * getting both is worse than getting either.
 */
static gboolean
paste_image(ClawtWindow *self)
{
    GdkClipboard *clipboard = gtk_widget_get_clipboard(GTK_WIDGET(self));
    GdkContentFormats *formats = gdk_clipboard_get_formats(clipboard);

    if (!gdk_content_formats_contain_gtype(formats, GDK_TYPE_TEXTURE))
        return FALSE;

    gdk_clipboard_read_texture_async(clipboard, NULL, on_texture_pasted,
                                     file_job_new(self));
    return TRUE;
}

static void
on_files_chosen(GObject *source, GAsyncResult *result, gpointer user_data)
{
    g_autoptr(FileJob) job = user_data;
    ClawtWindow *self = job->window;
    g_autoptr(GListModel) files = NULL;
    g_autoptr(GError) error = NULL;
    guint i;

    files = gtk_file_dialog_open_multiple_finish(GTK_FILE_DIALOG(source),
                                                 result, &error);

    if (files == NULL) {
        /* Dismissing the dialog is not a failure worth a toast. */
        if (error != NULL &&
            !g_error_matches(error, GTK_DIALOG_ERROR, GTK_DIALOG_ERROR_DISMISSED))
            clawt_window_toast(self, error->message);

        return;
    }

    if (!file_job_holds(job))
        return;

    for (i = 0; i < g_list_model_get_n_items(files); i++) {
        g_autoptr(GFile) file = g_list_model_get_item(files, i);
        g_autofree gchar *name = g_file_get_basename(file);
        g_autoptr(GBytes) bytes = NULL;
        g_autoptr(GError) read_error = NULL;

        bytes = clawt_attachment_load(file, &read_error);

        if (bytes == NULL) {
            clawt_window_toast(self, read_error->message);
            continue;
        }

        queue_attachment(self, name, bytes);
    }
}

static void
on_attach_clicked(GtkButton *button, gpointer user_data)
{
    ClawtWindow *self = user_data;
    g_autoptr(GtkFileDialog) dialog = gtk_file_dialog_new();

    (void)button;

    gtk_file_dialog_set_title(dialog, "Send with this message");
    gtk_file_dialog_open_multiple(dialog, GTK_WINDOW(self), NULL,
                                  on_files_chosen, file_job_new(self));
}

/*
 * Hands the queued files to the daemon and describes them in the body.
 *
 * The daemon writes them into the agent's exchange directory and says
 * what path the *agent* should use, which is not the host path when the
 * agent lives in a container. Naming them in the message is what makes
 * them reachable: an agent reads files with its own tools, and one it
 * has not been told about is one it will not open.
 *
 * @files have left the composer already (take_attachments()): sending one
 * waits with the window alive, for seconds when it is large, and a chip
 * removed or a file added meanwhile would change the list under the loop.
 *
 * Returns: (transfer full): the body to actually send
 */
static gchar *
body_with_attachments(ClawtWindow *self, const gchar *agent, const gchar *body,
                      GPtrArray *files)
{
    GString *out = NULL;
    guint i;

    if (files == NULL)
        return g_strdup(body);

    /*
     * The block itself is clawt_attachment_block_*()'s, shared with lrg
     * and the web composer: one spelling of the format, so every client
     * previews what every other one sent and attachment.list finds it.
     */
    out = clawt_attachment_block_new(body);

    for (i = 0; i < files->len; i++) {
        Attachment *attachment = g_ptr_array_index(files, i);
        g_autoptr(JsonNode) reply = NULL;
        g_autoptr(GError) error = NULL;

        clawt_gtk_wait_begin(self->client);
        reply = clawt_client_put_attachment(self->client, agent,
                                            attachment->name,
                                            attachment->bytes, &error);
        clawt_gtk_wait_end(self->client);

        if (reply == NULL) {
            toast_transfer_error(self, error);
            clawt_attachment_block_add_unsaved(out, attachment->name);
            continue;
        }

        {
            /*
             * Both paths and the id, as attachment.put reports them:
             * the host path for the agent's own read tool, the guest
             * path for a command inside its container, and the id for
             * every client's preview -- remote, sandboxed, or after the
             * exchange's cap swept the file.
             */
            JsonObject *result = clawt_payload_of(reply);

            clawt_attachment_block_add(
                out, attachment->name,
                clawt_json_string(result, "host_path", ""),
                clawt_json_string(result, "path", ""),
                clawt_json_string(result, "id", NULL));
        }
    }

    return g_string_free(out, FALSE);
}

/* ── Composing in $EDITOR ────────────────────────────────────────── */

/*
 * Ctrl+G: hand what is typed to $EDITOR, take back whatever comes out.
 *
 * A one-line GtkEntry is a bad place to write six paragraphs, and the
 * editor is where the person already knows how to write. The file is
 * seeded with the current text so this extends a draft rather than
 * replacing it.
 */
typedef struct {
    ClawtWindow *window;        /* held */
    gchar       *path;
    gchar       *given;         /* (nullable): what the editor was opened on */
    gchar       *connection;    /* (nullable) */
    gchar       *id;            /* the conversation it was opened for */
} Composing;

static void
composing_free(Composing *composing)
{
    g_unlink(composing->path);
    g_object_unref(composing->window);
    g_free(composing->path);
    g_free(composing->given);
    g_free(composing->connection);
    g_free(composing->id);
    g_free(composing);
}

G_DEFINE_AUTOPTR_CLEANUP_FUNC(Composing, composing_free)

static void
on_compose_finished(GObject *source, GAsyncResult *result, gpointer user_data)
{
    g_autoptr(Composing) composing = user_data;
    ClawtWindow *self = composing->window;
    g_autoptr(GError) error = NULL;
    g_autofree gchar *written = NULL;

    /*
     * An editor that failed is said, and what it saved is taken back all
     * the same: the text is the person's, and the file is about to go.
     */
    if (!g_subprocess_wait_check_finish(G_SUBPROCESS(source), result,
                                        &error))
        clawt_window_toast(self, error->message);

    if (!g_file_get_contents(composing->path, &written, NULL, NULL))
        return;

    /*
     * Trailing newline stripped: every editor adds one, and it would
     * otherwise arrive as an empty line at the end of every message
     * composed this way.
     */
    g_strchomp(written);

    /* left as it was found: nothing to put back over what is there now */
    if (g_strcmp0(written, composing->given) == 0)
        return;

    /*
     * Into the composer only while it is still that conversation's.  An
     * editor is open for minutes, and this used to replace whatever was
     * being written to whoever was on screen by then.
     */
    if (clawt_gtk_keep_draft(self, composing->connection, composing->id,
                             written)) {
        clawt_gtk_entry_set_text(self, written);
        entry_focus_end(self);
    } else {
        g_autofree gchar *note = g_strdup_printf(
            "Kept as your draft to %s.", composing->id);

        clawt_window_toast(self, note);
    }
}

static void
compose_in_editor(ClawtWindow *self)
{
    g_autoptr(GPtrArray) argv = g_ptr_array_new_with_free_func(g_free);
    g_autoptr(GSubprocess) process = NULL;
    g_autoptr(GError) error = NULL;
    g_auto(GStrv) parts = NULL;
    g_autofree gchar *path = NULL;
    const gchar *editor = clawt_gtk_editor_command();
    g_autofree gchar *current = NULL;
    Composing *composing;
    gint fd;
    gint i;

    if (editor == NULL) {
        clawt_window_toast(self, "no editor found; set $EDITOR or $VISUAL");
        return;
    }

    if (selected_label(self) == NULL)
        return;

    /*
     * .md, so an editor that picks a mode by extension gives you one
     * suited to prose rather than to nothing at all.
     */
    fd = g_file_open_tmp("clawtilla-message-XXXXXX.md", &path, &error);

    if (fd < 0) {
        clawt_window_toast(self, error->message);
        return;
    }

    close(fd);

    current = clawt_gtk_entry_text(self);

    if (!g_file_set_contents(path, current != NULL ? current : "", -1,
                             &error)) {
        clawt_window_toast(self, error->message);
        g_unlink(path);
        return;
    }

    if (!g_shell_parse_argv(editor, NULL, &parts, &error)) {
        clawt_window_toast(self, error->message);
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
        clawt_window_toast(self, error->message);
        g_unlink(path);
        return;
    }

    composing = g_new0(Composing, 1);
    composing->window = g_object_ref(self);
    composing->path = g_steal_pointer(&path);
    composing->given = g_steal_pointer(&current);
    composing->connection = g_strdup(self->active_connection != NULL
        ? clawt_connection_get_name(self->active_connection) : NULL);
    composing->id = g_strdup(selected_label(self));
    g_subprocess_wait_check_async(process, NULL, on_compose_finished,
                                  composing);
}

/* ── Slash commands ──────────────────────────────────────────────── */

/*
 * What "/" offers.
 *
 * A chat entry is the one place a person always is, so the things they
 * do most often should be reachable without going and finding a tab.
 * Everything here is a shortcut to something that already exists --
 * none of it is a second way to do anything.
 */
typedef struct {
    const gchar *name;
    const gchar *argument;   /* (nullable) what to type after it */
    const gchar *summary;
} SlashCommand;

static const SlashCommand slash_commands[] = {
    { "/help",    NULL,      "list these commands" },
    { "/start",   NULL,      "start this agent" },
    { "/stop",    NULL,      "stop this agent" },
    { "/restart", NULL,      "restart this agent" },
    { "/interrupt", NULL,    "stop what it is doing now, without stopping it" },
    { "/attach",  NULL,      "pick files to send with the next message" },
    { "/compose", NULL,      "write the message in $EDITOR (same as Ctrl+G)" },
    { "/edit",    "[file]",  "open a workspace file in $EDITOR" },
    { "/files",   NULL,      "list this agent's workspace files" },
    { "/memory",  "<query>", "search what this agent has remembered" },
    { "/recall",  "<query>", "search what was said, in every room and "
                             "every session" },
    { "/agents",  NULL,      "who is in the fleet" },
    { "/flow",    NULL,      "go to the conversations between agents" },
    { "/tasks",   NULL,      "go to the task board" },
    { "/reset",   NULL,      "start the agent's AI session again, from nothing" },
    { "/retry",   NULL,      "send your last message again" },
    { "/session", "new|<name>", "open, rename or archive a named session" },
    { "/export",  "[org]",   "save the conversation: text, markdown or org" },
    { "/copy",    "[org]",   "copy the conversation: text, markdown or org" },
    { "/clear",   NULL,      "clear this transcript on screen only" },
    { "/new",     NULL,      "create an agent" }
};

/* A reply that came from the client, not from the agent. */
static void
append_local(ClawtWindow *self, const gchar *text)
{
    /*
     * Follow again, because the operator asked for this.
     *
     * The follower refuses to move the view while `following` is
     * false, which is right for a message
     * arriving on its own and wrong for output the operator just asked
     * to see.  on_send() re-arms following at its end, but it returns
     * early when the text was a slash command -- so with the view
     * scrolled up, /help, /export, /copy and /clear appended their
     * output below the fold and the queued scroll bailed on the first
     * line.  The command looked like it had done nothing.
     *
     * Re-arming here rather than in on_send() covers every caller: the
     * point is not which path ran, it is that the operator's own action
     * put this on screen and they should be looking at it.
     */
    clawt_gtk_set_following(self, TRUE);

    clawt_gtk_append_message(self, "clawtilla", text, FALSE, 0);
    clawt_gtk_queue_scroll(self);
}

static void
show_command_help(ClawtWindow *self)
{
    g_autoptr(GString) out = g_string_new(NULL);
    gsize i;

    for (i = 0; i < G_N_ELEMENTS(slash_commands); i++) {
        g_string_append_printf(out, "%s%s%s\n    %s\n",
                               slash_commands[i].name,
                               slash_commands[i].argument != NULL ? " " : "",
                               slash_commands[i].argument != NULL
                                   ? slash_commands[i].argument : "",
                               slash_commands[i].summary);
    }

    g_string_append(out,
                    "\nCtrl+G writes the message in $EDITOR. Paste an image "
                    "or use /attach to send files.");

    append_local(self, out->str);
}

void
clawt_gtk_forget_room_members(ClawtWindow *self)
{
    g_hash_table_remove_all(self->room_rosters);
    g_hash_table_remove_all(self->room_file_agents);
}

void
clawt_gtk_note_room_members(ClawtWindow *self, const gchar *room_id,
                            JsonNode *members)
{
    GPtrArray *roster;
    JsonArray *array;
    guint i;

    if (room_id == NULL || *room_id == '\0')
        return;

    if (members == NULL || !JSON_NODE_HOLDS_ARRAY(members))
        return;

    array = json_node_get_array(members);

    if (array == NULL)
        return;

    roster = g_ptr_array_new_with_free_func(g_free);

    for (i = 0; i < json_array_get_length(array); i++) {
        const gchar *member = json_array_get_string_element(array, i);

        if (member != NULL && *member != '\0')
            g_ptr_array_add(roster, g_strdup(member));
    }

    g_hash_table_insert(self->room_rosters, g_strdup(room_id), roster);
    g_hash_table_insert(self->room_file_agents, g_strdup(room_id),
                        clawt_attachment_room_agent(array));

    if (g_strcmp0(room_id, self->selected_room_entry) == 0)
        clawt_gtk_sync_attach(self);
}

void
clawt_gtk_note_room_mention_names(ClawtWindow *self, const gchar *room_id,
                                  JsonNode *names)
{
    GPtrArray *roster = room_id != NULL
        ? g_hash_table_lookup(self->room_rosters, room_id) : NULL;
    JsonArray *array;
    guint i;

    /*
     * The other fleets' agents a room that crosses fleets can name
     * (0.72.0), after its members: room.list's `mention_names`.
     */
    if (roster == NULL || names == NULL || !JSON_NODE_HOLDS_ARRAY(names))
        return;
    array = json_node_get_array(names);
    for (i = 0; i < json_array_get_length(array); i++) {
        const gchar *name = json_array_get_string_element(array, i);

        if (name != NULL && *name != '\0')
            g_ptr_array_add(roster, g_strdup(name));
    }
}

/*
 * The text in the composer up to the cursor.
 *
 * The whole buffer would answer a different question: somebody who
 * goes back to correct an earlier `@` is typing there, not at the end,
 * and a completion taken from the end would offer names for a mention
 * they are not writing.  Bytes, because clawt_mention_prefix_at() reads
 * a byte offset and a character count is not one.
 */
static gchar *
entry_text_to_cursor(ClawtWindow *self)
{
    GtkTextBuffer *buffer = gtk_text_view_get_buffer(self->entry);
    GtkTextIter start;
    GtkTextIter cursor;

    gtk_text_buffer_get_start_iter(buffer, &start);
    gtk_text_buffer_get_iter_at_mark(buffer, &cursor,
                                     gtk_text_buffer_get_insert(buffer));

    return gtk_text_buffer_get_text(buffer, &start, &cursor, FALSE);
}

/*
 * Offers the room's members as the person types "@".
 *
 * Returns TRUE when it put something in the list, so the caller knows
 * whether to reveal it.  Same surface as the slash commands, and for
 * the same reason: a second popover would be a second set of rules
 * about when a completion is showing, and the two would differ exactly
 * once.  It follows that only one can be open, which is right -- "/"
 * and "@" cannot both start the word being typed.
 */
static gboolean
fill_mention_list(ClawtWindow *self)
{
    g_autofree gchar *to_cursor = NULL;
    g_autofree gchar *prefix = NULL;
    g_autoptr(GPtrArray) candidates = NULL;
    GPtrArray *members;
    guint i;

    /*
     * A DM has no roster and needs no completion: there is exactly one
     * other party and naming them changes nothing about delivery.  The
     * lookup answers that on its own -- an agent selection has no room
     * id to find, so nothing has to be cleared when one is made.
     */
    if (self->selected_room_entry == NULL)
        return FALSE;

    members = g_hash_table_lookup(self->room_rosters,
                                  self->selected_room_entry);

    if (members == NULL || members->len == 0)
        return FALSE;

    to_cursor = entry_text_to_cursor(self);
    prefix = clawt_mention_prefix_at(to_cursor,
                                     to_cursor != NULL ? strlen(to_cursor) : 0);

    /*
     * NULL is "not writing a mention" and "" is "the @ has just been
     * typed".  Reading the second as the first would mean the list only
     * ever appeared once a letter followed, which is exactly when
     * somebody no longer needs to be told the names.
     */
    if (prefix == NULL)
        return FALSE;

    candidates = clawt_mention_candidates(prefix, members);

    if (candidates->len == 0)
        return FALSE;

    clawt_gtk_clear_list(self->command_list);
    self->completion_highlight = -1;

    for (i = 0; i < candidates->len; i++) {
        const gchar *member = g_ptr_array_index(candidates, i);
        GtkWidget *row;
        g_autofree gchar *label = g_strconcat("@", member, NULL);

        row = adw_action_row_new();
        clawt_gtk_set_row_text(row, label, NULL);
        g_object_set_data_full(G_OBJECT(row), "mention", g_strdup(member),
                               g_free);
        gtk_list_box_append(self->command_list, row);
    }

    /*
     * `@all` last rather than first, and only for the operator, who is
     * the only sender it works for: an agent writing it reaches nobody.
     * Offered only on a bare `@` or a prefix it actually starts with,
     * so it does not sit under every name somebody types.
     *
     * And not at all when a member is literally called `all`, which a
     * hand-edited config can still produce: the broadcast resolver
     * defers to that member, so a second row spelled the same way
     * would be two rows that insert identical text and mean different
     * things.
     */
    if (g_ascii_strncasecmp(CLAWT_MENTION_ALL, prefix, strlen(prefix)) == 0 &&
        !g_ptr_array_find_with_equal_func(candidates, CLAWT_MENTION_ALL,
                                          g_str_equal, NULL)) {
        GtkWidget *row = adw_action_row_new();

        clawt_gtk_set_row_text(row, "@" CLAWT_MENTION_ALL,
                               "Everybody in this room. One turn each.");
        g_object_set_data_full(G_OBJECT(row), "mention",
                               g_strdup(CLAWT_MENTION_ALL), g_free);
        gtk_list_box_append(self->command_list, row);
    }

    return TRUE;
}

/*
 * Offers emoji as the person types `:jo` (0.83.0), in the same list as
 * the commands and the members, by the rule every client keeps
 * (clawt_emoji_prefix_at(), clawt_emoji_complete()).  Each row is the
 * glyph, its shortcode and its name.
 */
static gboolean
fill_emoji_list(ClawtWindow *self)
{
    g_autofree gchar *to_cursor = entry_text_to_cursor(self);
    g_autofree gchar *prefix = NULL;
    g_autoptr(GPtrArray) choices = NULL;
    guint i;

    prefix = clawt_emoji_prefix_at(to_cursor,
                                   to_cursor != NULL ? strlen(to_cursor) : 0,
                                   NULL);
    if (prefix == NULL)
        return FALSE;
    choices = clawt_emoji_complete(prefix, 0);
    if (choices->len == 0)
        return FALSE;

    clawt_gtk_clear_list(self->command_list);
    self->completion_highlight = -1;

    for (i = 0; i < choices->len; i++) {
        const LcEmojiInfo *info = g_ptr_array_index(choices, i);
        g_autofree gchar *label = clawt_emoji_choice_label(info);
        GtkWidget *row = adw_action_row_new();

        clawt_gtk_set_row_text(row, label, NULL);
        g_object_set_data_full(G_OBJECT(row), "emoji",
                               g_strdup(lc_emoji_info_get_glyph(info)), g_free);
        gtk_list_box_append(self->command_list, row);
    }
    return TRUE;
}

/*
 * The half-typed `:partial` at the cursor becomes the chosen emoji.  The
 * glyph is copied first: deleting refills the list, which frees the row
 * that holds it (see insert_mention()).
 */
static void
insert_emoji(ClawtWindow *self, const gchar *glyph)
{
    GtkTextBuffer *buffer = gtk_text_view_get_buffer(self->entry);
    g_autofree gchar *to_cursor = entry_text_to_cursor(self);
    g_autofree gchar *chosen = g_strdup(glyph);
    g_autofree gchar *prefix = NULL;
    GtkTextIter cursor;
    GtkTextIter start;
    gsize at = 0;

    prefix = clawt_emoji_prefix_at(to_cursor,
                                   to_cursor != NULL ? strlen(to_cursor) : 0,
                                   &at);
    if (prefix == NULL)
        return;

    gtk_text_buffer_get_iter_at_mark(buffer, &cursor,
                                     gtk_text_buffer_get_insert(buffer));
    start = cursor;
    /* the colon too */
    gtk_text_iter_backward_chars(&start,
                                 (gint)g_utf8_strlen(to_cursor + at, -1));
    gtk_text_buffer_delete(buffer, &start, &cursor);
    gtk_text_buffer_insert_at_cursor(buffer, chosen, -1);
}

/*
 * Replaces the half-typed `@name` at the cursor with the chosen one.
 *
 * Only the prefix is deleted, so the `@` somebody already typed stays
 * where it is and the rest of the line is untouched -- a completion
 * that rewrote the whole buffer the way the command list does would
 * throw away a message somebody was halfway through writing.
 */
static void
insert_mention(ClawtWindow *self, const gchar *member)
{
    GtkTextBuffer *buffer = gtk_text_view_get_buffer(self->entry);
    g_autofree gchar *to_cursor = entry_text_to_cursor(self);
    g_autofree gchar *prefix = NULL;
    g_autofree gchar *filled = NULL;
    GtkTextIter cursor;
    GtkTextIter start;

    prefix = clawt_mention_prefix_at(to_cursor,
                                     to_cursor != NULL ? strlen(to_cursor) : 0);

    if (prefix == NULL)
        return;

    /*
     * Built before the delete, because @member does not survive it.
     *
     * It points at the chosen row's own data, and deleting from the
     * buffer emits ::changed, which runs on_entry_changed(), which
     * refills the list -- destroying every row, and with them the
     * string being read here.  Reading it afterwards is a
     * use-after-free that mostly appears to work: the freed bytes are
     * usually still intact, so a click inserted the right name and the
     * keyboard path, arriving a moment differently, inserted nothing at
     * all and left the half-typed name deleted.
     *
     * A trailing space, so the next keystroke is the message.
     */
    filled = g_strconcat(member, " ", NULL);

    gtk_text_buffer_get_iter_at_mark(buffer, &cursor,
                                     gtk_text_buffer_get_insert(buffer));
    start = cursor;
    gtk_text_iter_backward_chars(&start,
                                 (gint)g_utf8_strlen(prefix, -1));

    gtk_text_buffer_delete(buffer, &start, &cursor);
    gtk_text_buffer_insert_at_cursor(buffer, filled, -1);
}

/*
 * Runs a slash command.
 *
 * Returns %TRUE when the text was a command and has been dealt with, so
 * the caller does not also send it to the agent -- a mistyped command
 * reaching the model as a message is how a person learns to distrust
 * the feature.
 *
 * @expanded is the one exception: a skill command is a command *and* a
 * message, so it comes back as text for the caller to send through the
 * ordinary path. Sending it here instead would be a second send with
 * its own attachment handling, its own draft clearing and its own idea
 * of what to do about a stopped agent.
 */
static void session_new(ClawtWindow *self, const ClawtGtkPlace *place,
                        const gchar *name);
static void session_open(ClawtWindow *self, const ClawtGtkPlace *place,
                         JsonObject *row);
static void session_rename(ClawtWindow *self, const gchar *agent,
                           const gchar *sid, const gchar *name);
static void session_delete(ClawtWindow *self, const gchar *agent,
                           const gchar *sid);

/* An answer to a slash command, unless its conversation has been left. */
static void
say_here(ClawtWindow *self, const ClawtGtkPlace *place, const gchar *text)
{
    if (clawt_gtk_place_holds(place, self))
        append_local(self, text);
}

static gboolean
run_slash_command(ClawtWindow *self, const gchar *text, gchar **expanded)
{
    /*
     * Whose command it is.  Every one below names its target from here,
     * and says what came back only while that conversation is on screen:
     * a report about one agent read as the next one's (say_here()).
     */
    g_autoptr(ClawtGtkPlace) place = NULL;
    g_auto(GStrv) parts = NULL;
    const gchar *name;
    const gchar *rest;
    gsize i;

    if (expanded != NULL)
        *expanded = NULL;

    if (text == NULL || text[0] != '/')
        return FALSE;

    place = clawt_gtk_place_new(self);
    parts = g_strsplit(text, " ", 2);
    name = parts[0];
    rest = (parts[1] != NULL) ? g_strstrip(parts[1]) : NULL;

    for (i = 0; i < G_N_ELEMENTS(slash_commands); i++) {
        if (g_strcmp0(slash_commands[i].name, name) == 0)
            break;
    }

    if (i == G_N_ELEMENTS(slash_commands)) {
        g_autofree gchar *prompt = NULL;
        g_autofree gchar *message = NULL;

        /*
         * Not a built-in, so it may be one of the agent's own skills.
         *
         * Expanded by the daemon and sent as an ordinary message, which
         * is what makes this and the web client send identical text.
         * Still returns TRUE either way: a mistyped command reaching
         * the model as prose is how a person learns to distrust the
         * feature.
         */
        if (clawt_gtk_skill_expand(self, text, &prompt) && prompt != NULL) {
            if (expanded != NULL)
                *expanded = g_steal_pointer(&prompt);

            return TRUE;
        }

        /* nobody said there is none: send_composer() says what happened */
        if (!clawt_client_is_connected(place->client))
            return TRUE;

        message = g_strdup_printf(
            "There is no %s. Type /help for the list.", name);

        say_here(self, place, message);
        return TRUE;
    }

    if (g_strcmp0(name, "/help") == 0) {
        show_command_help(self);
        return TRUE;
    }

    if (g_strcmp0(name, "/clear") == 0) {
        clawt_gtk_reset_transcript(self);
        g_hash_table_remove_all(self->shown);
        append_local(self, "Cleared on screen. The transcript on disk is "
                           "untouched -- reopen this agent to see it again.");
        return TRUE;
    }

    if (g_strcmp0(name, "/compose") == 0) {
        clawt_gtk_entry_set_text(self, "");
        compose_in_editor(self);
        return TRUE;
    }

    if (g_strcmp0(name, "/attach") == 0) {
        on_attach_clicked(NULL, self);
        return TRUE;
    }

    if (g_strcmp0(name, "/flow") == 0) {
        clawt_gtk_show_page(self, CLAWT_PAGE_FLOW);
        return TRUE;
    }

    if (g_strcmp0(name, "/tasks") == 0) {
        clawt_gtk_show_page(self, CLAWT_PAGE_TASKS);
        return TRUE;
    }

    if (g_strcmp0(name, "/new") == 0) {
        clawt_gtk_on_new_agent(NULL, self);
        return TRUE;
    }

    if (g_strcmp0(name, "/agents") == 0) {
        g_autoptr(JsonNode) reply = clawt_window_request(self, "agent.list",
                                                          NULL);
        g_autoptr(GString) out = g_string_new(NULL);
        JsonArray *agents;
        guint j;

        if (reply == NULL)
            return TRUE;

        agents = json_object_get_array_member(clawt_payload_of(reply),
                                              "agents");

        for (j = 0; j < json_array_get_length(agents); j++) {
            JsonObject *one = json_array_get_object_element(agents, j);

            g_string_append_printf(out, "%-20s %-10s %s\n",
                                   clawt_json_string(one, "id", "?"),
                                   clawt_json_string(one, "state", "?"),
                                   clawt_json_string(one, "description", ""));
        }

        say_here(self, place, out->str);
        return TRUE;
    }

    /*
     * Recall is not about one agent, so it goes to the memory page
     * rather than printing into this transcript: a result names the room
     * it came from, and a list of rooms rendered inside one of them
     * reads as that conversation having said all of it.
     */
    if (g_strcmp0(name, "/recall") == 0) {
        if (self->recall_entry != NULL)
            gtk_editable_set_text(GTK_EDITABLE(self->recall_entry),
                                  rest != NULL ? rest : "");

        clawt_gtk_show_page(self, CLAWT_PAGE_MEMORY);
        clawt_gtk_refresh_recall(self);
        return TRUE;
    }

    if (self->selected_agent == NULL) {
        append_local(self,
                     (self->selected_room_entry != NULL)
                         ? "That command is about one agent, and a room is "
                           "several. Pick an agent from the sidebar."
                         : "Pick an agent first.");
        return TRUE;
    }

    if (g_strcmp0(name, "/start") == 0 || g_strcmp0(name, "/stop") == 0 ||
        g_strcmp0(name, "/restart") == 0) {
        g_autofree gchar *verb = g_strdup_printf("agent.%s", name + 1);
        g_autoptr(JsonNode) reply = NULL;

        reply = clawt_window_request(
            self, verb,
            clawt_build_payload("agent", place->agent, NULL));

        if (reply != NULL) {
            g_autofree gchar *message = g_strdup_printf(
                "%s: %s requested.", place->agent, name + 1);

            say_here(self, place, message);
        }

        clawt_gtk_refresh_agents(self);
        return TRUE;
    }

    if (g_strcmp0(name, "/interrupt") == 0) {
        g_autofree gchar *said = interrupt_selected(self);

        if (said != NULL)
            say_here(self, place, said);

        clawt_gtk_refresh_agents(self);
        return TRUE;
    }

    if (g_strcmp0(name, "/reset") == 0) {
        /*
         * A named session drops that session's libreclaw conversation
         * and leaves every other one, including the main room, alone.
         * The main room keeps today's full wipe.
         */
        if (place->sid != NULL) {
            g_autofree gchar *said = g_strdup_printf(
                "Session \"%s\" reset. The main conversation was not "
                "cleared.",
                place->session_name != NULL ? place->session_name
                                            : place->sid);
            g_autoptr(JsonNode) reply = clawt_window_request(
                self, "session.reset",
                clawt_build_payload("agent", place->agent,
                                    "sid", place->sid, NULL));

            if (reply != NULL)
                say_here(self, place, said);

            return TRUE;
        }

        {
            g_autoptr(JsonNode) reply = clawt_window_request(
                self, "agent.reset",
                clawt_build_payload("agent", place->agent, NULL));

            if (reply != NULL) {
                JsonObject *result = clawt_payload_of(reply);
                g_autofree gchar *message = g_strdup_printf(
                    "Session reset: %" G_GINT64_FORMAT " stored session%s "
                    "cleared%s. The next thing you say starts a new one.",
                    clawt_json_int(result, "sessions_cleared", 0),
                    clawt_json_int(result, "sessions_cleared", 0) == 1 ? "" : "s",
                    /*
                     * A JSON boolean (daemon-agent.c), read with the
                     * boolean reader: the int reader answered its
                     * fallback for it, so "and the agent restarted"
                     * was never said (VENTURE #829).
                     */
                    clawt_json_boolean(result, "restarted", FALSE)
                        ? " and the agent restarted" : "");

                say_here(self, place, message);
            }
        }

        clawt_gtk_refresh_agents(self);
        return TRUE;
    }

    if (g_strcmp0(name, "/session") == 0) {
        g_auto(GStrv) words = g_strsplit(rest != NULL ? rest : "", " ", 2);
        const gchar *verb = (words[0] != NULL) ? words[0] : "";
        const gchar *arg = (words[1] != NULL && words[1][0] != '\0')
            ? words[1] : NULL;

        /*
         * Bare /session lists. new opens one (the dialog carries the
         * sentence about what is shared). rename, archive and delete
         * act on the session on screen.
         */
        if (*verb == '\0') {
            g_autoptr(JsonNode) reply = clawt_window_request(
                self, "session.list",
                clawt_build_payload("agent", place->agent, NULL));
            g_autoptr(GString) out = g_string_new(NULL);
            JsonArray *sessions;
            guint j;

            if (reply == NULL)
                return TRUE;

            sessions = json_object_get_array_member(clawt_payload_of(reply),
                                                    "sessions");
            g_string_append(out, "Named sessions:\n");

            for (j = 0; sessions != NULL &&
                 j < json_array_get_length(sessions); j++) {
                JsonObject *one = json_array_get_object_element(sessions, j);

                g_string_append_printf(
                    out, "%s%s  %s  unread %" G_GINT64_FORMAT "\n",
                    g_strcmp0(clawt_json_string(one, "sid", ""),
                              place->sid) == 0 ? "* " : "  ",
                    clawt_json_string(one, "sid", "?"),
                    clawt_json_string(one, "name", "?"),
                    clawt_json_int(one, "unread", 0));
            }

            if (sessions == NULL || json_array_get_length(sessions) == 0)
                g_string_append(out, "  (none open)\n");

            say_here(self, place, out->str);
            return TRUE;
        }

        if (g_strcmp0(verb, "new") == 0) {
            if (arg == NULL) {
                clawt_gtk_on_session_new(NULL, NULL, self);
                return TRUE;
            }

            say_here(self, place, "Persona, memories, skills and tasks are shared. This "
                "session has its own history and CLI context.");

            session_new(self, place, arg);
            return TRUE;
        }

        if (place->sid == NULL) {
            say_here(self, place, "Open a named session first.");
            return TRUE;
        }

        if (g_strcmp0(verb, "rename") == 0) {
            if (arg == NULL) {
                clawt_gtk_on_session_rename(NULL, NULL, self);
                return TRUE;
            }

            session_rename(self, place->agent, place->sid, arg);
            return TRUE;
        }

        if (g_strcmp0(verb, "archive") == 0) {
            clawt_gtk_on_session_archive(NULL, NULL, self);
            return TRUE;
        }

        if (g_strcmp0(verb, "delete") == 0) {
            if (arg != NULL && g_strcmp0(arg, "confirm") == 0) {
                session_delete(self, place->agent, place->sid);
                return TRUE;
            }

            clawt_gtk_on_session_delete(NULL, NULL, self);
            return TRUE;
        }

        say_here(self, place, "Usage: /session [new [name]|rename <name>|"
                           "archive|delete]");
        return TRUE;
    }

    if (g_strcmp0(name, "/retry") == 0) {
        g_autoptr(JsonNode) reply = NULL;
        JsonArray *messages;
        const gchar *last = NULL;
        guint j;

        {
            const gchar *room;
            const gchar *as;

            viewed_conversation(self, &room, &as);
            reply = clawt_window_request(
                self, "room.history",
                clawt_build_payload("room", room, "as", as, NULL));
        }

        /* another conversation's composer is not the place for it */
        if (reply == NULL || !clawt_gtk_place_holds(place, self))
            return TRUE;

        messages = json_object_get_array_member(clawt_payload_of(reply),
                                                "messages");

        for (j = 0; j < json_array_get_length(messages); j++) {
            JsonObject *one = json_array_get_object_element(messages, j);

            if (g_strcmp0(clawt_json_string(one, "sender", ""), "user") == 0)
                last = clawt_json_string(one, "body", NULL);
        }

        if (last == NULL) {
            say_here(self, place, "You have not said anything to resend.");
            return TRUE;
        }

        /*
         * Put in the box rather than sent. Retry usually means "that
         * did not go how I wanted", and the chance to change a word
         * before it goes again is the point.
         */
        clawt_gtk_entry_set_text(self, last);
        entry_focus_end(self);
        return TRUE;
    }

    if (g_strcmp0(name, "/export") == 0 || g_strcmp0(name, "/copy") == 0) {
        g_autofree gchar *what = g_strdup_printf(
            "%s-%s", g_strcmp0(name, "/copy") == 0 ? "copy" : "save",
            (rest != NULL && rest[0] != '\0') ? rest : "markdown");

        on_conversation_action(self, what, NULL);
        return TRUE;
    }

    if (g_strcmp0(name, "/files") == 0 || g_strcmp0(name, "/edit") == 0) {
        g_autoptr(JsonNode) reply = NULL;
        JsonArray *files;
        guint j;

        reply = clawt_window_request(
            self, "agent.files",
            clawt_build_payload("agent", place->agent, NULL));

        if (reply == NULL)
            return TRUE;

        files = json_object_get_array_member(clawt_payload_of(reply),
                                             "files");

        if (g_strcmp0(name, "/files") == 0 || rest == NULL) {
            g_autoptr(GString) out = g_string_new(NULL);

            for (j = 0; j < json_array_get_length(files); j++) {
                JsonObject *file = json_array_get_object_element(files, j);

                g_string_append_printf(out, "%-18s %s\n",
                                       clawt_json_string(file, "name", "?"),
                                       clawt_json_string(file, "title", ""));
            }

            g_string_append(out, "\n/edit <name> opens one in $EDITOR.");
            say_here(self, place, out->str);
            return TRUE;
        }

        for (j = 0; j < json_array_get_length(files); j++) {
            JsonObject *file = json_array_get_object_element(files, j);

            if (g_strcmp0(clawt_json_string(file, "name", ""), rest) != 0)
                continue;

            /*
             * The daemon's path, never one built here: it owns where a
             * workspace is, and a client that constructs the path is a
             * client that can be pointed at somebody else's.
             */
            clawt_gtk_open_path_in_editor(self, clawt_json_string(file, "path", ""),
                                          rest);
            return TRUE;
        }

        {
            g_autofree gchar *message = g_strdup_printf(
                "%s has no file called '%s'. /files lists them.",
                place->agent, rest);

            say_here(self, place, message);
        }

        return TRUE;
    }

    if (g_strcmp0(name, "/memory") == 0) {
        g_autoptr(JsonNode) reply = NULL;
        g_autoptr(GString) out = g_string_new(NULL);
        JsonArray *memories;
        guint j;

        reply = clawt_window_request(
            self, rest != NULL ? "memory.search" : "memory.list",
            rest != NULL
                ? clawt_build_payload("agent", place->agent,
                                      "query", rest, NULL)
                : clawt_build_payload("agent", place->agent, NULL));

        if (reply == NULL)
            return TRUE;

        memories = json_object_get_array_member(clawt_payload_of(reply),
                                                "memories");

        if (json_array_get_length(memories) == 0) {
            say_here(self, place, "Nothing remembered matches that.");
            return TRUE;
        }

        for (j = 0; j < json_array_get_length(memories); j++) {
            JsonObject *memory = json_array_get_object_element(memories, j);
            const gchar *summary = clawt_json_string(memory, "summary", NULL);

            g_string_append_printf(out, "%s [%s]\n  %s\n",
                                   clawt_json_string(memory, "id", "?"),
                                   clawt_json_string(memory, "category", "?"),
                                   summary != NULL
                                       ? summary
                                       : clawt_json_string(memory, "content",
                                                           ""));
        }

        say_here(self, place, out->str);
        return TRUE;
    }

    return TRUE;
}

static void
completion_apply(ClawtWindow *self, GtkListBoxRow *row)
{
    const gchar *name;
    g_autofree gchar *filled = NULL;

    if (row == NULL)
        return;

    /*
     * One list, two kinds of row.  Checked before the command key
     * rather than after, because a mention row carries no "command"
     * and would otherwise fall out of the early return in silence.
     */
    name = g_object_get_data(G_OBJECT(row), "emoji");

    if (name != NULL) {
        gtk_revealer_set_reveal_child(GTK_REVEALER(self->command_revealer),
                                      FALSE);
        insert_emoji(self, name);
        gtk_widget_grab_focus(GTK_WIDGET(self->entry));
        return;
    }

    name = g_object_get_data(G_OBJECT(row), "mention");

    if (name != NULL) {
        gtk_revealer_set_reveal_child(GTK_REVEALER(self->command_revealer),
                                      FALSE);
        insert_mention(self, name);

        /*
         * A plain focus grab, not entry_focus_end(): the insert leaves
         * the cursor after the name it wrote, and the command list can
         * jump to the end only because it replaces the whole line.
         * Completing an `@` in the middle of a written message must
         * not move somebody to the end of it.
         */
        gtk_widget_grab_focus(GTK_WIDGET(self->entry));
        return;
    }

    name = g_object_get_data(G_OBJECT(row), "command");

    if (name == NULL)
        return;

    /*
     * A trailing space for a command that takes an argument, so the
     * next keystroke is the argument rather than a correction.
     */
    filled = g_strconcat(name,
                         g_object_get_data(G_OBJECT(row), "takes-argument")
                             != NULL ? " " : "", NULL);

    gtk_revealer_set_reveal_child(GTK_REVEALER(self->command_revealer),
                                  FALSE);
    clawt_gtk_entry_set_text(self, filled);
    entry_focus_end(self);
}

/*
 * A click chooses a row.
 *
 * `::row-selected` rather than `::row-activated`, because an
 * #AdwActionRow is not activatable and never emits the latter.  That is
 * also why the keyboard does not move this selection: doing so would
 * insert on every arrow press.
 */
static void
on_command_row_selected(GtkListBox *list, GtkListBoxRow *row,
                        gpointer user_data)
{
    (void)list;
    completion_apply(user_data, row);
}

/* Is a completion list on screen right now? */
static gboolean
completion_showing(ClawtWindow *self)
{
    return self->command_revealer != NULL &&
           gtk_revealer_get_reveal_child(GTK_REVEALER(self->command_revealer));
}

/* How many rows it holds. */
static guint
completion_count(ClawtWindow *self)
{
    guint n = 0;

    while (gtk_list_box_get_row_at_index(self->command_list, (gint)n) != NULL)
        n++;

    return n;
}

/*
 * Draws the highlight on @index and takes it off everything else.
 *
 * Every row is walked rather than just the two that changed, because a
 * refill can leave the class on a row that has since been reused --
 * and a list showing two highlighted names is worse than one showing
 * none, since it is the thing Return acts on.
 */
static void
completion_highlight_set(ClawtWindow *self, gint index)
{
    guint count = completion_count(self);
    guint i;

    self->completion_highlight = index;

    for (i = 0; i < count; i++) {
        GtkListBoxRow *row =
            gtk_list_box_get_row_at_index(self->command_list, (gint)i);

        if ((gint)i == index)
            gtk_widget_add_css_class(GTK_WIDGET(row),
                                     "clawt-completion-active");
        else
            gtk_widget_remove_css_class(GTK_WIDGET(row),
                                        "clawt-completion-active");
    }

    if (index < 0 || count == 0)
        return;

    /*
     * And bring it into view, by moving the adjustment rather than by
     * grabbing focus.  A #GtkScrolledWindow scrolls whatever takes the
     * keyboard focus into view, and focusing the *list* scrolls to its
     * first row -- so the obvious way to do this would send somebody
     * back to the top of the names on every arrow press, and take the
     * keyboard out of the composer they are typing in.
     */
    {
        GtkListBoxRow *row =
            gtk_list_box_get_row_at_index(self->command_list, index);
        GtkWidget *scroll = gtk_widget_get_ancestor(
                                GTK_WIDGET(self->command_list),
                                GTK_TYPE_SCROLLED_WINDOW);
        GtkAdjustment *adjustment;
        graphene_rect_t bounds;

        if (scroll == NULL || row == NULL)
            return;

        if (!gtk_widget_compute_bounds(GTK_WIDGET(row),
                                       GTK_WIDGET(self->command_list),
                                       &bounds))
            return;

        adjustment = gtk_scrolled_window_get_vadjustment(
                         GTK_SCROLLED_WINDOW(scroll));

        if (bounds.origin.y < gtk_adjustment_get_value(adjustment))
            gtk_adjustment_set_value(adjustment, bounds.origin.y);
        else if (bounds.origin.y + bounds.size.height >
                 gtk_adjustment_get_value(adjustment) +
                 gtk_adjustment_get_page_size(adjustment))
            gtk_adjustment_set_value(adjustment,
                                     bounds.origin.y + bounds.size.height -
                                     gtk_adjustment_get_page_size(adjustment));
    }
}

/*
 * Moves the highlight by @delta, wrapping.
 *
 * From nothing, Down takes the first row and Up the last -- which is
 * what makes "open the list, press Up, press Return" reach the bottom
 * of a long roster without arrowing through it.
 */
static gboolean
completion_move(ClawtWindow *self, gint delta)
{
    guint count = completion_count(self);
    gint next;

    if (count == 0)
        return FALSE;

    if (self->completion_highlight < 0)
        next = (delta > 0) ? 0 : (gint)count - 1;
    else
        next = ((self->completion_highlight + delta) + (gint)count) %
               (gint)count;

    completion_highlight_set(self, next);
    return TRUE;
}

/*
 * Chooses the highlighted row, or @fallback_first when nothing is
 * highlighted.
 *
 * Tab passes TRUE: it is unambiguously the completion key, so it means
 * "the obvious one" even before anybody has arrowed.  Return passes
 * FALSE, because with nothing highlighted Return has always sent the
 * message and taking that over would break every `/command` anybody
 * types.
 */
static gboolean
completion_take(ClawtWindow *self, gboolean fallback_first)
{
    gint index = self->completion_highlight;

    if (index < 0) {
        if (!fallback_first || completion_count(self) == 0)
            return FALSE;

        index = 0;
    }

    {
        GtkListBoxRow *row =
            gtk_list_box_get_row_at_index(self->command_list, index);

        /*
         * FALSE when there is no such row, so the key keeps its own
         * meaning.  Answering TRUE here would swallow Return and do
         * nothing with it: no completion, and no message sent either.
         */
        if (row == NULL)
            return FALSE;

        completion_apply(self, row);
    }

    return TRUE;
}

/*
 * Shows the matching commands as the person types "/".
 *
 * Discoverability, not completion: the list is there to be read, and
 * clicking one fills it in. Anybody who already knows the command just
 * keeps typing and never looks at it.
 */
static void
on_entry_changed(GtkTextBuffer *buffer, gpointer user_data)
{
    ClawtWindow *self = user_data;
    g_autofree gchar *text = clawt_gtk_entry_text(self);
    guint matches = 0;
    gsize i;

    (void)buffer;

    /* GtkTextView has no placeholder of its own. */
    gtk_widget_set_visible(self->placeholder,
                           text == NULL || text[0] == '\0');

    if (text == NULL || text[0] != '/' || strchr(text, ' ') != NULL) {
        gtk_revealer_set_reveal_child(GTK_REVEALER(self->command_revealer),
                                      fill_mention_list(self) ||
                                      fill_emoji_list(self));

        /*
         * Whatever was highlighted described rows that no longer exist.
         * Left alone, Return would take row 3 of a list that has since
         * been refilled with different names.
         */
        if (self->completion_highlight >= 0 && !completion_showing(self))
            completion_highlight_set(self, -1);

        /*
         * Dropped when the line stops being a command, so the next `/`
         * asks again. A skill can be enabled while this window is open,
         * and a cache held for the life of the window would be right
         * about the fleet as it was when somebody last typed a slash.
         */
        clawt_gtk_skill_commands_forget(self);
        return;
    }

    clawt_gtk_clear_list(self->command_list);
    self->completion_highlight = -1;

    for (i = 0; i < G_N_ELEMENTS(slash_commands); i++) {
        GtkWidget *row;
        g_autofree gchar *label = NULL;

        if (!g_str_has_prefix(slash_commands[i].name, text))
            continue;

        label = g_strdup_printf("%s%s%s", slash_commands[i].name,
                                slash_commands[i].argument != NULL ? " " : "",
                                slash_commands[i].argument != NULL
                                    ? slash_commands[i].argument : "");

        row = adw_action_row_new();
        clawt_gtk_set_row_text(row, label, slash_commands[i].summary);
        g_object_set_data_full(G_OBJECT(row), "command",
                               g_strdup(slash_commands[i].name), g_free);

        if (slash_commands[i].argument != NULL)
            g_object_set_data(G_OBJECT(row), "takes-argument",
                              GINT_TO_POINTER(1));

        gtk_list_box_append(self->command_list, row);
        matches++;
    }

    /*
     * ...and the agent's own, from its workspace.
     *
     * In the same list rather than a second control, because a skill's
     * `/name` is the same kind of thing as a built-in: something you
     * type after a slash. Two lists would need two positions, two
     * dismiss rules and two keyboard behaviours, and a reader would
     * have to learn which one holds what.
     */
    {
        JsonNode *reply = clawt_gtk_skill_commands(self);
        JsonArray *commands = (reply != NULL)
            ? json_object_get_array_member(clawt_payload_of(reply),
                                           "commands")
            : NULL;
        guint c;

        for (c = 0; commands != NULL && c < json_array_get_length(commands);
             c++) {
            JsonObject *command = json_array_get_object_element(commands, c);
            const gchar *hint = clawt_json_string(command, "argument_hint",
                                                  NULL);
            GtkWidget *row;
            g_autofree gchar *name = NULL;
            g_autofree gchar *label = NULL;

            name = g_strconcat("/", clawt_json_string(command, "name", ""),
                               NULL);

            if (!g_str_has_prefix(name, text))
                continue;

            label = g_strdup_printf("%s%s%s", name,
                                    hint != NULL ? " " : "",
                                    hint != NULL ? hint : "");

            row = adw_action_row_new();
            clawt_gtk_set_row_text(row, label,
                                   clawt_json_string(command, "description",
                                                     ""));
            g_object_set_data_full(G_OBJECT(row), "command",
                                   g_steal_pointer(&name), g_free);

            if (hint != NULL)
                g_object_set_data(G_OBJECT(row), "takes-argument",
                                  GINT_TO_POINTER(1));

            gtk_list_box_append(self->command_list, row);
            matches++;
        }
    }

    gtk_revealer_set_reveal_child(GTK_REVEALER(self->command_revealer),
                                  matches > 0);
}

static gboolean
on_entry_key(GtkEventControllerKey *controller, guint keyval, guint keycode,
             GdkModifierType state, gpointer user_data)
{
    ClawtWindow *self = user_data;

    (void)controller;
    (void)keycode;

    /*
     * The completion list, while one is open.
     *
     * Handled before everything else and only while it is showing, so
     * that every one of these keys does exactly what it did before as
     * soon as it closes -- a completion that swallowed Escape or Tab
     * for the rest of the session would be a worse bug than having no
     * completion at all.
     */
    if (completion_showing(self)) {
        if (keyval == GDK_KEY_Down || keyval == GDK_KEY_KP_Down)
            return completion_move(self, 1) ? GDK_EVENT_STOP
                                            : GDK_EVENT_PROPAGATE;

        if (keyval == GDK_KEY_Up || keyval == GDK_KEY_KP_Up)
            return completion_move(self, -1) ? GDK_EVENT_STOP
                                             : GDK_EVENT_PROPAGATE;

        if (keyval == GDK_KEY_Tab || keyval == GDK_KEY_ISO_Left_Tab)
            return completion_take(self, TRUE) ? GDK_EVENT_STOP
                                               : GDK_EVENT_PROPAGATE;

        if (keyval == GDK_KEY_Escape) {
            gtk_revealer_set_reveal_child(
                GTK_REVEALER(self->command_revealer), FALSE);
            completion_highlight_set(self, -1);
            return GDK_EVENT_STOP;
        }

        /*
         * Return takes the highlighted row and nothing else.  With none
         * highlighted it falls through to the send below, because
         * typing `/help` and pressing Return has always sent it and the
         * list being open is not a reason to change that.
         */
        if ((keyval == GDK_KEY_Return || keyval == GDK_KEY_KP_Enter) &&
            (state & GDK_SHIFT_MASK) == 0 &&
            completion_take(self, FALSE))
            return GDK_EVENT_STOP;
    }

    /*
     * Enter sends; Shift+Enter is a newline.  A multi-line box needs
     * both, and a chat window where Enter inserts a newline is a chat
     * window nobody can send a message from.
     */
    if (keyval == GDK_KEY_Return || keyval == GDK_KEY_KP_Enter) {
        if ((state & GDK_SHIFT_MASK) != 0)
            return GDK_EVENT_PROPAGATE;

        on_send(NULL, self);
        return GDK_EVENT_STOP;
    }

    if ((state & GDK_CONTROL_MASK) == 0)
        return GDK_EVENT_PROPAGATE;

    if (keyval == GDK_KEY_g || keyval == GDK_KEY_G) {
        /*
         * Shift takes the whole conversation to $EDITOR as org; plain
         * Ctrl+G takes the message being written. Same gesture, and the
         * difference is how much of it you meant.
         */
        if ((state & GDK_SHIFT_MASK) != 0)
            on_conversation_action(self, "edit-org", NULL);
        else
            compose_in_editor(self);

        return GDK_EVENT_STOP;
    }

    /*
     * Ctrl+V is intercepted only when there is actually an image on the
     * clipboard; ordinary text paste is left to the entry, which
     * already does it correctly.
     */
    if (keyval == GDK_KEY_v || keyval == GDK_KEY_V)
        return paste_image(self) ? GDK_EVENT_STOP : GDK_EVENT_PROPAGATE;

    return GDK_EVENT_PROPAGATE;
}

void
clawt_gtk_load_history(ClawtWindow *self)
{
    /* Every change of conversation comes through here: the eye follows. */
    clawt_gtk_view_sync(self);
    clawt_gtk_call_sync(self);

    g_autoptr(JsonNode) reply = NULL;
    JsonArray *messages;
    guint generation;
    gint rule_at = -1;
    guint i;

    /*
     * No conversation at all -- the agent was removed, or nothing has
     * been selected yet.  A blank pane is the honest rendering, and
     * there is no answer to wait for.
     *
     * A selected *room* is a conversation.  This guard predates rooms
     * and tested the only kind of selection there was, so once
     * clawt_gtk_select_room() cleared selected_agent -- which it must,
     * since the two are exclusive -- clicking a group reset the
     * transcript and returned without ever asking for its history.  A
     * blank pane, no request, and nothing logged.
     */
    if (self->selected_agent == NULL && self->selected_room_entry == NULL &&
        self->selected_session == NULL) {
        self->history_generation++;
        clawt_gtk_reset_transcript(self);
        clawt_gtk_set_activity(self, NULL);
        g_clear_pointer(&self->selected_room, g_free);
        g_hash_table_remove_all(self->shown);
        clawt_gtk_release_events(self);
        return;
    }

    /*
     * The request first, and the view only after the answer is back --
     * the shape show_flow_room() already has, for the same reason:
     * clawt_window_request() iterates the main context while it waits,
     * so a click can re-enter this function inside the wait.  This used
     * to clear selected_room up front and restore it from the reply,
     * which meant the *outer* of two nested loads resumed last and wrote
     * its stale room over the inner's -- clicking a freshly created
     * agent and then back to the chief left the chief's chat filtered on
     * the new agent's empty room, silently, until the client restarted.
     *
     * The generation says which call owns the view: anyone who finds a
     * newer one when their answer arrives was superseded and must not
     * touch anything, the room most of all.
     */
    generation = ++self->history_generation;

    /*
     * The operator's own conversation, or one between this agent and a
     * peer. The daemon resolves either from a member and a viewer, so
     * neither client has to know how a direct room is named.
     */
    self->history_inflight++;
    {
        const gchar *room;
        const gchar *as;

        viewed_conversation(self, &room, &as);

        reply = clawt_window_request(
            self, "room.history",
            clawt_build_payload("room", room, "as", as, NULL));
    }
    self->history_inflight--;

    if (generation != self->history_generation)
        return;

    clawt_gtk_reset_transcript(self);
    clawt_gtk_set_activity(self, NULL);
    g_clear_pointer(&self->selected_room, g_free);
    g_hash_table_remove_all(self->shown);

    /*
     * A failed load leaves the pane blank and the room unset rather
     * than keeping the old conversation under a new heading.  Unset is
     * recoverable: the next message that belongs here, or a re-click on
     * the agent, runs this again.
     */
    if (reply == NULL) {
        clawt_gtk_release_events(self);
        return;
    }

    /*
     * From here the transcript is this room's and still empty, and two
     * more requests wait before it is drawn.  What arrives meanwhile is
     * held until it is: drawn now it would stand above the history, and
     * a message the history already has would be drawn twice.
     */
    self->events_held = TRUE;

    /*
     * The daemon says which room it resolved the agent to, and that is
     * what later messages are matched against.
     */
    self->selected_room = g_strdup(
        clawt_json_string(clawt_payload_of(reply), "room", NULL));

    messages = json_object_get_array_member(clawt_payload_of(reply),
                                            "messages");

    /*
     * Where the "New messages" rule goes: above the first message
     * somebody else sent after the operator's read mark, which the
     * daemon holds (`read_upto`) -- so the rule marks what is new since
     * the conversation was last read anywhere, not only since this
     * window last looked.  Not in a peer conversation, which the
     * operator is not part of and has no mark in.
     */
    if (self->selected_conversation == NULL)
        rule_at = clawt_unread_rule_index(
            messages, clawt_json_string(clawt_payload_of(reply), "read_upto",
                                        NULL));

    /*
     * Messages and steps, merged on time.
     *
     * They are fetched separately -- one is the room's transcript, the
     * other is what the agent did while producing it -- and appending
     * the steps afterwards would pile every tool call a room has ever
     * made at the bottom, underneath answers they came *before*.  A
     * merge on the timestamp puts each stretch of steps back between
     * the message that prompted it and the answer it produced, which is
     * where it happened and the only place it reads correctly.
     *
     * Every step drawn here is sealed: it is history by definition.  A
     * turn still running goes on adding to a fresh live block after
     * this, so a conversation opened mid-turn shows both.
     */
    /*
     * And the decisions asked from this room, merged the same way, so a
     * question sits where it was asked -- after the message that
     * prompted it -- with its buttons while open and how it ended once
     * settled.  clawt_decision_precedes() takes the message's seconds.
     */
    {
        g_autoptr(GPtrArray) steps = clawt_gtk_steps_fetch(self);
        g_autoptr(GPtrArray) asked = clawt_gtk_inline_decisions_fetch(self);
        guint s_at = 0;
        guint d_at = 0;

        /*
         * Both fetches iterate the main context; a newer load that began
         * inside them owns the view, and this one must draw nothing.
         */
        if (generation != self->history_generation)
            return;

        for (i = 0; i < json_array_get_length(messages); i++) {
            JsonObject *message = json_array_get_object_element(messages, i);
            const gchar *sender = clawt_json_string(message, "sender", "?");
            const gchar *id = clawt_json_string(message, "id", NULL);
            gint64 ts = clawt_json_int(message, "ts", 0);
            guint run = s_at;
            gboolean in_place;

            while (d_at < asked->len &&
                   clawt_decision_precedes(g_ptr_array_index(asked, d_at),
                                           ts))
                clawt_gtk_inline_decision_append(
                    self, g_ptr_array_index(asked, d_at++));

            /*
             * Everything that happened before this message.  The
             * comparison is clawt_turn_step_precedes_message(), because
             * the two stamps are in different units and doing it by hand
             * here is how every step ends up after every message -- and
             * the message's id breaks a tie inside one second.
             */
            while (run < steps->len &&
                   clawt_turn_step_precedes_message(
                       g_ptr_array_index(steps, run), ts, id))
                run++;

            clawt_gtk_steps_append_sealed(self, steps, s_at, run);
            s_at = run;

            if (id != NULL)
                g_hash_table_add(self->shown, g_strdup(id));

            /*
             * Above the message, as the live rule is: it labels the
             * block underneath it.  The borrowed pointer is the same one
             * the live rule uses, so reaching the bottom by hand clears
             * either the same way.
             */
            if ((gint)i == rule_at && self->unread_marker == NULL) {
                self->unread_marker = unread_marker_new();
                gtk_box_append(self->transcript, self->unread_marker);
            }

            /* A change note is one compact row, and nothing more. */
            if (clawt_json_string(message, "change", NULL) != NULL) {
                clawt_gtk_append_change_note(self,
                    clawt_json_string(message, "change", NULL),
                    clawt_json_string(message, "body", ""));
                continue;
            }

            clawt_gtk_append_round_marks(self,
                                     clawt_json_int(message, "round", 0),
                                     NULL, NULL, TRUE);
            self->appending_message_id = id;
            self->appending_reactions = json_object_get_member(message,
                                                               "reactions");
            in_place = clawt_gtk_append_message_marked(self, sender,
                                     clawt_json_string(message, "body", ""),
                                     g_strcmp0(sender, "user") == 0, ts,
                                     clawt_json_int(message, "acknowledged", 0) != 0,
                                     clawt_json_int(message, "merged", 0),
                                     clawt_json_int(message, "consult", 0),
                                     clawt_json_int(message, "interrupted", 0) != 0,
                                     clawt_json_string(message, "steered", NULL));
            self->appending_message_id = NULL;
            self->appending_reactions = NULL;
            /* a newer load, or another daemon, has the transcript now */
            if (!in_place)
                return;
            clawt_gtk_mark_crosstalk(self,
                                     clawt_json_string(message, "crosstalk_room", NULL),
                                     clawt_json_string(message, "answer_from", NULL));
            clawt_gtk_mark_waiting(self,
                                     clawt_json_string(message, "waiting_on", NULL));
            clawt_gtk_mark_delivery(self, clawt_json_string(message, "delivery", NULL),
                                    clawt_json_string(message, "delivery_detail", NULL));
            clawt_gtk_append_round_marks(self, 0,
                                     clawt_json_string(message, "skipped", NULL),
                                     clawt_json_string(message, "skip_reason", NULL),
                                     FALSE);
        }

        /* And anything after the last message. */
        clawt_gtk_steps_append_sealed(self, steps, s_at, steps->len);

        while (d_at < asked->len)
            clawt_gtk_inline_decision_append(self,
                                             g_ptr_array_index(asked, d_at++));
    }

    if (generation != self->history_generation)
        return;

    /*
     * Everything just drawn is read.  A message that arrived during the
     * wait was counted as unread -- the room match ran against the old
     * room -- and it is on screen now, so the pill it raised would be
     * a count of nothing.
     */
    /*
     * By the room, which is what the table is keyed on and what both
     * kinds of selection have.  This still said `selected_agent`, which
     * a room selection deliberately leaves NULL -- so clicking a group
     * reached g_str_hash(NULL) and took the client down with it, with
     * nothing in the log.
     */
    if (self->selected_room != NULL &&
        g_hash_table_remove(self->unread, self->selected_room))
        clawt_gtk_update_unread_tab(self);

    /*
     * And read for the daemon, up to the last message drawn -- after
     * the history, never before it, because the history's `read_upto`
     * is what placed the rule above.  Only when the daemon holds marks
     * (it sent `read_upto`), and only in a conversation the operator is
     * part of.
     */
    if (self->selected_conversation == NULL &&
        json_object_has_member(clawt_payload_of(reply), "read_upto") &&
        json_array_get_length(messages) > 0)
        clawt_gtk_mark_room_read(
            self, self->selected_room,
            clawt_json_string(json_array_get_object_element(
                                  messages,
                                  json_array_get_length(messages) - 1),
                              "id", NULL));

    clawt_gtk_set_following(self, TRUE);
    clawt_gtk_queue_scroll(self);
    clawt_gtk_release_events(self);
}

/*
 * The files that go with the message being sent, out of the composer.
 *
 * Returns: (transfer full) (nullable): %NULL when there are none
 */
static GPtrArray *
take_attachments(ClawtWindow *self)
{
    GPtrArray *files;

    if (self->pending->len == 0)
        return NULL;

    files = g_steal_pointer(&self->pending);
    self->pending = g_ptr_array_new_with_free_func(
        (GDestroyNotify)clawt_gtk_attachment_free);
    refresh_attachment_strip(self);

    return files;
}

/*
 * A message that did not go gives its files back, ahead of any queued
 * while it was on its way -- to the composer they were taken from.  With
 * another conversation on screen they wait for that one to be opened
 * again: put in the composer there, they went to somebody else with the
 * next message.
 */
static void
restore_attachments(ClawtWindow *self, const ClawtGtkPlace *place,
                    const gchar *key, GPtrArray *files)
{
    GPtrArray *into;
    guint i;

    if (files == NULL)
        return;

    into = self->pending;
    if (!clawt_gtk_place_agent_holds(place, self)) {
        if (key == NULL)
            return;
        /* Beside any attached there since, which wait for it as well. */
        into = g_hash_table_lookup(self->returned, key);
        if (into == NULL) {
            into = g_ptr_array_new_with_free_func(
                (GDestroyNotify)clawt_gtk_attachment_free);
            g_hash_table_insert(self->returned, g_strdup(key), into);
        }
    }

    for (i = 0; i < files->len; i++) {
        Attachment *from = g_ptr_array_index(files, i);
        Attachment *to = g_new0(Attachment, 1);

        to->name = g_strdup(from->name);
        to->bytes = g_bytes_ref(from->bytes);
        g_ptr_array_insert(into, (gint)i, to);
    }

    refresh_attachment_strip(self);
}

/*
 * Files attached and not sent stay with the conversation they were
 * attached in, as its text does.  They followed the window, and went to
 * the next agent somebody wrote to.
 */
void
clawt_gtk_keep_attachments(ClawtWindow *self, const gchar *id)
{
    GPtrArray *files = id != NULL ? take_attachments(self) : NULL;

    if (files != NULL)
        g_hash_table_insert(self->returned, g_strdup(id), files);
}

void
clawt_gtk_reclaim_attachments(ClawtWindow *self, const gchar *id)
{
    g_autoptr(GPtrArray) files = NULL;
    g_autofree gchar *key = NULL;
    g_autoptr(ClawtGtkPlace) place = NULL;

    if (!g_hash_table_steal_extended(self->returned, id, (gpointer *)&key,
                                     (gpointer *)&files))
        return;

    place = clawt_gtk_place_new(self);
    restore_attachments(self, place, key, files);
}

/*
 * Says what became of a message whose connection went while it was on its
 * way.  A failure with nobody connected is otherwise the banner's to tell,
 * and the banner goes when the window reaches another daemon: the text
 * was simply no longer there (VENTURE #1034).
 */
static void
say_cut_off(ClawtWindow *self, const gchar *what)
{
    g_autofree gchar *text = g_strdup_printf(
        "The connection went before the daemon answered. %s Its text is "
        "kept in that conversation.", what);

    clawt_window_toast(self, text);
}

/*
 * What was sent, or run, leaves the composer -- while it still holds just
 * that: somebody may have gone on typing, or gone to another conversation,
 * whose text is not this one's to clear.
 *
 * Leaving a conversation keeps what its composer held as its draft, so
 * there it is the draft that goes, under the key it was saved with: a room
 * has no agent to key on.
 */
static void
forget_sent(ClawtWindow *self, const ClawtGtkPlace *place, const gchar *key,
            const gchar *typed)
{
    gboolean here = clawt_gtk_place_agent_holds(place, self);
    g_autofree gchar *now = clawt_gtk_entry_text(self);

    if (g_strcmp0(here || key == NULL ? now
                                      : g_hash_table_lookup(self->drafts, key),
                  typed) != 0)
        return;

    if (here)
        clawt_gtk_entry_set_text(self, "");

    if (key != NULL) {
        g_hash_table_remove(self->drafts, key);
        clawt_gtk_persist_draft(self, key, NULL);
    }
}

static void
send_composer(ClawtWindow *self)
{
    g_autoptr(JsonNode) reply = NULL;
    g_autofree gchar *full = NULL;
    g_autofree gchar *body = NULL;
    g_autofree gchar *typed = NULL;
    g_autofree gchar *files_for = NULL;
    g_autoptr(ClawtGtkPlace) place = NULL;
    g_autoptr(GPtrArray) files = NULL;
    const gchar *target;
    g_autofree gchar *key = NULL;
    g_autofree gchar *looking_at = NULL;
    gboolean connected;
    gboolean sent;
    gboolean still_here;

    /* A room, or a named session, is somewhere to send to. */
    if (self->selected_agent == NULL && self->selected_room_entry == NULL &&
        self->selected_session == NULL)
        return;

    body = clawt_gtk_entry_text(self);

    /* a file needs no words with it, as in the other clients */
    if (body == NULL || (*body == '\0' && self->pending->len == 0))
        return;

    typed = g_strdup(body);

    /*
     * Who it is for, before anything asks the daemon.  A skill's command
     * is expanded there and a large file takes seconds, the window is
     * alive meanwhile, and a message must not follow whatever is selected
     * by the time they are done.
     *
     * The room when one is selected, the named session's room next, the
     * agent otherwise. msg.send resolves either: a room id names the
     * room, an agent id names the direct conversation with it.
     */
    place = clawt_gtk_place_new(self);
    files_for = g_strdup(file_agent(self));
    key = g_strdup(selected_label(self));
    target = (place->room_entry != NULL) ? place->room_entry
        : (place->session != NULL) ? place->session : place->agent;
    connected = clawt_client_is_connected(place->client);

    /*
     * And what goes with it, for the same reason: a file attached for
     * somebody else while a command was expanded went to the first one.
     * The line about what the operator is looking at is this
     * conversation's too -- kept fresh by gtk-view.c's timer, so sending
     * never waits for a capture.
     */
    files = take_attachments(self);
    looking_at = clawt_gtk_view_decorate(self, "");

    /*
     * A command never reaches the agent.  A mistyped one arriving as a
     * message is how somebody learns not to trust the feature.
     */
    {
        g_autofree gchar *expanded = NULL;

        if (run_slash_command(self, body, &expanded)) {
            /*
             * A skill command expands to a message, so it carries on
             * down the ordinary send path below rather than getting a
             * second one of its own -- and is cleared where that one
             * clears, once the message has gone.  Anything else is done;
             * what it put in the composer itself (/retry) stays.
             */
            if (expanded == NULL) {
                restore_attachments(self, place, key, files);

                if (connected && !clawt_client_is_connected(place->client))
                    say_cut_off(self, "The command may have been carried "
                                      "out.");
                else
                    forget_sent(self, place, key, typed);

                return;
            }

            g_free(body);
            body = g_steal_pointer(&expanded);
        }
    }

    /* A complete :shortcode: typed and never picked is its emoji (0.83.0). */
    {
        g_autofree gchar *emoji = clawt_emoji_expand(body);

        if (emoji != NULL) {
            g_free(body);
            body = g_steal_pointer(&emoji);
        }
    }

    /*
     * While this window has remote view on for the conversation, the
     * message says what the operator was looking at as it was sent.
     */
    {
        gchar *decorated = g_strconcat(looking_at, body, NULL);

        g_free(body);
        body = decorated;
    }

    if (files != NULL && files_for == NULL) {
        restore_attachments(self, place, key, files);
        clawt_window_toast(self, NO_FILE_AGENT);
        return;
    }

    full = body_with_attachments(self, files_for, body, files);
    sent = clawt_client_is_connected(place->client);

    reply = clawt_window_request(
        self, "msg.send",
        clawt_build_payload("target", target, "body", full, "from", "user",
                            NULL));

    /*
     * Refused: the text was never taken out, and the files go back.  A
     * connection lost with the message on it is not a refusal, and only
     * the daemon knows whether it was taken.
     */
    if (reply == NULL) {
        restore_attachments(self, place, key, files);

        if (connected && !clawt_client_is_connected(place->client))
            say_cut_off(self, sent ? "The message may have been sent."
                                   : "The message was not sent.");

        return;
    }

    /*
     * Not drawn here.  The daemon publishes an event for every message
     * it routes, this one included, so letting the send path draw its
     * own would put it on screen twice -- and the event is the version
     * that carries the room, which is what the transcript is filtered
     * on.
     *
     * The composer is emptied only while it still holds what was sent:
     * somebody may have gone on typing, or gone to another conversation.
     */
    still_here = clawt_gtk_place_agent_holds(place, self);
    forget_sent(self, place, key, typed);

    /*
     * A stopped agent accepts the message -- that is what a durable
     * mailbox is for -- but it will not answer it, and a spinner that
     * spins forever is a worse lie than no spinner at all.  The daemon
     * reports the target's state so this does not have to be inferred
     * from a sidebar that may be a refresh behind.
     */
    {
        const gchar *state = clawt_json_string(clawt_payload_of(reply),
                                               "target_state", NULL);
        gboolean steered = clawt_json_boolean(clawt_payload_of(reply),
                                           "steered", FALSE);

        /*
         * A steer is deliberately absent from the transcript until the
         * turn it is steering has ended, so this has to say where it
         * went: a message that leaves the composer and appears nowhere
         * reads exactly like a message that was lost.
         */
        if (steered) {
            g_autofree gchar *note = g_strdup_printf(
                "%s is mid-turn -- held, and sent when this turn ends",
                place->agent != NULL ? place->agent : key);

            clawt_window_toast(self, note);
        } else if (state != NULL && g_strcmp0(state, "running") != 0) {
            g_autofree gchar *warning = g_strdup_printf(
                "%s is %s -- held in its mailbox until it starts",
                place->agent != NULL ? place->agent : key, state);

            if (still_here)
                clawt_gtk_set_activity(self, NULL);
            clawt_window_toast(self, warning);
        } else if (still_here) {
            clawt_gtk_set_activity(self, "delivered -- waiting for a reply");
        }
    }

    if (!still_here)
        return;

    clawt_gtk_set_following(self, TRUE);
    clawt_gtk_queue_scroll(self);
}

static void
on_send(GtkWidget *widget, gpointer user_data)
{
    ClawtWindow *self = user_data;

    (void)widget;

    /*
     * Once at a time.  Sending waits with the window alive, and until a
     * large file has gone the text is still in the composer: a second
     * Return would send it again, without the files.
     */
    if (self->sending)
        return;

    self->sending = TRUE;
    g_object_ref(self);
    send_composer(self);
    self->sending = FALSE;
    g_object_unref(self);
}

/*
 * The conversations this agent is in, and which one is on screen.
 *
 * An agent has one with its operator and one with each peer it has
 * talked to. Work handed down a chain is answered back up it, so those
 * peer conversations are where a delegated answer actually is -- and
 * before this there was nowhere to read them: the operator saw an agent
 * go busy and had no way to see what it was saying to whom.
 *
 * Filled from room.list per agent rather than kept, because a direct
 * room is created the first time two agents speak; an agent that has
 * never delegated has one conversation and no switcher at all.
 */
/* The shared-persona sentence every New Session surface says. */
#define SESSION_SHARED_SENTENCE \
    "Persona, memories, skills and tasks are shared. This session has " \
    "its own history and CLI context."

void
clawt_gtk_clear_session(ClawtWindow *self)
{
    g_clear_pointer(&self->selected_session, g_free);
    g_clear_pointer(&self->selected_session_sid, g_free);
    g_clear_pointer(&self->selected_session_name, g_free);
}

/*
 * Open @row, which is either a session.list element or the session.new
 * reply. Both carry sid, room and name.
 */
static void
session_show(ClawtWindow *self, JsonObject *row)
{
    if (row == NULL)
        return;

    g_clear_pointer(&self->selected_conversation, g_free);
    clawt_gtk_clear_session(self);

    self->selected_session = g_strdup(clawt_json_string(row, "room", NULL));
    self->selected_session_sid = g_strdup(clawt_json_string(row, "sid", NULL));
    self->selected_session_name = g_strdup(clawt_json_string(row, "name",
                                                            NULL));

    clawt_gtk_load_history(self);
    clawt_gtk_fill_conversation_menu(self);
}

/*
 * Opens a session for @place's agent, and goes to it unless the person has
 * gone somewhere else: opening it there put one agent's session under
 * another's name, and the next message went to it.
 */
static void
session_new(ClawtWindow *self, const ClawtGtkPlace *place, const gchar *name)
{
    g_autoptr(JsonNode) reply = clawt_window_request(
        self, "session.new",
        clawt_build_payload("agent", place->agent, "name", name, NULL));

    if (reply == NULL)
        return;

    session_open(self, place, clawt_payload_of(reply));
}

static void
session_open(ClawtWindow *self, const ClawtGtkPlace *place, JsonObject *row)
{
    g_autofree gchar *said = NULL;

    if (clawt_gtk_place_holds(place, self)) {
        session_show(self, row);
        return;
    }

    said = g_strdup_printf("The new session with %s is in its session menu.",
                           place->agent);
    clawt_window_toast(self, said);

    if (clawt_gtk_place_agent_holds(place, self))
        clawt_gtk_fill_session_menu(self);
}

/*
 * Whether the session on screen is @agent's @sid.  Asked after each of the
 * requests below, which name the session they were pressed for.
 */
static gboolean
session_is_open(ClawtWindow *self, const gchar *agent, const gchar *sid)
{
    return g_strcmp0(self->selected_agent, agent) == 0 &&
           g_strcmp0(self->selected_session_sid, sid) == 0;
}

/* @agent's session is gone from the list: back to the main conversation. */
static void
session_left(ClawtWindow *self, const gchar *agent, const gchar *sid)
{
    if (session_is_open(self, agent, sid)) {
        clawt_gtk_clear_session(self);
        clawt_gtk_load_history(self);
    }

    clawt_gtk_fill_conversation_menu(self);
}

static void
session_rename(ClawtWindow *self, const gchar *agent, const gchar *sid,
               const gchar *name)
{
    g_autoptr(JsonNode) reply = clawt_window_request(
        self, "session.rename",
        clawt_build_payload("agent", agent, "sid", sid, "name", name, NULL));

    if (reply == NULL)
        return;

    if (session_is_open(self, agent, sid)) {
        g_free(self->selected_session_name);
        self->selected_session_name = g_strdup(name);
    }

    clawt_gtk_fill_conversation_menu(self);
}

static void
session_delete(ClawtWindow *self, const gchar *agent, const gchar *sid)
{
    g_autoptr(JsonNode) reply = clawt_window_request(
        self, "session.delete",
        clawt_build_payload("agent", agent, "sid", sid, "confirm", "true",
                            NULL));

    if (reply != NULL)
        session_left(self, agent, sid);
}

/*
 * What a session dialog is about: the agent and the session it was opened
 * for, whatever is chosen behind it by the time it is answered.
 */
typedef struct {
    ClawtWindow   *window;
    ClawtGtkPlace *place;
} SessionJob;

static void
session_job_free(gpointer data, GClosure *closure)
{
    SessionJob *job = data;

    (void)closure;

    clawt_gtk_place_free(job->place);
    g_free(job);
}

static SessionJob *
session_job_new(ClawtWindow *self)
{
    SessionJob *job = g_new0(SessionJob, 1);

    job->window = self;
    job->place = clawt_gtk_place_new(self);

    return job;
}

/* ── Fork from here (VENTURE #152) ────────────────────────────────── */

gchar *
clawt_gtk_fork_room(ClawtWindow *self)
{
    /*
     * A session, or the operator's main conversation with the selected
     * agent.  A group room and a conversation between two agents are
     * not a session's to fork.
     */
    if (self->selected_room_entry != NULL || self->selected_agent == NULL ||
        self->selected_conversation != NULL)
        return NULL;

    if (self->selected_session != NULL)
        return g_strdup(self->selected_session);

    return clawt_room_manager_direct_id("user", self->selected_agent);
}

/* The fork was confirmed: ask, open the new session, say how it went. */
static void
on_fork_confirmed(GtkButton *button, gpointer user_data)
{
    ClawtWindow *self = user_data;
    const gchar *room = g_object_get_data(G_OBJECT(self->fork_popover),
                                          "room");
    const gchar *message_id = g_object_get_data(G_OBJECT(self->fork_popover),
                                                "message-id");
    g_autoptr(ClawtGtkPlace) place = clawt_gtk_place_new(self);
    g_autoptr(JsonNode) reply = NULL;
    JsonObject *answer;
    g_autofree gchar *said = NULL;

    (void)button;

    gtk_popover_popdown(GTK_POPOVER(self->fork_popover));

    if (room == NULL || message_id == NULL)
        return;

    reply = clawt_window_request(
        self, "session.fork",
        clawt_build_payload("room", room, "message_id", message_id, NULL));

    if (reply == NULL)
        return;

    answer = clawt_payload_of(reply);

    if (g_strcmp0(clawt_json_string(answer, "mode", NULL), "native") == 0)
        said = g_strdup("Forked: native fork.");
    else
        said = g_strdup_printf("Forked: replayed %" G_GINT64_FORMAT
                               " messages to the agent with your first "
                               "message.",
                               clawt_json_int(answer, "replayed", 0));

    session_open(self, place, answer);
    clawt_window_toast(self, said);
}

/* The scroller is going away: take the popover off it first. */
static void
on_fork_owner_destroyed(GtkWidget *widget, gpointer user_data)
{
    ClawtWindow *self = user_data;

    (void)widget;

    if (self->fork_popover != NULL &&
        gtk_widget_get_parent(self->fork_popover) != NULL)
        gtk_widget_unparent(self->fork_popover);

    self->fork_popover = NULL;
}

void
clawt_gtk_fork_popup(ClawtWindow *self, GtkWidget *row)
{
    GtkWidget *scroller = GTK_WIDGET(self->transcript_scroll);
    graphene_rect_t bounds;
    GdkRectangle at;

    if (scroller == NULL ||
        g_object_get_data(G_OBJECT(row), "message-id") == NULL)
        return;

    /*
     * One popover, made once and parented to the scroller.  A plain
     * button: it does nothing until it is clicked, unlike a list row,
     * which a popover taking the focus would activate.
     */
    if (self->fork_popover == NULL) {
        GtkWidget *box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 6);
        GtkWidget *label = gtk_label_new(
            "A new session with this conversation up to and including "
            "this message. The original is not changed.");
        GtkWidget *button = gtk_button_new_with_label("Fork from here");

        gtk_label_set_wrap(GTK_LABEL(label), TRUE);
        gtk_label_set_max_width_chars(GTK_LABEL(label), 36);
        gtk_widget_add_css_class(button, "suggested-action");
        g_signal_connect(button, "clicked", G_CALLBACK(on_fork_confirmed),
                         self);
        gtk_box_append(GTK_BOX(box), label);
        gtk_box_append(GTK_BOX(box), button);

        self->fork_popover = gtk_popover_new();
        gtk_popover_set_has_arrow(GTK_POPOVER(self->fork_popover), TRUE);
        gtk_popover_set_child(GTK_POPOVER(self->fork_popover), box);
        gtk_widget_set_parent(self->fork_popover, scroller);
        g_signal_connect(scroller, "destroy",
                         G_CALLBACK(on_fork_owner_destroyed), self);
    }

    g_object_set_data_full(G_OBJECT(self->fork_popover), "room",
                           g_strdup(g_object_get_data(G_OBJECT(row), "room")),
                           g_free);
    g_object_set_data_full(G_OBJECT(self->fork_popover), "message-id",
                           g_strdup(g_object_get_data(G_OBJECT(row),
                                                      "message-id")),
                           g_free);

    /* Pointing at the row, in the scroller's coordinates. */
    if (!gtk_widget_compute_bounds(row, scroller, &bounds))
        graphene_rect_init(&bounds, 0, 0, 1, 1);

    at.x = (gint)bounds.origin.x;
    at.y = (gint)bounds.origin.y;
    at.width = MAX((gint)bounds.size.width, 1);
    at.height = MAX((gint)bounds.size.height, 1);
    gtk_popover_set_pointing_to(GTK_POPOVER(self->fork_popover), &at);
    gtk_popover_popup(GTK_POPOVER(self->fork_popover));
}

static void
on_new_session_response(AdwAlertDialog *dialog, const gchar *response,
                        gpointer user_data)
{
    SessionJob *job = user_data;
    GtkWidget *entry = g_object_get_data(G_OBJECT(dialog), "name-entry");
    const gchar *typed = gtk_editable_get_text(GTK_EDITABLE(entry));

    if (g_strcmp0(response, "open") != 0)
        return;

    if (typed != NULL && typed[0] == '\0')
        typed = NULL;

    session_new(job->window, job->place, typed);
}

void
clawt_gtk_on_session_new(GSimpleAction *action, GVariant *parameter,
                         gpointer user_data)
{
    ClawtWindow *self = user_data;
    AdwDialog *dialog;
    GtkWidget *entry;

    (void)action;
    (void)parameter;

    if (self->selected_agent == NULL)
        return;

    dialog = adw_alert_dialog_new("New session", SESSION_SHARED_SENTENCE);
    entry = gtk_entry_new();
    gtk_entry_set_placeholder_text(GTK_ENTRY(entry), "Name (optional)");
    adw_alert_dialog_set_extra_child(ADW_ALERT_DIALOG(dialog), entry);
    adw_alert_dialog_add_responses(ADW_ALERT_DIALOG(dialog),
                                   "cancel", "Cancel", "open", "Open", NULL);
    adw_alert_dialog_set_response_appearance(ADW_ALERT_DIALOG(dialog), "open",
                                             ADW_RESPONSE_SUGGESTED);
    adw_alert_dialog_set_default_response(ADW_ALERT_DIALOG(dialog), "open");
    adw_alert_dialog_set_close_response(ADW_ALERT_DIALOG(dialog), "cancel");
    g_object_set_data(G_OBJECT(dialog), "name-entry", entry);
    g_signal_connect_data(dialog, "response",
                          G_CALLBACK(on_new_session_response),
                          session_job_new(self), session_job_free, 0);
    clawt_gtk_present_dialog(dialog, GTK_WIDGET(self));
}

static void
on_rename_session_response(AdwAlertDialog *dialog, const gchar *response,
                           gpointer user_data)
{
    SessionJob *job = user_data;
    GtkWidget *entry = g_object_get_data(G_OBJECT(dialog), "name-entry");
    const gchar *typed = gtk_editable_get_text(GTK_EDITABLE(entry));

    if (g_strcmp0(response, "rename") != 0)
        return;

    if (typed == NULL || typed[0] == '\0')
        return;

    session_rename(job->window, job->place->agent, job->place->sid, typed);
}

void
clawt_gtk_on_session_rename(GSimpleAction *action, GVariant *parameter,
                            gpointer user_data)
{
    ClawtWindow *self = user_data;
    AdwDialog *dialog;
    GtkWidget *entry;

    (void)action;
    (void)parameter;

    if (self->selected_session_sid == NULL)
        return;

    dialog = adw_alert_dialog_new("Rename session", NULL);
    entry = gtk_entry_new();
    gtk_editable_set_text(GTK_EDITABLE(entry),
                          self->selected_session_name != NULL
                              ? self->selected_session_name : "");
    adw_alert_dialog_set_extra_child(ADW_ALERT_DIALOG(dialog), entry);
    adw_alert_dialog_add_responses(ADW_ALERT_DIALOG(dialog),
                                   "cancel", "Cancel", "rename", "Rename",
                                   NULL);
    adw_alert_dialog_set_default_response(ADW_ALERT_DIALOG(dialog), "rename");
    adw_alert_dialog_set_close_response(ADW_ALERT_DIALOG(dialog), "cancel");
    g_object_set_data(G_OBJECT(dialog), "name-entry", entry);
    g_signal_connect_data(dialog, "response",
                          G_CALLBACK(on_rename_session_response),
                          session_job_new(self), session_job_free, 0);
    clawt_gtk_present_dialog(dialog, GTK_WIDGET(self));
}

void
clawt_gtk_on_session_archive(GSimpleAction *action, GVariant *parameter,
                             gpointer user_data)
{
    ClawtWindow *self = user_data;
    g_autoptr(ClawtGtkPlace) place = clawt_gtk_place_new(self);
    g_autoptr(JsonNode) reply = NULL;

    (void)action;
    (void)parameter;

    if (place->sid == NULL)
        return;

    reply = clawt_window_request(
        self, "session.archive",
        clawt_build_payload("agent", place->agent, "sid", place->sid, NULL));

    if (reply != NULL)
        session_left(self, place->agent, place->sid);
}

static void
on_delete_session_response(AdwAlertDialog *dialog, const gchar *response,
                           gpointer user_data)
{
    SessionJob *job = user_data;

    (void)dialog;

    if (g_strcmp0(response, "delete") != 0)
        return;

    session_delete(job->window, job->place->agent, job->place->sid);
}

void
clawt_gtk_on_session_delete(GSimpleAction *action, GVariant *parameter,
                            gpointer user_data)
{
    ClawtWindow *self = user_data;
    AdwDialog *dialog;
    g_autofree gchar *body = NULL;

    (void)action;
    (void)parameter;

    if (self->selected_session_sid == NULL)
        return;

    body = g_strdup_printf(
        "Delete \"%s\"? The transcript and the libreclaw conversation "
        "cannot come back. Send again with confirm.",
        self->selected_session_name != NULL
            ? self->selected_session_name : self->selected_session_sid);

    dialog = adw_alert_dialog_new("Delete this session?", body);
    adw_alert_dialog_add_responses(ADW_ALERT_DIALOG(dialog),
                                   "cancel", "Cancel", "delete", "Delete",
                                   NULL);
    adw_alert_dialog_set_response_appearance(ADW_ALERT_DIALOG(dialog),
                                             "delete",
                                             ADW_RESPONSE_DESTRUCTIVE);
    adw_alert_dialog_set_default_response(ADW_ALERT_DIALOG(dialog), "cancel");
    adw_alert_dialog_set_close_response(ADW_ALERT_DIALOG(dialog), "cancel");

    g_signal_connect_data(dialog, "response",
                          G_CALLBACK(on_delete_session_response),
                          session_job_new(self), session_job_free, 0);
    clawt_gtk_present_dialog(dialog, GTK_WIDGET(self));
}

void
clawt_gtk_on_session_chosen(GSimpleAction *action, GVariant *parameter,
                            gpointer user_data)
{
    ClawtWindow *self = user_data;
    const gchar *sid = g_variant_get_string(parameter, NULL);
    g_autoptr(ClawtGtkPlace) place = clawt_gtk_place_new(self);
    g_autoptr(JsonNode) reply = NULL;
    JsonArray *sessions;
    guint i;

    g_simple_action_set_state(action, g_variant_new_string(sid));

    if (sid == NULL || *sid == '\0') {
        g_clear_pointer(&self->selected_conversation, g_free);
        clawt_gtk_clear_session(self);
        clawt_gtk_load_history(self);
        clawt_gtk_fill_conversation_menu(self);
        return;
    }

    reply = clawt_window_request(
        self, "session.list",
        clawt_build_payload("agent", place->agent, NULL));

    /* the list is one agent's, and the sid was picked from its menu */
    if (!clawt_gtk_place_holds(place, self))
        return;

    sessions = (reply != NULL)
        ? json_object_get_array_member(clawt_payload_of(reply), "sessions")
        : NULL;

    for (i = 0; sessions != NULL && i < json_array_get_length(sessions); i++) {
        JsonObject *one = json_array_get_object_element(sessions, i);

        if (g_strcmp0(clawt_json_string(one, "sid", ""), sid) == 0) {
            session_show(self, one);
            return;
        }
    }
}

/*
 * The menu row: the name, an unread count when there is one, and how
 * long ago the session was touched.  last_ts is seconds; the shared
 * label wants microseconds.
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

void
clawt_gtk_on_session_event(ClawtWindow *self, ClawtEvent *event)
{
    const gchar *kind;
    const gchar *subject;
    g_autofree gchar *agent = NULL;
    GAction *action;

    if (self == NULL || event == NULL || self->selected_agent == NULL)
        return;

    kind = clawt_event_get_kind(event);
    subject = clawt_event_get_subject(event);

    if (!clawt_session_parse(subject, &agent, NULL))
        return;

    if (g_strcmp0(agent, self->selected_agent) != 0)
        return;

    /*
     * Another client deleted the session on screen.  The main dm is
     * what is left; leaving the deleted room open would keep typing
     * into a conversation the daemon has forgotten.
     */
    if (g_strcmp0(kind, "session.deleted") == 0 &&
        self->selected_session != NULL &&
        g_strcmp0(subject, self->selected_session) == 0) {
        action = g_action_map_lookup_action(G_ACTION_MAP(self), "session");

        if (action != NULL) {
            g_action_activate(action, g_variant_new_string(""));
            return;
        }

        clawt_gtk_clear_session(self);
        clawt_gtk_load_history(self);
        clawt_gtk_fill_conversation_menu(self);
        return;
    }

    clawt_gtk_fill_session_menu(self);
}

void
clawt_gtk_on_session_switch(GSimpleAction *action, GVariant *parameter,
                            gpointer user_data)
{
    ClawtWindow *self = user_data;
    GAction *session_action;
    g_autoptr(ClawtGtkPlace) place = clawt_gtk_place_new(self);
    g_autoptr(JsonNode) reply = NULL;
    JsonArray *sessions = NULL;
    g_autofree gchar *next = NULL;
    guint i;
    gint found = -1;
    guint count;

    (void)action;
    (void)parameter;

    if (self->selected_agent == NULL)
        return;

    session_action = g_action_map_lookup_action(G_ACTION_MAP(self),
                                                "session");

    if (session_action == NULL)
        return;

    reply = clawt_window_request(
        self, "session.list",
        clawt_build_payload("agent", place->agent, NULL));

    if (!clawt_gtk_place_holds(place, self))
        return;

    if (reply != NULL)
        sessions = json_object_get_array_member(clawt_payload_of(reply),
                                                "sessions");

    count = (sessions != NULL) ? json_array_get_length(sessions) : 0;

    if (self->selected_session_sid != NULL) {
        for (i = 0; i < count; i++) {
            JsonObject *one = json_array_get_object_element(sessions, i);

            if (g_strcmp0(clawt_json_string(one, "sid", ""),
                          self->selected_session_sid) == 0) {
                found = (gint)i;
                break;
            }
        }
    }

    /*
     * Main, then each open session, then Main.  Nothing open stays on
     * Main.  The stateful session action is what a menu pick runs, so
     * the accelerator and the menu cannot drift.
     */
    if (self->selected_session_sid == NULL) {
        if (count == 0)
            next = g_strdup("");
        else
            next = g_strdup(clawt_json_string(
                json_array_get_object_element(sessions, 0), "sid", ""));
    } else if (found < 0 || (guint)found + 1 >= count) {
        next = g_strdup("");
    } else {
        next = g_strdup(clawt_json_string(
            json_array_get_object_element(sessions, (guint)found + 1),
            "sid", ""));
    }

    g_action_activate(session_action, g_variant_new_string(next));
}

/* Empties the session menu down to the two entries every agent has. */
static void
session_menu_head(ClawtWindow *self)
{
    g_autoptr(GMenuItem) item = g_menu_item_new("Main", NULL);

    g_menu_remove_all(self->session_menu);
    g_menu_item_set_action_and_target_value(item, "win.session",
                                            g_variant_new_string(""));
    g_menu_append_item(self->session_menu, item);
    g_menu_append(self->session_menu, "New session", "win.session-new");
}

void
clawt_gtk_fill_session_menu(ClawtWindow *self)
{
    g_autoptr(ClawtGtkPlace) place = clawt_gtk_place_new(self);
    g_autoptr(JsonNode) reply = NULL;
    JsonArray *sessions;
    GAction *action;
    guint generation;
    guint i;

    if (self->session_menu == NULL)
        return;

    generation = ++self->session_menu_generation;
    g_menu_remove_all(self->session_menu);

    /*
     * A group is not one agent's sessions. No agent means nothing to
     * list. The bar stays hidden in both cases; the peer switcher has
     * its own rule and is not what makes New session reachable.
     */
    if (self->selected_room_entry != NULL || self->selected_agent == NULL) {
        gtk_widget_set_visible(self->session_bar, FALSE);
        return;
    }

    gtk_widget_set_visible(self->session_bar, TRUE);

    /* what can be done meanwhile, and no other agent's sessions */
    session_menu_head(self);

    reply = clawt_window_request(
        self, "session.list",
        clawt_build_payload("agent", self->selected_agent, NULL));

    /*
     * Every session event fills this again, inside that wait too.  The
     * newest fill has the newest answer and has drawn it; one that
     * carried on here would list every session a second time.  And an
     * agent chosen inside it has a menu of its own coming: these are not
     * its sessions.
     */
    if (generation != self->session_menu_generation ||
        !clawt_gtk_place_agent_holds(place, self))
        return;

    session_menu_head(self);
    sessions = (reply != NULL)
        ? json_object_get_array_member(clawt_payload_of(reply), "sessions")
        : NULL;

    for (i = 0; sessions != NULL && i < json_array_get_length(sessions); i++) {
        JsonObject *one = json_array_get_object_element(sessions, i);
        const gchar *sid = clawt_json_string(one, "sid", "");
        const gchar *name = clawt_json_string(one, "name", sid);
        gint64 unread = clawt_json_int(one, "unread", 0);
        gint64 last_ts = clawt_json_int(one, "last_ts", 0);
        g_autofree gchar *activity = session_activity_label(name, last_ts,
                                                            unread);
        g_autofree gchar *lineage = clawt_session_lineage_label(one);
        g_autofree gchar *label = (lineage != NULL)
            ? g_strdup_printf("%s \xe2\x80\x94 %s", activity, lineage)
            : g_strdup(activity);
        g_autoptr(GMenuItem) item = g_menu_item_new(label, NULL);

        if (g_strcmp0(sid, self->selected_session_sid) == 0) {
            g_free(self->selected_session_name);
            self->selected_session_name = g_strdup(name);
        }

        g_menu_item_set_action_and_target_value(item, "win.session",
                                                g_variant_new_string(sid));
        g_menu_append_item(self->session_menu, item);
    }

    if (self->selected_session_sid != NULL) {
        g_menu_append(self->session_menu, "Rename", "win.session-rename");
        g_menu_append(self->session_menu, "Archive", "win.session-archive");
        g_menu_append(self->session_menu, "Delete", "win.session-delete");
    }

    action = g_action_map_lookup_action(G_ACTION_MAP(self), "session");

    if (action != NULL)
        g_simple_action_set_state(
            G_SIMPLE_ACTION(action),
            g_variant_new_string(self->selected_session_sid != NULL
                                 ? self->selected_session_sid : ""));

    gtk_menu_button_set_label(
        GTK_MENU_BUTTON(self->session_button),
        self->selected_session_name != NULL
            ? self->selected_session_name : "Sessions");
}

void
clawt_gtk_fill_conversation_menu(ClawtWindow *self)
{
    g_autoptr(ClawtGtkPlace) place = clawt_gtk_place_new(self);
    g_autoptr(JsonNode) reply = NULL;
    JsonArray *rooms;
    GAction *action;
    guint generation;
    guint peers = 0;
    guint i;

    if (self->conversation_menu == NULL) {
        clawt_gtk_fill_session_menu(self);
        return;
    }

    generation = ++self->conversation_menu_generation;
    g_menu_remove_all(self->conversation_menu);

    /*
     * A room has no peer switcher -- that menu lists one *agent's*
     * conversations -- but it is still a conversation somebody types
     * into, so the composer has to be enabled on the way out.
     *
     * Returning early here left it insensitive for anybody who had been
     * reading a peer conversation before clicking a group: the
     * sensitivity line lives at the end of this function, and the guard
     * that was written when a selection could only be an agent skipped
     * it entirely.
     */
    if (self->selected_room_entry != NULL) {
        gtk_widget_set_visible(self->conversation_bar, FALSE);

        if (self->entry != NULL) {
            gtk_widget_set_sensitive(GTK_WIDGET(self->entry), TRUE);
            gtk_text_view_set_editable(self->entry, TRUE);
        }

        clawt_gtk_fill_session_menu(self);
        return;
    }

    if (self->selected_agent == NULL) {
        gtk_widget_set_visible(self->conversation_bar, FALSE);
        clawt_gtk_fill_session_menu(self);
        return;
    }

    reply = clawt_window_request(self, "room.list", NULL);

    /* filled again inside the wait, as clawt_gtk_fill_session_menu() is */
    if (generation != self->conversation_menu_generation ||
        !clawt_gtk_place_agent_holds(place, self))
        return;

    /*
     * The operator's own, always first and always present. It is the one
     * the client opens on, and an agent with no peers still needs the
     * button to say which conversation this is when one appears later.
     */
    {
        g_autoptr(GMenuItem) item = g_menu_item_new("Chat", NULL);

        g_menu_item_set_action_and_target_value(item, "win.conversation",
                                                g_variant_new_string(""));
        g_menu_append_item(self->conversation_menu, item);
    }

    rooms = (reply != NULL)
        ? json_object_get_array_member(clawt_payload_of(reply), "rooms")
        : NULL;

    for (i = 0; rooms != NULL && i < json_array_get_length(rooms); i++) {
        JsonObject *room = json_array_get_object_element(rooms, i);
        JsonArray *members = json_object_get_array_member(room, "members");
        g_autofree GStrv ids = NULL;
        const gchar *peer;
        guint m;

        if (members == NULL)
            continue;

        ids = g_new0(gchar *, json_array_get_length(members) + 1);

        for (m = 0; m < json_array_get_length(members); m++)
            ids[m] = (gchar *)json_array_get_string_element(members, m);

        peer = clawt_chat_conversation_peer((const gchar *const *)ids,
                                            self->selected_agent);

        /*
         * The operator's own room is already the first entry, and a room
         * this agent is not in belongs to somebody else.
         */
        if (peer == NULL || g_strcmp0(peer, "user") == 0)
            continue;

        {
            g_autofree gchar *label = g_strdup_printf("with %s", peer);
            g_autoptr(GMenuItem) item = g_menu_item_new(label, NULL);

            g_menu_item_set_action_and_target_value(
                item, "win.conversation", g_variant_new_string(peer));
            g_menu_append_item(self->conversation_menu, item);
            peers++;
        }
    }

    /*
     * Hidden entirely when there is nothing to switch to. A control
     * offering one choice is a control that costs a line of the
     * transcript and answers a question nobody asked.
     */
    gtk_widget_set_visible(self->conversation_bar, peers > 0);

    /*
     * A peer conversation is read-only. Typing into it would post as the
     * operator into a room the operator is not a member of -- and what
     * the composer actually sends is a message to the agent, which would
     * land in the main chat while you were looking at a different one.
     *
     * Insensitive rather than hidden: a composer that disappears reads
     * as the client having lost the connection.
     */
    if (self->entry != NULL) {
        /*
         * A group is typed into.  The read-only rule above is about
         * posting into a room the operator is not part of, which is
         * exactly the opposite of a room they made -- and the router
         * exempts non-agent senders from the membership check for that
         * reason.  Reusing selected_conversation for a group would have
         * inherited a rule written against the other case.
         */
        gboolean own = self->selected_conversation == NULL ||
                       self->selected_room_entry != NULL;

        gtk_widget_set_sensitive(GTK_WIDGET(self->entry), own);
        gtk_text_view_set_editable(self->entry, own);
    }

    action = g_action_map_lookup_action(G_ACTION_MAP(self), "conversation");

    if (action != NULL)
        g_simple_action_set_state(
            G_SIMPLE_ACTION(action),
            g_variant_new_string(self->selected_conversation != NULL
                                 ? self->selected_conversation : ""));

    {
        g_autofree gchar *label =
            (self->selected_conversation != NULL)
            ? g_strdup_printf("with %s", self->selected_conversation)
            : g_strdup("Chat");

        gtk_menu_button_set_label(GTK_MENU_BUTTON(self->conversation_button),
                                  label);
    }

    clawt_gtk_fill_session_menu(self);
}

void
clawt_gtk_on_conversation_chosen(GSimpleAction *action, GVariant *parameter,
                                 gpointer user_data)
{
    ClawtWindow *self = user_data;
    const gchar *peer = g_variant_get_string(parameter, NULL);

    g_simple_action_set_state(action, g_variant_new_string(peer));

    g_clear_pointer(&self->selected_conversation, g_free);
    clawt_gtk_clear_session(self);

    if (*peer != '\0')
        self->selected_conversation = g_strdup(peer);

    clawt_gtk_load_history(self);
    clawt_gtk_fill_conversation_menu(self);
}

GtkWidget *
clawt_gtk_build_chat_page(ClawtWindow *self)
{
    GtkWidget *box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
    GtkWidget *scroll = gtk_scrolled_window_new();
    GtkWidget *entry_box = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);
    GtkWidget *attach;
    GtkWidget *files;
    GtkWidget *send;

    /*
     * The width the measure is a share of, and the notify that makes a
     * share mean anything.  Without it the column would be nine tenths
     * of whatever the window was when the page was built and would stay
     * there for ever -- a setting that works once and then silently
     * stops tracking, which reads as it having never worked.
     */
    self->chat_scroll = scroll;
    clawt_gtk_follow_viewport_width(self, scroll);

    self->transcript = GTK_BOX(gtk_box_new(GTK_ORIENTATION_VERTICAL, 0));

    /*
     * The last turn should not sit against the composer.  18px because
     * this is a container edge meeting a different control, not a gap
     * between two turns.
     */
    gtk_widget_set_margin_bottom(GTK_WIDGET(self->transcript), 18);

    /*
     * A measure limit, so widening the window widens the margins rather
     * than the lines.
     *
     * Nothing capped the column, so a body label's natural width was
     * whatever the window was: a 1280px window measured 877px of text on
     * its longest line, about 137 characters, and this scales with the
     * display -- a wider one is worse rather than equal.  The clamp
     * bounds it instead.
     *
     * Continuous prose reads comfortably at
     * roughly 45 to 90 characters; past that the eye has to cross the
     * full width and then hunt back for the start of the next line,
     * which is the failure measure exists to prevent.
     *
     * The clamp goes inside the scrolled window rather than around it,
     * so the scrollbar and the wheel target stay at the window edge
     * where they are reachable.
     *
     * AdwClamp's own defaults are the right numbers and are deliberately
     * left alone: maximum-size is 600 and tightening-threshold is 400,
     * which is what stops the column snapping in a narrow window.  A
     * default left unset is a number the platform can revise; a
     * hardcoded one is a number somebody has to maintain.
     *
     * What 600 leaves for words is 600 less CHAT_BODY_INSET at the start
     * and CHAT_ROW_MARGIN at the end: 532px, about 82 characters in the
     * default font.  An earlier reading of this said 576 and 90, which
     * forgot that an agent's body is indented past its avatar as well as
     * inset from the clamp -- 44px of it, seven characters' worth, on
     * every line.
     *
     * The body does not fill even that.  A wrapping GtkLabel set
     * GTK_ALIGN_START is allocated its natural width rather than the
     * column's, and measured here that is 437px against the 532px
     * offered -- about 66 characters.  So 82 is what the clamp permits
     * and 66 is what a reader sees; the two differ by the label's
     * alignment, not by anything decided here.
     */
    {
        GtkWidget *clamp = adw_clamp_new();

        adw_clamp_set_maximum_size(ADW_CLAMP(clamp), clawt_gtk_chat_measure(self));
        self->transcript_clamp = clamp;
        adw_clamp_set_child(ADW_CLAMP(clamp), GTK_WIDGET(self->transcript));
        gtk_scrolled_window_set_child(GTK_SCROLLED_WINDOW(scroll), clamp);
    }

    /*
     * Right-clicking the conversation itself, rather than one message.
     * Attached to the scrolled window so the empty space below the last
     * message counts too -- that is where somebody actually right
     * clicks.
     */
    {
        static const MenuEntry conversation_menu[] = {
            { "Copy conversation as text",     "copy-text" },
            { "Copy conversation as markdown", "copy-markdown" },
            { "Copy conversation as org",      "copy-org" },
            { NULL, NULL },
            { "Open in $EDITOR as text",       "edit-text" },
            { "Open in $EDITOR as markdown",   "edit-markdown" },
            { "Open in $EDITOR as org",        "edit-org" },
            { NULL, NULL },
            { "Save as text\xe2\x80\xa6",      "save-text" },
            { "Save as markdown\xe2\x80\xa6",  "save-markdown" },
            { "Save as org\xe2\x80\xa6",       "save-org" }
        };

        add_context_menu(self, scroll, conversation_menu,
                         G_N_ELEMENTS(conversation_menu),
                         on_conversation_action, NULL);
    }
    gtk_widget_set_vexpand(scroll, TRUE);
    self->transcript_scroll = GTK_SCROLLED_WINDOW(scroll);
    gtk_widget_set_name(scroll, "clawt-transcript");

    /*
     * Following, and the pill and rule the chat draws when it is off.
     * The Flow tab attaches the same follower to its own transcript.
     */
    clawt_gtk_follow_attach(&self->chat_follow, self,
                            GTK_SCROLLED_WINDOW(scroll), chat_armed);

    /*
     * The activity line.  A chat window that shows nothing between the
     * question and the answer is indistinguishable from a broken one,
     * and an agent turn can easily run for minutes.
     */
    self->streaming = GTK_LABEL(gtk_label_new(NULL));
    gtk_widget_add_css_class(GTK_WIDGET(self->streaming), "dim-label");
    gtk_label_set_wrap(self->streaming, TRUE);
    gtk_label_set_xalign(self->streaming, 0.0f);
    gtk_label_set_ellipsize(self->streaming, PANGO_ELLIPSIZE_END);

    self->activity_spinner = GTK_SPINNER(gtk_spinner_new());
    self->activity_bar = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
    gtk_box_append(GTK_BOX(self->activity_bar),
                   GTK_WIDGET(self->activity_spinner));
    gtk_box_append(GTK_BOX(self->activity_bar), GTK_WIDGET(self->streaming));
    gtk_widget_set_visible(self->activity_bar, FALSE);

    /* The queued files, hidden until there are some. */
    self->attachments = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);
    gtk_widget_set_margin_top(self->attachments, 6);
    gtk_widget_set_visible(self->attachments, FALSE);

    self->entry = GTK_TEXT_VIEW(gtk_text_view_new());
    gtk_text_view_set_wrap_mode(self->entry, GTK_WRAP_WORD_CHAR);
    gtk_text_view_set_top_margin(self->entry, 8);
    gtk_text_view_set_bottom_margin(self->entry, 8);
    gtk_text_view_set_left_margin(self->entry, 8);
    gtk_text_view_set_right_margin(self->entry, 8);
    gtk_widget_set_hexpand(GTK_WIDGET(self->entry), TRUE);
    g_signal_connect(gtk_text_view_get_buffer(self->entry), "changed",
                     G_CALLBACK(on_entry_changed), self);

    /*
     * The placeholder is a label under the view rather than a property,
     * because GtkTextView has none.  Hidden as soon as anything is
     * typed, and it must not eat clicks meant for the text.
     */
    self->placeholder = gtk_label_new(
        "Message  \xe2\x80\x94  / for commands, Ctrl+G to write it in $EDITOR");
    gtk_widget_add_css_class(self->placeholder, "dim-label");
    gtk_widget_set_halign(self->placeholder, GTK_ALIGN_START);
    gtk_widget_set_valign(self->placeholder, GTK_ALIGN_START);
    gtk_widget_set_margin_start(self->placeholder, 10);
    gtk_widget_set_margin_top(self->placeholder, 8);
    gtk_widget_set_can_target(self->placeholder, FALSE);

    {
        GtkEventController *keys = gtk_event_controller_key_new();

        /*
         * The capture phase, so Ctrl+V is seen before the entry's own
         * paste handler consumes it.
         */
        gtk_event_controller_set_propagation_phase(keys, GTK_PHASE_CAPTURE);
        g_signal_connect(keys, "key-pressed", G_CALLBACK(on_entry_key), self);
        gtk_widget_add_controller(GTK_WIDGET(self->entry), keys);
    }

    /*
     * The command list, parented to the entry it belongs to.  Note that
     * this makes it a *child* of the entry, so anything that walks the
     * entry's children has to expect it.
     */
    self->command_list = GTK_LIST_BOX(gtk_list_box_new());
    gtk_list_box_set_selection_mode(self->command_list, GTK_SELECTION_SINGLE);
    gtk_widget_add_css_class(GTK_WIDGET(self->command_list),
                             "navigation-sidebar");
    g_signal_connect(self->command_list, "row-selected",
                     G_CALLBACK(on_command_row_selected), self);

    {
        GtkWidget *command_scroll = gtk_scrolled_window_new();

        gtk_scrolled_window_set_child(GTK_SCROLLED_WINDOW(command_scroll),
                                      GTK_WIDGET(self->command_list));
        gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(command_scroll),
                                       GTK_POLICY_NEVER,
                                       GTK_POLICY_AUTOMATIC);
        gtk_scrolled_window_set_max_content_height(
            GTK_SCROLLED_WINDOW(command_scroll), 220);
        gtk_scrolled_window_set_propagate_natural_height(
            GTK_SCROLLED_WINDOW(command_scroll), TRUE);

        self->command_revealer = gtk_revealer_new();
        gtk_revealer_set_transition_type(
            GTK_REVEALER(self->command_revealer),
            GTK_REVEALER_TRANSITION_TYPE_SLIDE_UP);
        gtk_revealer_set_child(GTK_REVEALER(self->command_revealer),
                               command_scroll);
    }

    /*
     * Every file this conversation has carried, in a grid: beside the
     * paperclip, because it is the other half of the same thing.
     */
    files = gtk_button_new_from_icon_name("folder-pictures-symbolic");
    gtk_widget_set_name(files, "clawt-conversation-files");
    gtk_widget_set_tooltip_text(files, "Files in this conversation");
    gtk_accessible_update_property(GTK_ACCESSIBLE(files),
                                   GTK_ACCESSIBLE_PROPERTY_LABEL,
                                   "Files in this conversation", -1);
    g_signal_connect(files, "clicked", G_CALLBACK(on_files_clicked), self);

    attach = gtk_button_new_from_icon_name("mail-attachment-symbolic");
    gtk_widget_set_name(attach, "clawt-attach");
    gtk_widget_set_tooltip_text(attach,
                                "Send files with this message. You can also "
                                "paste an image.");
    g_signal_connect(attach, "clicked", G_CALLBACK(on_attach_clicked), self);
    self->attach_button = attach;

    send = gtk_button_new_from_icon_name("document-send-symbolic");
    gtk_widget_set_name(send, "clawt-send");
    g_signal_connect(send, "clicked", G_CALLBACK(on_send), self);

    /*
     * Stop, beside Send rather than in the agent menu, because it is
     * about the turn happening in front of you: the menu's Stop takes
     * the agent down and needs a start afterwards, and reaching for that
     * one to end a runaway turn costs the container or VM as well.
     */
    self->stop_turn = gtk_button_new_from_icon_name(
                          "process-stop-symbolic");
    gtk_widget_set_name(self->stop_turn, "clawt-stop-turn");
    gtk_widget_add_css_class(self->stop_turn, "destructive-action");
    gtk_widget_set_tooltip_text(self->stop_turn,
                                "Stop what this agent is doing now. Kills "
                                "the CLI running the turn and everything it "
                                "started; the agent stays up.");
    gtk_accessible_update_property(GTK_ACCESSIBLE(self->stop_turn),
                                   GTK_ACCESSIBLE_PROPERTY_LABEL,
                                   "Stop this turn", -1);
    gtk_widget_set_visible(self->stop_turn, FALSE);
    g_signal_connect(self->stop_turn, "clicked", G_CALLBACK(on_stop_turn),
                     self);

    {
        GtkWidget *overlay = gtk_overlay_new();
        GtkWidget *entry_scroll = gtk_scrolled_window_new();

        gtk_scrolled_window_set_child(GTK_SCROLLED_WINDOW(entry_scroll),
                                      GTK_WIDGET(self->entry));
        gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(entry_scroll),
                                       GTK_POLICY_NEVER,
                                       GTK_POLICY_AUTOMATIC);

        /*
         * Grows with the message and then stops: a pasted essay should
         * not push the transcript off the top of the window.
         */
        gtk_scrolled_window_set_max_content_height(
            GTK_SCROLLED_WINDOW(entry_scroll), 200);
        gtk_scrolled_window_set_propagate_natural_height(
            GTK_SCROLLED_WINDOW(entry_scroll), TRUE);
        gtk_widget_add_css_class(entry_scroll, "card");
        gtk_widget_set_name(entry_scroll, "clawt-entry");
        /* Painted in remote view's tone while it is on (gtk-view.c). */
        self->view_entry_card = entry_scroll;
        gtk_widget_set_hexpand(entry_scroll, TRUE);

        gtk_overlay_set_child(GTK_OVERLAY(overlay), entry_scroll);
        gtk_overlay_add_overlay(GTK_OVERLAY(overlay), self->placeholder);

        gtk_box_append(GTK_BOX(entry_box), overlay);
    }

    gtk_widget_set_valign(files, GTK_ALIGN_END);
    gtk_widget_set_valign(attach, GTK_ALIGN_END);
    gtk_widget_set_valign(send, GTK_ALIGN_END);
    gtk_widget_set_valign(self->stop_turn, GTK_ALIGN_END);
    gtk_box_append(GTK_BOX(entry_box), clawt_gtk_view_build_controls(self));
    gtk_box_append(GTK_BOX(entry_box), files);
    gtk_box_append(GTK_BOX(entry_box), attach);
    gtk_box_append(GTK_BOX(entry_box), self->stop_turn);
    gtk_box_append(GTK_BOX(entry_box), send);
    gtk_widget_set_margin_top(entry_box, 6);
    gtk_widget_set_margin_bottom(entry_box, 12);

    /*
     * The pill that says something arrived while you were reading.
     *
     * It floats over the transcript rather than sitting in the column,
     * because it is about the transcript rather than part of it, and it
     * carries the words -- a bare arrow says "go down", which the
     * scrollbar already says.  What was missing was "something is down
     * there", and that needs saying once, not counting: a message here
     * is a whole turn, so "3" could be three lines or three screens.
     *
     * It appears only when a message has arrived while `following` is
     * false, not merely because the reader has scrolled up.  A control
     * that is always there while you read carries no information; one
     * whose appearance is the signal carries exactly the bit that is
     * missing.
     */
    {
        GtkWidget *overlay = gtk_overlay_new();
        GtkWidget *revealer = gtk_revealer_new();
        GtkWidget *pill = gtk_button_new();
        GtkWidget *content = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);

        gtk_box_append(GTK_BOX(content),
                       gtk_image_new_from_icon_name("go-bottom-symbolic"));
        gtk_box_append(GTK_BOX(content), gtk_label_new("New messages"));

        gtk_button_set_child(GTK_BUTTON(pill), content);
        gtk_widget_add_css_class(pill, "osd");
        gtk_widget_add_css_class(pill, "pill");
        gtk_widget_add_css_class(pill, "clawt-jump-pill");
        gtk_widget_set_tooltip_text(pill, "Jump to latest");
        gtk_accessible_update_property(GTK_ACCESSIBLE(pill),
                                       GTK_ACCESSIBLE_PROPERTY_LABEL,
                                       "Jump to latest", -1);
        g_signal_connect(pill, "clicked", G_CALLBACK(on_jump_to_latest),
                         self);

        gtk_revealer_set_child(GTK_REVEALER(revealer), pill);
        gtk_revealer_set_transition_type(GTK_REVEALER(revealer),
                                         GTK_REVEALER_TRANSITION_TYPE_CROSSFADE);
        gtk_revealer_set_reveal_child(GTK_REVEALER(revealer), FALSE);

        /*
         * Centred over the transcript, 12px clear of the composer.  Not
         * anchored to the end: the reader this is for is scrolled up and
         * therefore the one most likely to be holding the scrollbar.
         */
        gtk_widget_set_halign(revealer, GTK_ALIGN_CENTER);
        gtk_widget_set_valign(revealer, GTK_ALIGN_END);
        gtk_widget_set_margin_bottom(revealer, 12);
        gtk_widget_set_can_target(revealer, FALSE);

        self->jump_revealer = GTK_REVEALER(revealer);

        gtk_widget_set_vexpand(overlay, TRUE);
        gtk_overlay_set_child(GTK_OVERLAY(overlay), scroll);
        gtk_overlay_add_overlay(GTK_OVERLAY(overlay), revealer);

        self->toasts = ADW_TOAST_OVERLAY(adw_toast_overlay_new());
        adw_toast_overlay_set_child(self->toasts, overlay);
        gtk_widget_set_vexpand(GTK_WIDGET(self->toasts), TRUE);

        gtk_box_append(GTK_BOX(box), GTK_WIDGET(self->toasts));
    }

    /*
     * Which conversation is on screen, above the transcript rather than
     * on the tab: the tab says what kind of thing this page is, and this
     * says which of several the page is showing.
     */
    {
        GtkWidget *bar = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);
        GtkWidget *button = gtk_menu_button_new();

        self->conversation_menu = g_menu_new();

        gtk_menu_button_set_menu_model(
            GTK_MENU_BUTTON(button),
            G_MENU_MODEL(self->conversation_menu));
        gtk_widget_add_css_class(button, "flat");
        gtk_menu_button_set_label(GTK_MENU_BUTTON(button), "Chat");

        gtk_widget_set_margin_start(bar, 12);
        gtk_widget_set_margin_end(bar, 12);
        gtk_widget_set_margin_top(bar, 6);
        gtk_box_append(GTK_BOX(bar), button);

        self->conversation_bar = bar;
        self->conversation_button = button;

        /* Nothing to switch to until an agent has a peer conversation. */
        gtk_widget_set_visible(bar, FALSE);
        gtk_box_prepend(GTK_BOX(box), bar);
    }

    /*
     * Named sessions, under the peer switcher. Shown whenever an agent
     * is selected, including one with no peers and no sessions yet:
     * New session has to be reachable before the first one exists.
     */
    {
        GtkWidget *bar = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);
        GtkWidget *button = gtk_menu_button_new();

        self->session_menu = g_menu_new();

        gtk_menu_button_set_menu_model(GTK_MENU_BUTTON(button),
                                       G_MENU_MODEL(self->session_menu));
        gtk_widget_add_css_class(button, "flat");
        gtk_menu_button_set_label(GTK_MENU_BUTTON(button), "Sessions");
        gtk_widget_set_tooltip_text(button, "Named sessions (Ctrl+Shift+S)");

        gtk_widget_set_margin_start(bar, 12);
        gtk_widget_set_margin_end(bar, 12);
        gtk_widget_set_margin_top(bar, 6);
        gtk_box_append(GTK_BOX(bar), button);

        self->session_bar = bar;
        self->session_button = button;

        gtk_widget_set_visible(bar, FALSE);
        gtk_box_insert_child_after(GTK_BOX(box), bar, self->conversation_bar);
    }

    /*
     * The composer follows the transcript's column.
     *
     * It becomes visible the moment the transcript is clamped: a
     * full-width entry under a narrow column of text looks like a
     * rendering fault rather than a layout.  The thing you read and the
     * thing you type into should be the same column, so the same clamp
     * wraps the whole composer cluster -- the activity line, the
     * slash-command list, the staged attachments and the entry.
     */
    {
        GtkWidget *composer = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
        gtk_widget_set_name(composer, "clawt-composer");
        GtkWidget *clamp = adw_clamp_new();

        /*
         * The same measure as the transcript, from the same resolver.
         * A column somebody widened while the box they type into stayed
         * put would reproduce the misalignment this whole arrangement
         * exists to fix, and only for the people who changed it.
         */
        adw_clamp_set_maximum_size(ADW_CLAMP(clamp), clawt_gtk_chat_measure(self));
        self->composer_clamp = clamp;

        /*
         * And it stands on the same line as the words above it.
         *
         * The same clamp is not the same column: a row spends
         * CHAT_ROW_MARGIN plus CHAT_GUTTER of its 600 before a body
         * starts, and the composer spent only CHAT_ROW_MARGIN -- so the
         * entry's frame, the strongest vertical in the whole page, stood
         * CHAT_GUTTER left of every line of text and inside the one
         * column deliberately left empty.  Insetting by CHAT_BODY_INSET
         * puts it back under the text; CHAT_ROW_MARGIN on the trailing
         * edge is what a row already ends at, so both ends agree.
         *
         * This aligns the frame, not the text inside it.  GtkText keeps
         * an inset of its own, so the caret sits a little inside the
         * rail -- which is right, because a bordered control reads as a
         * box and the box's edge is the line the eye follows down.
         */
        gtk_widget_set_margin_start(composer, CHAT_BODY_INSET);
        gtk_widget_set_margin_end(composer, CHAT_ROW_MARGIN);

        gtk_box_append(GTK_BOX(composer), clawt_gtk_build_rescue(self));
        gtk_box_append(GTK_BOX(composer), self->activity_bar);
        gtk_box_append(GTK_BOX(composer), self->command_revealer);
        gtk_box_append(GTK_BOX(composer), self->attachments);
        gtk_box_append(GTK_BOX(composer), clawt_gtk_view_build_banner(self));
        gtk_box_append(GTK_BOX(composer), entry_box);

        adw_clamp_set_child(ADW_CLAMP(clamp), composer);
        gtk_box_append(GTK_BOX(box), clamp);
    }

    return box;
}
