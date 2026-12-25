/*
 * gtk-prefs-connectors.c - Settings: connectors
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * The MCP connectors an agent can be granted, and the flows that
 * authorise one.
 *
 * One of the pages split out of clawt-window.c.  Everything it needs
 * from the window -- the instance struct, and the helpers more than one
 * page uses -- comes from clawt-window-private.h.
 */

#include "clawt-window-private.h"

/* ── Connectors ──────────────────────────────────────────────────── */

/*
 * One flow in flight: the window, and the dialog showing the code by
 * weak reference.  Authorising takes as long as a person takes -- up to
 * fifteen minutes -- and that wait used to be a synchronous request
 * iterating the window's context inside the click, during which the
 * person could press Close: the dialog was freed and the code after the
 * wait closed it again (VENTURE #628).  Both requests are asynchronous
 * now, and an answer closes the dialog only if it is still there.
 */
typedef struct {
    ClawtWindow *window;   /* reffed */
    GWeakRef     dialog;
} ConnectorFlow;

static ConnectorFlow *
connector_flow_new(ClawtWindow *window)
{
    ConnectorFlow *flow = g_new0(ConnectorFlow, 1);

    flow->window = g_object_ref(window);
    g_weak_ref_init(&flow->dialog, NULL);

    return flow;
}

static void
connector_flow_free(ConnectorFlow *flow)
{
    g_object_unref(flow->window);
    g_weak_ref_clear(&flow->dialog);
    g_free(flow);
}

G_DEFINE_AUTOPTR_CLEANUP_FUNC(ConnectorFlow, connector_flow_free)

static void
connector_flow_toast(ConnectorFlow *flow, const GError *error,
                     JsonNode *reply)
{
    g_autofree gchar *text = clawt_ipc_reply_toast_text(error, reply);

    if (text != NULL)
        clawt_window_toast(flow->window, text);
}

static void
on_connector_awaited(GObject *source, GAsyncResult *result,
                     gpointer user_data)
{
    g_autoptr(ConnectorFlow) flow = user_data;
    g_autoptr(GError) error = NULL;
    g_autoptr(JsonNode) done = NULL;
    g_autoptr(AdwDialog) dialog = NULL;

    done = clawt_client_request_finish(CLAWT_CLIENT(source), result, &error);
    connector_flow_toast(flow, error, done);
    dialog = g_weak_ref_get(&flow->dialog);

    if (dialog != NULL)
        clawt_gtk_close_dialog(dialog);

    if (done != NULL)
        clawt_window_toast(flow->window, "Connected.");

    clawt_gtk_refresh_settings_connectors(flow->window);
}

/*
 * Shows the code, then waits.
 *
 * The code is the whole of the interaction for a device flow, so it gets
 * the dialog's heading at full size rather than being a line of body
 * text: it is about to be read off this screen and typed into another
 * device, quite possibly across a room.
 */
static void
on_connector_begun(GObject *source, GAsyncResult *result, gpointer user_data)
{
    g_autoptr(ConnectorFlow) flow = user_data;
    g_autoptr(GError) error = NULL;
    g_autoptr(JsonNode) begun = NULL;
    ClawtWindow *self = flow->window;
    JsonObject *root;
    AdwAlertDialog *dialog;
    const gchar *method;
    const gchar *flow_id;
    g_autofree gchar *body = NULL;

    begun = clawt_client_request_finish(CLAWT_CLIENT(source), result, &error);
    connector_flow_toast(flow, error, begun);

    /* the sign-in is the daemon's that began it, wherever the window went */
    if (begun == NULL || self->client != CLAWT_CLIENT(source))
        return;

    root = clawt_payload_of(begun);
    method = clawt_json_string(root, "method", "");
    flow_id = clawt_json_string(root, "flow", NULL);

    if (g_strcmp0(method, "device") == 0) {
        const gchar *uri = clawt_json_string(root, "verification_uri",
                                             "the provider's page");
        const gchar *code = clawt_json_string(root, "user_code", "?");

        body = g_strdup_printf("Enter this code at\n%s", uri);
        dialog = ADW_ALERT_DIALOG(adw_alert_dialog_new(code, body));
    } else {
        const gchar *url = clawt_json_string(root, "authorize_url", NULL);
        const gchar *server = clawt_json_string(root, "auth_server", NULL);
        g_autofree gchar *where = (server != NULL)
            ? clawt_connector_sign_in_label(server) : NULL;

        /*
         * Where, before the link: a discovered server is the remote
         * server's claim, and this is what the address bar is checked
         * against.
         */
        body = g_strdup_printf("%s%sOpen this to approve:\n\n%s",
                               where != NULL ? where : "",
                               where != NULL ? ".\n\n" : "",
                               url != NULL ? url : "(no URL)");
        dialog = ADW_ALERT_DIALOG(adw_alert_dialog_new("Waiting for you",
                                                        body));

        if (url != NULL) {
            g_autoptr(GtkUriLauncher) launcher = gtk_uri_launcher_new(url);

            /*
             * Opened for them, and still shown above: a browser that
             * declines to open -- or opens somewhere they are not
             * looking -- would otherwise leave a dialog saying "approve
             * this" with nothing to approve.
             */
            gtk_uri_launcher_launch(launcher, GTK_WINDOW(self), NULL, NULL,
                                    NULL);
        }
    }

    adw_alert_dialog_add_response(dialog, "close", "Close");
    clawt_gtk_present_dialog(ADW_DIALOG(dialog), GTK_WIDGET(self));
    g_weak_ref_set(&flow->dialog, dialog);

    /*
     * Fifteen minutes, which is how long a device code is usually good
     * for. Giving up sooner would report a failure for a flow that was
     * about to succeed -- and leave the daemon holding a credential
     * nobody had been told about.
     */
    clawt_client_request_async_full(self->client, "connector.await",
                                    clawt_build_payload("flow", flow_id,
                                                        NULL),
                                    900, NULL, on_connector_awaited,
                                    g_steal_pointer(&flow));
}

static void
connector_run_flow(ClawtWindow *self, const gchar *name)
{
    if (self->client == NULL) {
        clawt_window_toast(self, "Not connected to the daemon");
        return;
    }

    clawt_client_request_async(self->client, "connector.begin",
                               clawt_build_payload("name", name, NULL), NULL,
                               on_connector_begun, connector_flow_new(self));
}

typedef struct {
    ClawtWindow *window;
    gchar       *name;
    AdwDialog   *dialog;
    GtkWidget   *entry;
} ConnectorAction;

static void
connector_action_free(gpointer data, GClosure *closure)
{
    ConnectorAction *action = data;

    g_free(action->name);
    g_free(action);
}

static void
on_connector_connect(GtkButton *button, gpointer user_data)
{
    ConnectorAction *action = user_data;

    clawt_gtk_close_dialog(action->dialog);
    connector_run_flow(action->window, action->name);
}

/* The same flow as Authorize again; the daemon decides where it signs in. */
static void
on_connector_sign_in(GtkButton *button, gpointer user_data)
{
    ConnectorAction *action = user_data;

    clawt_gtk_close_dialog(action->dialog);
    connector_run_flow(action->window, action->name);
}

static void
on_connector_key_entered(AdwAlertDialog *dialog, const gchar *response,
                         gpointer user_data)
{
    ConnectorAction *action = user_data;
    g_autoptr(JsonNode) reply = NULL;
    const gchar *key;

    if (g_strcmp0(response, "save") != 0)
        return;

    key = gtk_editable_get_text(GTK_EDITABLE(action->entry));

    if (key == NULL || *key == '\0')
        return;

    reply = clawt_window_request(action->window, "connector.key",
                                 clawt_build_payload("name", action->name,
                                                      "key", key, NULL));

    /*
     * Cleared whether or not it was accepted.  A rejected token is still
     * a live one, and leaving it in a widget puts it in the accessibility
     * tree and in whatever the toolkit last rendered.
     */
    gtk_editable_set_text(GTK_EDITABLE(action->entry), "");

    if (reply != NULL)
        clawt_window_toast(action->window, "Token stored.");

    clawt_gtk_refresh_settings_connectors(action->window);
}

static void
on_connector_key(GtkButton *button, gpointer user_data)
{
    ConnectorAction *from = user_data;
    ConnectorAction *action = g_new0(ConnectorAction, 1);
    AdwAlertDialog *ask;
    GtkWidget *entry;

    /* The question's own: the button's goes with the dialog it is on. */
    action->window = from->window;
    action->name = g_strdup(from->name);

    clawt_gtk_close_dialog(from->dialog);

    ask = ADW_ALERT_DIALOG(adw_alert_dialog_new(
        "Paste a token",
        "A personal access token works as well as an authorization, and "
        "needs no application registered with the provider. It is stored "
        "0600 and never reaches the agent."));

    entry = gtk_password_entry_new();
    gtk_password_entry_set_show_peek_icon(GTK_PASSWORD_ENTRY(entry), TRUE);
    adw_alert_dialog_set_extra_child(ask, entry);

    adw_alert_dialog_add_response(ask, "cancel", "Cancel");
    adw_alert_dialog_add_response(ask, "save", "Store");
    adw_alert_dialog_set_response_appearance(ask, "save",
                                             ADW_RESPONSE_SUGGESTED);

    action->entry = entry;

    g_signal_connect_data(ask, "response",
                          G_CALLBACK(on_connector_key_entered), action,
                          connector_action_free, 0);

    clawt_gtk_present_dialog(ADW_DIALOG(ask), GTK_WIDGET(action->window));
}

