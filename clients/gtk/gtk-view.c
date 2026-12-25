/*
 * gtk-view.c - Remote view in clawtilla-gtk
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * The eye beside the message box (docs/remote-view.org): turning it on
 * lets the agent in the selected conversation see this machine's screen
 * -- and, with Drive, act on it -- until it is turned off, the window
 * closes or the lease runs out.  Everything that decides anything is in
 * libclawt: ClawtViewHost offers and serves, the daemon judges each
 * call, clawt_view_lease_tone() and _label() say how a lease is drawn.
 * This file draws it, and draws it loudly: the entry card, the banner
 * and the eye itself all take the tone's colour, and the banner says in
 * words whether the agent is watching or can act.
 *
 * Nothing here blocks: offering, capturing and serving happen on the
 * host's workers, and the per-message context is refreshed on a timer
 * so sending never waits for it.
 */

#include "clawt-gtk.h"
#include "clawt-window-private.h"

/* How often the per-message context line is refreshed while it is on. */
#define CONTEXT_REFRESH_SECONDS (3)

/* ── Which conversation, and its lease ───────────────────────────── */

/*
 * The conversation the composer sends to, as on_send() resolves it: a
 * room, a named session's room, else the agent's own conversation.
 */
static ClawtViewLease *
current_lease(ClawtWindow *self)
{
    if (self->view_host == NULL)
        return NULL;
    if (self->selected_room_entry != NULL)
        return clawt_view_host_get_lease(self->view_host,
                                         self->selected_room_entry);
    if (self->selected_session != NULL)
        return clawt_view_host_get_lease(self->view_host,
                                         self->selected_session);
    return clawt_view_host_get_agent_lease(self->view_host,
                                           self->selected_agent);
}

static gboolean
has_conversation(ClawtWindow *self)
{
    return self->selected_room_entry != NULL ||
           self->selected_session != NULL || self->selected_agent != NULL;
}

/* ── The per-message context ─────────────────────────────────────── */

static void
on_context(GObject *source, GAsyncResult *result, gpointer data)
{
    g_autoptr(ClawtWindow) self = data;

    g_free(self->view_context_line);
    self->view_context_line = clawt_view_host_context_finish(
        CLAWT_VIEW_HOST(source), result);
}

static gboolean
on_context_tick(gpointer data)
{
    ClawtWindow *self = data;
    ClawtViewLease *lease = current_lease(self);

    if (lease != NULL && clawt_view_host_is_mine(self->view_host, lease))
        clawt_view_host_context_async(self->view_host, lease, NULL,
                                      on_context, g_object_ref(self));
    else
        g_clear_pointer(&self->view_context_line, g_free);
    return G_SOURCE_CONTINUE;
}

/*
 * Runs only while this window serves the selected conversation; a
 * timer for every window all day would poll the screen for nothing.
 */
static void
context_timer_set(ClawtWindow *self, gboolean on)
{
    if (on && self->view_context_timer == NULL) {
        self->view_context_timer = clawt_timeout_add_seconds(
            CONTEXT_REFRESH_SECONDS, on_context_tick, self);
        on_context_tick(self);
    } else if (!on && self->view_context_timer != NULL) {
        g_source_destroy(self->view_context_timer);
        g_clear_pointer(&self->view_context_timer, g_source_unref);
        g_clear_pointer(&self->view_context_line, g_free);
    }
}

gchar *
clawt_gtk_view_decorate(ClawtWindow *self, const gchar *body)
{
    ClawtViewLease *lease = current_lease(self);

    if (body == NULL)
        return NULL;
    if (lease == NULL || self->view_context_line == NULL ||
        !clawt_view_host_is_mine(self->view_host, lease))
        return g_strdup(body);
    return g_strdup_printf("%s\n\n%s", self->view_context_line, body);
}

/* ── Drawing ─────────────────────────────────────────────────────── */

static void
set_tone_class(GtkWidget *widget, ClawtViewTone tone)
{
    ClawtViewTone all[] = { CLAWT_VIEW_TONE_OFF, CLAWT_VIEW_TONE_OBSERVE,
                            CLAWT_VIEW_TONE_DRIVE };
    guint i;

    if (widget == NULL)
        return;
    for (i = 0; i < G_N_ELEMENTS(all); i++)
        gtk_widget_remove_css_class(widget, clawt_view_tone_css_class(all[i]));
    gtk_widget_add_css_class(widget, clawt_view_tone_css_class(tone));
}

