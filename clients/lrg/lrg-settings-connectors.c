/*
 * lrg-settings-connectors.c - Settings: Connectors
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * The accounts clawtilla holds a credential for, and the flows that
 * authorise one.  Mirrors clients/gtk/gtk-prefs-connectors.c: the list
 * with each connector's state (through clawt_connector_state(), the
 * rule both other clients use), adding one from the catalogue, the
 * device-code and browser flows, pasting a token, renewing, revoking,
 * removing, and importing the open MCP registry.
 *
 * `connector.await` waits on a person -- somebody unlocking a phone to
 * type a code -- so GTK gives it fifteen minutes on a blocking request.
 * Here it is an ordinary async request, which has no client-side
 * timeout at all: the reply arrives when the daemon has an answer, and
 * the window keeps drawing meanwhile.
 */

#include "clawt-lrg.h"
#include "clawt-lrg-settings-model.h"

#include <string.h>

typedef struct {
    LrgWidget *list;
    guint      generation;

    /* connectors.directory_min_tools and _min_chars, filled on refresh. */
    LrgWidget *min_tools;
    LrgWidget *min_chars;

    /* connectors.max_result_bytes, the fleet's result budget. */
    LrgWidget *fleet_budget;
    /* The integration broker's row and buttons, refilled per broker.status. */
    LrgWidget *broker;
    guint      broker_generation;
    /* The fleet's mail server and agents' inboxes, from memory. */
    LrgWidget *mail;
    guint      mail_generation;
} Connectors;

static Connectors connectors;

static void refresh(ClawtLrgApp *app);

/* ── Authorising ──────────────────────────────────────────────────── */

typedef struct {
    gchar     *name;
    LrgDialog *dialog;    /* weak: the code, while it waits */
} Flow;

static void
flow_free(gpointer data)
{
    Flow *flow = data;

    g_clear_weak_pointer(&flow->dialog);
    g_free(flow->name);
    g_free(flow);
}

static void
on_awaited(ClawtLrgApp *app, JsonNode *reply, const GError *error,
           gpointer user_data)
{
    Flow *flow = user_data;

    if (flow->dialog != NULL)
        clawt_lrg_dialog_close(flow->dialog);

    if (reply != NULL)
        clawt_lrg_toast(app, "Connected.");

    refresh(app);
}

static gboolean
on_code_copied(ClawtLrgApp *app, LrgDialog *dialog, gint response,
               gpointer user_data)
{
    clawt_lrg_copy(app, user_data);
    clawt_lrg_toast(app, "Copied.");

    /* still waiting: the code is about to be typed somewhere else */
    return FALSE;
}

static void
on_open_page(LrgButton *button, gpointer user_data)
{
    ClawtLrgApp *app = g_object_get_data(G_OBJECT(button), "clawt-app");

    clawt_lrg_open_uri(app, user_data);
}

static void
on_begun(ClawtLrgApp *app, JsonNode *reply, const GError *error,
         gpointer user_data)
{
    Flow *flow = user_data;
    JsonObject *root = clawt_ipc_reply_object(reply);
    const gchar *method = clawt_ipc_payload_string(root, "method");
    const gchar *flow_id = clawt_ipc_payload_string(root, "flow");
    LrgWidget *content = clawt_lrg_vbox(12.0f);
    Flow *waiting;
    LrgDialog *dialog;

    if (root == NULL || flow_id == NULL) {
        g_object_unref(content);
        return;
    }

    if (g_strcmp0(method, "device") == 0) {
        const gchar *uri = clawt_ipc_payload_string(root, "verification_uri");
        const gchar *code = clawt_ipc_payload_string(root, "user_code");
        LrgWidget *code_label = clawt_lrg_label((code != NULL) ? code : "?",
                                                "title");
        LrgWidget *open;

        /*
         * The code is the whole interaction, so it is the biggest thing
         * on the dialog: it is about to be read off this screen and
         * typed into another device, quite possibly across a room.
         */
        lrg_widget_set_halign(code_label, LRG_ALIGN_CENTER);
        clawt_lrg_take(content, code_label);
        clawt_lrg_take(content, clawt_lrg_paragraph(
            (uri != NULL) ? uri : "the provider's page", "muted"));

        if (uri != NULL) {
            open = clawt_lrg_button("Open the page", NULL, NULL, NULL);
            g_object_set_data(G_OBJECT(open), "clawt-app", app);
            g_signal_connect_data(open, "clicked", G_CALLBACK(on_open_page),
                                  g_strdup(uri),
                                  (GClosureNotify)(void (*)(void))g_free, 0);
            clawt_lrg_take(content, open);
        }

        dialog = clawt_lrg_dialog(app, "Enter this code", NULL, content,
                                  "Copy the code", FALSE, on_code_copied,
                                  g_strdup((code != NULL) ? code : ""),
                                  g_free);
    } else {
        const gchar *url = clawt_ipc_payload_string(root, "authorize_url");
        const gchar *server = clawt_ipc_payload_string(root, "auth_server");

        /*
         * Where, before the link: a discovered server is the remote
         * server's claim, and this is what the address bar is checked
         * against.
         */
        if (server != NULL) {
            g_autofree gchar *where = clawt_connector_sign_in_label(server);

            clawt_lrg_take(content, clawt_lrg_label(where, "heading"));
        }

        /*
         * Opened for them, and still shown: a browser that declines to
         * open -- or opens somewhere they are not looking -- would leave
         * a dialog saying "approve this" with nothing to approve.
         */
        if (url != NULL)
            clawt_lrg_open_uri(app, url);

        clawt_lrg_take(content, clawt_lrg_paragraph(
            (url != NULL) ? url : "(no URL)", NULL));

        dialog = clawt_lrg_dialog(app, "Waiting for you",
                                  "Open this to approve:", content,
                                  "Copy the link", FALSE, on_code_copied,
                                  g_strdup((url != NULL) ? url : ""),
                                  g_free);
    }

    waiting = g_new0(Flow, 1);
    waiting->name = g_strdup(flow->name);
    g_set_weak_pointer(&waiting->dialog, dialog);
    g_object_unref(dialog);
    g_object_unref(content);

    clawt_lrg_request(app, "connector.await",
                      clawt_ipc_payload_new("flow", flow_id, NULL),
                      CLAWT_LRG_REQUEST_NONE, on_awaited, waiting, flow_free);
}

static void
run_flow(ClawtLrgApp *app, const gchar *name)
{
    Flow *flow = g_new0(Flow, 1);

    flow->name = g_strdup(name);
    clawt_lrg_request(app, "connector.begin",
                      clawt_ipc_payload_new("name", name, NULL),
                      CLAWT_LRG_REQUEST_NONE, on_begun, flow, flow_free);
}

/* ── One connector's actions ──────────────────────────────────────── */

typedef struct {
    ClawtLrgApp *app;
    gchar       *name;
    LrgDialog   *menu;    /* weak: the actions dialog */
} Action;

static void
action_free(gpointer data)
{
    Action *action = data;

    g_clear_weak_pointer(&action->menu);
    g_free(action->name);
    g_free(action);
}

static void
close_menu(Action *action)
{
    if (action->menu != NULL)
        clawt_lrg_dialog_close(action->menu);
}

static void
on_connect_clicked(LrgButton *button, gpointer user_data)
{
    Action *action = user_data;

    close_menu(action);
    run_flow(action->app, action->name);
}

/* The same flow as Authorize again; the daemon decides where it signs in. */
static void
on_connector_sign_in(LrgButton *button, gpointer user_data)
{
    Action *action = user_data;

    close_menu(action);
    run_flow(action->app, action->name);
}