static void
on_connector_refresh(GtkButton *button, gpointer user_data)
{
    ConnectorAction *action = user_data;
    g_autoptr(JsonNode) reply = NULL;

    clawt_gtk_close_dialog(action->dialog);

    reply = clawt_window_request(action->window, "connector.refresh",
                                 clawt_build_payload("name", action->name,
                                                      NULL));

    if (reply != NULL)
        clawt_window_toast(action->window, "Renewed.");

    clawt_gtk_refresh_settings_connectors(action->window);
}

static void
on_connector_revoke(GtkButton *button, gpointer user_data)
{
    ConnectorAction *action = user_data;
    g_autoptr(JsonNode) reply = NULL;

    clawt_gtk_close_dialog(action->dialog);

    reply = clawt_window_request(action->window, "connector.revoke",
                                 clawt_build_payload("name", action->name,
                                                      NULL));

    if (reply != NULL) {
        JsonObject *root = json_node_get_object(reply);

        /*
         * Says which of the two things happened.  Somebody who believes
         * a token is dead and finds it working months later has been
         * misled by this message, and the remaining step is on a page
         * only they can reach.
         */
        if (json_object_get_boolean_member_with_default(root, "told_provider",
                                                         FALSE))
            clawt_window_toast(action->window,
                               "Revoked, and the provider was told.");
        else
            clawt_window_toast(action->window,
                               "Forgotten here -- withdraw it in the "
                               "provider's settings to finish.");
    }

    clawt_gtk_refresh_settings_connectors(action->window);
}

static void
on_connector_remove(GtkButton *button, gpointer user_data)
{
    ConnectorAction *action = user_data;
    g_autoptr(JsonNode) revoked = NULL;
    g_autoptr(JsonNode) reply = NULL;

    clawt_gtk_close_dialog(action->dialog);

    /*
     * The credential first. Removing the integration and leaving the
     * token behind would strand a live credential under a name nothing
     * refers to any more.
     */
    revoked = clawt_window_request(action->window, "connector.revoke",
                                   clawt_build_payload("name", action->name,
                                                        NULL));

    reply = clawt_window_request(action->window, "integration.remove",
                                 clawt_build_payload("name", action->name,
                                                      NULL));

    if (reply != NULL)
        clawt_window_toast(action->window, "Removed.");

    clawt_gtk_refresh_settings_connectors(action->window);
}

typedef struct {
    ClawtWindow *window;
    gchar       *name;
} DirectoryChoice;

static void
directory_choice_free(gpointer data, GClosure *closure)
{
    DirectoryChoice *choice = data;

    g_free(choice->name);
    g_free(choice);
}

/*
 * Saved the moment it changes, through the same integration.update every
 * other connector field goes through.  It reaches an agent the next time
 * its relay starts, which is the next time its CLI starts a session.
 */
static void
on_directory_chosen(AdwComboRow *row, GParamSpec *pspec, gpointer user_data)
{
    DirectoryChoice *choice = user_data;
    g_autoptr(JsonNode) reply = NULL;
    guint selected = adw_combo_row_get_selected(row);

    if (selected >= clawt_tool_directory_mode_count())
        return;

    reply = clawt_window_request(
        choice->window, "integration.update",
        clawt_build_payload("name", choice->name,
                            "directory",
                            clawt_tool_directory_mode_nth_nick(selected),
                            NULL));

    if (reply != NULL)
        clawt_gtk_refresh_settings_connectors(choice->window);
}

/*
 * "Present as a directory: Auto / Always / Never", walked from the
 * library's enumeration so a mode added there is offered here at once.
 */
static GtkWidget *
build_directory_choice(ClawtWindow *self, AdwDialog *dialog,
                       const gchar *name, const gchar *current)
{
    GtkWidget *list = gtk_list_box_new();
    GtkWidget *row = clawt_gtk_combo_row_new();
    GtkStringList *labels = gtk_string_list_new(NULL);
    DirectoryChoice *choice = g_new0(DirectoryChoice, 1);
    guint selected = 0;
    guint i;

    for (i = 0; i < clawt_tool_directory_mode_count(); i++) {
        gtk_string_list_append(labels, clawt_tool_directory_mode_nth_label(i));

        if (g_strcmp0(current, clawt_tool_directory_mode_nth_nick(i)) == 0)
            selected = i;
    }

    gtk_list_box_set_selection_mode(GTK_LIST_BOX(list), GTK_SELECTION_NONE);
    gtk_widget_add_css_class(list, "boxed-list");

    adw_preferences_row_set_title(ADW_PREFERENCES_ROW(row),
                                  "Present as a directory");
    adw_action_row_set_subtitle(
        ADW_ACTION_ROW(row),
        "Three tools that search, describe and run the rest, instead of "
        "every tool in every prompt");
    adw_combo_row_set_model(ADW_COMBO_ROW(row), G_LIST_MODEL(labels));
    g_object_unref(labels);
    adw_combo_row_set_selected(ADW_COMBO_ROW(row), selected);

    choice->window = self;
    choice->name = g_strdup(name);
    g_signal_connect_data(row, "notify::selected",
                          G_CALLBACK(on_directory_chosen), choice,
                          directory_choice_free, 0);

    gtk_list_box_append(GTK_LIST_BOX(list), row);
    (void)dialog;

    return list;
}

typedef struct {
    ClawtWindow *window;
    gchar       *name;
    gboolean     syncing;
} BudgetChoice;

static void
budget_choice_free(gpointer data, GClosure *closure)
{
    BudgetChoice *choice = data;

    g_free(choice->name);
    g_free(choice);
    (void)closure;
}

/*
 * The connector's own budget, saved as it changes.  -1 hands the
 * decision back to the fleet's connectors.max_result_bytes, 0 turns the
 * budget off for this connector, anything else is bytes (the daemon
 * reads below 1024 as 1024).  Sent as a JSON integer: a value the daemon
 * cannot read is refused, never taken as 0.
 */
static void
on_budget_changed(AdwSpinRow *row, GParamSpec *pspec, gpointer user_data)
{
    BudgetChoice *choice = user_data;
    g_autoptr(JsonNode) reply = NULL;
    g_autoptr(JsonBuilder) builder = NULL;

    if (choice->syncing)
        return;

    builder = json_builder_new();
    json_builder_begin_object(builder);
    json_builder_set_member_name(builder, "name");
    json_builder_add_string_value(builder, choice->name);
    json_builder_set_member_name(builder, "max_result_bytes");
    json_builder_add_int_value(builder,
                               (gint64)adw_spin_row_get_value(row));
    json_builder_end_object(builder);

    reply = clawt_window_request(choice->window, "integration.update",
                                 json_builder_get_root(builder));

    if (reply != NULL)
        clawt_gtk_refresh_settings_connectors(choice->window);

    (void)pspec;
}

/*
 * "Largest result shown": the connector's own max_result_bytes, with
 * what it currently resolves to in the subtitle -- the library's label,
 * so all three clients say the same thing about the same number.
 */
static GtkWidget *
build_budget_field(ClawtWindow *self, const gchar *name, gint64 own,
                   gint64 effective)
{
    GtkWidget *list = gtk_list_box_new();
    GtkWidget *row = adw_spin_row_new_with_range(-1, 64.0 * 1024 * 1024,
                                                 1024);
    BudgetChoice *choice = g_new0(BudgetChoice, 1);
    g_autofree gchar *label = clawt_mcp_result_budget_label(effective);
    g_autofree gchar *subtitle = g_strdup_printf(
        "Now %s. A tool result past this is trimmed, announced at both "
        "ends, and kept whole for the agent to query. -1 uses the fleet's "
        "budget, 0 turns it off.", label);

    gtk_list_box_set_selection_mode(GTK_LIST_BOX(list), GTK_SELECTION_NONE);
    gtk_widget_add_css_class(list, "boxed-list");

    adw_preferences_row_set_use_markup(ADW_PREFERENCES_ROW(row), FALSE);
    adw_preferences_row_set_title(ADW_PREFERENCES_ROW(row),
                                  "Largest result shown (bytes)");
    adw_action_row_set_subtitle(ADW_ACTION_ROW(row), subtitle);

    choice->window = self;
    choice->name = g_strdup(name);
    choice->syncing = TRUE;
    adw_spin_row_set_value(ADW_SPIN_ROW(row), (gdouble)own);
    choice->syncing = FALSE;

    g_signal_connect_data(row, "notify::value",
                          G_CALLBACK(on_budget_changed), choice,
                          budget_choice_free, 0);

    gtk_list_box_append(GTK_LIST_BOX(list), row);

    return list;
}

static void
on_apps_switched(AdwSwitchRow *row, GParamSpec *pspec, gpointer user_data)
{
    DirectoryChoice *choice = user_data;
    g_autoptr(JsonNode) reply = NULL;

    reply = clawt_window_request(
        choice->window, "integration.update",
        clawt_build_payload("name", choice->name,
                            "show_apps",
                            adw_switch_row_get_active(row) ? "true" : "false",
                            NULL));

    if (reply != NULL)
        clawt_gtk_refresh_settings_connectors(choice->window);

    (void)pspec;
}