void
clawt_gtk_view_sync(ClawtWindow *self)
{
    ClawtViewLease *lease;
    ClawtViewTone tone;
    g_autofree gchar *label = NULL;

    if (self->view_toggle == NULL)
        return;

    lease = current_lease(self);
    tone = clawt_view_lease_tone(lease);
    label = clawt_view_lease_label(lease);

    /* The toggle follows the lease, whoever made it; no offer fires. */
    g_signal_handler_block(self->view_toggle, self->view_toggle_handler);
    gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(self->view_toggle),
                                 lease != NULL);
    g_signal_handler_unblock(self->view_toggle, self->view_toggle_handler);

    gtk_widget_set_sensitive(self->view_toggle,
                             has_conversation(self) && self->view_host != NULL);
    gtk_widget_set_tooltip_text(
        self->view_toggle,
        lease != NULL ? label
                      : "Remote view: let this conversation's agent see your "
                        "screen until you turn it off");

    set_tone_class(self->view_toggle, tone);
    set_tone_class(self->view_entry_card, tone);
    set_tone_class(self->view_banner, tone);

    if (self->view_banner != NULL) {
        if (label != NULL)
            adw_banner_set_title(ADW_BANNER(self->view_banner), label);
        adw_banner_set_revealed(ADW_BANNER(self->view_banner), lease != NULL);
    }

    context_timer_set(self, lease != NULL &&
                            clawt_view_host_is_mine(self->view_host, lease));
}

static void
on_host_changed(ClawtViewHost *host, const gchar *room, gpointer data)
{
    clawt_gtk_view_sync(CLAWT_WINDOW(data));
}

/* ── Turning it on and off ───────────────────────────────────────── */

static void
on_offered(GObject *source, GAsyncResult *result, gpointer data)
{
    g_autoptr(ClawtWindow) self = data;
    g_autoptr(GError) error = NULL;
    g_autoptr(ClawtViewLease) lease = clawt_view_host_offer_finish(
        CLAWT_VIEW_HOST(source), result, &error);

    if (lease == NULL) {
        g_autofree gchar *message = g_strdup_printf(
            "Remote view did not turn on: %s", error->message);

        clawt_window_toast(self, message);
    }
    clawt_gtk_view_sync(self);
}

static void
on_toggled(GtkToggleButton *button, gpointer data)
{
    ClawtWindow *self = data;
    ClawtViewLease *lease = current_lease(self);

    if (self->view_host == NULL || !has_conversation(self))
        return;

    if (!gtk_toggle_button_get_active(button)) {
        clawt_view_host_withdraw(self->view_host, lease);
        return;
    }

    /*
     * The room when one is selected, else the agent's own conversation
     * (a named session is a room of its own).  Drive comes from the
     * options menu and is off unless somebody switched it on for this
     * offer -- and it is reset to off afterwards, so the next one starts
     * from watching again.
     */
    clawt_view_host_offer_async(
        self->view_host,
        self->selected_room_entry != NULL ? self->selected_room_entry
                                          : self->selected_session,
        self->selected_room_entry == NULL && self->selected_session == NULL
            ? self->selected_agent : NULL,
        self->view_drive != NULL &&
            gtk_check_button_get_active(GTK_CHECK_BUTTON(self->view_drive)),
        NULL, on_offered, g_object_ref(self));
    if (self->view_drive != NULL)
        gtk_check_button_set_active(GTK_CHECK_BUTTON(self->view_drive), FALSE);
}

static void
on_banner_off(AdwBanner *banner, gpointer data)
{
    ClawtWindow *self = data;

    clawt_view_host_withdraw(self->view_host, current_lease(self));
}

static void
on_off_everywhere(GtkButton *button, gpointer data)
{
    ClawtWindow *self = data;
    GtkWidget *popover = gtk_widget_get_ancestor(GTK_WIDGET(button),
                                                 GTK_TYPE_POPOVER);

    if (popover != NULL)
        gtk_popover_popdown(GTK_POPOVER(popover));
    if (self->view_host != NULL)
        clawt_view_host_withdraw_all(self->view_host);
}