static void
on_key_stored(ClawtLrgApp *app, JsonNode *reply, const GError *error,
              gpointer user_data)
{
    LrgDialog **dialog = user_data;

    if (reply != NULL) {
        clawt_lrg_toast(app, "Token stored.");

        if (*dialog != NULL)
            clawt_lrg_dialog_close(*dialog);
    }

    refresh(app);
}

static void
weak_dialog_free(gpointer data)
{
    LrgDialog **dialog = data;

    g_clear_weak_pointer(dialog);
    g_free(dialog);
}

static gboolean
on_key_response(ClawtLrgApp *app, LrgDialog *dialog, gint response,
                gpointer user_data)
{
    LrgWidget *entry = user_data;
    const gchar *name = g_object_get_data(G_OBJECT(entry), "clawt-connector");
    g_autofree gchar *key = g_strdup(clawt_lrg_entry_text(entry));
    LrgDialog **weak = g_new0(LrgDialog *, 1);

    /*
     * Cleared whether or not it is accepted.  A rejected token is still
     * a live one, and leaving it in a widget keeps it in whatever the
     * toolkit last drew.
     */
    lrg_text_input_set_text(LRG_TEXT_INPUT(entry), "");

    if (*key == '\0') {
        g_free(weak);
        return FALSE;
    }

    g_set_weak_pointer(weak, dialog);
    clawt_lrg_dialog_request(app, dialog, "connector.key",
                             clawt_ipc_payload_new("name", name, "key", key,
                                                   NULL),
                             on_key_stored, weak,
                             weak_dialog_free);
    memset(key, 0, strlen(key));

    return FALSE;
}

static void
on_key_clicked(LrgButton *button, gpointer user_data)
{
    Action *action = user_data;
    LrgWidget *entry = clawt_lrg_entry(NULL, "Token");

    close_menu(action);

    lrg_text_input_set_password_mode(LRG_TEXT_INPUT(entry), TRUE);
    lrg_widget_set_min_size(entry, 420.0f * (gfloat)action->app->scale,
                            0.0f);
    g_object_set_data_full(G_OBJECT(entry), "clawt-connector",
                           g_strdup(action->name), g_free);

    g_object_unref(clawt_lrg_dialog(
        action->app, "Paste a token",
        "A personal access token works as well as an authorization, and "
        "needs no application registered with the provider. It is stored "
        "0600 and never reaches the agent.",
        entry, "Store", FALSE, on_key_response, entry, NULL));
    g_object_unref(entry);
}

static void
on_renewed(ClawtLrgApp *app, JsonNode *reply, const GError *error,
           gpointer user_data)
{
    if (reply != NULL)
        clawt_lrg_toast(app, "Renewed.");

    refresh(app);
}

static void
on_refresh_clicked(LrgButton *button, gpointer user_data)
{
    Action *action = user_data;

    close_menu(action);
    clawt_lrg_request(action->app, "connector.refresh",
                      clawt_ipc_payload_new("name", action->name, NULL),
                      CLAWT_LRG_REQUEST_NONE, on_renewed, NULL, NULL);
}

static void
on_revoked(ClawtLrgApp *app, JsonNode *reply, const GError *error,
           gpointer user_data)
{
    if (reply != NULL)
        clawt_lrg_toast(app, clawt_lrg_settings_revoked_text(
                                 clawt_ipc_reply_object(reply)));

    refresh(app);
}

static void
on_revoke_confirmed(ClawtLrgApp *app, gpointer user_data)
{
    clawt_lrg_request(app, "connector.revoke",
                      clawt_ipc_payload_new("name", user_data, NULL),
                      CLAWT_LRG_REQUEST_NONE, on_revoked, NULL, NULL);
}

static void
on_revoke_clicked(LrgButton *button, gpointer user_data)
{
    Action *action = user_data;
    g_autofree gchar *title = g_strdup_printf("Revoke %s?", action->name);

    close_menu(action);
    clawt_lrg_confirm(action->app, title,
                      "Every agent loses its tools until it is authorised "
                      "again. Where the provider has an endpoint for it, it "
                      "is told too.",
                      "Revoke", TRUE, on_revoke_confirmed,
                      g_strdup(action->name), g_free);
}

static void
on_integration_removed(ClawtLrgApp *app, JsonNode *reply,
                       const GError *error, gpointer user_data)
{
    if (reply != NULL)
        clawt_lrg_toast(app, "Removed.");

    refresh(app);
}

/*
 * The credential first.  Removing the integration and leaving the
 * token behind would strand a live credential under a name nothing
 * refers to any more -- so the removal waits for the revoke, whichever
 * way the revoke went.
 */
static void
on_revoked_for_removal(ClawtLrgApp *app, JsonNode *reply,
                       const GError *error, gpointer user_data)
{
    clawt_lrg_request(app, "integration.remove",
                      clawt_ipc_payload_new("name", user_data, NULL),
                      CLAWT_LRG_REQUEST_NONE, on_integration_removed, NULL,
                      NULL);
}

static void
on_remove_confirmed(ClawtLrgApp *app, gpointer user_data)
{
    clawt_lrg_request(app, "connector.revoke",
                      clawt_ipc_payload_new("name", user_data, NULL),
                      CLAWT_LRG_QUIET, on_revoked_for_removal,
                      g_strdup(user_data), g_free);
}

static void
on_remove_clicked(LrgButton *button, gpointer user_data)
{
    Action *action = user_data;
    g_autofree gchar *title = g_strdup_printf("Remove %s?", action->name);

    close_menu(action);
    clawt_lrg_confirm(action->app, title,
                      "The credential is revoked first, then the connector "
                      "is removed from every agent.",
                      "Remove", TRUE, on_remove_confirmed,
                      g_strdup(action->name), g_free);
}

/* ── Presenting a big server as a directory ───────────────────────── */

static void
on_directory_saved(ClawtLrgApp *app, JsonNode *reply, const GError *error,
                   gpointer user_data)
{
    if (reply != NULL)
        clawt_lrg_toast(app, "Saved. It applies the next time an agent's "
                             "session starts.");

    refresh(app);
}

/*
 * Saved as soon as it changes, through integration.update like every
 * other connector field.
 */
static void
on_directory_changed(LrgComboBox *combo, gpointer user_data)
{
    Action *action = user_data;
    const gchar *nick = clawt_lrg_combo_id(LRG_WIDGET(combo));

    if (nick == NULL)
        return;

    clawt_lrg_request(action->app, "integration.update",
                      clawt_ipc_payload_new("name", action->name,
                                            "directory", nick, NULL),
                      CLAWT_LRG_REQUEST_NONE, on_directory_saved, NULL, NULL);
}

/*
 * "Present as a directory: Auto / Always / Never", walked from the
 * library's enumeration so a mode added there is offered here at once.
 */
static LrgWidget *
directory_choice(ClawtLrgApp *app, const gchar *name, const gchar *current)
{
    g_autoptr(GPtrArray) nicks = g_ptr_array_new();
    g_autoptr(GPtrArray) labels = g_ptr_array_new();
    LrgWidget *form = clawt_lrg_form_new();
    LrgWidget *combo;
    Action *action = g_new0(Action, 1);
    guint i;

    for (i = 0; i < clawt_tool_directory_mode_count(); i++) {
        g_ptr_array_add(nicks,
                        (gpointer)clawt_tool_directory_mode_nth_nick(i));
        g_ptr_array_add(labels,
                        (gpointer)clawt_tool_directory_mode_nth_label(i));
    }

    g_ptr_array_add(nicks, NULL);
    g_ptr_array_add(labels, NULL);

    combo = clawt_lrg_combo((const gchar *const *)nicks->pdata,
                            (const gchar *const *)labels->pdata,
                            (current != NULL) ? current : "auto");

    action->app = app;
    action->name = g_strdup(name);
    g_signal_connect_data(combo, "changed", G_CALLBACK(on_directory_changed),
                          action,
                          (GClosureNotify)(void (*)(void))action_free, 0);

    clawt_lrg_form_add(form, "Present as a directory", combo,
                       "Three tools that search, describe and run the "
                       "rest, instead of every tool in every prompt.");

    return form;
}