/*
 * "Show its apps in chat": the integration's show_apps.  This client
 * cannot draw an app's HTML, so the subtitle says where it goes -- a
 * link to the web client's sandboxed view of it.
 */
static GtkWidget *
build_apps_switch(ClawtWindow *self, const gchar *name, gboolean active)
{
    GtkWidget *list = gtk_list_box_new();
    GtkWidget *row = adw_switch_row_new();
    DirectoryChoice *choice = g_new0(DirectoryChoice, 1);

    gtk_list_box_set_selection_mode(GTK_LIST_BOX(list), GTK_SELECTION_NONE);
    gtk_widget_add_css_class(list, "boxed-list");

    adw_preferences_row_set_title(ADW_PREFERENCES_ROW(row),
                                  "Show its apps in chat");
    adw_action_row_set_subtitle(
        ADW_ACTION_ROW(row),
        "When a tool ships an interactive view, it appears in the "
        "conversation. The view is the server's own code, run in your "
        "browser in a sandbox, and may tell the server what it is shown; "
        "this window links to it in the web client.");
    adw_switch_row_set_active(ADW_SWITCH_ROW(row), active);

    choice->window = self;
    choice->name = g_strdup(name);
    g_signal_connect_data(row, "notify::active",
                          G_CALLBACK(on_apps_switched), choice,
                          directory_choice_free, 0);

    gtk_list_box_append(GTK_LIST_BOX(list), row);

    return list;
}

/*
 * Plain buttons in a box rather than a list.
 *
 * A GtkListBox selects a row when it takes focus and a popover takes
 * focus as it opens, so a menu built from ::row-selected runs its first
 * entry before anybody has chosen anything -- and the first entry here
 * would be Revoke.
 */
static void
on_connector_activated(GtkListBox *list, GtkListBoxRow *row,
                       gpointer user_data)
{
    ClawtWindow *self = user_data;
    const gchar *name = g_object_get_data(G_OBJECT(row), "clawt-connector");
    const gchar *provider = g_object_get_data(G_OBJECT(row),
                                              "clawt-connector-provider");
    const gchar *server = g_object_get_data(G_OBJECT(row),
                                            "clawt-connector-auth-server");
    gboolean sign_in = GPOINTER_TO_INT(g_object_get_data(
        G_OBJECT(row), "clawt-connector-sign-in"));
    AdwDialog *dialog;
    GtkWidget *toolbar;
    GtkWidget *box;
    GtkWidget *button;
    ConnectorAction *action;
    struct {
        const gchar *label;
        const gchar *css;
        GCallback    handler;
    } actions[] = {
        { "Authorize again", NULL,      G_CALLBACK(on_connector_connect) },
        { "Paste a token",   NULL,      G_CALLBACK(on_connector_key) },
        { "Renew now",       NULL,      G_CALLBACK(on_connector_refresh) },
        { "Revoke",          "destructive-action",
          G_CALLBACK(on_connector_revoke) },
        { "Remove",          "destructive-action",
          G_CALLBACK(on_connector_remove) }
    };
    gsize i;

    if (name == NULL)
        return;

    dialog = adw_dialog_new();
    adw_dialog_set_title(dialog, name);
    adw_dialog_set_content_width(dialog, 380);

    toolbar = adw_toolbar_view_new();
    adw_toolbar_view_add_top_bar(ADW_TOOLBAR_VIEW(toolbar),
                                 adw_header_bar_new());

    box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 12);
    gtk_widget_set_margin_top(box, 18);
    gtk_widget_set_margin_bottom(box, 18);
    gtk_widget_set_margin_start(box, 18);
    gtk_widget_set_margin_end(box, 18);

    if (provider != NULL) {
        GtkWidget *label = gtk_label_new(provider);

        gtk_widget_add_css_class(label, "dim-label");
        gtk_box_append(GTK_BOX(box), label);
    }

    /*
     * First when discovery found a server or the server refused the
     * agent: the one action this row is asking for, named with where it
     * happens.
     */
    if (sign_in) {
        g_autofree gchar *label = clawt_connector_sign_in_label(server);

        action = g_new0(ConnectorAction, 1);
        action->window = self;
        action->name = g_strdup(name);
        action->dialog = dialog;

        button = gtk_button_new_with_label(label);
        gtk_widget_add_css_class(button, "suggested-action");
        g_signal_connect_data(button, "clicked",
                              G_CALLBACK(on_connector_sign_in), action,
                              connector_action_free, 0);
        gtk_box_append(GTK_BOX(box), button);
    }
    gtk_box_append(GTK_BOX(box),
                   build_directory_choice(self, dialog, name,
                                          g_object_get_data(
                                              G_OBJECT(row),
                                              "clawt-connector-directory")));
    gtk_box_append(GTK_BOX(box),
                   build_budget_field(
                       self, name,
                       GPOINTER_TO_INT(g_object_get_data(
                           G_OBJECT(row), "clawt-connector-max-result")),
                       GPOINTER_TO_INT(g_object_get_data(
                           G_OBJECT(row),
                           "clawt-connector-effective-max-result"))));
    gtk_box_append(GTK_BOX(box),
                   build_apps_switch(
                       self, name,
                       GPOINTER_TO_INT(g_object_get_data(
                           G_OBJECT(row), "clawt-connector-show-apps"))));

    for (i = 0; i < G_N_ELEMENTS(actions); i++) {
        action = g_new0(ConnectorAction, 1);
        action->window = self;
        action->name = g_strdup(name);
        action->dialog = dialog;

        button = gtk_button_new_with_label(actions[i].label);

        if (actions[i].css != NULL)
            gtk_widget_add_css_class(button, actions[i].css);

        g_signal_connect_data(button, "clicked", actions[i].handler, action,
                              connector_action_free, 0);
        gtk_box_append(GTK_BOX(box), button);
    }

    adw_toolbar_view_set_content(ADW_TOOLBAR_VIEW(toolbar), box);
    adw_dialog_set_child(dialog, toolbar);
    clawt_gtk_present_dialog(dialog, GTK_WIDGET(self));
}

/*
 * The registry is imported by id, not by name -- an entry the daemon
 * added since the last time this page opened is invisible until the
 * catalogue is asked for again, which "Add a connector" does on its own
 * every time it opens.  So this button's only job is to say what
 * happened, in a fleet's own words: how many, or why not (most often
 * that connectors.registry_enabled is still off).
 */
static void
on_registry_refresh(GtkButton *button, gpointer user_data)
{
    ClawtWindow *self = user_data;
    g_autoptr(JsonNode) reply = NULL;

    reply = clawt_window_request(self, "connector.registry_refresh", NULL);

    if (reply != NULL) {
        gint64 imported = json_object_get_int_member_with_default(
            json_node_get_object(reply), "imported", 0);
        g_autofree gchar *message = g_strdup_printf(
            "Imported %" G_GINT64_FORMAT " connector%s from the registry.",
            imported, imported == 1 ? "" : "s");

        clawt_window_toast(self, message);
    }

    (void)button;
}

/* Fills the threshold rows without that counting as an edit. */
static void
sync_directory_thresholds(ClawtWindow *self, gint64 min_tools,
                          gint64 min_chars, gint64 max_result_bytes)
{
    if (self->settings_directory_min_tools == NULL)
        return;

    self->settings_directory_syncing = TRUE;

    if (self->settings_max_result_bytes != NULL)
        adw_spin_row_set_value(ADW_SPIN_ROW(self->settings_max_result_bytes),
                               (gdouble)max_result_bytes);

    adw_spin_row_set_value(ADW_SPIN_ROW(self->settings_directory_min_tools),
                           (gdouble)min_tools);
    adw_spin_row_set_value(ADW_SPIN_ROW(self->settings_directory_min_chars),
                           (gdouble)min_chars);
    self->settings_directory_syncing = FALSE;
}

/*
 * connectors.directory_min_tools and _min_chars, written through
 * connector.settings, which checks both before saving either.
 */
static void
on_directory_threshold_changed(AdwSpinRow *row, GParamSpec *pspec,
                               gpointer user_data)
{
    ClawtWindow *self = user_data;
    g_autoptr(JsonNode) reply = NULL;
    g_autoptr(JsonBuilder) builder = NULL;

    if (self->settings_directory_syncing)
        return;

    builder = json_builder_new();
    json_builder_begin_object(builder);
    json_builder_set_member_name(builder, "directory_min_tools");
    json_builder_add_int_value(
        builder, (gint64)adw_spin_row_get_value(
                     ADW_SPIN_ROW(self->settings_directory_min_tools)));
    json_builder_set_member_name(builder, "directory_min_chars");
    json_builder_add_int_value(
        builder, (gint64)adw_spin_row_get_value(
                     ADW_SPIN_ROW(self->settings_directory_min_chars)));

    if (self->settings_max_result_bytes != NULL) {
        json_builder_set_member_name(builder, "max_result_bytes");
        json_builder_add_int_value(
            builder, (gint64)adw_spin_row_get_value(
                         ADW_SPIN_ROW(self->settings_max_result_bytes)));
    }

    json_builder_end_object(builder);

    reply = clawt_window_request(self, "connector.settings",
                                 json_builder_get_root(builder));

    if (reply != NULL)
        clawt_gtk_refresh_settings_connectors(self);

    (void)row;
}