GtkWidget *
clawt_gtk_view_build_controls(ClawtWindow *self)
{
    GtkWidget *box = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 0);
    GtkWidget *menu = gtk_menu_button_new();
    GtkWidget *popover = gtk_popover_new();
    GtkWidget *content = gtk_box_new(GTK_ORIENTATION_VERTICAL, 6);
    GtkWidget *explain;
    GtkWidget *off;

    gtk_widget_add_css_class(box, "linked");
    gtk_widget_set_valign(box, GTK_ALIGN_END);

    self->view_toggle = gtk_toggle_button_new();
    gtk_button_set_icon_name(GTK_BUTTON(self->view_toggle),
                             "view-reveal-symbolic");
    gtk_widget_set_name(self->view_toggle, "clawt-view-toggle");
    gtk_accessible_update_property(GTK_ACCESSIBLE(self->view_toggle),
                                   GTK_ACCESSIBLE_PROPERTY_LABEL,
                                   "Remote view", -1);
    self->view_toggle_handler = g_signal_connect(self->view_toggle, "toggled",
                                                 G_CALLBACK(on_toggled), self);

    gtk_widget_set_margin_start(content, 12);
    gtk_widget_set_margin_end(content, 12);
    gtk_widget_set_margin_top(content, 12);
    gtk_widget_set_margin_bottom(content, 12);

    explain = gtk_label_new(
        "Turning the eye on lets this conversation's agent see your screen "
        "until you turn it off. With Drive it can also type, click and run "
        "things here; each action can be made to ask you first with a "
        "policy rule.");
    gtk_label_set_wrap(GTK_LABEL(explain), TRUE);
    gtk_label_set_max_width_chars(GTK_LABEL(explain), 40);
    gtk_label_set_xalign(GTK_LABEL(explain), 0.0f);
    gtk_widget_add_css_class(explain, "dim-label");

    self->view_drive = gtk_check_button_new_with_label(
        "Drive: also let it act (next time it is turned on)");
    gtk_widget_set_name(self->view_drive, "clawt-view-drive");

    off = gtk_button_new_with_label("Turn remote view off everywhere");
    gtk_widget_add_css_class(off, "destructive-action");
    g_signal_connect(off, "clicked", G_CALLBACK(on_off_everywhere), self);

    gtk_box_append(GTK_BOX(content), explain);
    gtk_box_append(GTK_BOX(content), self->view_drive);
    gtk_box_append(GTK_BOX(content), off);
    gtk_popover_set_child(GTK_POPOVER(popover), content);

    gtk_menu_button_set_popover(GTK_MENU_BUTTON(menu), popover);
    gtk_menu_button_set_icon_name(GTK_MENU_BUTTON(menu), "pan-up-symbolic");
    gtk_widget_set_tooltip_text(menu, "Remote view options");

    gtk_box_append(GTK_BOX(box), self->view_toggle);
    gtk_box_append(GTK_BOX(box), menu);

    clawt_gtk_view_sync(self);
    return box;
}

GtkWidget *
clawt_gtk_view_build_banner(ClawtWindow *self)
{
    self->view_banner = clawt_gtk_banner_new("");
    gtk_widget_set_name(self->view_banner, "clawt-view-banner");
    adw_banner_set_button_label(ADW_BANNER(self->view_banner), "Turn off");
    adw_banner_set_revealed(ADW_BANNER(self->view_banner), FALSE);
    g_signal_connect(self->view_banner, "button-clicked",
                     G_CALLBACK(on_banner_off), self);
    return self->view_banner;
}

/* ── The host's life ─────────────────────────────────────────────── */

void
clawt_gtk_view_attach(ClawtWindow *self)
{
    clawt_gtk_view_detach(self);

    if (self->client == NULL)
        return;

    self->view_host = clawt_view_host_new(self->client);
    g_signal_connect(self->view_host, "changed", G_CALLBACK(on_host_changed),
                     self);
    clawt_gtk_view_sync(self);
}

void
clawt_gtk_view_detach(ClawtWindow *self)
{
    context_timer_set(self, FALSE);
    if (self->view_host != NULL) {
        g_signal_handlers_disconnect_by_data(self->view_host, self);
        g_clear_object(&self->view_host);
    }
}

/* ── Style ───────────────────────────────────────────────────────── */

gchar *
clawt_gtk_view_css(void)
{
    const gchar *observe = clawt_view_tone_color(CLAWT_VIEW_TONE_OBSERVE);
    const gchar *drive = clawt_view_tone_color(CLAWT_VIEW_TONE_DRIVE);

    /*
     * The entry card gets a thick border and a tint, the banner and the
     * eye are filled: remote view on is the loudest thing in the window
     * on purpose.  Drive is dashed as well as darker, so the two differ
     * by more than a shade.
     */
    return g_strdup_printf(
        "#clawt-entry.clawt-view-observe {"
        " border: 3px solid %s; background-color: alpha(%s, 0.10); }\n"
        "#clawt-entry.clawt-view-drive {"
        " border: 3px dashed %s; background-color: alpha(%s, 0.14); }\n"
        "#clawt-view-toggle.clawt-view-observe {"
        " background-color: %s; color: #ffffff; }\n"
        "#clawt-view-toggle.clawt-view-drive {"
        " background-color: %s; color: #ffffff; }\n"
        "#clawt-view-banner.clawt-view-observe > revealer > widget {"
        " background-color: %s; color: #ffffff; font-weight: bold; }\n"
        "#clawt-view-banner.clawt-view-drive > revealer > widget {"
        " background-color: %s; color: #ffffff; font-weight: bold; }\n",
        observe, observe, drive, drive, observe, drive, observe, drive);
}