/* ── The result budget and apps in chat ───────────────────────────── */

static void
on_connector_field_saved(ClawtLrgApp *app, JsonNode *reply,
                         const GError *error, gpointer user_data)
{
    if (reply != NULL)
        clawt_lrg_toast(app, "Saved. It applies the next time an agent's "
                             "session starts.");

    refresh(app);
}

/*
 * A number typed in and saved with its own button: the budget is a JSON
 * integer on the wire, and text that is not one is refused here rather
 * than sent and read as 0, which would be "no budget".
 */
static void
on_budget_save(LrgButton *button, gpointer user_data)
{
    Action *action = user_data;
    LrgWidget *entry = g_object_get_data(G_OBJECT(button),
                                         "clawt-budget-entry");
    g_autoptr(JsonBuilder) builder = json_builder_new();
    gint64 value = 0;

    if (!clawt_lrg_settings_budget_value(clawt_lrg_entry_text(entry), TRUE,
                                         &value)) {
        clawt_lrg_toast(action->app, "A budget is a whole number of bytes, "
                                     "0 for none, or empty for the "
                                     "fleet's.");
        return;
    }

    json_builder_begin_object(builder);
    json_builder_set_member_name(builder, "name");
    json_builder_add_string_value(builder, action->name);
    json_builder_set_member_name(builder, "max_result_bytes");
    json_builder_add_int_value(builder, value);
    json_builder_end_object(builder);

    clawt_lrg_request(action->app, "integration.update",
                      json_builder_get_root(builder), CLAWT_LRG_REQUEST_NONE,
                      on_connector_field_saved, NULL, NULL);
}

/* "Result budget": the connector's max_result_bytes, with what applies. */
static LrgWidget *
budget_field(ClawtLrgApp *app, const gchar *name, const gchar *current,
             const gchar *hint)
{
    LrgWidget *form = clawt_lrg_form_new();
    LrgWidget *box = clawt_lrg_vbox(6.0f);
    LrgWidget *entry = clawt_lrg_entry(current != NULL ? current : "",
                                       "the fleet's");
    LrgWidget *save;
    Action *action = g_new0(Action, 1);

    action->app = app;
    action->name = g_strdup(name);
    save = clawt_lrg_button("Save the budget", "flat", NULL, NULL);
    g_object_set_data(G_OBJECT(save), "clawt-budget-entry", entry);
    g_signal_connect_data(save, "clicked", G_CALLBACK(on_budget_save),
                          action,
                          (GClosureNotify)(void (*)(void))action_free, 0);

    clawt_lrg_form_add(form, "Result budget", entry, hint);
    clawt_lrg_take(box, form);
    clawt_lrg_take(box, save);

    return box;
}

static void
on_apps_toggled(LrgCheckbox *toggle, gboolean checked, gpointer user_data)
{
    Action *action = user_data;

    clawt_lrg_request(action->app, "integration.update",
                      clawt_ipc_payload_new("name", action->name,
                                            "show_apps",
                                            checked ? "true" : "false",
                                            NULL),
                      CLAWT_LRG_REQUEST_NONE, on_connector_field_saved, NULL,
                      NULL);
}

/*
 * "Show its apps in chat".  lrg cannot draw an app's HTML, so here an
 * app is a link to the web client's view of it; saying so is part of
 * the explanation, because the switch would otherwise look broken.
 */
static LrgWidget *
apps_toggle(ClawtLrgApp *app, const gchar *name, gboolean current)
{
    LrgWidget *box = clawt_lrg_vbox(4.0f);
    LrgWidget *toggle = clawt_lrg_switch("Show its apps in chat", current);
    Action *action = g_new0(Action, 1);

    action->app = app;
    action->name = g_strdup(name);
    g_signal_connect_data(toggle, "toggled", G_CALLBACK(on_apps_toggled),
                          action,
                          (GClosureNotify)(void (*)(void))action_free, 0);

    clawt_lrg_take(box, toggle);
    clawt_lrg_take(box, clawt_lrg_paragraph(
        "When one of its tools ships an interactive view, the call appears "
        "in the conversation as an app. The view is the server's own code, "
        "and may tell the server what it is shown; the web client runs it in a sandboxed frame, and here it opens in "
        "the browser.", "muted"));

    return box;
}

/*
 * Plain buttons in a dialog rather than a menu that runs on selection:
 * GTK learned that a list selecting its first row as it takes focus
 * ran the first entry -- here, Authorize again -- before anybody chose.
 */
static void
on_actions_clicked(LrgButton *button, gpointer user_data)
{
    ClawtLrgApp *app = user_data;
    const gchar *name = g_object_get_data(G_OBJECT(button),
                                          "clawt-connector");
    const gchar *provider = g_object_get_data(G_OBJECT(button),
                                              "clawt-connector-provider");
    const gchar *server = g_object_get_data(G_OBJECT(button),
                                            "clawt-connector-auth-server");
    gboolean sign_in = GPOINTER_TO_INT(g_object_get_data(
        G_OBJECT(button), "clawt-connector-sign-in"));
    LrgWidget *box = clawt_lrg_vbox(8.0f);
    LrgDialog *dialog;
    static const struct {
        const gchar *label;
        const gchar *style;
        GCallback    handler;
    } actions[] = {
        { "Authorize again", "primary", G_CALLBACK(on_connect_clicked) },
        { "Paste a token",   NULL,      G_CALLBACK(on_key_clicked) },
        { "Renew now",       NULL,      G_CALLBACK(on_refresh_clicked) },
        { "Revoke",          "danger",  G_CALLBACK(on_revoke_clicked) },
        { "Remove",          "danger",  G_CALLBACK(on_remove_clicked) }
    };
    GPtrArray *made = g_ptr_array_new();
    guint i;

    lrg_widget_set_min_size(box, 320.0f * (gfloat)app->scale, 0.0f);

    /*
     * First when discovery found a server or the server refused the
     * agent: the one action this row is asking for, named with where it
     * happens.
     */
    if (sign_in) {
        Action *action = g_new0(Action, 1);
        g_autofree gchar *label = clawt_connector_sign_in_label(server);
        LrgWidget *one;

        action->app = app;
        action->name = g_strdup(name);
        one = clawt_lrg_button(label, "primary", NULL, NULL);
        g_signal_connect_data(one, "clicked",
                              G_CALLBACK(on_connector_sign_in), action,
                              (GClosureNotify)(void (*)(void))action_free, 0);
        lrg_widget_set_halign(one, LRG_ALIGN_FILL);
        g_ptr_array_add(made, action);
        clawt_lrg_take(box, one);
    }
    clawt_lrg_take(box, directory_choice(
        app, name, g_object_get_data(G_OBJECT(button),
                                     "clawt-connector-directory")));
    clawt_lrg_take(box, budget_field(
        app, name,
        g_object_get_data(G_OBJECT(button), "clawt-connector-budget"),
        g_object_get_data(G_OBJECT(button), "clawt-connector-budget-hint")));
    clawt_lrg_take(box, apps_toggle(
        app, name, GPOINTER_TO_INT(g_object_get_data(
                       G_OBJECT(button), "clawt-connector-show-apps"))));

    for (i = 0; i < G_N_ELEMENTS(actions); i++) {
        Action *action = g_new0(Action, 1);
        LrgWidget *one;

        action->app = app;
        action->name = g_strdup(name);
        one = clawt_lrg_button(actions[i].label, actions[i].style, NULL,
                               NULL);
        g_signal_connect_data(one, "clicked", actions[i].handler, action,
                              (GClosureNotify)(void (*)(void))action_free,
                              0);
        lrg_widget_set_halign(one, LRG_ALIGN_FILL);
        g_ptr_array_add(made, action);
        clawt_lrg_take(box, one);
    }

    dialog = clawt_lrg_dialog(app, name, provider, box, NULL, FALSE, NULL,
                              NULL, NULL);

    for (i = 0; i < made->len; i++)
        g_set_weak_pointer(&((Action *)g_ptr_array_index(made, i))->menu,
                           dialog);

    g_ptr_array_unref(made);
    g_object_unref(dialog);
    g_object_unref(box);
}