/* ── The integration broker ──────────────────────────────────────── */

/*
 * Start, stop and restart answer at once with the new status -- the work
 * is the daemon's, in the background -- so the row redraws from the
 * reply and again from each broker.changed as the broker moves.
 */
static void
on_broker_action(GtkButton *button, gpointer user_data)
{
    ClawtWindow *self = user_data;
    const gchar *kind = g_object_get_data(G_OBJECT(button), "broker-kind");
    g_autoptr(JsonNode) reply = NULL;

    if (kind == NULL)
        return;

    reply = clawt_window_request(self, kind, NULL);
    clawt_gtk_refresh_settings_connectors(self);
}

static void
on_broker_dashboard(GtkButton *button, gpointer user_data)
{
    ClawtWindow *self = user_data;
    const gchar *url = g_object_get_data(G_OBJECT(button), "dashboard_url");
    g_autoptr(GtkUriLauncher) launcher = NULL;

    if (url == NULL)
        return;

    launcher = gtk_uri_launcher_new(url);
    gtk_uri_launcher_launch(launcher, GTK_WINDOW(self), NULL, NULL, NULL);
}

/*
 * Tailscale Serve on or off.  The daemon writes broker.serve, sets up
 * tailscaled and answers once it has, so the redraw that follows says
 * where it is served or why it is not -- the same whether this window
 * runs on the daemon's machine or on a laptop across the tailnet.
 */
static void
on_broker_serve_switched(GObject *row, GParamSpec *pspec, gpointer user_data)
{
    ClawtWindow *self = user_data;
    g_autoptr(JsonNode) reply = NULL;
    JsonObject *object;
    JsonNode *payload;

    if (self->settings_broker_serve_updating)
        return;

    object = json_object_new();
    json_object_set_boolean_member(
        object, "enabled", adw_switch_row_get_active(ADW_SWITCH_ROW(row)));
    payload = json_node_new(JSON_NODE_OBJECT);
    json_node_take_object(payload, object);
    reply = clawt_window_request(self, "broker.serve", payload);
    clawt_gtk_refresh_settings_connectors(self);
}

static GtkWidget *
broker_button(ClawtWindow *self, const gchar *icon, const gchar *tooltip,
              const gchar *kind)
{
    GtkWidget *button = gtk_button_new_from_icon_name(icon);

    gtk_widget_set_tooltip_text(button, tooltip);
    gtk_widget_set_valign(button, GTK_ALIGN_CENTER);
    gtk_widget_add_css_class(button, "flat");

    if (kind != NULL) {
        g_object_set_data(G_OBJECT(button), "broker-kind", (gpointer)kind);
        g_signal_connect(button, "clicked", G_CALLBACK(on_broker_action),
                         self);
    } else {
        g_signal_connect(button, "clicked", G_CALLBACK(on_broker_dashboard),
                         self);
    }

    return button;
}

/*
 * The row: which broker and the library's word for its state, then what
 * it is doing or why it failed, then where its dashboard is.  The buttons
 * offered are the ones that can do something now.
 */
static void
refresh_broker_row(ClawtWindow *self)
{
    g_autoptr(JsonNode) reply = NULL;
    g_autofree gchar *title = NULL;
    g_autofree gchar *subtitle = NULL;
    JsonObject *status;
    const gchar *nick;
    const gchar *detail;
    const gchar *url;
    gint state = (gint)CLAWT_BROKER_STATE_DISABLED;
    gboolean enabled;

    if (self->settings_broker_row == NULL)
        return;

    reply = clawt_window_request(self, "broker.status", NULL);

    if (reply == NULL || !JSON_NODE_HOLDS_OBJECT(reply))
        return;

    status = json_node_get_object(reply);
    enabled = json_object_get_boolean_member_with_default(status, "enabled",
                                                          FALSE);
    nick = json_object_get_string_member_with_default(status, "state", NULL);
    detail = json_object_get_string_member_with_default(status, "detail",
                                                        NULL);
    url = clawt_broker_status_open_url(status);

    if (nick != NULL)
        clawt_enum_from_nick(CLAWT_TYPE_BROKER_STATE, nick, &state);

    title = g_strdup_printf(
        "%s — %s",
        json_object_get_string_member_with_default(status, "label",
                                                   "Integration broker"),
        clawt_broker_state_label((ClawtBrokerState)state));

    if (!enabled)
        subtitle = g_strdup("Off. Set broker.enabled to run it; clawtilla "
                            "then pulls its image and starts it with the "
                            "daemon.");
    else if (json_object_has_member(status, "refusal"))
        subtitle = g_strdup(json_object_get_string_member(status,
                                                          "refusal"));
    else if (detail != NULL)
        subtitle = g_strdup_printf("%s\nDashboard: %s", detail,
                                   url != NULL ? url : "?");
    else
        subtitle = g_strdup_printf("Dashboard: %s", url != NULL ? url : "?");

    adw_preferences_row_set_title(ADW_PREFERENCES_ROW(self->settings_broker_row),
                                  title);
    adw_action_row_set_subtitle(ADW_ACTION_ROW(self->settings_broker_row),
                                subtitle);

    g_object_set_data_full(G_OBJECT(self->settings_broker_dashboard),
                           "dashboard_url", g_strdup(url), g_free);
    gtk_widget_set_sensitive(self->settings_broker_dashboard,
                             state == CLAWT_BROKER_STATE_RUNNING);
    gtk_widget_set_sensitive(self->settings_broker_start,
                             enabled &&
                             (state == CLAWT_BROKER_STATE_STOPPED ||
                              state == CLAWT_BROKER_STATE_ERROR));
    gtk_widget_set_sensitive(self->settings_broker_stop,
                             state == CLAWT_BROKER_STATE_STARTING ||
                             state == CLAWT_BROKER_STATE_RUNNING ||
                             state == CLAWT_BROKER_STATE_ERROR);
    gtk_widget_set_sensitive(self->settings_broker_restart,
                             enabled &&
                             (state == CLAWT_BROKER_STATE_RUNNING ||
                              state == CLAWT_BROKER_STATE_ERROR));

    if (self->settings_broker_serve != NULL) {
        g_autofree gchar *caption = clawt_broker_serve_caption(status);
        JsonObject *serve = json_object_has_member(status, "serve")
            ? json_object_get_object_member(status, "serve") : NULL;

        self->settings_broker_serve_updating = TRUE;
        adw_switch_row_set_active(
            ADW_SWITCH_ROW(self->settings_broker_serve),
            serve != NULL &&
            json_object_get_boolean_member_with_default(serve, "enabled",
                                                        FALSE));
        self->settings_broker_serve_updating = FALSE;
        adw_action_row_set_subtitle(ADW_ACTION_ROW(self->settings_broker_serve),
                                    caption);
        gtk_widget_set_sensitive(self->settings_broker_serve, enabled);
    }
}

/* ── The fleet's mail server and agents' inboxes ──────────────────── */

/*
 * The row: Stalwart, the mode, the library's word for the state; then
 * what it is doing, where it answers and which domain it serves.  The
 * buttons are for a managed server only -- an external one is somebody
 * else's to start.
 */
static void
refresh_mailserver_row(ClawtWindow *self)
{
    g_autoptr(JsonNode) reply = NULL;
    g_autofree gchar *title = NULL;
    g_autoptr(GString) subtitle = g_string_new(NULL);
    JsonObject *status;
    const gchar *mode;
    const gchar *nick;
    gint state = (gint)CLAWT_BROKER_STATE_DISABLED;
    gboolean managed;

    if (self->settings_mailserver_row == NULL)
        return;

    reply = clawt_window_request(self, "mailserver.status", NULL);
    if (reply == NULL || !JSON_NODE_HOLDS_OBJECT(reply))
        return;

    status = json_node_get_object(reply);
    mode = json_object_get_string_member_with_default(status, "mode", "off");
    nick = json_object_get_string_member_with_default(status, "state", NULL);
    managed = g_strcmp0(mode, "managed") == 0;
    if (managed && nick != NULL)
        clawt_enum_from_nick(CLAWT_TYPE_BROKER_STATE, nick, &state);

    title = g_strdup_printf("Stalwart (%s) — %s", mode,
        managed ? clawt_broker_state_label((ClawtBrokerState)state)
                : json_object_get_string_member_with_default(status, "label",
                                                             "Off"));

    if (g_strcmp0(mode, "off") == 0)
        g_string_append(subtitle, "Off. Set mailserver.mode to managed (clawtilla "
                        "runs Stalwart in podman) or external, for stalwart "
                        "inboxes.");
    else {
        const gchar *detail = json_object_get_string_member_with_default(
            status, "detail", NULL);
        const gchar *note = json_object_get_string_member_with_default(
            status, "note", NULL);
        const gchar *url = json_object_get_string_member_with_default(
            status, "url", NULL);
        const gchar *domain = json_object_get_string_member_with_default(
            status, "domain", "");

        if (detail != NULL)
            g_string_append_printf(subtitle, "%s\n", detail);
        if (note != NULL)
            g_string_append_printf(subtitle, "%s\n", note);
        g_string_append_printf(subtitle, "JMAP: %s — domain: %s",
                               url != NULL ? url : "?",
                               *domain != '\0' ? domain : "not set");
    }

    adw_preferences_row_set_title(ADW_PREFERENCES_ROW(self->settings_mailserver_row),
                                  title);
    adw_action_row_set_subtitle(ADW_ACTION_ROW(self->settings_mailserver_row),
                                subtitle->str);

    gtk_widget_set_sensitive(self->settings_mailserver_start,
                             managed && (state == CLAWT_BROKER_STATE_STOPPED ||
                                         state == CLAWT_BROKER_STATE_ERROR));
    gtk_widget_set_sensitive(self->settings_mailserver_stop,
                             managed && (state == CLAWT_BROKER_STATE_STARTING ||
                                         state == CLAWT_BROKER_STATE_RUNNING ||
                                         state == CLAWT_BROKER_STATE_ERROR));
    gtk_widget_set_sensitive(self->settings_mailserver_restart,
                             managed && (state == CLAWT_BROKER_STATE_RUNNING ||
                                         state == CLAWT_BROKER_STATE_ERROR));
}

/* Check now: a poll; the answer arrives as inbox.* events. */
static void
on_inbox_check(GtkButton *button, gpointer user_data)
{
    ClawtWindow *self = user_data;
    g_autoptr(JsonBuilder) builder = json_builder_new();
    g_autoptr(JsonNode) reply = NULL;

    json_builder_begin_object(builder);
    json_builder_set_member_name(builder, "agent");
    json_builder_add_string_value(builder,
        g_object_get_data(G_OBJECT(button), "inbox-agent"));
    json_builder_set_member_name(builder, "label");
    json_builder_add_string_value(builder,
        g_object_get_data(G_OBJECT(button), "inbox-label"));
    json_builder_end_object(builder);

    reply = clawt_window_request(self, "inbox.check",
                                 json_builder_get_root(builder));
}

/* Every agent's inboxes: address, how mail wakes it, whether it is live. */
static void
refresh_inboxes(ClawtWindow *self)
{
    g_autoptr(JsonNode) reply = NULL;
    JsonArray *rows;
    guint i;

    if (self->settings_inboxes == NULL)
        return;

    clawt_gtk_clear_list(GTK_LIST_BOX(self->settings_inboxes));
    reply = clawt_window_request(self, "inbox.list", NULL);
    rows = reply != NULL && JSON_NODE_HOLDS_OBJECT(reply)
        ? json_object_get_array_member(json_node_get_object(reply), "inboxes")
        : NULL;

    if (rows == NULL || json_array_get_length(rows) == 0) {
        GtkWidget *row = adw_action_row_new();

        adw_preferences_row_set_title(ADW_PREFERENCES_ROW(row), "No inboxes");
        adw_preferences_row_set_use_markup(ADW_PREFERENCES_ROW(row), FALSE);
        adw_action_row_set_subtitle(ADW_ACTION_ROW(row),
            "Add an agentmail or stalwart integration, then `clawtilla inbox "
            "provision <agent> <integration>`");
        gtk_widget_set_sensitive(row, FALSE);
        gtk_list_box_append(GTK_LIST_BOX(self->settings_inboxes), row);
        return;
    }

    for (i = 0; i < json_array_get_length(rows); i++) {
        JsonObject *one = json_array_get_object_element(rows, i);
        GtkWidget *row = adw_action_row_new();
        GtkWidget *check = gtk_button_new_from_icon_name("mail-send-receive-symbolic");
        const gchar *wake = json_object_get_string_member_with_default(one, "wake",
                                                                       "off");
        const gchar *address = json_object_get_string_member_with_default(
            one, "address", "");
        JsonNode *problem = json_object_get_member(one, "error");
        g_autofree gchar *title = g_strdup_printf("%s · %s",
            json_object_get_string_member_with_default(one, "agent", "?"),
            json_object_get_string_member_with_default(one, "label", "?"));
        g_autofree gchar *how = g_strcmp0(wake, "delayed") == 0
            ? g_strdup_printf("wakes after %" G_GINT64_FORMAT " min unread",
                              json_object_get_int_member_with_default(
                                  one, "wake_delay_minutes", 10))
            : g_strdup(g_strcmp0(wake, "immediate") == 0 ? "wakes at once"
                                                         : "never wakes");
        g_autofree gchar *subtitle = g_strdup_printf("%s (%s) — %s%s%s%s",
            *address != '\0' ? address : "not provisioned",
            json_object_get_string_member_with_default(one, "service", "?"),
            how,
            json_object_get_boolean_member_with_default(one, "streaming", FALSE)
            ? ", live" : "",
            problem != NULL && !json_node_is_null(problem) ? "\n" : "",
            problem != NULL && !json_node_is_null(problem)
            ? json_node_get_string(problem) : "");

        /* an address or a server's words, never markup */
        adw_preferences_row_set_use_markup(ADW_PREFERENCES_ROW(row), FALSE);
        adw_preferences_row_set_title(ADW_PREFERENCES_ROW(row), title);
        adw_action_row_set_subtitle(ADW_ACTION_ROW(row), subtitle);
        adw_action_row_set_subtitle_lines(ADW_ACTION_ROW(row), 3);

        gtk_widget_set_tooltip_text(check, "Check for new mail now");
        gtk_widget_set_valign(check, GTK_ALIGN_CENTER);
        gtk_widget_add_css_class(check, "flat");
        gtk_widget_set_sensitive(check,
            json_object_get_boolean_member_with_default(one, "live", FALSE));
        g_object_set_data_full(G_OBJECT(check), "inbox-agent",
            g_strdup(json_object_get_string_member_with_default(one, "agent", "")),
            g_free);
        g_object_set_data_full(G_OBJECT(check), "inbox-label",
            g_strdup(json_object_get_string_member_with_default(one, "label", "")),
            g_free);
        g_signal_connect(check, "clicked", G_CALLBACK(on_inbox_check), self);
        adw_action_row_add_suffix(ADW_ACTION_ROW(row), check);

        gtk_list_box_append(GTK_LIST_BOX(self->settings_inboxes), row);
    }
}