/* ── Adding one ───────────────────────────────────────────────────── */

typedef struct {
    LrgWidget *provider;
    LrgWidget *name;
    LrgWidget *account;
    LrgWidget *client_id;
    LrgWidget *instance;
    LrgWidget *url;
    LrgWidget *scope;
    LrgWidget *agents;
    LrgDialog *dialog;     /* weak */
    gchar     *chosen;
    gboolean   authorise;
    gboolean   remote;
} AddConnector;

static void
add_clear(gpointer data)
{
    AddConnector *add = data;

    g_clear_weak_pointer(&add->dialog);
    g_free(add->chosen);
}

static void
add_release(gpointer data)
{
    g_rc_box_release_full(data, add_clear);
}

/*
 * A server added by URL is asked how to sign in to it at once -- the
 * person has just asked for it, which is when the network is wanted --
 * and signed in to when it says.
 */
static void
on_discovered(ClawtLrgApp *app, JsonNode *reply, const GError *error,
              gpointer user_data)
{
    JsonObject *root = clawt_ipc_reply_object(reply);
    g_autofree gchar *note = NULL;
    g_autofree gchar *said = NULL;

    refresh(app);

    if (root != NULL && clawt_ipc_payload_boolean(root, "sign_in", FALSE)) {
        run_flow(app, user_data);
        return;
    }

    note = clawt_connector_no_sign_in_note(reply);
    said = g_strconcat("Added. ", note, NULL);
    clawt_lrg_toast(app, said);
}

static void
on_connector_added(ClawtLrgApp *app, JsonNode *reply, const GError *error,
                   gpointer user_data)
{
    AddConnector *add = user_data;

    if (reply == NULL)
        return;

    if (add->dialog != NULL)
        clawt_lrg_dialog_close(add->dialog);

    refresh(app);

    /*
     * Straight into the flow only when there is an application to run
     * it with: without a client id the provider has nothing to identify
     * the request, and starting something that cannot succeed is worse
     * than leaving the next step visible on the list.
     */
    if (add->authorise)
        run_flow(app, add->chosen);
    else if (add->remote)
        clawt_lrg_request(app, "connector.discover",
                          clawt_ipc_payload_new("name", add->chosen, NULL),
                          CLAWT_LRG_REQUEST_NONE, on_discovered,
                          g_strdup(add->chosen), g_free);
    else
        clawt_lrg_toast(app, "Added. Open it to paste a token, or set a "
                             "client id to authorize.");
}

static gboolean
on_add_response(ClawtLrgApp *app, LrgDialog *dialog, gint response,
                gpointer user_data)
{
    AddConnector *add = user_data;
    g_autoptr(GError) error = NULL;
    const gchar *client_id = clawt_lrg_entry_text(add->client_id);
    const gchar *url = clawt_lrg_entry_text(add->url);
    JsonNode *payload;

    payload = clawt_lrg_settings_connector_payload(
        clawt_lrg_entry_text(add->name), clawt_lrg_combo_id(add->provider),
        clawt_lrg_combo_id(add->scope),
        clawt_lrg_entry_text(add->account), client_id,
        clawt_lrg_entry_text(add->instance), url,
        clawt_lrg_entry_text(add->agents), &error);

    if (payload == NULL) {
        clawt_lrg_toast(app, error->message);
        return FALSE;
    }

    /* The name the payload settled on, which may be the URL's. */
    g_free(add->chosen);
    add->chosen = g_strdup(json_object_get_string_member(
        json_node_get_object(payload), "name"));
    add->authorise = client_id != NULL && *client_id != '\0';
    add->remote = url != NULL && *url != '\0';

    clawt_lrg_dialog_request(app, dialog, "integration.add", payload,
                             on_connector_added,
                             g_rc_box_acquire(add), add_release);

    return FALSE;
}

static void
on_catalog(ClawtLrgApp *app, JsonNode *reply, const GError *error,
           gpointer user_data)
{
    JsonArray *entries = clawt_lrg_settings_member_array(
        clawt_ipc_reply_object(reply), "connectors");
    g_autoptr(GPtrArray) ids = g_ptr_array_new();
    g_autoptr(GPtrArray) labels = g_ptr_array_new_with_free_func(g_free);
    g_autoptr(GPtrArray) scope_ids = g_ptr_array_new();
    g_autoptr(GPtrArray) scope_labels = g_ptr_array_new();
    AddConnector *add;
    LrgWidget *form;
    LrgDialog *dialog;
    guint i;

    if (reply == NULL)
        return;

    for (i = 0; entries != NULL && i < json_array_get_length(entries); i++) {
        JsonObject *entry = json_array_get_object_element(entries, i);
        const gchar *id = clawt_ipc_payload_string(entry, "id");

        if (id == NULL)
            continue;

        g_ptr_array_add(ids, (gpointer)id);
        g_ptr_array_add(labels, clawt_lrg_settings_catalog_label(entry));
    }

    g_ptr_array_add(ids, NULL);
    g_ptr_array_add(labels, NULL);

    add = g_rc_box_new0(AddConnector);
    form = clawt_lrg_form_new();

    add->provider = clawt_lrg_combo((const gchar *const *)ids->pdata,
                                    (const gchar *const *)labels->pdata,
                                    (ids->len > 1)
                                        ? g_ptr_array_index(ids, 0) : NULL);
    add->name = clawt_lrg_entry(NULL, "github-work");
    add->account = clawt_lrg_entry(NULL, "work, personal");
    add->client_id = clawt_lrg_entry(NULL, "leave empty to paste a token");
    add->instance = clawt_lrg_entry(NULL, "if you host it yourself");
    add->url = clawt_lrg_entry(NULL, "https://mcp.example.com/mcp");
    /* walked from ClawtScope, like the integration editor's */
    for (i = 0; i < clawt_lrg_settings_scope_count(); i++) {
        const gchar *nick = clawt_lrg_settings_scope_nth_nick(i);

        g_ptr_array_add(scope_ids, (gpointer)nick);
        g_ptr_array_add(scope_labels,
                        (gpointer)clawt_lrg_settings_scope_label(nick));
    }

    g_ptr_array_add(scope_ids, NULL);
    g_ptr_array_add(scope_labels, NULL);
    add->scope = clawt_lrg_combo((const gchar *const *)scope_ids->pdata,
                                 (const gchar *const *)scope_labels->pdata,
                                 "all");
    add->agents = clawt_lrg_entry(NULL, "kudu, oryx");

    clawt_lrg_form_add(form, "Service", add->provider,
                       "The kind of sign-in is beside each: a device "
                       "connector needs a client id, an api_key one a "
                       "pasted token.");
    clawt_lrg_form_add(form, "Server URL", add->url,
                       "Any remote MCP server: the URL is all it needs, "
                       "and it says where to sign in.");
    clawt_lrg_form_add(form, "Name", add->name,
                       "Left empty, it comes from the URL.");
    clawt_lrg_form_add(form, "Account", add->account,
                       "Required, and unique, for a second account on the "
                       "same service: it is what the agent's tools are "
                       "named for.");
    clawt_lrg_form_add(form, "Client ID", add->client_id, NULL);
    clawt_lrg_form_add(form, "Instance", add->instance, NULL);
    clawt_lrg_form_add(form, "Who gets it", add->scope, NULL);
    clawt_lrg_form_add(form, "Agents, comma separated", add->agents, NULL);
    lrg_widget_set_min_size(form, 500.0f * (gfloat)app->scale, 0.0f);

    dialog = clawt_lrg_dialog(
        app, "Add a connector",
        "clawtilla holds the credential and hands it to the tool server. "
        "Agents get the tools; they never get the token.",
        form, "Add", FALSE, on_add_response, add, add_release);
    g_set_weak_pointer(&add->dialog, dialog);
    g_object_unref(dialog);
    g_object_unref(form);
}