void
clawt_gtk_refresh_settings_connectors(ClawtWindow *self)
{
    if (self->settings_connectors == NULL)
        return;

    if (!clawt_gtk_refresh_enter(self, CLAWT_REFRESH_CONNECTORS))
        return;

    do {
        g_autoptr(JsonNode) reply = NULL;
        JsonArray *connectors;
        gint64 min_tools;
        gint64 min_chars;
        guint i;

        clawt_gtk_clear_list(GTK_LIST_BOX(self->settings_connectors));
        refresh_broker_row(self);
        refresh_mailserver_row(self);
        refresh_inboxes(self);

        reply = clawt_window_request(self, "connector.list", NULL);

        if (reply == NULL)
            continue;

        connectors = json_object_get_array_member(json_node_get_object(reply),
                                                  "connectors");
        min_tools = json_object_get_int_member_with_default(
            json_node_get_object(reply), "directory_min_tools", 40);
        min_chars = json_object_get_int_member_with_default(
            json_node_get_object(reply), "directory_min_chars", 100000);
        sync_directory_thresholds(
            self, min_tools, min_chars,
            json_object_get_int_member_with_default(
                json_node_get_object(reply), "max_result_bytes",
                clawt_mcp_result_default_budget()));

        if (json_array_get_length(connectors) == 0) {
            GtkWidget *row = adw_action_row_new();

            adw_preferences_row_set_title(ADW_PREFERENCES_ROW(row),
                                          "No connected accounts");
            adw_action_row_set_subtitle(
                ADW_ACTION_ROW(row),
                "Connect one to give agents a service's tools without "
                "giving them the credential");
            gtk_widget_set_sensitive(row, FALSE);
            gtk_list_box_append(GTK_LIST_BOX(self->settings_connectors), row);
            continue;
        }

        for (i = 0; i < json_array_get_length(connectors); i++) {
            JsonObject *entry =
                json_array_get_object_element(connectors, i);
            const gchar *name =
                json_object_get_string_member_with_default(entry, "name", "?");
            const gchar *provider =
                json_object_get_string_member_with_default(entry, "provider",
                                                           "");
            const gchar *account =
                json_object_get_string_member_with_default(entry, "account",
                                                           NULL);
            gboolean connected =
                json_object_get_boolean_member_with_default(entry,
                                                            "connected",
                                                            FALSE);
            gint64 expires =
                json_object_get_int_member_with_default(entry, "expires_at",
                                                        0);
            GtkWidget *row = adw_action_row_new();
            g_autofree gchar *subtitle = NULL;
            /*
             * Seeded with the unauthorised icon so -Wmaybe-uninitialized
             * has nothing to say, while the switch below keeps its
             * missing `default:` -- which is what makes -Wswitch name a
             * ClawtConnectorState nobody classified.
             */
            const gchar *icon = "channel-insecure-symbolic";

            const gchar *directory =
                json_object_get_string_member_with_default(entry, "directory",
                                                           "auto");
            g_autofree gchar *tools_line = clawt_mcp_directory_status_label(
                directory,
                json_object_get_int_member_with_default(entry, "tool_count",
                                                        -1),
                json_object_get_int_member_with_default(entry, "tool_chars",
                                                        0),
                min_tools, min_chars);

            /*
             * How many tools, and whether agents see them as a directory,
             * on the row itself: the reason somebody opens this page
             * after an agent's context filled up with one server.
             */
            subtitle = clawt_connector_row_subtitle(provider, account);

            /*
             * A server that refused the agent's last call says so on the
             * row; one that publishes a sign-in nobody has used yet says
             * where.  The button is one click further, in the dialog.
             */
            if (json_object_get_boolean_member_with_default(
                    entry, "needs_sign_in", FALSE)) {
                gchar *more = g_strdup_printf("%s -- needs a sign-in",
                                              subtitle);

                g_free(subtitle);
                subtitle = more;
            } else if (!connected &&
                       json_object_get_boolean_member_with_default(
                           entry, "sign_in", FALSE)) {
                g_autofree gchar *where = clawt_connector_sign_in_label(
                    json_object_get_string_member_with_default(
                        entry, "auth_server", NULL));
                gchar *more = g_strdup_printf("%s -- %s", subtitle, where);

                g_free(subtitle);
                subtitle = more;
            }

            {
                gchar *more = g_strdup_printf("%s\n%s", subtitle,
                                              tools_line);

                g_free(subtitle);
                subtitle = more;
            }

            adw_preferences_row_set_use_markup(ADW_PREFERENCES_ROW(row), FALSE);
            adw_preferences_row_set_title(ADW_PREFERENCES_ROW(row), name);
            adw_action_row_set_subtitle(ADW_ACTION_ROW(row), subtitle);

            /*
             * Three states, not two.  An expired credential that can
             * renew itself is working normally, and showing it as broken
             * would light up the list every hour and teach somebody to
             * ignore the one that genuinely is.
             *
             * Through the library, because the web client draws this too
             * and had never once drawn it right -- it read a member the
             * daemon does not send and reported every connector as
             * unauthorised.  A rule two clients apply separately is a
             * rule they disagree about.
             */
            switch (clawt_connector_state(
                        connected, expires,
                        json_object_get_boolean_member_with_default(
                            entry, "renewable", FALSE), 0)) {
            case CLAWT_CONNECTOR_UNAUTHORISED:
                icon = "channel-insecure-symbolic";
                break;

            case CLAWT_CONNECTOR_EXPIRED:
                icon = "dialog-warning-symbolic";
                break;

            case CLAWT_CONNECTOR_READY:
                icon = "emblem-ok-symbolic";
                break;
            }

            adw_action_row_add_suffix(ADW_ACTION_ROW(row),
                                      gtk_image_new_from_icon_name(icon));

            g_object_set_data_full(G_OBJECT(row), "clawt-connector",
                                   g_strdup(name), g_free);
            g_object_set_data_full(G_OBJECT(row), "clawt-connector-provider",
                                   g_strdup(provider), g_free);
            g_object_set_data_full(
                G_OBJECT(row), "clawt-connector-auth-server",
                g_strdup(json_object_get_string_member_with_default(
                    entry, "auth_server", NULL)), g_free);
            g_object_set_data(G_OBJECT(row), "clawt-connector-sign-in",
                              GINT_TO_POINTER(
                                  json_object_get_boolean_member_with_default(
                                      entry, "sign_in", FALSE)));
            g_object_set_data_full(G_OBJECT(row), "clawt-connector-directory",
                                   g_strdup(directory), g_free);

            /*
             * The budget and the apps switch, for the dialog.  Ints in a
             * pointer: a budget is at most 64 MiB, which fits.  The
             * switch is a JSON boolean and read with the boolean reader.
             */
            g_object_set_data(
                G_OBJECT(row), "clawt-connector-max-result",
                GINT_TO_POINTER((gint)CLAMP(
                    json_object_get_int_member_with_default(
                        entry, "max_result_bytes", -1),
                    -1, G_MAXINT)));
            g_object_set_data(
                G_OBJECT(row), "clawt-connector-effective-max-result",
                GINT_TO_POINTER((gint)CLAMP(
                    json_object_get_int_member_with_default(
                        entry, "effective_max_result_bytes", 0),
                    0, G_MAXINT)));
            g_object_set_data(
                G_OBJECT(row), "clawt-connector-show-apps",
                GINT_TO_POINTER(json_object_get_boolean_member_with_default(
                    entry, "show_apps", FALSE)));

            /*
             * This used to pass the row as its own activatable widget,
             * which made it activatable and crashed the client on the
             * first click. See row_opens_something().
             */
            clawt_gtk_row_opens_something(row);

            gtk_list_box_append(GTK_LIST_BOX(self->settings_connectors), row);
        }
    } while (clawt_gtk_refresh_repeat(self, CLAWT_REFRESH_CONNECTORS));
}

typedef struct {
    ClawtWindow   *window;
    AdwDialog     *dialog;
    GtkWidget     *provider;
    GtkWidget     *name;
    GtkWidget     *account;
    GtkWidget     *client_id;
    GtkWidget     *instance;
    GtkWidget     *url;
    GtkWidget     *scope;
    GtkWidget     *agents;
    GtkStringList *provider_ids;
} AddConnector;

static void
add_connector_free(gpointer data, GClosure *closure)
{
    AddConnector *add = data;

    g_clear_object(&add->provider_ids);
    g_free(add);
}

static void
on_create_connector(GtkButton *button, gpointer user_data)
{
    AddConnector *add = user_data;
    g_autoptr(JsonBuilder) builder = json_builder_new();
    g_autoptr(JsonNode) reply = NULL;
    const gchar *name = gtk_editable_get_text(GTK_EDITABLE(add->name));
    const gchar *client_id =
        gtk_editable_get_text(GTK_EDITABLE(add->client_id));
    const gchar *instance = gtk_editable_get_text(GTK_EDITABLE(add->instance));
    const gchar *url = gtk_editable_get_text(GTK_EDITABLE(add->url));
    const gchar *account = gtk_editable_get_text(GTK_EDITABLE(add->account));
    const gchar *agents = gtk_editable_get_text(GTK_EDITABLE(add->agents));
    const gchar *provider;
    guint selected;
    gboolean remote = (url != NULL && *url != '\0');
    g_autofree gchar *chosen = NULL;

    /* A URL is enough: the name comes from its host, as in every client. */
    chosen = (name != NULL && *name != '\0')
        ? g_strdup(name)
        : (remote ? clawt_connector_name_for_url(url) : NULL);

    if (chosen == NULL) {
        clawt_window_toast(add->window, "It needs a name.");
        return;
    }

    name = chosen;

    selected = adw_combo_row_get_selected(ADW_COMBO_ROW(add->provider));
    provider = gtk_string_list_get_string(add->provider_ids, selected);

    json_builder_begin_object(builder);
    json_builder_set_member_name(builder, "name");
    json_builder_add_string_value(builder, name);
    json_builder_set_member_name(builder, "type");
    json_builder_add_string_value(builder, "connector");
    json_builder_set_member_name(builder, "provider");
    json_builder_add_string_value(builder, provider);
    json_builder_set_member_name(builder, "scope");
    json_builder_add_string_value(
        builder, adw_combo_row_get_selected(ADW_COMBO_ROW(add->scope)) == 0
                 ? "all" : "selected");

    if (account != NULL && *account != '\0') {
        json_builder_set_member_name(builder, "account");
        json_builder_add_string_value(builder, account);
    }

    if (client_id != NULL && *client_id != '\0') {
        json_builder_set_member_name(builder, "client_id");
        json_builder_add_string_value(builder, client_id);
    }

    if (instance != NULL && *instance != '\0') {
        json_builder_set_member_name(builder, "instance");
        json_builder_add_string_value(builder, instance);
    }

    if (remote) {
        json_builder_set_member_name(builder, "url");
        json_builder_add_string_value(builder, url);
    }

    if (agents != NULL && *agents != '\0') {
        g_auto(GStrv) ids = g_strsplit(agents, ",", -1);
        gsize i;

        json_builder_set_member_name(builder, "agents");
        json_builder_begin_array(builder);

        for (i = 0; ids[i] != NULL; i++)
            json_builder_add_string_value(builder, g_strstrip(ids[i]));

        json_builder_end_array(builder);
    }

    json_builder_end_object(builder);

    reply = clawt_window_request(add->window, "integration.add",
                                 json_builder_get_root(builder));

    if (reply == NULL)
        return;

    clawt_gtk_close_dialog(add->dialog);
    clawt_gtk_refresh_settings_connectors(add->window);

    /*
     * Straight into the flow only when there is an application to run
     * it with. Without a client id the provider has nothing to identify
     * the request, and starting something that cannot succeed is worse
     * than leaving the person on a list where the next step is visible.
     */
    if (client_id != NULL && *client_id != '\0') {
        connector_run_flow(add->window, chosen);
    } else if (remote) {
        g_autoptr(JsonNode) found = NULL;

        /*
         * Asked how to sign in now -- the person has just asked for this
         * server, which is when the network is wanted -- and signed in to
         * when it says.
         */
        found = clawt_window_request(add->window, "connector.discover",
                                     clawt_build_payload("name", chosen,
                                                         NULL));
        clawt_gtk_refresh_settings_connectors(add->window);

        if (found != NULL &&
            json_object_get_boolean_member_with_default(
                json_node_get_object(found), "sign_in", FALSE))
            connector_run_flow(add->window, chosen);
        else {
            g_autofree gchar *note = clawt_connector_no_sign_in_note(found);
            g_autofree gchar *said = g_strconcat("Added. ", note, NULL);

            clawt_window_toast(add->window, said);
        }
    } else
        clawt_window_toast(add->window,
                           "Added. Open it to paste a token, or set a "
                           "client id to authorize.");
}

static void
on_add_connector(GtkButton *button, gpointer user_data)
{
    ClawtWindow *self = user_data;
    AddConnector *add = g_new0(AddConnector, 1);
    g_autoptr(JsonNode) reply = NULL;
    AdwDialog *dialog = adw_dialog_new();
    GtkWidget *page = adw_preferences_page_new();
    GtkWidget *group = adw_preferences_group_new();
    GtkWidget *toolbar = adw_toolbar_view_new();
    GtkStringList *labels = gtk_string_list_new(NULL);
    GtkWidget *create;
    GtkStringList *scopes;
    JsonArray *connectors;
    guint i;

    (void)button;

    add->window = self;
    add->dialog = dialog;
    add->provider_ids = gtk_string_list_new(NULL);

    reply = clawt_window_request(self, "connector.catalog", NULL);

    if (reply == NULL) {
        g_object_unref(labels);
        add_connector_free(add, NULL);
        clawt_gtk_close_dialog(dialog);
        return;
    }

    connectors = json_object_get_array_member(json_node_get_object(reply),
                                              "connectors");

    for (i = 0; i < json_array_get_length(connectors); i++) {
        JsonObject *entry = json_array_get_object_element(connectors, i);
        const gchar *id =
            json_object_get_string_member_with_default(entry, "id", "?");
        const gchar *label =
            json_object_get_string_member_with_default(entry, "name", id);
        g_autofree gchar *shown = NULL;

        /*
         * The auth kind is on the label because it decides what happens
         * next: a device connector needs a client id, an api_key one
         * needs a token pasted, and being told after pressing Add is too
         * late to be useful.
         */
        shown = g_strdup_printf("%s (%s)", label,
                                json_object_get_string_member_with_default(
                                    entry, "auth", ""));

        gtk_string_list_append(labels, shown);
        gtk_string_list_append(add->provider_ids, id);
    }

    adw_dialog_set_title(dialog, "Add a connector");
    adw_dialog_set_content_width(dialog, 460);
    adw_toolbar_view_add_top_bar(ADW_TOOLBAR_VIEW(toolbar),
                                 adw_header_bar_new());

    adw_preferences_group_set_description(
        ADW_PREFERENCES_GROUP(group),
        "clawtilla holds the credential and hands it to the tool server. "
        "Agents get the tools; they never get the token.");

    add->provider = clawt_gtk_combo_row_new();
    adw_preferences_row_set_title(ADW_PREFERENCES_ROW(add->provider),
                                  "Service");
    adw_combo_row_set_model(ADW_COMBO_ROW(add->provider),
                            G_LIST_MODEL(labels));
    adw_preferences_group_add(ADW_PREFERENCES_GROUP(group), add->provider);

    add->url = adw_entry_row_new();
    adw_preferences_row_set_title(ADW_PREFERENCES_ROW(add->url),
                                  "Server URL (any remote MCP server)");
    adw_preferences_group_add(ADW_PREFERENCES_GROUP(group), add->url);

    add->name = adw_entry_row_new();
    adw_preferences_row_set_title(ADW_PREFERENCES_ROW(add->name),
                                  "Name (from the URL if empty)");
    adw_preferences_group_add(ADW_PREFERENCES_GROUP(group), add->name);

    /*
     * Said on the field, not only in the refusal: the label is what the
     * agent's tools are named for once there are two accounts.
     */
    add->account = adw_entry_row_new();
    adw_preferences_row_set_title(
        ADW_PREFERENCES_ROW(add->account),
        "Account label (required for a second account)");
    adw_preferences_group_add(ADW_PREFERENCES_GROUP(group), add->account);

    add->client_id = adw_entry_row_new();
    adw_preferences_row_set_title(ADW_PREFERENCES_ROW(add->client_id),
                                  "Client ID (leave empty to paste a token)");
    adw_preferences_group_add(ADW_PREFERENCES_GROUP(group), add->client_id);

    add->instance = adw_entry_row_new();
    adw_preferences_row_set_title(ADW_PREFERENCES_ROW(add->instance),
                                  "Instance (if you host it yourself)");
    adw_preferences_group_add(ADW_PREFERENCES_GROUP(group), add->instance);

    scopes = gtk_string_list_new(NULL);
    gtk_string_list_append(scopes, "Every agent");
    gtk_string_list_append(scopes, "Only the agents I name");

    add->scope = clawt_gtk_combo_row_new();
    adw_preferences_row_set_title(ADW_PREFERENCES_ROW(add->scope), "Who gets it");
    adw_combo_row_set_model(ADW_COMBO_ROW(add->scope), G_LIST_MODEL(scopes));
    adw_preferences_group_add(ADW_PREFERENCES_GROUP(group), add->scope);

    add->agents = adw_entry_row_new();
    adw_preferences_row_set_title(ADW_PREFERENCES_ROW(add->agents),
                                  "Agents, comma separated");
    adw_preferences_group_add(ADW_PREFERENCES_GROUP(group), add->agents);

    create = gtk_button_new_with_label("Add");
    gtk_widget_add_css_class(create, "suggested-action");
    gtk_widget_set_margin_top(create, 12);
    g_signal_connect_data(create, "clicked",
                          G_CALLBACK(on_create_connector), add,
                          add_connector_free, 0);
    adw_preferences_group_add(ADW_PREFERENCES_GROUP(group), create);

    adw_preferences_page_add(ADW_PREFERENCES_PAGE(page),
                             ADW_PREFERENCES_GROUP(group));
    adw_toolbar_view_set_content(ADW_TOOLBAR_VIEW(toolbar), page);
    adw_dialog_set_child(dialog, toolbar);
    clawt_gtk_present_dialog(dialog, GTK_WIDGET(self));
}