static void
on_add_clicked(LrgButton *button, gpointer user_data)
{
    clawt_lrg_request(user_data, "connector.catalog", NULL,
                      CLAWT_LRG_REQUEST_NONE, on_catalog, NULL, NULL);
}

/*
 * The registry is imported by id, and "Add a connector" asks for the
 * catalogue afresh each time -- so this button's only job is to say
 * what happened: how many, or why not (most often that
 * connectors.registry_enabled is still off).
 */
static void
on_registry(ClawtLrgApp *app, JsonNode *reply, const GError *error,
            gpointer user_data)
{
    g_autofree gchar *text = NULL;

    if (reply == NULL)
        return;

    text = clawt_lrg_settings_imported_text(clawt_ipc_payload_int(
        clawt_ipc_reply_object(reply), "imported", 0));
    clawt_lrg_toast(app, text);
}

static void
on_registry_clicked(LrgButton *button, gpointer user_data)
{
    clawt_lrg_request(user_data, "connector.registry_refresh", NULL,
                      CLAWT_LRG_REQUEST_NONE, on_registry, NULL, NULL);
}

/* ── The list ─────────────────────────────────────────────────────── */

static void
on_list(ClawtLrgApp *app, JsonNode *reply, const GError *error,
        gpointer user_data)
{
    JsonArray *list;
    gint64 min_tools;
    gint64 min_chars;
    guint i;

    if (GPOINTER_TO_UINT(user_data) != connectors.generation ||
        reply == NULL)
        return;

    clawt_lrg_clear(connectors.list);
    list = clawt_lrg_settings_member_array(clawt_ipc_reply_object(reply),
                                           "connectors");
    min_tools = json_object_get_int_member_with_default(
        clawt_ipc_reply_object(reply), "directory_min_tools", 40);
    min_chars = json_object_get_int_member_with_default(
        clawt_ipc_reply_object(reply), "directory_min_chars", 100000);

    if (connectors.min_tools != NULL) {
        g_autofree gchar *tools_text = g_strdup_printf("%" G_GINT64_FORMAT,
                                                       min_tools);
        g_autofree gchar *chars_text = g_strdup_printf("%" G_GINT64_FORMAT,
                                                       min_chars);

        clawt_lrg_entry_show(app, connectors.min_tools, tools_text);
        clawt_lrg_entry_show(app, connectors.min_chars, chars_text);
    }

    if (connectors.fleet_budget != NULL) {
        g_autofree gchar *budget_text = g_strdup_printf(
            "%" G_GINT64_FORMAT, json_object_get_int_member_with_default(
                                     clawt_ipc_reply_object(reply),
                                     "max_result_bytes",
                                     clawt_mcp_result_default_budget()));

        clawt_lrg_entry_show(app, connectors.fleet_budget, budget_text);
    }

    if (list == NULL || json_array_get_length(list) == 0)
        clawt_lrg_take(connectors.list, clawt_lrg_row(
            "No connected accounts",
            "Connect one to give agents a service's tools without giving "
            "them the credential"));

    for (i = 0; list != NULL && i < json_array_get_length(list); i++) {
        JsonObject *entry = json_array_get_object_element(list, i);
        const gchar *name = clawt_ipc_payload_string(entry, "name");
        const gchar *provider = clawt_ipc_payload_string(entry, "provider");
        g_autofree gchar *subtitle =
            clawt_lrg_settings_connector_subtitle(entry);
        ClawtConnectorState state =
            clawt_lrg_settings_connector_state(entry, 0);
        LrgWidget *row;
        LrgWidget *open;

        if (name == NULL)
            continue;

        /*
         * Three states, not two: an expired credential that renews
         * itself is working normally, and drawing it as broken lights
         * the list up every hour and teaches somebody to ignore the one
         * that genuinely is.
         */
        row = clawt_lrg_row(name, subtitle);
        clawt_lrg_row_add_suffix(row, clawt_lrg_badge(
            clawt_connector_state_label(state),
            clawt_lrg_settings_connector_tone(state)));

        open = clawt_lrg_button("Actions…", "flat",
                                G_CALLBACK(on_actions_clicked), app);
        g_object_set_data_full(G_OBJECT(open), "clawt-connector",
                               g_strdup(name), g_free);
        g_object_set_data_full(G_OBJECT(open), "clawt-connector-provider",
                               g_strdup(provider), g_free);
        g_object_set_data_full(
            G_OBJECT(open), "clawt-connector-auth-server",
            g_strdup(clawt_ipc_payload_string(entry, "auth_server")), g_free);
        g_object_set_data(G_OBJECT(open), "clawt-connector-sign-in",
                          GINT_TO_POINTER(clawt_ipc_payload_boolean(
                              entry, "sign_in", FALSE)));
        g_object_set_data_full(G_OBJECT(open), "clawt-connector-directory",
                               g_strdup(clawt_ipc_payload_string(
                                   entry, "directory")), g_free);
        g_object_set_data_full(
            G_OBJECT(open), "clawt-connector-budget",
            clawt_lrg_settings_connector_budget_text(entry), g_free);
        g_object_set_data_full(
            G_OBJECT(open), "clawt-connector-budget-hint",
            clawt_lrg_settings_connector_budget_hint(entry), g_free);
        g_object_set_data(G_OBJECT(open), "clawt-connector-show-apps",
                          GINT_TO_POINTER(
                              clawt_lrg_settings_connector_show_apps(entry)));
        clawt_lrg_row_add_suffix(row, open);

        clawt_lrg_appear(app, row, i);
        clawt_lrg_take(connectors.list, row);

        /*
         * How many tools, and whether agents see them as a directory --
         * libclawt's sentence, the one the other clients draw too.  Its
         * own wrapping line, since a row's subtitle is one.
         */
        {
            g_autofree gchar *tools_line = clawt_mcp_directory_status_label(
                clawt_ipc_payload_string(entry, "directory"),
                json_object_get_int_member_with_default(entry, "tool_count",
                                                        -1),
                json_object_get_int_member_with_default(entry, "tool_chars",
                                                        0),
                min_tools, min_chars);

            clawt_lrg_take(connectors.list,
                           clawt_lrg_paragraph(tools_line, "muted"));
        }
    }

    clawt_lrg_app_wake(app);
}

static void
on_thresholds_saved(ClawtLrgApp *app, JsonNode *reply, const GError *error,
                    gpointer user_data)
{
    if (reply != NULL)
        clawt_lrg_toast(app, "Saved.");

    refresh(app);
}

/*
 * Through connector.settings, which refuses a negative threshold before
 * writing either.  Text that is not a whole number is said so here and
 * not sent, rather than saved as zero.
 */
static void
on_thresholds_save(LrgButton *button, gpointer user_data)
{
    ClawtLrgApp *app = user_data;
    g_autoptr(JsonBuilder) builder = json_builder_new();
    LrgWidget *entries[2];
    const gchar *keys[] = { "directory_min_tools", "directory_min_chars" };
    guint k;

    entries[0] = connectors.min_tools;
    entries[1] = connectors.min_chars;

    json_builder_begin_object(builder);

    for (k = 0; k < G_N_ELEMENTS(keys); k++) {
        const gchar *text = clawt_lrg_entry_text(entries[k]);
        gint64 value = 0;

        if (text == NULL || *text == '\0')
            continue;

        if (!g_ascii_string_to_signed(text, 10, 0, G_MAXINT64, &value,
                                      NULL)) {
            clawt_lrg_toast(app, "A threshold has to be a whole number, "
                                 "zero or more.");
            return;
        }

        json_builder_set_member_name(builder, keys[k]);
        json_builder_add_int_value(builder, value);
    }

    json_builder_end_object(builder);

    clawt_lrg_request(app, "connector.settings",
                      json_builder_get_root(builder), CLAWT_LRG_REQUEST_NONE,
                      on_thresholds_saved, NULL, NULL);
}

/* connectors.max_result_bytes, through connector.settings. */
static void
on_fleet_budget_save(LrgButton *button, gpointer user_data)
{
    ClawtLrgApp *app = user_data;
    g_autoptr(JsonBuilder) builder = json_builder_new();
    gint64 value = 0;

    if (!clawt_lrg_settings_budget_value(
            clawt_lrg_entry_text(connectors.fleet_budget), FALSE, &value)) {
        clawt_lrg_toast(app, "The budget is a whole number of bytes, 0 for "
                             "none.");
        return;
    }

    json_builder_begin_object(builder);
    json_builder_set_member_name(builder, "max_result_bytes");
    json_builder_add_int_value(builder, value);
    json_builder_end_object(builder);

    clawt_lrg_request(app, "connector.settings",
                      json_builder_get_root(builder), CLAWT_LRG_REQUEST_NONE,
                      on_thresholds_saved, NULL, NULL);
}

/* "Result budget" for every connector that does not set its own. */
static LrgWidget *
fleet_budget_field(ClawtLrgApp *app)
{
    LrgWidget *box = clawt_lrg_vbox(10.0f);
    LrgWidget *form = clawt_lrg_form_new();

    clawt_lrg_take(box, clawt_lrg_section("Results bigger than the budget"));
    clawt_lrg_take(box, clawt_lrg_paragraph(
        "A tool result past this many bytes is trimmed before the agent "
        "reads it, with a note at both ends; the whole result is kept for "
        "a day for the agent to query. A connector can set its own in its "
        "Actions. 0 turns the budget off.", "muted"));

    {
        g_autofree gchar *fallback = g_strdup_printf(
            "%" G_GINT64_FORMAT, clawt_mcp_result_default_budget());

        connectors.fleet_budget = clawt_lrg_entry(fallback, fallback);
    }
    clawt_lrg_form_add(form, "Result budget, in bytes",
                       connectors.fleet_budget, NULL);
    clawt_lrg_take(box, form);
    clawt_lrg_take(box, clawt_lrg_button(
        "Save", "primary", G_CALLBACK(on_fleet_budget_save), app));

    return box;
}

/* ── The integration broker ──────────────────────────────────────── */

static void
on_broker_moved(ClawtLrgApp *app, JsonNode *reply, const GError *error,
                gpointer user_data)
{
    refresh(app);
}

/* Start, stop and restart answer at once; the row follows the events. */
static void
on_broker_clicked(LrgButton *button, gpointer user_data)
{
    ClawtLrgApp *app = user_data;
    const gchar *kind = g_object_get_data(G_OBJECT(button), "clawt-kind");

    if (kind != NULL)
        clawt_lrg_request(app, kind, NULL, CLAWT_LRG_REQUEST_NONE,
                          on_broker_moved, NULL, NULL);
}

/*
 * Tailscale Serve on or off, as a JSON boolean.  The daemon answers once
 * tailscaled agrees; the row redraws from that answer and the
 * broker.changed that follows.
 */
static void
on_broker_serve_clicked(LrgButton *button, gpointer user_data)
{
    ClawtLrgApp *app = user_data;
    gboolean on = GPOINTER_TO_INT(g_object_get_data(G_OBJECT(button),
                                                    "clawt-serve"));
    JsonObject *object = json_object_new();
    JsonNode *payload = json_node_new(JSON_NODE_OBJECT);

    json_object_set_boolean_member(object, "enabled", on);
    json_node_take_object(payload, object);
    clawt_lrg_request(app, "broker.serve", payload, CLAWT_LRG_REQUEST_NONE,
                      on_broker_moved, NULL, NULL);
}

static void
add_broker_button(ClawtLrgApp *app, LrgWidget *row, const gchar *label,
                  const gchar *kind)
{
    LrgWidget *button = clawt_lrg_button(label, "flat",
                                         G_CALLBACK(on_broker_clicked), app);

    g_object_set_data(G_OBJECT(button), "clawt-kind", (gpointer)kind);
    clawt_lrg_row_add_suffix(row, button);
}

/*
 * The row: which broker and the library's word for its state, what it
 * is doing or why it failed, its dashboard, and the buttons that can do
 * something now.
 */