GtkWidget *
clawt_gtk_build_connectors_page(ClawtWindow *self)
{
    GtkWidget *page = adw_preferences_page_new();
    GtkWidget *group = adw_preferences_group_new();
    GtkWidget *add;
    GtkWidget *refresh_registry;
    GtkWidget *header_suffix = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);

    adw_preferences_page_set_name(ADW_PREFERENCES_PAGE(page), "connectors");
    adw_preferences_page_set_title(ADW_PREFERENCES_PAGE(page), "Connectors");
    adw_preferences_page_set_icon_name(ADW_PREFERENCES_PAGE(page),
                                       "changes-prevent-symbolic");

    /*
     * The integration broker first: when it runs, its connectors are in
     * the list below, and this is where its dashboard is -- where SaaS
     * sign-ins happen, with the person's own OAuth clients.
     */
    {
        GtkWidget *broker = adw_preferences_group_new();
        GtkWidget *list = gtk_list_box_new();
        GtkWidget *row = adw_action_row_new();

        adw_preferences_group_set_title(ADW_PREFERENCES_GROUP(broker),
                                        "Integration broker");
        adw_preferences_group_set_description(
            ADW_PREFERENCES_GROUP(broker),
            "App integrations behind one gateway clawtilla runs in podman. "
            "Its dashboard holds the SaaS sign-ins; each agent or team "
            "names its gateway server in broker_server and reaches it as "
            "a connector below.");

        gtk_list_box_set_selection_mode(GTK_LIST_BOX(list),
                                        GTK_SELECTION_NONE);
        gtk_widget_add_css_class(list, "boxed-list");
        adw_preferences_row_set_title(ADW_PREFERENCES_ROW(row),
                                      "Integration broker");

        /*
         * Subtitles that are somebody else's words -- podman's, or
         * tailscaled's -- are text: one `<` in them and a row that parses
         * markup draws nothing at all.
         */
        adw_preferences_row_set_use_markup(ADW_PREFERENCES_ROW(row), FALSE);
        adw_action_row_set_subtitle_lines(ADW_ACTION_ROW(row), 4);

        self->settings_broker_dashboard =
            broker_button(self, "web-browser-symbolic",
                          "Open the broker's dashboard", NULL);
        self->settings_broker_start =
            broker_button(self, "media-playback-start-symbolic", "Start",
                          "broker.start");
        self->settings_broker_stop =
            broker_button(self, "media-playback-stop-symbolic", "Stop",
                          "broker.stop");
        self->settings_broker_restart =
            broker_button(self, "view-refresh-symbolic", "Restart",
                          "broker.restart");

        adw_action_row_add_suffix(ADW_ACTION_ROW(row),
                                  self->settings_broker_dashboard);
        adw_action_row_add_suffix(ADW_ACTION_ROW(row),
                                  self->settings_broker_start);
        adw_action_row_add_suffix(ADW_ACTION_ROW(row),
                                  self->settings_broker_stop);
        adw_action_row_add_suffix(ADW_ACTION_ROW(row),
                                  self->settings_broker_restart);

        /* plain-row: self->settings_broker_row */
        self->settings_broker_row = row;
        gtk_list_box_append(GTK_LIST_BOX(list), row);

        /* AdwSwitchRow is an action row, so its subtitle is settable */
        self->settings_broker_serve = adw_switch_row_new();
        adw_preferences_row_set_use_markup(
            ADW_PREFERENCES_ROW(self->settings_broker_serve), FALSE);
        adw_preferences_row_set_title(
            ADW_PREFERENCES_ROW(self->settings_broker_serve),
            "Serve over HTTPS on the tailnet");
        adw_action_row_set_subtitle_lines(
            ADW_ACTION_ROW(self->settings_broker_serve), 4);
        g_signal_connect(self->settings_broker_serve, "notify::active",
                         G_CALLBACK(on_broker_serve_switched), self);
        gtk_list_box_append(GTK_LIST_BOX(list), self->settings_broker_serve);
        adw_preferences_group_add(ADW_PREFERENCES_GROUP(broker), list);
        adw_preferences_page_add(ADW_PREFERENCES_PAGE(page),
                                 ADW_PREFERENCES_GROUP(broker));
    }

    /*
     * Email: the fleet's Stalwart, when there is one, and every agent's
     * inboxes -- AgentMail or Stalwart -- with how new mail reaches it.
     */
    {
        GtkWidget *mail = adw_preferences_group_new();
        GtkWidget *list = gtk_list_box_new();
        GtkWidget *inboxes = gtk_list_box_new();
        GtkWidget *row = adw_action_row_new();

        adw_preferences_group_set_title(ADW_PREFERENCES_GROUP(mail),
                                        "Agent email");
        adw_preferences_group_set_description(
            ADW_PREFERENCES_GROUP(mail),
            "Agents' own inboxes. New mail wakes an agent at once, after it "
            "has sat unread a while, or never, as each inbox's wake says; "
            "priority senders always wake it. A stalwart inbox lives on the "
            "fleet's mail server below, or on any Stalwart it names.");

        gtk_list_box_set_selection_mode(GTK_LIST_BOX(list), GTK_SELECTION_NONE);
        gtk_widget_add_css_class(list, "boxed-list");
        adw_preferences_row_set_title(ADW_PREFERENCES_ROW(row), "Stalwart");
        adw_preferences_row_set_use_markup(ADW_PREFERENCES_ROW(row), FALSE);
        adw_action_row_set_subtitle_lines(ADW_ACTION_ROW(row), 4);

        self->settings_mailserver_start =
            broker_button(self, "media-playback-start-symbolic", "Start",
                          "mailserver.start");
        self->settings_mailserver_stop =
            broker_button(self, "media-playback-stop-symbolic", "Stop",
                          "mailserver.stop");
        self->settings_mailserver_restart =
            broker_button(self, "view-refresh-symbolic", "Restart",
                          "mailserver.restart");
        adw_action_row_add_suffix(ADW_ACTION_ROW(row),
                                  self->settings_mailserver_start);
        adw_action_row_add_suffix(ADW_ACTION_ROW(row),
                                  self->settings_mailserver_stop);
        adw_action_row_add_suffix(ADW_ACTION_ROW(row),
                                  self->settings_mailserver_restart);
        /* plain-row: self->settings_mailserver_row */
        self->settings_mailserver_row = row;
        gtk_list_box_append(GTK_LIST_BOX(list), row);
        adw_preferences_group_add(ADW_PREFERENCES_GROUP(mail), list);

        gtk_list_box_set_selection_mode(GTK_LIST_BOX(inboxes), GTK_SELECTION_NONE);
        gtk_widget_add_css_class(inboxes, "boxed-list");
        gtk_widget_set_margin_top(inboxes, 12);
        self->settings_inboxes = inboxes;
        adw_preferences_group_add(ADW_PREFERENCES_GROUP(mail), inboxes);

        adw_preferences_page_add(ADW_PREFERENCES_PAGE(page),
                                 ADW_PREFERENCES_GROUP(mail));
    }

    adw_preferences_group_set_title(ADW_PREFERENCES_GROUP(group),
                                    "Connected accounts");
    adw_preferences_group_set_description(
        ADW_PREFERENCES_GROUP(group),
        "An account clawtilla holds the credential for. Agents get its "
        "tools; the token stays here, is renewed here, and can be "
        "withdrawn here.");

    refresh_registry = gtk_button_new_from_icon_name("view-refresh-symbolic");
    gtk_widget_set_tooltip_text(refresh_registry,
                                "Import the open MCP registry now");
    gtk_widget_add_css_class(refresh_registry, "flat");
    g_signal_connect(refresh_registry, "clicked",
                     G_CALLBACK(on_registry_refresh), self);
    gtk_box_append(GTK_BOX(header_suffix), refresh_registry);

    add = gtk_button_new_from_icon_name("list-add-symbolic");
    gtk_widget_set_tooltip_text(add, "Connect an account");
    gtk_widget_add_css_class(add, "flat");
    g_signal_connect(add, "clicked", G_CALLBACK(on_add_connector), self);
    gtk_box_append(GTK_BOX(header_suffix), add);

    adw_preferences_group_set_header_suffix(ADW_PREFERENCES_GROUP(group),
                                            header_suffix);

    self->settings_connectors = gtk_list_box_new();
    gtk_list_box_set_selection_mode(GTK_LIST_BOX(self->settings_connectors),
                                    GTK_SELECTION_NONE);
    gtk_widget_add_css_class(self->settings_connectors, "boxed-list");
    g_signal_connect(self->settings_connectors, "row-activated",
                     G_CALLBACK(on_connector_activated), self);
    adw_preferences_group_add(ADW_PREFERENCES_GROUP(group),
                              self->settings_connectors);

    adw_preferences_page_add(ADW_PREFERENCES_PAGE(page),
                             ADW_PREFERENCES_GROUP(group));

    /*
     * Servers with many tools: when a connector becomes three tools
     * instead of hundreds.  Per connector the choice is in its dialog;
     * these are the thresholds `auto` measures against.
     */
    {
        GtkWidget *many = adw_preferences_group_new();

        adw_preferences_group_set_title(ADW_PREFERENCES_GROUP(many),
                                        "Servers with many tools");
        adw_preferences_group_set_description(
            ADW_PREFERENCES_GROUP(many),
            "Past either of these, a connector set to Auto reaches agents "
            "as a directory -- search, describe and call -- unless the "
            "agent's CLI searches tools itself, as Claude Code does.");

        self->settings_directory_min_tools =
            adw_spin_row_new_with_range(1, 10000, 1);
        adw_preferences_row_set_title(
            ADW_PREFERENCES_ROW(self->settings_directory_min_tools),
            "More tools than");
        adw_spin_row_set_value(
            ADW_SPIN_ROW(self->settings_directory_min_tools), 40);

        self->settings_directory_min_chars =
            adw_spin_row_new_with_range(1000, 10000000, 1000);
        adw_preferences_row_set_title(
            ADW_PREFERENCES_ROW(self->settings_directory_min_chars),
            "More characters of tool definitions than");
        adw_spin_row_set_value(
            ADW_SPIN_ROW(self->settings_directory_min_chars), 100000);

        g_signal_connect(self->settings_directory_min_tools, "notify::value",
                         G_CALLBACK(on_directory_threshold_changed), self);
        g_signal_connect(self->settings_directory_min_chars, "notify::value",
                         G_CALLBACK(on_directory_threshold_changed), self);

        adw_preferences_group_add(ADW_PREFERENCES_GROUP(many),
                                  self->settings_directory_min_tools);
        adw_preferences_group_add(ADW_PREFERENCES_GROUP(many),
                                  self->settings_directory_min_chars);
        adw_preferences_page_add(ADW_PREFERENCES_PAGE(page),
                                 ADW_PREFERENCES_GROUP(many));
    }

    /*
     * The fleet's result budget, connectors.max_result_bytes: what every
     * connector that does not set its own is held to.
     */
    {
        GtkWidget *budget = adw_preferences_group_new();

        adw_preferences_group_set_title(ADW_PREFERENCES_GROUP(budget),
                                        "Big tool results");
        adw_preferences_group_set_description(
            ADW_PREFERENCES_GROUP(budget),
            "A connector's tool result past this many bytes is trimmed "
            "before the agent reads it, with a note at both ends; the "
            "whole result is kept for a day for the agent to query. Each "
            "connector can set its own. 0 turns the budget off.");

        self->settings_max_result_bytes =
            adw_spin_row_new_with_range(0, 64.0 * 1024 * 1024, 1024);
        adw_preferences_row_set_title(
            ADW_PREFERENCES_ROW(self->settings_max_result_bytes),
            "Largest result shown (bytes)");
        adw_spin_row_set_value(
            ADW_SPIN_ROW(self->settings_max_result_bytes),
            (gdouble)clawt_mcp_result_default_budget());
        g_signal_connect(self->settings_max_result_bytes, "notify::value",
                         G_CALLBACK(on_directory_threshold_changed), self);

        adw_preferences_group_add(ADW_PREFERENCES_GROUP(budget),
                                  self->settings_max_result_bytes);
        adw_preferences_page_add(ADW_PREFERENCES_PAGE(page),
                                 ADW_PREFERENCES_GROUP(budget));
    }

    return page;
}