static void
on_broker_status(ClawtLrgApp *app, JsonNode *reply, const GError *error,
                 gpointer user_data)
{
    JsonObject *status;
    g_autofree gchar *title = NULL;
    g_autofree gchar *subtitle = NULL;
    const gchar *nick;
    const gchar *detail;
    const gchar *url;
    gint state = (gint)CLAWT_BROKER_STATE_DISABLED;
    gboolean enabled;
    LrgWidget *row;

    if (GPOINTER_TO_UINT(user_data) != connectors.broker_generation ||
        reply == NULL || connectors.broker == NULL)
        return;

    status = clawt_ipc_reply_object(reply);
    enabled = clawt_ipc_payload_boolean(status, "enabled", FALSE);
    nick = clawt_ipc_payload_string(status, "state");
    detail = clawt_ipc_payload_string(status, "detail");
    url = clawt_broker_status_open_url(status);

    if (nick != NULL)
        clawt_enum_from_nick(CLAWT_TYPE_BROKER_STATE, nick, &state);

    title = g_strdup_printf("%s — %s",
                            clawt_ipc_payload_string(status, "label") != NULL
                            ? clawt_ipc_payload_string(status, "label")
                            : "Integration broker",
                            clawt_broker_state_label((ClawtBrokerState)state));

    if (!enabled)
        subtitle = g_strdup("Off. Set broker.enabled to run it");
    else if (clawt_ipc_payload_string(status, "refusal") != NULL)
        subtitle = g_strdup(clawt_ipc_payload_string(status, "refusal"));
    else
        subtitle = g_strdup_printf("Dashboard: %s", url != NULL ? url : "?");

    clawt_lrg_clear(connectors.broker);
    row = clawt_lrg_row(title, subtitle);

    if (url != NULL && state == CLAWT_BROKER_STATE_RUNNING) {
        LrgWidget *open = clawt_lrg_button("Dashboard", "flat", NULL, NULL);

        /* on_open_page() reads the app off the button and the URL as data */
        g_object_set_data(G_OBJECT(open), "clawt-app", app);
        g_signal_connect_data(open, "clicked", G_CALLBACK(on_open_page),
                              g_strdup(url),
                              (GClosureNotify)(void (*)(void))g_free, 0);
        clawt_lrg_row_add_suffix(row, open);
    }

    if (enabled && (state == CLAWT_BROKER_STATE_STOPPED ||
                    state == CLAWT_BROKER_STATE_ERROR))
        add_broker_button(app, row, "Start", "broker.start");

    if (state == CLAWT_BROKER_STATE_STARTING ||
        state == CLAWT_BROKER_STATE_RUNNING ||
        state == CLAWT_BROKER_STATE_ERROR)
        add_broker_button(app, row, "Stop", "broker.stop");

    if (enabled && (state == CLAWT_BROKER_STATE_RUNNING ||
                    state == CLAWT_BROKER_STATE_ERROR))
        add_broker_button(app, row, "Restart", "broker.restart");

    clawt_lrg_take(connectors.broker, row);

    /* What it is doing, on a line of its own: a row's subtitle is one. */
    if (enabled && detail != NULL)
        clawt_lrg_take(connectors.broker, clawt_lrg_paragraph(detail,
                                                              "muted"));

    /* Tailscale Serve: where it is served or why not, and the switch. */
    if (enabled) {
        g_autofree gchar *caption = clawt_broker_serve_caption(status);
        JsonObject *serve = json_object_has_member(status, "serve")
            ? json_object_get_object_member(status, "serve") : NULL;
        gboolean serving = clawt_ipc_payload_boolean(serve, "enabled", FALSE);
        LrgWidget *serve_row = clawt_lrg_row("Serve over HTTPS on the tailnet",
                                             NULL);
        LrgWidget *toggle = clawt_lrg_button(
            serving ? "Stop serving" : "Serve", "flat",
            G_CALLBACK(on_broker_serve_clicked), app);

        g_object_set_data(G_OBJECT(toggle), "clawt-serve",
                          GINT_TO_POINTER(!serving));
        clawt_lrg_row_add_suffix(serve_row, toggle);
        clawt_lrg_take(connectors.broker, serve_row);
        clawt_lrg_take(connectors.broker, clawt_lrg_paragraph(caption,
                                                              "muted"));
    }

    clawt_lrg_app_wake(app);
}

/* ── Agent email ──────────────────────────────────────────────────── */

/* Check now: a poll; what it finds arrives as inbox.* events. */
static void
on_inbox_check(LrgButton *button, gpointer user_data)
{
    ClawtLrgApp *app = user_data;
    g_autoptr(JsonBuilder) builder = json_builder_new();

    json_builder_begin_object(builder);
    json_builder_set_member_name(builder, "agent");
    json_builder_add_string_value(builder,
        g_object_get_data(G_OBJECT(button), "clawt-agent"));
    json_builder_set_member_name(builder, "label");
    json_builder_add_string_value(builder,
        g_object_get_data(G_OBJECT(button), "clawt-label"));
    json_builder_end_object(builder);

    clawt_lrg_request(app, "inbox.check", json_builder_get_root(builder),
                      CLAWT_LRG_REQUEST_NONE, on_broker_moved, NULL, NULL);
}

static void
on_inboxes(ClawtLrgApp *app, JsonNode *reply, const GError *error,
           gpointer user_data)
{
    JsonObject *listing;
    JsonArray *inboxes = NULL;
    guint i;

    if (GPOINTER_TO_UINT(user_data) != connectors.mail_generation ||
        reply == NULL || connectors.mail == NULL)
        return;

    listing = clawt_ipc_reply_object(reply);
    if (listing != NULL && json_object_has_member(listing, "inboxes"))
        inboxes = json_object_get_array_member(listing, "inboxes");

    if (inboxes == NULL || json_array_get_length(inboxes) == 0) {
        clawt_lrg_take(connectors.mail, clawt_lrg_paragraph(
            "No inboxes. Add an agentmail or stalwart integration, then "
            "`clawtilla inbox provision <agent> <integration>`.", "muted"));
        clawt_lrg_app_wake(app);
        return;
    }

    for (i = 0; i < json_array_get_length(inboxes); i++) {
        JsonObject *one = json_array_get_object_element(inboxes, i);
        const gchar *wake = clawt_ipc_payload_string(one, "wake");
        const gchar *address = clawt_ipc_payload_string(one, "address");
        const gchar *problem = clawt_ipc_payload_string(one, "error");
        g_autofree gchar *title = g_strdup_printf("%s · %s",
            clawt_ipc_payload_string(one, "agent"),
            clawt_ipc_payload_string(one, "label"));
        g_autofree gchar *how = g_strcmp0(wake, "delayed") == 0
            ? g_strdup_printf("wakes after %" G_GINT64_FORMAT " min unread",
                              clawt_ipc_payload_int(one, "wake_delay_minutes", 10))
            : g_strdup(g_strcmp0(wake, "immediate") == 0 ? "wakes at once"
                                                         : "never wakes");
        g_autofree gchar *subtitle = g_strdup_printf("%s (%s), %s%s",
            address != NULL && *address != '\0' ? address : "not provisioned",
            clawt_ipc_payload_string(one, "service"), how,
            clawt_ipc_payload_boolean(one, "streaming", FALSE) ? ", live" : "");
        LrgWidget *row = clawt_lrg_row(title, subtitle);

        if (clawt_ipc_payload_boolean(one, "live", FALSE)) {
            LrgWidget *check = clawt_lrg_button("Check now", "flat",
                                                G_CALLBACK(on_inbox_check), app);

            g_object_set_data_full(G_OBJECT(check), "clawt-agent",
                g_strdup(clawt_ipc_payload_string(one, "agent")), g_free);
            g_object_set_data_full(G_OBJECT(check), "clawt-label",
                g_strdup(clawt_ipc_payload_string(one, "label")), g_free);
            clawt_lrg_row_add_suffix(row, check);
        }
        clawt_lrg_take(connectors.mail, row);
        if (problem != NULL)
            clawt_lrg_take(connectors.mail, clawt_lrg_paragraph(problem, "muted"));
    }

    clawt_lrg_app_wake(app);
}

/*
 * The fleet's Stalwart: the mode and the library's word for its state,
 * what it is doing, where it answers, and the buttons for a managed one.
 * Then the inboxes, in the same card.
 */
static void
on_mailserver_status(ClawtLrgApp *app, JsonNode *reply, const GError *error,
                     gpointer user_data)
{
    JsonObject *status;
    g_autofree gchar *title = NULL;
    g_autofree gchar *subtitle = NULL;
    const gchar *mode;
    const gchar *nick;
    gint state = (gint)CLAWT_BROKER_STATE_DISABLED;
    gboolean managed;
    LrgWidget *row;

    if (GPOINTER_TO_UINT(user_data) != connectors.mail_generation ||
        reply == NULL || connectors.mail == NULL)
        return;

    status = clawt_ipc_reply_object(reply);
    mode = clawt_ipc_payload_string(status, "mode");
    nick = clawt_ipc_payload_string(status, "state");
    managed = g_strcmp0(mode, "managed") == 0;
    if (managed && nick != NULL)
        clawt_enum_from_nick(CLAWT_TYPE_BROKER_STATE, nick, &state);

    title = g_strdup_printf("Stalwart (%s) — %s", mode != NULL ? mode : "off",
        managed ? clawt_broker_state_label((ClawtBrokerState)state)
                : (clawt_ipc_payload_string(status, "label") != NULL
                   ? clawt_ipc_payload_string(status, "label") : "Off"));
    subtitle = g_strcmp0(mode, "off") == 0 || mode == NULL
        ? g_strdup("Off. Set mailserver.mode for stalwart inboxes")
        : g_strdup_printf("JMAP %s, domain %s",
                          clawt_ipc_payload_string(status, "url") != NULL
                          ? clawt_ipc_payload_string(status, "url") : "?",
                          clawt_ipc_payload_string(status, "domain") != NULL &&
                          *clawt_ipc_payload_string(status, "domain") != '\0'
                          ? clawt_ipc_payload_string(status, "domain") : "not set");

    clawt_lrg_clear(connectors.mail);
    row = clawt_lrg_row(title, subtitle);
    if (managed && (state == CLAWT_BROKER_STATE_STOPPED ||
                    state == CLAWT_BROKER_STATE_ERROR))
        add_broker_button(app, row, "Start", "mailserver.start");
    if (managed && (state == CLAWT_BROKER_STATE_STARTING ||
                    state == CLAWT_BROKER_STATE_RUNNING ||
                    state == CLAWT_BROKER_STATE_ERROR))
        add_broker_button(app, row, "Stop", "mailserver.stop");
    if (managed && (state == CLAWT_BROKER_STATE_RUNNING ||
                    state == CLAWT_BROKER_STATE_ERROR))
        add_broker_button(app, row, "Restart", "mailserver.restart");
    clawt_lrg_take(connectors.mail, row);

    if (clawt_ipc_payload_string(status, "detail") != NULL)
        clawt_lrg_take(connectors.mail, clawt_lrg_paragraph(
            clawt_ipc_payload_string(status, "detail"), "muted"));
    if (clawt_ipc_payload_string(status, "note") != NULL)
        clawt_lrg_take(connectors.mail, clawt_lrg_paragraph(
            clawt_ipc_payload_string(status, "note"), "muted"));

    /* the inboxes follow, under the same generation */
    clawt_lrg_request(app, "inbox.list", NULL, CLAWT_LRG_QUIET, on_inboxes,
                      GUINT_TO_POINTER(connectors.mail_generation), NULL);
    clawt_lrg_app_wake(app);
}

void
clawt_lrg_settings_connectors_event(ClawtLrgApp *app, ClawtEvent *event)
{
    const gchar *kind = clawt_event_get_kind(event);

    /* every end of an inbox's life is an event, so nothing only counts up */
    if (g_strcmp0(kind, "broker.changed") == 0 ||
        g_strcmp0(kind, "mailserver.changed") == 0 ||
        g_str_has_prefix(kind != NULL ? kind : "", "inbox."))
        refresh(app);
}

static void
refresh(ClawtLrgApp *app)
{
    if (connectors.list == NULL)
        return;

    connectors.generation++;
    clawt_lrg_request(app, "connector.list", NULL, CLAWT_LRG_QUIET, on_list,
                      GUINT_TO_POINTER(connectors.generation), NULL);

    if (connectors.broker != NULL) {
        connectors.broker_generation++;
        clawt_lrg_request(app, "broker.status", NULL, CLAWT_LRG_QUIET,
                          on_broker_status,
                          GUINT_TO_POINTER(connectors.broker_generation),
                          NULL);
    }

    if (connectors.mail != NULL) {
        connectors.mail_generation++;
        clawt_lrg_request(app, "mailserver.status", NULL, CLAWT_LRG_QUIET,
                          on_mailserver_status,
                          GUINT_TO_POINTER(connectors.mail_generation), NULL);
    }
}

static LrgWidget *
build(ClawtLrgApp *app)
{
    LrgWidget *page = clawt_lrg_page_new("Connectors",
                                         "Connected accounts");
    LrgWidget *toolbar = clawt_lrg_page_toolbar(page);
    LrgWidget *box = clawt_lrg_vbox(10.0f);

    clawt_lrg_take(toolbar,
                   clawt_lrg_button("Import the registry", "flat",
                                    G_CALLBACK(on_registry_clicked), app));
    clawt_lrg_take(toolbar,
                   clawt_lrg_button("Connect an account", "primary",
                                    G_CALLBACK(on_add_clicked), app));

    /*
     * The integration broker first: its connectors are in the list below,
     * and its dashboard is where SaaS sign-ins happen.
     */
    {
        LrgWidget *broker = clawt_lrg_vbox(6.0f);

        clawt_lrg_take(broker, clawt_lrg_section("Integration broker"));
        clawt_lrg_take(broker, clawt_lrg_paragraph(
            "App integrations behind one gateway clawtilla runs in podman. "
            "Each agent or team names its gateway server in broker_server "
            "and reaches it as a connector below.", "muted"));
        connectors.broker = clawt_lrg_vbox(6.0f);
        clawt_lrg_add(broker, connectors.broker);
        g_object_unref(connectors.broker);
        clawt_lrg_take(clawt_lrg_page_body(page), clawt_lrg_card(broker));
    }

    /* Agent email: the fleet's Stalwart and every agent's inboxes. */
    {
        LrgWidget *mail = clawt_lrg_vbox(6.0f);

        clawt_lrg_take(mail, clawt_lrg_section("Agent email"));
        clawt_lrg_take(mail, clawt_lrg_paragraph(
            "Agents' own inboxes. New mail wakes an agent at once, after it "
            "has sat unread a while, or never, as each inbox's wake says; "
            "priority senders always wake it.", "muted"));
        connectors.mail = clawt_lrg_vbox(6.0f);
        clawt_lrg_add(mail, connectors.mail);
        g_object_unref(connectors.mail);
        clawt_lrg_take(clawt_lrg_page_body(page), clawt_lrg_card(mail));
    }

    clawt_lrg_take(box, clawt_lrg_paragraph(
        "An account clawtilla holds the credential for. Agents get its "
        "tools; the token stays here, is renewed here, and can be "
        "withdrawn here.", "muted"));

    connectors.list = clawt_lrg_vbox(6.0f);
    clawt_lrg_add(box, connectors.list);
    g_object_unref(connectors.list);

    clawt_lrg_take(clawt_lrg_page_body(page), clawt_lrg_card(box));

    /*
     * Servers with many tools: the thresholds `auto` measures a
     * connector against.  Per connector the choice is in its Actions.
     */
    {
        LrgWidget *many = clawt_lrg_vbox(10.0f);
        LrgWidget *form = clawt_lrg_form_new();

        clawt_lrg_take(many, clawt_lrg_section("Servers with many tools"));
        clawt_lrg_take(many, clawt_lrg_paragraph(
            "Past either of these, a connector set to Auto reaches agents "
            "as a directory -- search, describe and call -- unless the "
            "agent's CLI searches tools itself, as Claude Code does.",
            "muted"));

        connectors.min_tools = clawt_lrg_entry("40", "40");
        connectors.min_chars = clawt_lrg_entry("100000", "100000");
        clawt_lrg_form_add(form, "More tools than", connectors.min_tools,
                           NULL);
        clawt_lrg_form_add(form, "More characters of tool definitions than",
                           connectors.min_chars, NULL);
        clawt_lrg_take(many, form);
        clawt_lrg_take(many, clawt_lrg_button(
            "Save", "primary", G_CALLBACK(on_thresholds_save), app));

        clawt_lrg_take(clawt_lrg_page_body(page), clawt_lrg_card(many));
    }

    clawt_lrg_take(clawt_lrg_page_body(page),
                   clawt_lrg_card(fleet_budget_field(app)));

    return page;
}

static const ClawtLrgSettingsPage page_impl = {
    "connectors", "Connectors", build, refresh
};

const ClawtLrgSettingsPage *
clawt_lrg_settings_connectors_page(void)
{
    return &page_impl;
}
