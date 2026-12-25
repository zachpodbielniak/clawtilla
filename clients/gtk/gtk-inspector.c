/*
 * gtk-inspector.c - The inspector page
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * Everything an agent is configured with, and the two things that page
 * does beyond editing: deleting the agent, and opening one of its
 * workspace files in $EDITOR.
 *
 * One of the pages split out of clawt-window.c.  Everything it needs
 * from the window -- the instance struct, and the helpers more than one
 * page uses -- comes from clawt-window-private.h.
 */

#include "clawt-window-private.h"
#include "clawt-gtk-face.h"

static const gchar *use_row_value(ClawtWindow *self);

/* ── Inspector ───────────────────────────────────────────────────── */

/*
 * The runtime.network nickname the combo row holds, walked from the
 * enum the rows were drawn from -- never a list of names of our own.
 */
static const gchar *
network_row_value(ClawtWindow *self)
{
    g_autoptr(GEnumClass) klass = NULL;
    guint chosen;

    if (self->network_row == NULL)
        return NULL;

    klass = g_type_class_ref(CLAWT_TYPE_RUNTIME_NETWORK);
    chosen = adw_combo_row_get_selected(ADW_COMBO_ROW(self->network_row));

    return chosen < klass->n_values ? klass->values[chosen].value_nick
                                    : NULL;
}

/*
 * What the network row says under itself: the chosen option's one line
 * while the sandbox is on, and why it is greyed while it is off -- in
 * the library's words, which are the refusal the daemon would give.
 */
static void
sync_network_row(ClawtWindow *self)
{
    gboolean confined;
    const gchar *network;

    if (self->network_row == NULL || self->confine_row == NULL)
        return;

    confined = adw_switch_row_get_active(ADW_SWITCH_ROW(self->confine_row));

    /*
     * Turning the sandbox off takes the network back to open with it,
     * since nothing else could be saved: the row shows what will be.
     */
    if (!confined)
        adw_combo_row_set_selected(ADW_COMBO_ROW(self->network_row),
                                   CLAWT_RUNTIME_NETWORK_OPEN);

    network = network_row_value(self);
    gtk_widget_set_sensitive(self->network_row, confined);
    adw_action_row_set_subtitle(
        ADW_ACTION_ROW(self->network_row),
        confined ? clawt_egress_network_choice_explanation(network)
                 : clawt_egress_network_notice(network, "none"));
}

static void
on_network_inputs_changed(GObject *object, GParamSpec *pspec,
                          gpointer user_data)
{
    (void)object;
    (void)pspec;

    sync_network_row(user_data);
}

static GtkWidget *
info_row(const gchar *title, const gchar *value)
{
    GtkWidget *row = adw_action_row_new();

    clawt_gtk_set_row_text(row, title, value != NULL ? value : "-");

    return row;
}

/*
 * Shared by the inspector and the sidebar's context menu, which names
 * the agent it was opened on: right-clicking a row does not select it
 * (opening a conversation reads it, and a menu is not a navigation).
 */
void
clawt_gtk_agent_action_for(ClawtWindow *self, const gchar *agent_id,
                           const gchar *kind)
{
    g_autoptr(JsonNode) reply = NULL;

    if (agent_id == NULL || kind == NULL)
        return;

    reply = clawt_window_request(
        self, kind, clawt_build_payload("agent", agent_id, NULL));

    (void)reply;

    /*
     * Refreshed whether or not it worked.  A start that fails still moves
     * the agent to ERROR, and skipping the refresh on failure left the
     * sidebar showing "stopped" next to a toast explaining why it could
     * not start -- two contradictory answers on screen at once.
     */
    clawt_gtk_refresh_agents(self);
    clawt_gtk_refresh_selected(self);
}

static void
on_agent_action(GtkButton *button, gpointer user_data)
{
    g_autofree gchar *agent = g_strdup(clawt_gtk_inspector_agent(user_data));
    g_autofree gchar *kind =
        g_strdup(g_object_get_data(G_OBJECT(button), "kind"));

    clawt_gtk_agent_action_for(user_data, agent, kind);
}

static GtkWidget *
action_button(ClawtWindow *self, const gchar *label, const gchar *kind,
              gboolean sensitive, const gchar *why_not)
{
    GtkWidget *button = gtk_button_new_with_label(label);

    g_object_set_data_full(G_OBJECT(button), "kind", g_strdup(kind), g_free);
    g_signal_connect(button, "clicked", G_CALLBACK(on_agent_action), self);

    gtk_widget_set_sensitive(button, sensitive);

    /*
     * A disabled control says why.  A greyed-out button with no
     * explanation is the interface equivalent of a shrug.
     */
    if (!sensitive && why_not != NULL)
        gtk_widget_set_tooltip_text(button, why_not);

    return button;
}

/* The Rehearse form on the agent this Overview was drawn for (#148). */
static void
on_rehearse_agent(GtkButton *button, gpointer user_data)
{
    const gchar *agent_id = g_object_get_data(G_OBJECT(button), "agent-id");

    clawt_gtk_open_rehearse_form(user_data, agent_id);
}

/*
 * Sends one of @agent_id's settings, and reports it if the daemon
 * refuses.  The agent is always named by the caller: "the selected one"
 * is a different agent by the second of two requests.
 *
 * Returns: %TRUE if it was accepted
 */
gboolean
clawt_gtk_apply_setting_for(ClawtWindow *self, const gchar *agent_id,
                            const gchar *key, const gchar *value,
                            gboolean *restart_required)
{
    g_autoptr(JsonNode) reply = NULL;

    if (agent_id == NULL)
        return FALSE;

    reply = clawt_window_request(
        self, "agent.set",
        clawt_build_payload("agent", agent_id, "key", key,
                            "value", value, NULL));

    if (reply == NULL)
        return FALSE;

    /*
     * An AI CLI lists its tools once, when its session starts, so a
     * permission changed under a running agent reaches its files and not
     * its session. Handed back rather than toasted here, because a save
     * applies a dozen settings and a dozen toasts is not an answer.
     */
    if (restart_required != NULL)
        *restart_required = clawt_json_boolean(clawt_payload_of(reply),
                                               "restart_required", FALSE);

    return TRUE;
}

/*
 * The computer types, walked from the library rather than named here.
 *
 * There were four copies of this list in this file and a fifth in the
 * web client, so adding a type meant editing five places and the one
 * missed was a type the fleet had and a client could not offer. Same
 * shape as the colour schemes, and invisible to `make parity` for the
 * same reason: a computer type sends no frame of its own.
 *
 * Built once and kept, because a GtkStringList made from it outlives
 * the call and the nicks are static storage in the library.
 */
const gchar *const *
clawt_gtk_computer_type_nicks(void)
{
    static const gchar **nicks = NULL;

    if (nicks == NULL) {
        guint n = clawt_computer_type_count();
        guint i;

        nicks = g_new0(const gchar *, n + 1);

        for (i = 0; i < n; i++)
            nicks[i] = clawt_computer_type_nth_nick(i);
    }

    return (const gchar *const *)nicks;
}

/*
 * A combo's selection as a type nick.
 *
 * Clamped against the library's own count. The bound used to be a
 * literal 3, which is the kind of number that is silently one short the
 * day a type is added -- and the symptom would be the last entry in the
 * list choosing the one before it.
 */
const gchar *
clawt_gtk_computer_type_nick_at(guint selected)
{
    return clawt_computer_type_nth_nick(
        MIN(selected, clawt_computer_type_count() - 1));
}

ClawtComputerType
clawt_gtk_computer_type_from_nick(const gchar *nick)
{
    gint value = CLAWT_COMPUTER_NONE;

    clawt_enum_from_nick(CLAWT_TYPE_COMPUTER_TYPE, nick, &value);

    return (ClawtComputerType)value;
}

/* ── Fallbacks ───────────────────────────────────────────────────── */

/*
 * One entry of `model.fallbacks` as the editor draws it: the provider
 * and model rows every other model picker in this client uses, and an
 * account combo whose ids are kept beside it because its labels say
 * more than the id.
 */
typedef struct {
    ClawtWindow  *window;
    ModelChooser  models;
    GtkWidget    *account_row;
    GPtrArray    *account_ids;      /* gchar*, "" for the CLI's own login */
} FallbackEntry;

static void
fallback_entry_free(gpointer data)
{
    FallbackEntry *entry = data;

    g_clear_pointer(&entry->models.catalog, json_node_unref);
    g_clear_pointer(&entry->account_ids, g_ptr_array_unref);
    g_free(entry);
}

/*
 * A widget pointer that goes NULL when the widget does.  The inspector
 * is cleared from more places than it is built (a room selection, a
 * removal), and a plain pointer kept across that is one a later event
 * writes through.
 */
static void
set_weak(GtkWidget **slot, GtkWidget *widget)
{
    if (*slot != NULL)
        g_object_remove_weak_pointer(G_OBJECT(*slot), (gpointer *)slot);

    *slot = widget;

    if (widget != NULL)
        g_object_add_weak_pointer(G_OBJECT(widget), (gpointer *)slot);
}

/* The editor's own state, before it is drawn again. */
static void
fallback_editor_reset(ClawtWindow *self)
{
    g_clear_pointer(&self->fallback_entries, g_ptr_array_unref);
    g_clear_pointer(&self->fallback_rows, g_ptr_array_unref);
    g_clear_pointer(&self->fallback_catalog, json_node_unref);
    g_clear_pointer(&self->fallback_accounts, json_node_unref);
    g_clear_pointer(&self->fallbacks_saved, g_free);
    set_weak(&self->fallbacks_row, NULL);
}

void
clawt_gtk_fallback_editor_clear(ClawtWindow *self)
{
    fallback_editor_reset(self);
    set_weak(&self->failover_row, NULL);
}

/*
 * The logins an entry for @provider can name, and @want whatever it is.
 *
 * Asked of clawt_model_fallback_account_fits() per entry, because
 * account.list's own "usable" is about the agent's provider and an entry
 * may run another CLI.  The current account stays even when it does not
 * fit -- a combo that cannot show the value replaces it on the next save
 * without anybody choosing to, and the daemon's refusal is the better
 * place to learn it is wrong.
 */
static void
fallback_fill_accounts(FallbackEntry *entry, const gchar *provider,
                       const gchar *want)
{
    ClawtWindow *self = entry->window;
    g_autoptr(GtkStringList) labels = gtk_string_list_new(NULL);
    JsonObject *root = (self->fallback_accounts != NULL)
                       ? clawt_payload_of(self->fallback_accounts) : NULL;
    JsonArray *accounts = NULL;
    guint selected = 0;
    guint i;

    if (root != NULL && json_object_has_member(root, "accounts") &&
        JSON_NODE_HOLDS_ARRAY(json_object_get_member(root, "accounts")))
        accounts = json_object_get_array_member(root, "accounts");

    g_ptr_array_set_size(entry->account_ids, 0);
    g_ptr_array_add(entry->account_ids, g_strdup(""));
    gtk_string_list_append(labels, "The CLI's own login");

    for (i = 0; accounts != NULL && i < json_array_get_length(accounts); i++) {
        JsonObject *account = json_array_get_object_element(accounts, i);
        const gchar *id = clawt_json_string(account, "id", NULL);
        const gchar *description = clawt_json_string(account, "description",
                                                     NULL);
        gboolean fits = clawt_model_fallback_account_fits(
            clawt_json_string(account, "provider", NULL), provider);
        g_autofree gchar *label = NULL;

        if (id == NULL || (!fits && g_strcmp0(id, want) != 0))
            continue;

        label = g_strdup_printf("%s%s%s%s", id,
                                description != NULL ? " -- " : "",
                                description != NULL ? description : "",
                                fits ? "" : " (a login for another CLI)");

        if (g_strcmp0(id, want) == 0)
            selected = entry->account_ids->len;

        g_ptr_array_add(entry->account_ids, g_strdup(id));
        gtk_string_list_append(labels, label);
    }

    /* Named but not declared at all: still shown, still the value. */
    if (want != NULL && *want != '\0' && selected == 0) {
        g_autofree gchar *label = g_strdup_printf("%s (not declared)", want);

        selected = entry->account_ids->len;
        g_ptr_array_add(entry->account_ids, g_strdup(want));
        gtk_string_list_append(labels, label);
    }

    adw_combo_row_set_model(ADW_COMBO_ROW(entry->account_row),
                            G_LIST_MODEL(labels));
    adw_combo_row_set_selected(ADW_COMBO_ROW(entry->account_row), selected);
}

static const gchar *
fallback_account_id(FallbackEntry *entry)
{
    guint chosen = adw_combo_row_get_selected(ADW_COMBO_ROW(entry->account_row));

    if (chosen >= entry->account_ids->len)
        return "";

    return g_ptr_array_index(entry->account_ids, chosen);
}

/*
 * A login belongs to one CLI, so the list follows the provider.  The
 * chosen one is kept when it is a login for the new provider too.
 */
static void
on_fallback_provider_changed(GObject *object, GParamSpec *pspec,
                             gpointer user_data)
{
    FallbackEntry *entry = user_data;
    g_autofree gchar *was = g_strdup(fallback_account_id(entry));
    const gchar *provider = clawt_gtk_chooser_provider_id(&entry->models);
    const gchar *keep = NULL;
    JsonObject *root;
    JsonArray *accounts = NULL;
    guint i;

    (void)object;
    (void)pspec;

    root = (entry->window->fallback_accounts != NULL)
           ? clawt_payload_of(entry->window->fallback_accounts) : NULL;
    if (root != NULL && json_object_has_member(root, "accounts") &&
        JSON_NODE_HOLDS_ARRAY(json_object_get_member(root, "accounts")))
        accounts = json_object_get_array_member(root, "accounts");

    for (i = 0; accounts != NULL && i < json_array_get_length(accounts); i++) {
        JsonObject *account = json_array_get_object_element(accounts, i);

        if (g_strcmp0(clawt_json_string(account, "id", NULL), was) == 0 &&
            clawt_model_fallback_account_fits(
                clawt_json_string(account, "provider", NULL), provider))
            keep = was;
    }

    fallback_fill_accounts(entry, provider, keep);
}

/*
 * What the editor holds, in order.  An entry whose model was left blank
 * is kept with an empty model so that adding or moving a row does not
 * lose it; saving is what refuses it.
 *
 * Returns: (transfer full) (element-type ClawtModelFallback): the entries
 */
static GPtrArray *
fallback_editor_read(ClawtWindow *self)
{
    GPtrArray *list = g_ptr_array_new_with_free_func(
        (GDestroyNotify)clawt_model_fallback_free);
    guint i;

    for (i = 0; self->fallback_entries != NULL &&
                i < self->fallback_entries->len; i++) {
        FallbackEntry *entry = g_ptr_array_index(self->fallback_entries, i);
        g_autofree gchar *model = clawt_gtk_chooser_model(&entry->models);
        const gchar *provider = clawt_gtk_chooser_provider_id(&entry->models);

        g_ptr_array_add(list, clawt_model_fallback_new(
            provider != NULL ? provider : "", model != NULL ? model : "",
            fallback_account_id(entry)));
    }

    return list;
}

static void fallback_editor_draw(ClawtWindow *self, GPtrArray *list);

/*
 * Add, remove and move all edit the list as read back from the rows and
 * draw it again, so an unsaved choice in one entry survives moving
 * another.  Nothing is sent until "Save changes".
 */
static void
on_fallback_edit(GtkButton *button, gpointer user_data)
{
    ClawtWindow *self = user_data;
    const gchar *op = g_object_get_data(G_OBJECT(button), "fallback-op");
    guint index = GPOINTER_TO_UINT(g_object_get_data(G_OBJECT(button),
                                                     "fallback-index"));
    g_autoptr(GPtrArray) list = fallback_editor_read(self);

    if (g_strcmp0(op, "add") == 0) {
        /*
         * Starting from the agent's own provider is a guess, and the
         * cheapest one to correct: the commonest fallback is a smaller
         * model on the same CLI, or the same model on another login.
         */
        const gchar *provider =
            clawt_gtk_chooser_provider_id(&self->inspector_models);

        g_ptr_array_add(list, clawt_model_fallback_new(
            provider != NULL ? provider : "", "", NULL));
    } else if (g_strcmp0(op, "remove") == 0 && index < list->len) {
        g_ptr_array_remove_index(list, index);
    } else if (g_strcmp0(op, "up") == 0 && index > 0 && index < list->len) {
        gpointer moved = list->pdata[index];

        list->pdata[index] = list->pdata[index - 1];
        list->pdata[index - 1] = moved;
    } else if (g_strcmp0(op, "down") == 0 && index + 1 < list->len) {
        gpointer moved = list->pdata[index];

        list->pdata[index] = list->pdata[index + 1];
        list->pdata[index + 1] = moved;
    } else {
        return;
    }

    fallback_editor_draw(self, list);

    if (self->fallbacks_row != NULL)
        adw_expander_row_set_expanded(ADW_EXPANDER_ROW(self->fallbacks_row),
                                      TRUE);
}

static GtkWidget *
fallback_button(ClawtWindow *self, const gchar *icon, const gchar *tooltip,
                const gchar *op, guint index, gboolean sensitive)
{
    GtkWidget *button = gtk_button_new_from_icon_name(icon);

    gtk_widget_set_valign(button, GTK_ALIGN_CENTER);
    gtk_widget_add_css_class(button, "flat");
    gtk_widget_set_tooltip_text(button, tooltip);
    gtk_widget_set_sensitive(button, sensitive);
    g_object_set_data(G_OBJECT(button), "fallback-op", (gpointer)op);
    g_object_set_data(G_OBJECT(button), "fallback-index",
                      GUINT_TO_POINTER(index));
    g_signal_connect(button, "clicked", G_CALLBACK(on_fallback_edit), self);

    return button;
}

static void
fallback_add_row(ClawtWindow *self, GtkWidget *row)
{
    adw_expander_row_add_row(ADW_EXPANDER_ROW(self->fallbacks_row), row);
    g_ptr_array_add(self->fallback_rows, row);
}

/*
 * The entries, drawn into the expander from @list.  The rows of the
 * previous drawing are taken out first: an expander, like a preferences
 * group, cannot enumerate what it was given.
 */
static void
fallback_editor_draw(ClawtWindow *self, GPtrArray *list)
{
    guint i;

    if (self->fallbacks_row == NULL)
        return;

    for (i = 0; i < self->fallback_rows->len; i++)
        adw_expander_row_remove(ADW_EXPANDER_ROW(self->fallbacks_row),
                                g_ptr_array_index(self->fallback_rows, i));

    g_ptr_array_set_size(self->fallback_rows, 0);
    g_ptr_array_set_size(self->fallback_entries, 0);

    if (list->len == 0) {
        GtkWidget *none = adw_action_row_new();

        clawt_gtk_set_row_text(none, "No fallbacks",
                               "At a limit the agent waits for the reset. "
                               "Add one with the + button.");
        fallback_add_row(self, none);
    }

    for (i = 0; i < list->len; i++) {
        ClawtModelFallback *value = g_ptr_array_index(list, i);
        FallbackEntry *entry = g_new0(FallbackEntry, 1);
        GtkWidget *header = adw_action_row_new();
        g_autofree gchar *title = g_strdup_printf("Fallback %u", i + 1);
        g_autofree gchar *label = (*value->provider != '\0')
                                  ? clawt_model_fallback_label(value) : NULL;

        entry->window = self;
        entry->account_ids = g_ptr_array_new_with_free_func(g_free);
        g_ptr_array_add(self->fallback_entries, entry);

        /*
         * A heading row per entry carrying its own order buttons, so
         * which entry a button moves is never a question of which row
         * happens to be focused.
         */
        clawt_gtk_set_row_text(header, title,
                               i == 0 ? "Tried first" : "Tried if the one above "
                                        "is out too");
        if (label != NULL)
            adw_action_row_set_subtitle(ADW_ACTION_ROW(header), label);
        gtk_widget_add_css_class(header, "clawt-fallback-entry");
        adw_action_row_add_suffix(ADW_ACTION_ROW(header), fallback_button(
            self, "go-up-symbolic", "Try this one earlier", "up", i, i > 0));
        adw_action_row_add_suffix(ADW_ACTION_ROW(header), fallback_button(
            self, "go-down-symbolic", "Try this one later", "down", i,
            i + 1 < list->len));
        adw_action_row_add_suffix(ADW_ACTION_ROW(header), fallback_button(
            self, "user-trash-symbolic", "Remove this fallback", "remove", i,
            TRUE));
        fallback_add_row(self, header);

        clawt_gtk_model_chooser_build_from(
            &entry->models, self, self->fallbacks_row, self->fallback_catalog,
            *value->provider != '\0' ? value->provider : NULL,
            (value->model != NULL && *value->model != '\0') ? value->model
                                                             : NULL);
        g_ptr_array_add(self->fallback_rows, entry->models.provider_row);
        g_ptr_array_add(self->fallback_rows, entry->models.model_row);
        g_ptr_array_add(self->fallback_rows, entry->models.model_entry);

        entry->account_row = clawt_gtk_combo_row_new();
        adw_preferences_row_set_title(ADW_PREFERENCES_ROW(entry->account_row),
                                      "Account");
        fallback_fill_accounts(entry,
                               clawt_gtk_chooser_provider_id(&entry->models),
                               value->account);
        fallback_add_row(self, entry->account_row);

        g_signal_connect(entry->models.provider_row, "notify::selected",
                         G_CALLBACK(on_fallback_provider_changed), entry);
    }
}

/*
 * The editor, under the agent's own model and account.
 *
 * Shown shut when the list could not be read rather than empty: an empty
 * editor would save the empty list over the one in clawtilla.yaml.
 */
static void
build_fallbacks(ClawtWindow *self, GtkWidget *group, JsonObject *settings)
{
    GtkWidget *expander = adw_expander_row_new();
    GtkWidget *add;
    g_autoptr(GError) error = NULL;
    g_autoptr(GPtrArray) list = NULL;
    const gchar *spelled = (settings != NULL)
        ? clawt_json_string(settings, "model.fallbacks", "") : "";

    fallback_editor_reset(self);

    adw_preferences_row_set_title(ADW_PREFERENCES_ROW(expander), "Fallbacks");
    adw_expander_row_set_subtitle(
        ADW_EXPANDER_ROW(expander),
        "Where its conversations continue, in this order, when its own "
        "backend hits a usage limit, a rate limit, a sign-out or an outage. "
        "It comes back at the reset. A different CLI or login starts a fresh "
        "conversation; another sign-in to the same subscription is refused.");
    adw_expander_row_set_subtitle_lines(ADW_EXPANDER_ROW(expander), 0);
    gtk_widget_add_css_class(expander, "clawt-fallbacks");
    adw_preferences_group_add(ADW_PREFERENCES_GROUP(group), expander);
    set_weak(&self->fallbacks_row, expander);

    list = clawt_model_fallback_parse_list(spelled, &error);

    if (list == NULL) {
        GtkWidget *row = adw_action_row_new();
        g_autofree gchar *why = g_strdup_printf(
            "%s. Fix it in clawtilla.yaml or with `clawtilla agent set`; "
            "this editor will not save over a list it cannot show.",
            error->message);

        clawt_gtk_set_row_text(row, "Cannot read the list", why);
        adw_action_row_set_subtitle_lines(ADW_ACTION_ROW(row), 0);
        gtk_widget_add_css_class(row, "error");
        adw_expander_row_add_row(ADW_EXPANDER_ROW(expander), row);
        adw_expander_row_set_expanded(ADW_EXPANDER_ROW(expander), TRUE);
        return;
    }

    self->fallbacks_saved = clawt_model_fallback_list_to_string(list);
    self->fallback_entries = g_ptr_array_new_with_free_func(fallback_entry_free);
    self->fallback_rows = g_ptr_array_new();

    /*
     * Once for the whole editor.  Without a refresh: the inspector's own
     * chooser asked for one a moment ago.
     */
    self->fallback_catalog = clawt_window_request(self, "model.list", NULL);
    self->fallback_accounts = clawt_window_request(self, "account.list", NULL);

    add = fallback_button(self, "list-add-symbolic", "Add a fallback", "add",
                          0, TRUE);
    adw_expander_row_add_suffix(ADW_EXPANDER_ROW(expander), add);

    fallback_editor_draw(self, list);
    adw_expander_row_set_expanded(ADW_EXPANDER_ROW(expander), list->len > 0);
}

/*
 * The list as the editor would save it, or NULL with @error set when an
 * entry is missing its provider or its model.  Spelled by the library,
 * never here, so it is the text agent.set reads.
 */
static gchar *
fallback_editor_spell(ClawtWindow *self, GError **error)
{
    g_autoptr(GPtrArray) list = fallback_editor_read(self);
    guint i;

    for (i = 0; i < list->len; i++) {
        ClawtModelFallback *entry = g_ptr_array_index(list, i);

        if (*entry->provider == '\0' || entry->model == NULL ||
            *entry->model == '\0') {
            g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_INVALID_ARGUMENT,
                        "Fallback %u needs a model: pick one or type its "
                        "name under \"Something else\"", i + 1);
            return NULL;
        }
    }

    return clawt_model_fallback_list_to_string(list);
}

/* ── On fallback ─────────────────────────────────────────────────── */

static JsonObject *
failover_of(JsonObject *agent)
{
    if (agent == NULL || !json_object_has_member(agent, "failover") ||
        !JSON_NODE_HOLDS_OBJECT(json_object_get_member(agent, "failover")))
        return NULL;

    return json_object_get_object_member(agent, "failover");
}

GtkWidget *
clawt_gtk_failover_badge(JsonObject *agent, gboolean brief)
{
    JsonObject *failover = failover_of(agent);
    g_autofree gchar *text = brief ? clawt_failover_sidebar_badge(failover)
                                   : clawt_failover_badge(failover);
    GtkWidget *badge;

    if (text == NULL)
        return NULL;

    badge = clawt_gtk_badge(text, "warning",
                            clawt_json_string(agent, "failover_message", NULL));

    /* The tooltip has the whole sentence; the row has a name to keep. */
    gtk_label_set_ellipsize(GTK_LABEL(badge), PANGO_ELLIPSIZE_END);
    gtk_label_set_max_width_chars(GTK_LABEL(badge), 18);

    return badge;
}

void
clawt_gtk_inspector_sync_failover(ClawtWindow *self, JsonObject *agent)
{
    JsonObject *failover = failover_of(agent);
    g_autofree gchar *text = clawt_failover_badge(failover);

    if (self->failover_row == NULL)
        return;

    gtk_widget_set_visible(self->failover_row, text != NULL);

    if (text == NULL)
        return;

    clawt_gtk_set_row_text(self->failover_row, text,
                           clawt_json_string(agent, "failover_message", ""));
}

/*
 * One row built from a schema entry, and the key it writes.
 */
typedef struct {
    GtkWidget       *row;
    gchar           *key;
    ClawtSchemaType  type;
    GStrv            choices;               /* for an enum */
} SchemaRow;

void
clawt_gtk_schema_row_free(gpointer data)
{
    SchemaRow *row = data;

    g_free(row->key);
    g_strfreev(row->choices);
    g_free(row);
}

/* ── Saving ──────────────────────────────────────────────────────── */

/* Where in a save a setting goes; see on_save_agent(). */
typedef enum {
    SETTING_BEFORE_MODEL,
    SETTING_BACKEND,    /* model.*, checked together: see save_backend() */
    SETTING_AFTER_MODEL
} SettingStage;

typedef enum {
    SETTING_PLAIN   = 0,
    SETTING_MACHINE = 1 << 0,   /* the machine's own: skipped on a shared one */
    SETTING_INHERIT = 1 << 1    /* empty, or the fleet's, until moved here */
} SettingFlags;

typedef struct {
    SettingStage  stage;
    SettingFlags  flags;
    gchar        *key;
    gchar        *value;
} Setting;

static void
setting_free(gpointer data)
{
    Setting *setting = data;

    g_free(setting->key);
    g_free(setting->value);
    g_free(setting);
}

static void
add_setting(GPtrArray *settings, SettingStage stage, SettingFlags flags,
            const gchar *key, const gchar *value)
{
    Setting *setting;

    if (value == NULL)
        return;

    setting = g_new0(Setting, 1);
    setting->stage = stage;
    setting->flags = flags;
    setting->key = g_strdup(key);
    setting->value = g_strdup(value);
    g_ptr_array_add(settings, setting);
}

static void
add_text(GPtrArray *settings, SettingStage stage, SettingFlags flags,
         const gchar *key, GtkWidget *row)
{
    if (row != NULL)
        add_setting(settings, stage, flags, key,
                    gtk_editable_get_text(GTK_EDITABLE(row)));
}

/*
 * One of the VM's settings.  An emptied field takes the setting off, so
 * the default is used again.  These once meant "leave it": the page said
 * "Saved" and the old number came back at the next look.
 */
static void
add_vm_text(GPtrArray *settings, const gchar *key, GtkWidget *row)
{
    add_text(settings, SETTING_AFTER_MODEL, SETTING_MACHINE, key, row);
}

/*
 * What an image chooser holds: "" for its own field left empty, which
 * takes the setting off, and NULL while the list could not be read.
 */
static void
add_image(GPtrArray *settings, const gchar *key, ImageChooser *chooser,
          const gchar *value)
{
    if (chooser->row != NULL && chooser->catalog != NULL)
        add_setting(settings, SETTING_AFTER_MODEL, SETTING_MACHINE, key,
                    value != NULL ? value : "");
}

/* A limit or a wake command: trimmed, and empty takes it off. */
static void
add_trimmed_text(GPtrArray *settings, const gchar *key, GtkWidget *row)
{
    g_autofree gchar *text = NULL;

    if (row == NULL)
        return;

    text = g_strstrip(g_strdup(gtk_editable_get_text(GTK_EDITABLE(row))));
    add_setting(settings, SETTING_AFTER_MODEL,
                SETTING_MACHINE | SETTING_INHERIT, key, text);
}

static void
add_switch(GPtrArray *settings, SettingFlags flags, const gchar *key,
           GtkWidget *row)
{
    if (row != NULL)
        add_setting(settings, SETTING_AFTER_MODEL, flags, key,
                    adw_switch_row_get_active(ADW_SWITCH_ROW(row))
                        ? "true" : "false");
}

static void
add_schema_settings(ClawtWindow *self, GPtrArray *settings)
{
    guint i;

    for (i = 0; i < self->schema_rows->len; i++) {
        SchemaRow *record = g_ptr_array_index(self->schema_rows, i);
        const gchar *value = NULL;

        switch (record->type) {
        case CLAWT_SCHEMA_BOOLEAN:
            value = adw_switch_row_get_active(ADW_SWITCH_ROW(record->row))
                ? "true" : "false";
            break;

        case CLAWT_SCHEMA_ENUM: {
            guint selected =
                adw_combo_row_get_selected(ADW_COMBO_ROW(record->row));

            if (record->choices != NULL &&
                selected < g_strv_length(record->choices))
                value = record->choices[selected];
            break;
        }

        default:
            value = gtk_editable_get_text(GTK_EDITABLE(record->row));
            break;
        }

        add_setting(settings, SETTING_BEFORE_MODEL, SETTING_PLAIN,
                    record->key, value);
    }
}

/*
 * Every setting the page's rows hold right now, in the order a save
 * sends them.
 *
 * One reader for both halves of "was it changed": what the page was
 * drawn with is this list taken as it was drawn, and what a save would
 * write is this list taken when Save is pressed.  Each row used to keep
 * its own idea of what it had shown, or none -- the ones with none were
 * written on every save, which pinned the fleet's values onto the agent,
 * and the others were not told that a save had gone through.
 *
 * Copies throughout, because a save's requests iterate the main loop
 * and a rebuild in there frees the rows.
 */
static GPtrArray *
collect_settings(ClawtWindow *self)
{
    static const gchar *const restarts[] = { "never", "on-failure",
                                             "always" };
    static const gchar *const roles[] = { "member", "lead" };
    GPtrArray *settings = g_ptr_array_new_with_free_func(setting_free);

    add_schema_settings(self, settings);
    add_text(settings, SETTING_BEFORE_MODEL, SETTING_PLAIN, "name",
             self->name_row);
    add_text(settings, SETTING_BEFORE_MODEL, SETTING_PLAIN, "description",
             self->description_row);
    add_text(settings, SETTING_BEFORE_MODEL, SETTING_PLAIN, "skills",
             self->skills_row);
    add_text(settings, SETTING_BEFORE_MODEL, SETTING_PLAIN, "policy.rules",
             self->policy_row);

    /* ── The backend ── */
    if (self->account_row != NULL && self->account_ids != NULL) {
        guint chosen = adw_combo_row_get_selected(
            ADW_COMBO_ROW(self->account_row));

        if (chosen < self->account_ids->len)
            add_setting(settings, SETTING_BACKEND, SETTING_PLAIN,
                        "model.account",
                        g_ptr_array_index(self->account_ids, chosen));
    }

    {
        g_autofree gchar *model =
            clawt_gtk_chooser_model(&self->inspector_models);

        add_setting(settings, SETTING_BACKEND, SETTING_PLAIN,
                    "model.provider",
                    clawt_gtk_chooser_provider_id(&self->inspector_models));
        add_setting(settings, SETTING_BACKEND, SETTING_PLAIN, "model.model",
                    model);
    }

    add_text(settings, SETTING_BACKEND, SETTING_PLAIN, "model.command",
             self->acp_command_row);

    if (self->refused_drafts_row != NULL)
        add_setting(settings, SETTING_AFTER_MODEL, SETTING_PLAIN,
                    "model.refused_drafts",
                    clawt_refused_drafts_nick((ClawtRefusedDrafts)
                        adw_combo_row_get_selected(
                            ADW_COMBO_ROW(self->refused_drafts_row))));

    /* A value, not an index: "" is the model's own default (0.51.3). */
    add_setting(settings, SETTING_AFTER_MODEL, SETTING_PLAIN, "model.effort",
                clawt_gtk_value_row_get(self->effort_row));

    if (self->review_by_row != NULL)
        add_setting(settings, SETTING_AFTER_MODEL, SETTING_PLAIN,
                    "review_by",
                    clawt_gtk_value_row_get(self->review_by_row));

    /* ── The computer: the shared machine first ── */
    add_setting(settings, SETTING_AFTER_MODEL, SETTING_PLAIN, "computer.use",
                use_row_value(self));

    if (self->computer_row != NULL)
        add_setting(settings, SETTING_AFTER_MODEL, SETTING_MACHINE,
                    "computer.type",
                    clawt_gtk_computer_type_nick_at(
                        adw_combo_row_get_selected(
                            ADW_COMBO_ROW(self->computer_row))));

    if (self->display_backend_row != NULL) {
        add_setting(settings, SETTING_AFTER_MODEL, SETTING_MACHINE,
                    "computer.display.backend",
                    clawt_gtk_value_row_get(self->display_backend_row));
        add_setting(settings, SETTING_AFTER_MODEL, SETTING_MACHINE,
                    "computer.display.resolution",
                    clawt_gtk_value_row_get(self->display_resolution_row));
    }

    if (self->vm_cpus_row != NULL) {
        g_autofree gchar *image =
            clawt_gtk_disk_chooser_value(&self->inspector_disk);

        add_image(settings, "computer.vm.image", &self->inspector_disk,
                  image);
        add_vm_text(settings, "computer.vm.cpus", self->vm_cpus_row);
        add_vm_text(settings, "computer.vm.memory_mb", self->vm_memory_row);
        add_vm_text(settings, "computer.vm.disk_gb", self->vm_disk_row);

        /*
         * Read out of the model rather than from a fixed table, because
         * the list is built per agent: one whose size is not among the
         * common ones has it added, so saving cannot silently replace
         * it with the first entry.
         */
        if (self->vm_resolution_row != NULL)
            add_setting(settings, SETTING_AFTER_MODEL, SETTING_MACHINE,
                        "computer.vm.resolution",
                        clawt_gtk_value_row_get(self->vm_resolution_row));

        add_vm_text(settings, "computer.vm.ssh_host", self->vm_ssh_host_row);
        add_switch(settings, SETTING_MACHINE, "computer.desktop.enabled",
                   self->vm_desktop_row);
        add_switch(settings, SETTING_MACHINE, "computer.desktop.allow_input",
                   self->vm_desktop_input_row);
    }

    if (self->inspector_image.row != NULL) {
        g_autofree gchar *image =
            clawt_gtk_image_chooser_value(&self->inspector_image);

        add_image(settings, "computer.container.image",
                  &self->inspector_image, image);
    }

    /*
     * The start choice, the podman limits and the wake command.  A limit
     * reaches a running machine in place (podman update); the other two
     * are read the next time they are needed.
     */
    if (self->computer_start_row != NULL) {
        guint selected = adw_combo_row_get_selected(
            ADW_COMBO_ROW(self->computer_start_row));

        if (selected < clawt_computer_start_count())
            add_setting(settings, SETTING_AFTER_MODEL,
                        SETTING_MACHINE | SETTING_INHERIT, "computer.start",
                        clawt_computer_start_nth_nick(selected));
    }

    add_trimmed_text(settings, "computer.container.cpus",
                     self->container_cpus_row);
    add_trimmed_text(settings, "computer.container.cpu_weight",
                     self->container_cpu_weight_row);
    add_trimmed_text(settings, "computer.container.cpuset",
                     self->container_cpuset_row);
    add_trimmed_text(settings, "computer.container.pids_limit",
                     self->container_pids_row);
    add_trimmed_text(settings, "computer.container.memory",
                     self->container_memory_row);
    add_trimmed_text(settings, "computer.container.memory_swap",
                     self->container_swap_row);
    /* One command line; the daemon splits it and refuses shell syntax. */
    add_trimmed_text(settings, "computer.ssh.wake_command",
                     self->ssh_wake_row);

    /* ── The process ── */
    add_setting(settings, SETTING_AFTER_MODEL, SETTING_PLAIN,
                "runtime.restart",
                restarts[MIN(adw_combo_row_get_selected(
                                 ADW_COMBO_ROW(self->restart_row)), 2)]);
    add_switch(settings, SETTING_PLAIN, "runtime.autostart",
               self->autostart_row);

    /*
     * The network rides with the sandbox, and the daemon refuses either
     * one that would leave a gated network without a box -- so the order
     * matters: opening the network goes first, before the sandbox it
     * depended on is turned off; gating it goes after the sandbox is on.
     */
    {
        const gchar *network = network_row_value(self);
        gboolean network_first = g_strcmp0(network, "open") == 0;

        if (network_first)
            add_setting(settings, SETTING_AFTER_MODEL, SETTING_PLAIN,
                        "runtime.network", network);

        if (self->confine_row != NULL)
            add_setting(settings, SETTING_AFTER_MODEL, SETTING_PLAIN,
                        "runtime.confine",
                        adw_switch_row_get_active(
                            ADW_SWITCH_ROW(self->confine_row))
                            ? "bwrap" : "none");

        if (!network_first)
            add_setting(settings, SETTING_AFTER_MODEL, SETTING_PLAIN,
                        "runtime.network", network);
    }

    add_switch(settings, SETTING_PLAIN, "computer.confine_tools",
               self->confine_tools_row);

    /* ── Who it is among the others ── */
    if (self->team_row != NULL && self->team_ids != NULL) {
        guint chosen = adw_combo_row_get_selected(
            ADW_COMBO_ROW(self->team_row));

        /* "" is "No team", and is written: that is how it leaves one. */
        if (chosen < g_strv_length(self->team_ids))
            add_setting(settings, SETTING_AFTER_MODEL, SETTING_PLAIN, "team",
                        self->team_ids[chosen]);
    }

    if (self->steer_row != NULL)
        add_setting(settings, SETTING_AFTER_MODEL, SETTING_PLAIN, "steer",
                    clawt_steer_policy_nick((ClawtSteerPolicy)
                        adw_combo_row_get_selected(
                            ADW_COMBO_ROW(self->steer_row))));

    if (self->crosstalk_row != NULL)
        add_setting(settings, SETTING_AFTER_MODEL, SETTING_PLAIN,
                    "crosstalk_summary",
                    clawt_crosstalk_summary_nick((ClawtCrosstalkSummary)
                        adw_combo_row_get_selected(
                            ADW_COMBO_ROW(self->crosstalk_row))));

    if (self->crosstalk_to_row != NULL)
        add_setting(settings, SETTING_AFTER_MODEL, SETTING_PLAIN,
                    "crosstalk_summary_to",
                    clawt_crosstalk_summary_to_nick((ClawtCrosstalkSummaryTo)
                        adw_combo_row_get_selected(
                            ADW_COMBO_ROW(self->crosstalk_to_row))));

    if (self->team_role_row != NULL)
        add_setting(settings, SETTING_AFTER_MODEL, SETTING_PLAIN, "team_role",
                    roles[MIN(adw_combo_row_get_selected(
                                  ADW_COMBO_ROW(self->team_role_row)), 1)]);

    add_switch(settings, SETTING_PLAIN, "chief_of_staff", self->chief_row);
    add_switch(settings, SETTING_PLAIN, "tools.manage_fleet",
               self->manage_fleet_row);

    return settings;
}

static const gchar *
setting_value(GPtrArray *settings, const gchar *key)
{
    guint i;

    for (i = 0; i < settings->len; i++) {
        Setting *setting = g_ptr_array_index(settings, i);

        if (g_strcmp0(setting->key, key) == 0)
            return setting->value;
    }

    return NULL;
}

/*
 * One drawing of the Agent page: whose it is, and what each setting
 * holds on the daemon as far as this page knows -- what it was drawn
 * with, then what a save wrote.
 *
 * Shared by the window and any save still running over it, so a save
 * whose page has been replaced finishes on the agent it was pressed for
 * and updates its own page, not the new one.
 */
struct _InspectorPage {
    gint        refs;
    gchar      *agent;
    GHashTable *saved;      /* key -> value */
    gchar      *provider;   /* the backend agent.show gave, for putting */
    gchar      *account;    /* one back; the rows may show it otherwise */
    gchar      *model;
    gchar      *fallbacks;  /* NULL: could not be read, so never written */

    /*
     * What each row held as it was drawn, by "group/title": what somebody
     * has changed since is the difference, and it is carried over when
     * the page of the same agent is drawn again (keep_edits()).
     */
    GHashTable *rows;       /* key -> what row_state() says */
};

static InspectorPage *
page_ref(InspectorPage *page)
{
    page->refs++;

    return page;
}

void
clawt_gtk_inspector_page_unref(gpointer data)
{
    InspectorPage *page = data;

    if (page == NULL || --page->refs > 0)
        return;

    g_free(page->agent);
    g_hash_table_unref(page->saved);
    g_hash_table_unref(page->rows);
    g_free(page->provider);
    g_free(page->account);
    g_free(page->model);
    g_free(page->fallbacks);
    g_free(page);
}

G_DEFINE_AUTOPTR_CLEANUP_FUNC(InspectorPage, clawt_gtk_inspector_page_unref)

/* The rows of a drawn page are what the agent has; notes each of them. */
static void
page_note_drawn(InspectorPage *page, GPtrArray *settings)
{
    const gchar *use = setting_value(settings, "computer.use");
    gboolean shared = use != NULL && *use != '\0';
    guint i;

    for (i = 0; i < settings->len; i++) {
        Setting *setting = g_ptr_array_index(settings, i);

        /*
         * On a shared machine these rows show the machine's settings, not
         * the agent's.  Left out, so taking the agent off it writes them
         * -- except the ones that only ever say "follow the default".
         */
        if (shared && (setting->flags & SETTING_MACHINE) &&
            !(setting->flags & SETTING_INHERIT))
            continue;

        g_hash_table_insert(page->saved, g_strdup(setting->key),
                            g_strdup(setting->value));
    }
}

static InspectorPage *
page_new(const gchar *agent)
{
    InspectorPage *page = g_new0(InspectorPage, 1);

    page->refs = 1;
    page->agent = g_strdup(agent);
    page->saved = g_hash_table_new_full(g_str_hash, g_str_equal, g_free,
                                        g_free);
    page->rows = g_hash_table_new_full(g_str_hash, g_str_equal, g_free,
                                       g_free);

    return page;
}

/*
 * The agent the page on screen was drawn for.
 *
 * Every control on it is about this one, not about the selected agent:
 * another can be chosen while a reply is waited for, and until its page
 * is drawn the controls of the first are still there to be pressed.  A
 * handler copies it before its first request, which may free the page.
 */
const gchar *
clawt_gtk_inspector_agent(ClawtWindow *self)
{
    return self->inspector_page != NULL ? self->inspector_page->agent : NULL;
}

/* ── Edits kept across a redraw ──────────────────────────────────── */

/*
 * The page is drawn again by things its reader did not do: a mount added,
 * an integration switched, an agent started from the sidebar.  Whatever
 * was typed and not saved is read off the old rows and put on the new
 * ones.  By the rows rather than by the settings, so a control added to
 * the page later is covered without anybody remembering to.
 */
struct _InspectorEdits {
    GHashTable *rows;       /* key -> state, only what was changed */
    GPtrArray  *fallbacks;  /* ClawtModelFallback, or NULL: not changed */
    gchar      *focused;    /* the key of the field being typed in */
    gint        position;
};

static void
edits_free(InspectorEdits *edits)
{
    if (edits == NULL)
        return;

    g_hash_table_unref(edits->rows);
    g_clear_pointer(&edits->fallbacks, g_ptr_array_unref);
    g_free(edits->focused);
    g_free(edits);
}

/*
 * A row's value as text, or NULL for one that holds none.  A choice is
 * its place and its label, "2:label": the label is what finds it again in
 * a list that has changed, the place which of two alike it was.
 */
static gchar *
row_state(GtkWidget *row)
{
    if (ADW_IS_ENTRY_ROW(row))
        return g_strdup(gtk_editable_get_text(GTK_EDITABLE(row)));

    if (ADW_IS_SWITCH_ROW(row))
        return g_strdup(adw_switch_row_get_active(ADW_SWITCH_ROW(row))
                            ? "true" : "false");

    if (ADW_IS_COMBO_ROW(row)) {
        gpointer item = adw_combo_row_get_selected_item(ADW_COMBO_ROW(row));

        if (GTK_IS_STRING_OBJECT(item))
            return g_strdup_printf(
                "%u:%s", adw_combo_row_get_selected(ADW_COMBO_ROW(row)),
                gtk_string_object_get_string(GTK_STRING_OBJECT(item)));
    }

    return NULL;
}

static void
row_restore(GtkWidget *row, const gchar *state)
{
    if (ADW_IS_ENTRY_ROW(row)) {
        gtk_editable_set_text(GTK_EDITABLE(row), state);
    } else if (ADW_IS_SWITCH_ROW(row)) {
        adw_switch_row_set_active(ADW_SWITCH_ROW(row),
                                  strcmp(state, "true") == 0);
    } else if (ADW_IS_COMBO_ROW(row)) {
        GListModel *model = adw_combo_row_get_model(ADW_COMBO_ROW(row));
        const gchar *label = strchr(state, ':') + 1;
        guint place = (guint)g_ascii_strtoull(state, NULL, 10);
        guint n = (model != NULL) ? g_list_model_get_n_items(model) : 0;
        guint found = GTK_INVALID_LIST_POSITION;
        guint i;

        for (i = 0; i < n; i++) {
            g_autoptr(GObject) item = g_list_model_get_item(model, i);

            if (!GTK_IS_STRING_OBJECT(item) ||
                g_strcmp0(gtk_string_object_get_string(
                              GTK_STRING_OBJECT(item)), label) != 0)
                continue;

            if (found == GTK_INVALID_LIST_POSITION || i == place)
                found = i;
        }

        /* no longer on offer: the page shows what the agent has */
        if (found != GTK_INVALID_LIST_POSITION)
            adw_combo_row_set_selected(ADW_COMBO_ROW(row), found);
    }
}

typedef void (*RowFunc)(GtkWidget *row, const gchar *key, gpointer data);

typedef struct {
    const gchar *group;
    GHashTable  *seen;      /* titles met so far: two rows may share one */
    RowFunc      func;
    gpointer     data;
} RowWalk;

static void
rows_walk(GtkWidget *widget, RowWalk *walk)
{
    GtkWidget *child;

    /* the fallbacks' editor is kept as the list it holds */
    if (ADW_IS_EXPANDER_ROW(widget))
        return;

    if (ADW_IS_ENTRY_ROW(widget) || ADW_IS_SWITCH_ROW(widget) ||
        ADW_IS_COMBO_ROW(widget)) {
        const gchar *title =
            adw_preferences_row_get_title(ADW_PREFERENCES_ROW(widget));
        guint n = GPOINTER_TO_UINT(g_hash_table_lookup(walk->seen, title));
        g_autofree gchar *key = g_strdup_printf("%s/%s/%u", walk->group,
                                                title, n);

        g_hash_table_insert(walk->seen, g_strdup(title),
                            GUINT_TO_POINTER(n + 1));
        walk->func(widget, key, walk->data);
        return;
    }

    for (child = gtk_widget_get_first_child(widget); child != NULL;
         child = gtk_widget_get_next_sibling(child))
        rows_walk(child, walk);
}

/* Calls @func on every row with a value in one of the page's groups. */
static void
group_rows(GtkWidget *group, RowFunc func, gpointer data)
{
    g_autoptr(GHashTable) seen = g_hash_table_new_full(
        g_str_hash, g_str_equal, g_free, NULL);
    RowWalk walk;

    walk.group = adw_preferences_group_get_title(ADW_PREFERENCES_GROUP(group));
    walk.seen = seen;
    walk.func = func;
    walk.data = data;
    rows_walk(group, &walk);
}

#define EDITS_KEPT_KEY       "clawt-edits-kept"
#define SHARED_FOLDERS_TITLE "Shared folders"

static void
note_row(GtkWidget *row, const gchar *key, gpointer data)
{
    gchar *state = row_state(row);

    if (state != NULL)
        g_hash_table_insert(data, g_strdup(key), state);
}

static void
keep_row(GtkWidget *row, const gchar *key, gpointer data)
{
    ClawtWindow *self = data;
    InspectorEdits *edits = self->inspector_edits;
    GtkRoot *root = gtk_widget_get_root(row);
    GtkWidget *focus = (root != NULL) ? gtk_root_get_focus(root) : NULL;
    const gchar *drawn = g_hash_table_lookup(self->inspector_page->rows, key);
    g_autofree gchar *state = row_state(row);

    if (state != NULL && g_strcmp0(state, drawn) != 0)
        g_hash_table_insert(edits->rows, g_strdup(key),
                            g_steal_pointer(&state));

    if (ADW_IS_ENTRY_ROW(row) && focus != NULL &&
        gtk_widget_is_ancestor(focus, row)) {
        g_free(edits->focused);
        edits->focused = g_strdup(key);
        edits->position = gtk_editable_get_position(GTK_EDITABLE(row));
    }
}

static void
restore_row(GtkWidget *row, const gchar *key, gpointer data)
{
    InspectorEdits *edits = data;
    const gchar *state = g_hash_table_lookup(edits->rows, key);

    if (state != NULL)
        row_restore(row, state);
}

static void
focus_row(GtkWidget *row, const gchar *key, gpointer data)
{
    InspectorEdits *edits = data;

    if (g_strcmp0(edits->focused, key) != 0)
        return;

    gtk_widget_grab_focus(row);
    gtk_editable_set_position(GTK_EDITABLE(row), edits->position);
}

/* Calls @func on the rows of every group whose edits are kept. */
static void
page_rows(ClawtWindow *self, RowFunc func, gpointer data)
{
    GtkWidget *child;

    for (child = gtk_widget_get_first_child(GTK_WIDGET(self->inspector));
         child != NULL; child = gtk_widget_get_next_sibling(child))
        if (g_object_get_data(G_OBJECT(child), EDITS_KEPT_KEY) != NULL)
            group_rows(child, func, data);
}

/* What was typed in one group has gone where it was going. */
static void
forget_edits_in(ClawtWindow *self, const gchar *title)
{
    GtkWidget *child;

    for (child = gtk_widget_get_first_child(GTK_WIDGET(self->inspector));
         child != NULL; child = gtk_widget_get_next_sibling(child))
        if (g_object_get_data(G_OBJECT(child), EDITS_KEPT_KEY) != NULL &&
            g_strcmp0(adw_preferences_group_get_title(
                          ADW_PREFERENCES_GROUP(child)), title) == 0)
            group_rows(child, note_row, self->inspector_page->rows);
}

/*
 * Puts @group on the page: notes what its rows were drawn with, then puts
 * back what had been changed on them.  In that order and before the group
 * is on screen, so an edit is still an edit after the second redraw.
 */
static void
append_edited(ClawtWindow *self, GtkWidget *group)
{
    g_object_set_data(G_OBJECT(group), EDITS_KEPT_KEY, GINT_TO_POINTER(TRUE));

    if (self->inspector_page != NULL)
        group_rows(group, note_row, self->inspector_page->rows);

    if (self->inspector_edits != NULL)
        group_rows(group, restore_row, self->inspector_edits);

    gtk_box_append(self->inspector, group);
}

static gboolean
page_differs(InspectorPage *page, const gchar *key, const gchar *value)
{
    const gchar *saved = g_hash_table_lookup(page->saved, key);

    return value != NULL && (saved == NULL || strcmp(saved, value) != 0);
}

static void
keep_text(gchar **slot, const gchar *value)
{
    g_free(*slot);
    *slot = g_strdup(value);
}

/* Every row but those of @except is now as it is in @shown. */
static void
settle_rows(InspectorPage *page, GHashTable *shown, const gchar *except)
{
    g_autofree gchar *prefix = g_strdup_printf("%s/", except);
    GHashTableIter iter;
    gpointer key;
    gpointer state;

    g_hash_table_iter_init(&iter, shown);

    while (g_hash_table_iter_next(&iter, &key, &state))
        if (!g_str_has_prefix(key, prefix))
            g_hash_table_insert(page->rows, g_strdup(key), g_strdup(state));
}

/*
 * One save in progress.  Everything it needs is its own: the requests
 * iterate the main loop, and somebody may choose another agent -- and
 * save that one -- before this is done.
 */
typedef struct {
    ClawtWindow   *window;
    InspectorPage *page;
    gboolean       restart;     /* a write needs the agent restarted */
} Save;

/*
 * The page of the same agent that is on screen now, when an event drew it
 * again during the save.  It learns what the save writes as the save's own
 * page does: left believing the old value, it took putting that value back
 * for no change at all and never sent it.
 *
 * Returns: (transfer none) (nullable): %NULL while it is the save's own
 */
static InspectorPage *
save_redrawn(Save *save)
{
    InspectorPage *now = save->window->inspector_page;

    return now != NULL && now != save->page &&
           g_strcmp0(now->agent, save->page->agent) == 0 ? now : NULL;
}

/* @page's agent holds @value now. */
static void
page_note_saved(InspectorPage *page, const gchar *key, const gchar *value)
{
    g_hash_table_insert(page->saved, g_strdup(key), g_strdup(value));

    if (strcmp(key, "model.provider") == 0)
        keep_text(&page->provider, value);
    else if (strcmp(key, "model.account") == 0)
        keep_text(&page->account, value);
    else if (strcmp(key, "model.model") == 0)
        keep_text(&page->model, value);
    else if (strcmp(key, "model.fallbacks") == 0)
        keep_text(&page->fallbacks, value);
}

static void
forget_machine(InspectorPage *page, GPtrArray *settings)
{
    guint i;

    if (page == NULL)
        return;

    for (i = 0; i < settings->len; i++) {
        Setting *setting = g_ptr_array_index(settings, i);

        if ((setting->flags & SETTING_MACHINE) &&
            !(setting->flags & SETTING_INHERIT))
            g_hash_table_remove(page->saved, setting->key);
    }
}

/* Sends one setting to the save's own agent, and notes that it holds. */
static gboolean
save_send(Save *save, const gchar *key, const gchar *value)
{
    InspectorPage *redrawn;
    gboolean restart = FALSE;

    if (!clawt_gtk_apply_setting_for(save->window, save->page->agent, key,
                                     value, &restart))
        return FALSE;

    save->restart |= restart;
    page_note_saved(save->page, key, value);
    redrawn = save_redrawn(save);

    if (redrawn != NULL)
        page_note_saved(redrawn, key, value);

    return TRUE;
}

/* The settings of one stage that are not what the agent already has. */
static gboolean
save_stage(Save *save, GPtrArray *settings, SettingStage stage)
{
    gboolean ok = TRUE;
    guint i;

    for (i = 0; i < settings->len; i++) {
        Setting *setting = g_ptr_array_index(settings, i);

        if (setting->stage != stage ||
            !page_differs(save->page, setting->key, setting->value))
            continue;

        /*
         * Nothing else under computer.* while there is a shared machine:
         * those keys are the machine's, kept under computers:, and the
         * daemon refuses to write them onto an agent that uses it.
         */
        if (setting->flags & SETTING_MACHINE) {
            const gchar *use = setting_value(settings, "computer.use");

            if (use != NULL && *use != '\0')
                continue;
        }

        if (!save_send(save, setting->key, setting->value)) {
            ok = FALSE;
            continue;
        }

        /*
         * Now on a shared machine: its own settings are unknown again,
         * so taking it off writes them (page_note_drawn()).
         */
        if (strcmp(setting->key, "computer.use") == 0 &&
            *setting->value != '\0') {
            forget_machine(save->page, settings);
            forget_machine(save_redrawn(save), settings);
        }
    }

    return ok;
}

/*
 * Memory and memory-plus-swap changed together go in the order podman
 * accepts them, which depends on what they were.
 */
static void
order_memory_settings(InspectorPage *page, GPtrArray *settings)
{
    Setting *memory = NULL;
    guint at = 0;
    guint i;

    for (i = 0; i < settings->len; i++) {
        Setting *setting = g_ptr_array_index(settings, i);

        if (strcmp(setting->key, "computer.container.memory") == 0) {
            memory = setting;
            at = i;
        } else if (memory != NULL &&
                   strcmp(setting->key,
                          "computer.container.memory_swap") == 0) {
            const gchar *had = g_hash_table_lookup(page->saved, memory->key);
            const gchar *had_swap = g_hash_table_lookup(page->saved,
                                                        setting->key);

            if (page_differs(page, memory->key, memory->value) &&
                page_differs(page, setting->key, setting->value) &&
                clawt_container_limits_swap_first(had, had_swap,
                                                  memory->value,
                                                  setting->value)) {
                settings->pdata[at] = setting;
                settings->pdata[i] = memory;
            }
            return;
        }
    }
}

/* Sends @plan in order, stopping at the first refusal. */
static gboolean
save_model_plan(Save *save, GPtrArray *plan)
{
    guint i;

    for (i = 0; i < plan->len; i++) {
        ClawtModelSetting *setting = g_ptr_array_index(plan, i);

        if (!save_send(save, setting->key, setting->value))
            return FALSE;
    }

    return TRUE;
}

/*
 * A save that cleared the stored fallback list and then had something
 * refused -- the provider, the account, the model or the new list
 * itself -- put the old list back, so no refusal leaves the agent with
 * none.  The library says how: the old list on the new backend first,
 * then the old backend with it.
 */
static void
restore_fallbacks(Save *save, const gchar *fallbacks, const gchar *provider,
                  const gchar *account, const gchar *model)
{
    g_autoptr(GPtrArray) keep = NULL;
    g_autoptr(GPtrArray) undo = NULL;

    keep = clawt_model_fallback_restore_plan(fallbacks, provider, account,
                                             model, FALSE);

    if (save_model_plan(save, keep)) {
        clawt_window_toast(save->window,
                           "The fallback list was not saved; the "
                           "agent keeps the list it had.");
        return;
    }

    undo = clawt_model_fallback_restore_plan(fallbacks, provider, account,
                                             model, TRUE);

    if (save_model_plan(save, undo))
        clawt_window_toast(save->window,
                           "The fallback list was not saved, and the "
                           "list the agent had does not fit the new "
                           "provider -- so the provider and account "
                           "are back as they were, with that list.");
    else
        clawt_window_toast(save->window,
                           "The fallback list could not be put back. "
                           "Check Model and fallbacks before saving "
                           "again.");
}

/*
 * The provider, the account, the model and the fallback list, each
 * checked by the daemon against the others.
 *
 * The account is cleared before the provider changes and set after:
 * setting a codex provider while the agent still names a Claude login is
 * refused.  Only when it changes: with a fallback list, the agent's own
 * CLI on its default login can be a rotation the daemon refuses, so
 * clearing an account nobody touched would fail a save about something
 * else.  The fallback list is checked against the backend it is the
 * fallback of, so it comes off before that backend changes and goes back
 * on after -- the account's own rule, one level up.
 */
static gboolean
save_backend(Save *save, GPtrArray *settings, const gchar *fallbacks)
{
    InspectorPage *page = save->page;
    const gchar *account = setting_value(settings, "model.account");
    const gchar *provider = setting_value(settings, "model.provider");
    const gchar *model = setting_value(settings, "model.model");
    const gchar *command = setting_value(settings, "model.command");
    g_autofree gchar *had_fallbacks = g_strdup(page->fallbacks);
    g_autofree gchar *had_provider = g_strdup(page->provider);
    g_autofree gchar *had_account = g_strdup(page->account);
    g_autofree gchar *had_model = g_strdup(page->model);
    gboolean account_changes = page_differs(page, "model.account", account);
    gboolean provider_changes = page_differs(page, "model.provider",
                                             provider);
    gboolean list_changes = fallbacks != NULL &&
                            g_strcmp0(fallbacks, had_fallbacks) != 0;
    gboolean cleared = FALSE;
    gboolean command_ok = TRUE;
    gboolean ok = TRUE;

    if (list_changes && (account_changes || provider_changes) &&
        had_fallbacks != NULL && *had_fallbacks != '\0') {
        cleared = save_send(save, "model.fallbacks", "");
        ok &= cleared;
    }

    if (account_changes && had_account != NULL && *had_account != '\0')
        ok &= save_send(save, "model.account", "");

    if (provider_changes)
        ok &= save_send(save, "model.provider", provider);

    if (account_changes && *account != '\0')
        ok &= save_send(save, "model.account", account);

    /* a new provider is told its model even when the name is the same */
    if (model != NULL &&
        (provider_changes || page_differs(page, "model.model", model)))
        ok &= save_send(save, "model.model", model);

    /* the program an acp agent runs; not something the list hangs on */
    if (page_differs(page, "model.command", command))
        command_ok = save_send(save, "model.command", command);

    if (list_changes)
        ok &= save_send(save, "model.fallbacks", fallbacks);

    /*
     * Cleared and then refused somewhere: the old list goes back before
     * anything else, or the agent is left with none until somebody
     * notices and saves again.  The page keeps showing what was typed.
     */
    if (cleared && !ok)
        restore_fallbacks(save, had_fallbacks, had_provider, had_account,
                          had_model);

    return ok && command_ok;
}

/*
 * Confined tools changed on a running agent: its CLI's flags and its
 * prompt are fixed at session start, so it takes a reset (VENTURE #431).
 * Offered, not done: a reset ends the conversation the agent is in.
 */
static void
on_confine_tools_reset(AdwAlertDialog *dialog, gchar *response,
                       gpointer user_data)
{
    ClawtWindow *self = user_data;
    const gchar *agent_id = g_object_get_data(G_OBJECT(dialog), "agent-id");
    g_autoptr(JsonNode) reply = NULL;

    if (g_strcmp0(response, "reset") != 0 || agent_id == NULL)
        return;

    reply = clawt_window_request(self, "agent.reset",
                                 clawt_build_payload("agent", agent_id, NULL));
    if (reply != NULL)
        clawt_window_toast(self, "Reset. The agent starts a fresh session "
                                 "with its tools as now configured.");
    clawt_gtk_refresh_agents(self);
}

static void
offer_confine_tools_reset(ClawtWindow *self, const gchar *agent)
{
    AdwAlertDialog *dialog = ADW_ALERT_DIALOG(
        adw_alert_dialog_new("Saved", clawt_agent_confine_tools_reset_note()));

    g_object_set_data_full(G_OBJECT(dialog), "agent-id",
                           g_strdup(agent), g_free);
    adw_alert_dialog_add_response(dialog, "later", "Later");
    adw_alert_dialog_add_response(dialog, "reset", "Reset");
    adw_alert_dialog_set_response_appearance(dialog, "reset",
                                             ADW_RESPONSE_SUGGESTED);
    adw_alert_dialog_set_default_response(dialog, "later");
    adw_alert_dialog_set_close_response(dialog, "later");
    g_signal_connect(dialog, "response", G_CALLBACK(on_confine_tools_reset),
                     self);
    clawt_gtk_present_dialog(ADW_DIALOG(dialog), GTK_WIDGET(self));
}

/*
 * Writes what was changed on the page, to the agent the page is about.
 *
 * Everything is read before the first request.  Each one iterates the
 * main loop, and this used to read the rows and the selected agent again
 * for every setting: choosing another agent while a slow daemon was
 * answering sent the rest of the settings to that one (VENTURE #998).
 *
 * Only what differs is written.  A row may be showing the fleet's value,
 * and writing that back pins the agent to it -- a later change of the
 * fleet's setting would then reach nobody.
 */
static void
on_save_agent(GtkButton *button, gpointer user_data)
{
    ClawtWindow *self = user_data;
    g_autoptr(ClawtWindow) held_window = NULL;
    g_autoptr(GtkWidget) held_button = NULL;
    g_autoptr(InspectorPage) page = NULL;
    g_autoptr(GPtrArray) settings = NULL;
    g_autoptr(GHashTable) shown = g_hash_table_new_full(
        g_str_hash, g_str_equal, g_free, g_free);
    g_autofree gchar *fallbacks = NULL;
    Save save = { NULL, NULL, FALSE };
    InspectorPage *redrawn;
    gboolean confine_changes;
    gboolean confine_saved;
    gboolean ok = TRUE;

    if (self->inspector_page == NULL || self->client == NULL)
        return;

    /*
     * Spelled first: a fallback with no model stops the save before
     * anything is sent, rather than halfway through it.
     */
    if (self->fallbacks_row != NULL &&
        self->inspector_page->fallbacks != NULL) {
        g_autoptr(GError) why = NULL;

        fallbacks = fallback_editor_spell(self, &why);

        if (fallbacks == NULL) {
            clawt_window_toast(self, why->message);
            return;
        }
    }

    held_window = g_object_ref(self);
    page = page_ref(self->inspector_page);
    settings = collect_settings(self);
    order_memory_settings(page, settings);
    save.window = self;
    save.page = page;
    confine_changes = page_differs(
        page, "computer.confine_tools",
        setting_value(settings, "computer.confine_tools"));

    /* a second press would send all of it again, interleaved with this */
    held_button = g_object_ref(GTK_WIDGET(button));
    gtk_widget_set_sensitive(held_button, FALSE);

    /* as they are being saved: what is typed meanwhile is a new edit */
    page_rows(self, note_row, shown);

    ok &= save_stage(&save, settings, SETTING_BEFORE_MODEL);
    ok &= save_backend(&save, settings, fallbacks);
    ok &= save_stage(&save, settings, SETTING_AFTER_MODEL);

    gtk_widget_set_sensitive(held_button, TRUE);
    confine_saved = confine_changes &&
        !page_differs(page, "computer.confine_tools",
                      setting_value(settings, "computer.confine_tools"));

    /*
     * A page being drawn over this one may be from before the last write,
     * and says so of the wrong values: it is drawn once more.
     */
    if (self->refreshing[CLAWT_REFRESH_SELECTED])
        self->refresh_again[CLAWT_REFRESH_SELECTED] = TRUE;

    if (!ok) {
        /* cut short by somebody going to another daemon in the middle */
        if (self->switch_client != NULL) {
            g_autofree gchar *text = g_strdup_printf(
                "The daemon was changed during the save, so not everything "
                "was saved on %s.", page->agent);

            clawt_window_toast(self, text);
        }
        return;
    }

    /*
     * Saved, so these are no longer edits.  Not the fields for a folder to
     * share: those have a button of their own, and are still unsent.
     */
    settle_rows(page, shown, SHARED_FOLDERS_TITLE);
    redrawn = save_redrawn(&save);
    if (redrawn != NULL)
        settle_rows(redrawn, shown, SHARED_FOLDERS_TITLE);

    /*
     * Said plainly, because most of these only take effect on the next
     * start -- the model and the computer especially.  A reload does not
     * restart running agents on purpose, and an interface that implied
     * otherwise would have people wondering why nothing changed.
     *
     * The tool list is named separately when it changed, because it is
     * the one where "restart it" is not general advice but the whole
     * answer: an AI CLI lists its tools once, at session start, so a
     * permission granted under a running agent reaches its files and not
     * its session -- and the agent then says, accurately, that it does
     * not have the tool.
     */
    if (save.restart && confine_saved) {
        offer_confine_tools_reset(self, page->agent);
    } else if (save.restart) {
        clawt_window_toast(self,
                           "Saved. Restart the agent -- it lists its tools "
                           "when it starts, so it cannot see the change "
                           "until then.");
    } else {
        clawt_window_toast(self,
                           "Saved. Restart the agent for the model or "
                           "computer to take effect.");
    }

    clawt_gtk_refresh_agents(self);
}

/* ── Deleting ────────────────────────────────────────────────────── */

/*
 * Who a question is about, kept on the question.  Asked of the window
 * when it was answered, a selection changed underneath meanwhile made
 * "Delete scout?" delete somebody else.
 */
static void
ask_about(AdwAlertDialog *dialog, const gchar *agent)
{
    g_object_set_data_full(G_OBJECT(dialog), "agent-id", g_strdup(agent),
                           g_free);
}

static const gchar *
asked_about(AdwAlertDialog *dialog)
{
    return g_object_get_data(G_OBJECT(dialog), "agent-id");
}

/*
 * The kind of machine @agent has, for the question about deleting it.
 * The page on screen knows its own agent's; anybody else's is asked for,
 * since the wrong one offers to delete a machine that is not there, or
 * says nothing about one that is.
 */
static gchar *
computer_of(ClawtWindow *self, const gchar *agent)
{
    g_autoptr(JsonNode) reply = NULL;
    JsonObject *root;

    if (g_strcmp0(clawt_gtk_inspector_agent(self), agent) == 0)
        return g_strdup(self->inspector_computer);

    reply = clawt_window_request(self, "agent.show",
                                 clawt_build_payload("agent", agent, NULL));
    root = clawt_ipc_reply_object(reply);

    if (root == NULL || !json_object_has_member(root, "agent"))
        return NULL;

    return g_strdup(clawt_json_string(
        json_object_get_object_member(root, "agent"), "computer", NULL));
}

/* @agent has gone from the fleet: off the screen too, if it is on it. */
static void
leave_agent(ClawtWindow *self, const gchar *agent)
{
    if (g_strcmp0(self->selected_agent, agent) != 0)
        return;

    g_clear_pointer(&self->selected_agent, g_free);
    g_clear_pointer(&self->selected_conversation, g_free);
    clawt_gtk_clear_session(self);
    clawt_gtk_inspector_forget(self);
    /* nobody's now: empties it, and ends a load that is still under way */
    clawt_gtk_load_history(self);
}

static void
on_delete_confirmed_twice(AdwAlertDialog *dialog, gchar *response,
                          gpointer user_data)
{
    ClawtWindow *self = user_data;
    GtkWidget *check = g_object_get_data(G_OBJECT(dialog), "remove-computer");
    GtkWidget *purge_check = g_object_get_data(G_OBJECT(dialog),
                                               "remove-files");
    g_autoptr(JsonNode) reply = NULL;
    g_autofree gchar *agent_id = NULL;
    gboolean with_computer;
    gboolean purge;

    if (g_strcmp0(response, "delete") != 0)
        return;

    agent_id = g_strdup(asked_about(dialog));
    with_computer = check != NULL &&
                    gtk_check_button_get_active(GTK_CHECK_BUTTON(check));
    purge = purge_check != NULL &&
            gtk_check_button_get_active(GTK_CHECK_BUTTON(purge_check));

    reply = clawt_window_request(
        self, "agent.remove",
        clawt_build_payload("agent", agent_id,
                            "remove_computer", with_computer ? "true" : NULL,
                            "remove_files", purge ? "true" : NULL,
                            NULL));

    if (reply == NULL)
        return;

    leave_agent(self, agent_id);

    {
        const gchar *computer = clawt_json_string(clawt_payload_of(reply),
                                                   "computer", NULL);
        g_autofree gchar *message = NULL;

        /*
         * The computer's fate is reported rather than assumed: a
         * teardown that failed is not fatal to the removal, and a toast
         * saying "is gone" over a container still running would be a
         * lie.
         */
        if (computer != NULL && g_strcmp0(computer, "removed") == 0)
            message = g_strdup_printf("%s and its computer are gone.",
                                      agent_id);
        else if (computer != NULL)
            message = g_strdup_printf("%s is gone; its computer was not "
                                      "removed: %s", agent_id, computer);
        else
            message = g_strdup_printf("%s is gone.", agent_id);

        clawt_window_toast(self, message);
    }

    clawt_gtk_refresh_agents(self);
}

static void
on_delete_confirmed_once(AdwAlertDialog *dialog, gchar *response,
                         gpointer user_data)
{
    ClawtWindow *self = user_data;
    AdwAlertDialog *second;

    if (g_strcmp0(response, "delete") != 0)
        return;

    /*
     * A second, deliberately louder confirmation.  Removing an agent
     * takes its running process and its place in every room with it, and
     * a single click between "browsing" and "gone" is too few.
     */
    second = ADW_ALERT_DIALOG(
        adw_alert_dialog_new("ARE YOU REALLY SURE!?", NULL));
    ask_about(second, asked_about(dialog));

    adw_alert_dialog_set_body(
        second,
        "This removes the agent from the fleet and stops it if it is "
        "running.\n\n"
        "Its mailbox and transcripts stay on disk -- removing an agent is "
        "reversible, deleting its history is not.");

    /*
     * The container or VM is a separate decision.
     *
     * Removing the agent used to leave it running under a name derived
     * from an agent that no longer existed, so the only way to find it
     * again was to remember what it had been called. Off by default,
     * because a container may hold work that was never anywhere else.
     */
    {
        GtkWidget *box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 6);
        GtkWidget *purge;
        g_autofree gchar *label = NULL;
        gint type = CLAWT_COMPUTER_NONE;

        gtk_widget_set_margin_top(box, 12);
        clawt_enum_from_nick(CLAWT_TYPE_COMPUTER_TYPE,
                             g_object_get_data(G_OBJECT(dialog), "computer"),
                             &type);
        label = clawt_computer_type_delete_label((ClawtComputerType)type,
                                                 asked_about(dialog));

        if (label != NULL) {
            GtkWidget *check;

            check = gtk_check_button_new_with_label(label);
            gtk_box_append(GTK_BOX(box), check);

            /*
             * Kept on the dialog rather than in the window: the dialog
             * is what the response handler is given, and a second delete
             * started before the first finished would otherwise read the
             * wrong checkbox.
             */
            g_object_set_data(G_OBJECT(second), "remove-computer", check);
        }

        /*
         * And the files, which is the half with no undo.
         *
         * Off by default and worded without euphemism: removing an agent
         * from the fleet is reversible and deleting what it wrote is
         * not. It is here because a throwaway agent made to test
         * something should be throwable away, and leaving seven
         * abandoned workspaces behind is its own kind of mess.
         */
        purge = gtk_check_button_new_with_label(
            "Also delete everything it owns: its persona, notes, "
            "mailbox, memories, transcripts and credentials");
        gtk_label_set_wrap(
            GTK_LABEL(gtk_widget_get_last_child(purge)), TRUE);
        gtk_box_append(GTK_BOX(box), purge);
        g_object_set_data(G_OBJECT(second), "remove-files", purge);

        adw_alert_dialog_set_extra_child(second, box);
    }

    adw_alert_dialog_add_response(second, "cancel", "Keep it");
    adw_alert_dialog_add_response(second, "delete", "Delete it for good");
    adw_alert_dialog_set_response_appearance(second, "delete",
                                             ADW_RESPONSE_DESTRUCTIVE);
    adw_alert_dialog_set_default_response(second, "cancel");
    adw_alert_dialog_set_close_response(second, "cancel");

    g_signal_connect(second, "response",
                     G_CALLBACK(on_delete_confirmed_twice), self);

    clawt_gtk_present_dialog(ADW_DIALOG(second), GTK_WIDGET(self));
}

void
clawt_gtk_delete_agent(ClawtWindow *self, const gchar *agent_id)
{
    AdwAlertDialog *first;
    g_autofree gchar *agent = g_strdup(agent_id);
    g_autofree gchar *heading = NULL;

    if (agent == NULL)
        return;

    heading = g_strdup_printf("Delete %s?", agent);

    first = ADW_ALERT_DIALOG(adw_alert_dialog_new("Are you sure?", NULL));
    ask_about(first, agent);
    g_object_set_data_full(G_OBJECT(first), "computer",
                           computer_of(self, agent), g_free);

    adw_alert_dialog_set_body(first, heading);
    adw_alert_dialog_add_response(first, "cancel", "Cancel");
    adw_alert_dialog_add_response(first, "delete", "Delete");
    adw_alert_dialog_set_response_appearance(first, "delete",
                                             ADW_RESPONSE_DESTRUCTIVE);
    adw_alert_dialog_set_default_response(first, "cancel");
    adw_alert_dialog_set_close_response(first, "cancel");

    g_signal_connect(first, "response",
                     G_CALLBACK(on_delete_confirmed_once), self);

    clawt_gtk_present_dialog(ADW_DIALOG(first), GTK_WIDGET(self));
}

/* ── Reaping a helper (0.55.0) ───────────────────────────────────── */

static void
on_reap_confirmed(AdwAlertDialog *dialog, gchar *response, gpointer user_data)
{
    ClawtWindow *self = user_data;
    g_autoptr(JsonNode) reply = NULL;
    g_autofree gchar *agent_id = NULL;
    g_autofree gchar *message = NULL;

    if (g_strcmp0(response, "reap") != 0)
        return;

    agent_id = g_strdup(asked_about(dialog));
    /* asked once, so open work goes with it: the dialog said so */
    reply = clawt_window_request(self, "agent.reap",
                                 clawt_build_payload("agent", agent_id,
                                                     "force", "true", NULL));
    if (reply == NULL)
        return;

    leave_agent(self, agent_id);
    message = g_strdup_printf("Reaped %s.", agent_id);
    clawt_window_toast(self, message);
    clawt_gtk_refresh_agents(self);
}

static void
on_reap_agent(GtkButton *button, gpointer user_data)
{
    ClawtWindow *self = user_data;
    g_autofree gchar *heading = NULL;
    const gchar *agent;
    AdwAlertDialog *confirm;

    (void)button;

    agent = clawt_gtk_inspector_agent(self);

    if (agent == NULL)
        return;

    heading = g_strdup_printf("Reap %s?", agent);
    confirm = ADW_ALERT_DIALOG(adw_alert_dialog_new(heading,
        "It stops and its workspace is removed. Any work still open on it is "
        "dropped. Normally the agent that spawned it reaps it when the work "
        "is done."));
    ask_about(confirm, agent);
    adw_alert_dialog_add_response(confirm, "cancel", "Keep it");
    adw_alert_dialog_add_response(confirm, "reap", "Reap");
    adw_alert_dialog_set_response_appearance(confirm, "reap", ADW_RESPONSE_DESTRUCTIVE);
    adw_alert_dialog_set_default_response(confirm, "cancel");
    adw_alert_dialog_set_close_response(confirm, "cancel");
    g_signal_connect(confirm, "response", G_CALLBACK(on_reap_confirmed), self);
    clawt_gtk_present_dialog(ADW_DIALOG(confirm), GTK_WIDGET(self));
}

static void
on_delete_agent(GtkButton *button, gpointer user_data)
{
    (void)button;

    clawt_gtk_delete_agent(user_data, clawt_gtk_inspector_agent(user_data));
}

/* ── The inspector ───────────────────────────────────────────────── */

static guint
index_of(const gchar *const *values, const gchar *wanted)
{
    guint i;

    for (i = 0; values[i] != NULL; i++) {
        if (g_strcmp0(values[i], wanted) == 0)
            return i;
    }

    return 0;
}

/*
 * The accounts this agent can log in as, asked of the daemon -- which
 * answers with the same check agent.set applies, so the picker offers
 * only what saving will accept.  The current value is always present
 * even when it is no longer usable: a combo that cannot show the value
 * would replace it on the next save without anybody choosing to.
 */
static GtkWidget *
account_row_build(ClawtWindow *self, const gchar *current)
{
    g_autoptr(JsonNode) reply = NULL;
    g_autoptr(GtkStringList) labels = gtk_string_list_new(NULL);
    GtkWidget *row = clawt_gtk_combo_row_new();
    JsonArray *accounts = NULL;
    guint selected = 0;
    guint i;

    if (self->account_ids == NULL)
        self->account_ids = g_ptr_array_new_with_free_func(g_free);
    g_ptr_array_set_size(self->account_ids, 0);

    g_ptr_array_add(self->account_ids, g_strdup(""));
    gtk_string_list_append(labels, "The CLI's own login");

    reply = clawt_window_request(self, "account.list",
                                 clawt_build_payload("agent", clawt_gtk_inspector_agent(self), NULL));
    if (reply != NULL && clawt_payload_of(reply) != NULL &&
        json_object_has_member(clawt_payload_of(reply), "accounts"))
        accounts = json_object_get_array_member(clawt_payload_of(reply), "accounts");

    for (i = 0; accounts != NULL && i < json_array_get_length(accounts); i++) {
        JsonObject *account = json_array_get_object_element(accounts, i);
        const gchar *id = clawt_json_string(account, "id", NULL);
        gboolean usable = clawt_json_boolean(account, "usable", FALSE);
        g_autofree gchar *label = NULL;

        if (id == NULL || (!usable && g_strcmp0(id, current) != 0))
            continue;

        label = g_strdup_printf("%s%s%s%s", id,
                                clawt_json_string(account, "description", NULL) != NULL ? " -- " : "",
                                clawt_json_string(account, "description", ""),
                                usable ? "" : " (cannot be used: see the agent's warning)");
        if (g_strcmp0(id, current) == 0)
            selected = self->account_ids->len;
        g_ptr_array_add(self->account_ids, g_strdup(id));
        gtk_string_list_append(labels, label);
    }

    /* Named but not declared at all: still shown, still the value. */
    if (current != NULL && *current != '\0' && selected == 0) {
        g_autofree gchar *label = g_strdup_printf("%s (not declared)", current);

        selected = self->account_ids->len;
        g_ptr_array_add(self->account_ids, g_strdup(current));
        gtk_string_list_append(labels, label);
    }

    adw_preferences_row_set_title(ADW_PREFERENCES_ROW(row), "Account");
    adw_combo_row_set_model(ADW_COMBO_ROW(row), G_LIST_MODEL(labels));
    adw_combo_row_set_selected(ADW_COMBO_ROW(row), selected);
    clawt_gtk_set_row_hint(row,
        "Which login this agent's CLI uses. Add one with "
        "`clawtilla account add`, then `clawtilla account login`.");

    return row;
}

/*
 * The machines this agent can share, from computer.shared -- the same
 * list the web client's select is built from. The current value stays
 * even when it is no longer declared, so saving cannot silently move the
 * agent onto a machine of its own.
 */
static GtkWidget *
use_row_build(ClawtWindow *self, const gchar *current)
{
    g_autoptr(JsonNode) reply = NULL;
    g_autoptr(GtkStringList) labels = gtk_string_list_new(NULL);
    GtkWidget *row = clawt_gtk_combo_row_new();
    JsonArray *computers = NULL;
    guint selected = 0;
    guint i;

    if (self->use_ids == NULL)
        self->use_ids = g_ptr_array_new_with_free_func(g_free);
    g_ptr_array_set_size(self->use_ids, 0);

    g_ptr_array_add(self->use_ids, g_strdup(""));
    gtk_string_list_append(labels, "Its own machine");

    reply = clawt_window_request(self, "computer.shared", NULL);
    if (reply != NULL && clawt_payload_of(reply) != NULL &&
        json_object_has_member(clawt_payload_of(reply), "computers"))
        computers = json_object_get_array_member(clawt_payload_of(reply), "computers");

    for (i = 0; computers != NULL && i < json_array_get_length(computers); i++) {
        JsonObject *computer = json_array_get_object_element(computers, i);
        const gchar *id = clawt_json_string(computer, "id", NULL);
        gboolean shareable = clawt_json_boolean(computer, "shareable", TRUE);
        g_autofree gchar *label = NULL;

        if (id == NULL || (!shareable && g_strcmp0(id, current) != 0))
            continue;

        label = g_strdup_printf("%s (%s)%s%s", id,
                                clawt_json_string(computer, "type", "none"),
                                clawt_json_string(computer, "description", NULL) != NULL
                                    ? " -- " : "",
                                clawt_json_string(computer, "description", ""));
        if (g_strcmp0(id, current) == 0)
            selected = self->use_ids->len;
        g_ptr_array_add(self->use_ids, g_strdup(id));
        gtk_string_list_append(labels, label);
    }

    if (current != NULL && *current != '\0' && selected == 0) {
        g_autofree gchar *label = g_strdup_printf("%s (not declared)", current);

        selected = self->use_ids->len;
        g_ptr_array_add(self->use_ids, g_strdup(current));
        gtk_string_list_append(labels, label);
    }

    adw_preferences_row_set_title(ADW_PREFERENCES_ROW(row), "Use computer");
    adw_combo_row_set_model(ADW_COMBO_ROW(row), G_LIST_MODEL(labels));
    adw_combo_row_set_selected(ADW_COMBO_ROW(row), selected);
    clawt_gtk_set_row_hint(row,
        "A machine declared under computers: that several agents share. "
        "Its settings are the machine's, not this agent's.");

    return row;
}

/* The shared machine chosen in the inspector, or "" for its own. */
static const gchar *
use_row_value(ClawtWindow *self)
{
    guint chosen;

    if (self->use_row == NULL || self->use_ids == NULL)
        return "";

    chosen = adw_combo_row_get_selected(ADW_COMBO_ROW(self->use_row));
    return chosen < self->use_ids->len ? g_ptr_array_index(self->use_ids, chosen) : "";
}

/*
 * The steer level's own explanation, under the row, following the
 * choice -- libclawt's words, so the three clients say the same thing
 * the daemon does.
 */
static void
on_steer_selected(GObject *row, GParamSpec *pspec, gpointer user_data)
{
    (void)pspec;
    (void)user_data;

    adw_action_row_set_subtitle(ADW_ACTION_ROW(row),
        clawt_steer_policy_explanation((ClawtSteerPolicy)
            adw_combo_row_get_selected(ADW_COMBO_ROW(row))));
}

/*
 * crosstalk_summary's own explanation, under the row, following the
 * choice -- libclawt's words, as the steer level's are.
 */
static void
on_crosstalk_selected(GObject *row, GParamSpec *pspec, gpointer user_data)
{
    (void)pspec;
    (void)user_data;

    adw_action_row_set_subtitle(ADW_ACTION_ROW(row),
        clawt_crosstalk_summary_explanation((ClawtCrosstalkSummary)
            adw_combo_row_get_selected(ADW_COMBO_ROW(row))));
}

/*
 * crosstalk_summary: whether this agent's conversations with other
 * agents and bots are summarised into your chat with it.  Walked from
 * libclawt in order, so the row's position is the enumeration value.
 */
static GtkWidget *
crosstalk_row_new(const gchar *current)
{
    g_autoptr(GtkStringList) labels = gtk_string_list_new(NULL);
    GtkWidget *row = clawt_gtk_combo_row_new();
    guint shown = (guint)clawt_crosstalk_summary_from_nick(current);
    guint i;

    for (i = 0; i < clawt_crosstalk_summary_count(); i++)
        gtk_string_list_append(labels, clawt_crosstalk_summary_label(
            (ClawtCrosstalkSummary)i));

    adw_preferences_row_set_title(ADW_PREFERENCES_ROW(row),
                                  clawt_crosstalk_summary_title());
    adw_combo_row_set_model(ADW_COMBO_ROW(row), G_LIST_MODEL(labels));
    adw_combo_row_set_selected(ADW_COMBO_ROW(row), shown);
    on_crosstalk_selected(G_OBJECT(row), NULL, NULL);
    g_signal_connect(row, "notify::selected",
                     G_CALLBACK(on_crosstalk_selected), NULL);

    return row;
}

/* crosstalk_summary_to's explanation, following the choice. */
static void
on_crosstalk_to_selected(GObject *row, GParamSpec *pspec, gpointer user_data)
{
    (void)pspec;
    (void)user_data;

    adw_action_row_set_subtitle(ADW_ACTION_ROW(row),
        clawt_crosstalk_summary_to_explanation((ClawtCrosstalkSummaryTo)
            adw_combo_row_get_selected(ADW_COMBO_ROW(row))));
}

/*
 * crosstalk_summary_to: whether a summary goes back where the request
 * came from (a Matrix room, a group) or always to your chat with the
 * agent.  Walked from libclawt in order, as crosstalk_row_new() is.
 */
static GtkWidget *
crosstalk_to_row_new(const gchar *current)
{
    g_autoptr(GtkStringList) labels = gtk_string_list_new(NULL);
    GtkWidget *row = clawt_gtk_combo_row_new();
    guint shown = (guint)clawt_crosstalk_summary_to_from_nick(current);
    guint i;

    for (i = 0; i < clawt_crosstalk_summary_to_count(); i++)
        gtk_string_list_append(labels, clawt_crosstalk_summary_to_label(
            (ClawtCrosstalkSummaryTo)i));

    adw_preferences_row_set_title(ADW_PREFERENCES_ROW(row),
                                  clawt_crosstalk_summary_to_title());
    adw_combo_row_set_model(ADW_COMBO_ROW(row), G_LIST_MODEL(labels));
    adw_combo_row_set_selected(ADW_COMBO_ROW(row), shown);
    on_crosstalk_to_selected(G_OBJECT(row), NULL, NULL);
    g_signal_connect(row, "notify::selected",
                     G_CALLBACK(on_crosstalk_to_selected), NULL);

    return row;
}

/*
 * What the choice does to the reply, or why it does nothing on this
 * agent's CLI, following the choice.
 */
static void
on_refused_drafts_selected(GObject *row, GParamSpec *pspec, gpointer user_data)
{
    ClawtRefusedDrafts chosen = (ClawtRefusedDrafts)
        adw_combo_row_get_selected(ADW_COMBO_ROW(row));
    const gchar *notice = clawt_refused_drafts_notice(
        chosen, g_object_get_data(row, "provider"));

    (void)pspec;
    (void)user_data;

    /* plain-row: row (a clawt_gtk_combo_row_new() one) */
    adw_action_row_set_subtitle(ADW_ACTION_ROW(row),
        notice != NULL ? notice : clawt_refused_drafts_explanation(chosen));
}

/*
 * model.refused_drafts, walked from libclawt in order, so the row's
 * position is the enumeration value.
 */
static GtkWidget *
refused_drafts_row_new(const gchar *current, const gchar *provider)
{
    g_autoptr(GtkStringList) labels = gtk_string_list_new(NULL);
    GtkWidget *row = clawt_gtk_combo_row_new();
    guint shown = (guint)clawt_refused_drafts_from_nick(current);
    guint i;

    for (i = 0; i < clawt_refused_drafts_count(); i++)
        gtk_string_list_append(labels, clawt_refused_drafts_label(
            (ClawtRefusedDrafts)i));

    adw_preferences_row_set_title(ADW_PREFERENCES_ROW(row),
                                  clawt_refused_drafts_title());
    adw_combo_row_set_model(ADW_COMBO_ROW(row), G_LIST_MODEL(labels));
    adw_combo_row_set_selected(ADW_COMBO_ROW(row), shown);
    g_object_set_data_full(G_OBJECT(row), "provider", g_strdup(provider),
                           g_free);
    on_refused_drafts_selected(G_OBJECT(row), NULL, NULL);
    g_signal_connect(row, "notify::selected",
                     G_CALLBACK(on_refused_drafts_selected), NULL);

    return row;
}

/*
 * agents.steer: which messages may be handed to the turn the agent is
 * already running.  The levels are walked from libclawt in order, so
 * the row's position is the enumeration value.
 */
static GtkWidget *
steer_row_new(const gchar *current)
{
    g_autoptr(GtkStringList) labels = gtk_string_list_new(NULL);
    GtkWidget *row = clawt_gtk_combo_row_new();
    guint i;

    for (i = 0; i < clawt_steer_policy_count(); i++)
        gtk_string_list_append(labels,
                               clawt_steer_policy_label((ClawtSteerPolicy)i));

    adw_preferences_row_set_title(ADW_PREFERENCES_ROW(row),
                                  "Messages that steer a running turn");
    adw_combo_row_set_model(ADW_COMBO_ROW(row), G_LIST_MODEL(labels));
    adw_combo_row_set_selected(ADW_COMBO_ROW(row),
                               (guint)clawt_steer_policy_from_nick(current));
    on_steer_selected(G_OBJECT(row), NULL, NULL);
    g_signal_connect(row, "notify::selected",
                     G_CALLBACK(on_steer_selected), NULL);

    return row;
}

static GtkWidget *
combo_row(const gchar *title, const gchar *const *values,
          const gchar *selected)
{
    GtkWidget *row = clawt_gtk_combo_row_new();

    adw_preferences_row_set_title(ADW_PREFERENCES_ROW(row), title);
    adw_combo_row_set_model(ADW_COMBO_ROW(row),
                            G_LIST_MODEL(gtk_string_list_new(values)));
    adw_combo_row_set_selected(ADW_COMBO_ROW(row),
                               index_of(values, selected));

    return row;
}

/*
 * The screen sizes worth offering, plus whatever this agent already has.
 *
 * The second half matters: a resolution set by hand or by another client
 * that is not in this list would otherwise be shown as the first entry,
 * and saving the page -- without touching this row -- would quietly
 * change it. A combo box has no way to say "something else", so the
 * something else joins the list.
 */
static GtkWidget *
resolution_row(const gchar *current)
{
    return clawt_gtk_resolution_row_new(current);
}

/*
 * Where the agent may connect, what the gate has refused it today, and
 * which of its keys the broker holds.  The summary line is the
 * library's, so the three clients say "egress: gated (3 refused today)"
 * the same way; each refusal names the host, the address it resolved to
 * and why, because "refused" about a public-looking name is what DNS
 * rebinding looks like, and the address is what says so.
 */
static void
build_egress(ClawtWindow *self, JsonObject *payload)
{
    JsonObject *egress = (payload != NULL &&
                          json_object_has_member(payload, "egress"))
                         ? json_object_get_object_member(payload, "egress")
                         : NULL;
    GtkWidget *group;
    g_autofree gchar *summary = NULL;
    JsonArray *refusals;
    JsonArray *keys;
    guint i;

    if (egress == NULL)
        return;

    summary = clawt_egress_status_line(
        clawt_json_string(egress, "network", "open"),
        (guint)clawt_json_int(egress, "refused_today", 0));

    group = adw_preferences_group_new();
    adw_preferences_group_set_title(ADW_PREFERENCES_GROUP(group),
                                    clawt_egress_network_label());
    clawt_gtk_group_set_description(group, summary);

    refusals = json_object_has_member(egress, "refusals")
               ? json_object_get_array_member(egress, "refusals") : NULL;

    for (i = 0; refusals != NULL && i < json_array_get_length(refusals);
         i++) {
        JsonObject *refusal = json_array_get_object_element(refusals, i);
        g_autofree gchar *line = NULL;
        GtkWidget *row;

        if (refusal == NULL)
            continue;

        line = clawt_egress_refusal_line(
            clawt_json_string(refusal, "host", NULL),
            (guint)clawt_json_int(refusal, "port", 0),
            clawt_json_string(refusal, "address", NULL), NULL);
        row = info_row(line, clawt_json_string(refusal, "reason", NULL));
        adw_action_row_set_subtitle_lines(ADW_ACTION_ROW(row), 0);
        adw_preferences_group_add(ADW_PREFERENCES_GROUP(group), row);
    }

    keys = json_object_has_member(egress, "keys")
           ? json_object_get_array_member(egress, "keys") : NULL;

    for (i = 0; keys != NULL && i < json_array_get_length(keys); i++) {
        JsonObject *key = json_array_get_object_element(keys, i);
        gboolean brokered;
        g_autofree gchar *title = NULL;
        GtkWidget *row;

        if (key == NULL)
            continue;

        brokered = clawt_json_boolean(key, "brokered", FALSE);
        title = g_strdup_printf("%s: %s",
                                clawt_json_string(key, "name", "?"),
                                brokered ? "brokered" : "not brokered");
        row = info_row(title, brokered
                       ? "The agent holds a token for this process; the "
                         "daemon adds the real key."
                       : clawt_json_string(key, "reason", NULL));
        adw_action_row_set_subtitle_lines(ADW_ACTION_ROW(row), 0);

        if (!brokered)
            gtk_widget_add_css_class(row, "warning");

        adw_preferences_group_add(ADW_PREFERENCES_GROUP(group), row);
    }

    gtk_box_append(self->inspector, group);
}

static GtkWidget *
entry_row(const gchar *title, const gchar *value)
{
    GtkWidget *row = adw_entry_row_new();

    adw_preferences_row_set_use_markup(ADW_PREFERENCES_ROW(row), FALSE);
    adw_preferences_row_set_title(ADW_PREFERENCES_ROW(row), title);
    gtk_editable_set_text(GTK_EDITABLE(row), value != NULL ? value : "");

    return row;
}

static GtkWidget *
switch_row(const gchar *title, const gchar *subtitle, gboolean active)
{
    GtkWidget *row = adw_switch_row_new();

    clawt_gtk_set_row_text(row, title, subtitle);
    adw_switch_row_set_active(ADW_SWITCH_ROW(row), active);

    return row;
}

/* A text row with its explanation under it. */
static GtkWidget *
hinted_entry_row(const gchar *title, const gchar *value, const gchar *hint)
{
    GtkWidget *row = entry_row(title, value);

    clawt_gtk_set_row_hint(row, hint);

    return row;
}

/*
 * The six podman limits, beside the image.
 *
 * Drawn only when the daemon reported a container_* member, which it
 * does for a container or a distrobox and not for anything else. The
 * text is the agent's own value -- empty when it sets none -- so a
 * save of an untouched field writes nothing. The suggestion and the
 * inherited team or fleet value are the hint, not the text.
 */
static void
container_limit_rows(ClawtWindow *self, GtkWidget *group, JsonObject *agent)
{
    JsonObject *limits = json_object_has_member(agent, "container_limits")
        ? json_object_get_object_member(agent, "container_limits") : NULL;
    static const struct {
        const gchar *title;
        const gchar *key;
        const gchar *member;
    } rows[] = {
        { "CPUs", "cpus", "container_cpus" },
        { "CPU weight", "cpu_weight", "container_cpu_weight" },
        { "CPU set", "cpuset", "container_cpuset" },
        { "Process limit", "pids_limit", "container_pids_limit" },
        { "Memory", "memory", "container_memory" },
        { "Memory + swap", "memory_swap", "container_memory_swap" }
    };
    GtkWidget **slots[] = {
        &self->container_cpus_row,
        &self->container_cpu_weight_row,
        &self->container_cpuset_row,
        &self->container_pids_row,
        &self->container_memory_row,
        &self->container_swap_row
    };
    guint i;

    self->container_cpus_row = NULL;
    self->container_cpu_weight_row = NULL;
    self->container_cpuset_row = NULL;
    self->container_pids_row = NULL;
    self->container_memory_row = NULL;
    self->container_swap_row = NULL;

    if (!json_object_has_member(agent, "container_cpus") &&
        !json_object_has_member(agent, "container_memory"))
        return;

    for (i = 0; i < G_N_ELEMENTS(rows); i++) {
        g_autofree gchar *placeholder =
            clawt_container_limits_field_placeholder(rows[i].key, limits);
        g_autofree gchar *inherit =
            clawt_container_limits_inherit_for(limits, rows[i].key);
        g_autofree gchar *hint = (inherit != NULL)
            ? g_strdup_printf("%s %s", placeholder, inherit)
            : g_strdup(placeholder);
        GtkWidget *row;

        row = hinted_entry_row(
            rows[i].title,
            clawt_json_string(agent, rows[i].member, ""),
            hint);
        *slots[i] = row;
        adw_preferences_group_add(ADW_PREFERENCES_GROUP(group), row);
    }

    {
        GtkWidget *note = info_row("Limits",
            "CPUs, for example 2 or 0.5 (empty: no cap). CPU weight is "
            "1 to 10000 (empty: the default). CPU set is a list, for "
            "example 0-3. Process limit e.g. 2048 (empty: podman's "
            "default, -1: none). Memory e.g. 512m or 4g (empty: none). "
            "Memory + swap is the two together. A change reaches a "
            "running machine in place with podman update; nothing is "
            "rebuilt. Leave a field empty to keep a team or fleet value.");

        adw_action_row_set_subtitle_lines(ADW_ACTION_ROW(note), 0);
        adw_preferences_group_add(ADW_PREFERENCES_GROUP(group), note);
    }
}

/*
 * When the machine starts, walked from the library's enumeration so a
 * choice added there is offered here, with the library's own labels.
 */
static GtkWidget *
computer_start_row_build(const gchar *current)
{
    g_autoptr(GtkStringList) labels = gtk_string_list_new(NULL);
    GtkWidget *row = clawt_gtk_combo_row_new();
    guint n = clawt_computer_start_count();
    guint selected = 0;
    guint i;

    for (i = 0; i < n; i++) {
        gtk_string_list_append(labels, clawt_computer_start_nth_label(i));

        if (g_strcmp0(clawt_computer_start_nth_nick(i), current) == 0)
            selected = i;
    }

    adw_preferences_row_set_title(ADW_PREFERENCES_ROW(row),
                                  "Start the computer");
    adw_combo_row_set_model(ADW_COMBO_ROW(row), G_LIST_MODEL(labels));
    adw_combo_row_set_selected(ADW_COMBO_ROW(row), selected);
    clawt_gtk_set_row_hint(row,
        "On first use leaves the machine off until the agent first runs a "
        "command in it; the agent's own tools run on the host either way.");
    adw_action_row_set_subtitle_lines(ADW_ACTION_ROW(row), 0);

    return row;
}

/*
 * The nicknames an enum option accepts, from its own GType.
 */
static GStrv
schema_enum_choices(const ClawtSchemaEntry *entry)
{
    g_autoptr(GPtrArray) values = g_ptr_array_new();
    g_autoptr(GEnumClass) klass = NULL;
    guint i;

    if (entry->enum_type == NULL || !G_TYPE_IS_ENUM(entry->enum_type()))
        return NULL;

    klass = g_type_class_ref(entry->enum_type());

    for (i = 0; i < klass->n_values; i++)
        g_ptr_array_add(values, g_strdup(klass->values[i].value_nick));

    g_ptr_array_add(values, NULL);

    return (GStrv)g_ptr_array_free(g_steal_pointer(&values), FALSE);
}

/*
 * Every option an agent can set that has no hand-built row of its own.
 *
 * Walked from the schema rather than listed, which is what makes these
 * appear at all: the six mailbox overrides and three memories ones are
 * not `agents.*` keys, so nothing here knew their names until
 * clawt_config_schema_agent_name() could say. They were settable in a
 * config file and absent from both clients for the whole life of the
 * feature.
 *
 * The rows are generic on purpose. The hand-built ones above earn their
 * copy -- "May create agents" explains which of two similarly-named
 * settings actually grants the tool -- and a generated row cannot do
 * that. These get the schema's own first line instead, which is better
 * than not existing.
 */
static void
build_schema_rows(ClawtWindow *self, JsonObject *settings)
{
    GtkWidget *group = adw_preferences_group_new();
    const ClawtSchemaEntry *schema;
    gsize n_entries = 0;
    gsize i;
    guint added = 0;

    g_ptr_array_set_size(self->schema_rows, 0);

    adw_preferences_group_set_title(ADW_PREFERENCES_GROUP(group),
                                    "Mailbox and memories");
    adw_preferences_group_set_description(
        ADW_PREFERENCES_GROUP(group),
        "Fleet settings this agent may override. Left as they are, each "
        "follows the fleet.");

    schema = clawt_config_schema_get(&n_entries);

    for (i = 0; i < n_entries; i++) {
        const ClawtSchemaEntry *entry = &schema[i];
        const gchar *key = clawt_config_schema_agent_name(entry);
        const gchar *value;
        SchemaRow *record;

        /*
         * Only the ones with no row of their own. An `agents.*` option
         * is already on screen above, written by hand.
         */
        if (key == NULL || g_str_has_prefix(entry->key, "agents."))
            continue;

        value = (settings != NULL && json_object_has_member(settings, key))
                ? json_object_get_string_member(settings, key) : NULL;

        record = g_new0(SchemaRow, 1);
        record->key = g_strdup(key);
        record->type = entry->type;

        switch (entry->type) {
        case CLAWT_SCHEMA_BOOLEAN:
            record->row = switch_row(key, entry->doc,
                                     g_strcmp0(value, "true") == 0);
            break;

        case CLAWT_SCHEMA_ENUM:
            record->choices = schema_enum_choices(entry);

            if (record->choices != NULL) {
                record->row = combo_row(
                    key, (const gchar *const *)record->choices, value);
                break;
            }

            record->row = entry_row(key, value);
            record->type = CLAWT_SCHEMA_STRING;
            break;

        default:
            record->row = entry_row(key, value);
            break;
        }

        g_ptr_array_add(self->schema_rows, record);
        adw_preferences_group_add(ADW_PREFERENCES_GROUP(group), record->row);
        added++;
    }

    if (added == 0) {
        gtk_widget_unparent(group);
        return;
    }

    if (self->inspector_page != NULL) {
        g_autoptr(GPtrArray) drawn =
            g_ptr_array_new_with_free_func(setting_free);

        add_schema_settings(self, drawn);
        page_note_drawn(self->inspector_page, drawn);
    }

    append_edited(self, group);
}

/*
 * Shares a host folder with the agent's computer.
 *
 * The mount list has always been read and applied -- bind mounts for a
 * container, virtiofs devices for a VM -- and no client could write one,
 * so the only way to share a folder was to edit the YAML by hand.
 */
static void
on_add_mount(GtkButton *button, gpointer user_data)
{
    ClawtWindow *self = user_data;
    g_autoptr(JsonNode) reply = NULL;
    static const gchar *const modes[] = { "ro", "rw" };
    g_autofree gchar *agent = g_strdup(clawt_gtk_inspector_agent(self));
    g_autofree gchar *source = NULL;
    g_autofree gchar *target = NULL;
    guint mode;

    (void)button;

    if (agent == NULL || self->mount_source_row == NULL)
        return;

    source = g_strdup(gtk_editable_get_text(
        GTK_EDITABLE(self->mount_source_row)));
    target = g_strdup(gtk_editable_get_text(
        GTK_EDITABLE(self->mount_target_row)));

    if (*source == '\0' || *target == '\0') {
        clawt_window_toast(self, "A share needs a folder and a path inside.");
        return;
    }

    mode = adw_combo_row_get_selected(ADW_COMBO_ROW(self->mount_mode_row));

    /*
     * Relabel goes on the frame too.
     *
     * Absent means `shared` at the daemon, and shared is podman
     * relabelling every file under the source at every start -- which
     * on a folder this user does not own is refused, and the refusal
     * names a setting this window could not reach.  A control that
     * cannot spell the remedy its own error recommends is the control
     * that caused the error.
     */
    {
        guint relabel = adw_combo_row_get_selected(
            ADW_COMBO_ROW(self->mount_relabel_row));

        reply = clawt_window_request(
            self, "agent.mount.add",
            clawt_build_payload("agent", agent,
                                "source", source, "target", target,
                                "mode", modes[MIN(mode, 1)],
                                "relabel",
                                clawt_relabel_nth_nick(
                                    MIN(relabel,
                                        clawt_relabel_count() - 1)),
                                NULL));
    }

    if (reply == NULL)
        return;

    /* sent: the page drawn next has its fields empty again */
    if (g_strcmp0(clawt_gtk_inspector_agent(self), agent) == 0)
        forget_edits_in(self, SHARED_FOLDERS_TITLE);

    clawt_window_toast(self, "Shared. It appears when the agent restarts.");
    clawt_gtk_refresh_selected(self);
}

static void
on_remove_mount(GtkButton *button, gpointer user_data)
{
    ClawtWindow *self = user_data;
    const gchar *target = g_object_get_data(G_OBJECT(button), "target");
    const gchar *agent = clawt_gtk_inspector_agent(self);
    g_autoptr(JsonNode) reply = NULL;

    if (agent == NULL || target == NULL)
        return;

    reply = clawt_window_request(
        self, "agent.mount.remove",
        clawt_build_payload("agent", agent, "target", target,
                            NULL));

    if (reply == NULL)
        return;

    clawt_window_toast(self, "Removed. Takes effect on the next restart.");
    clawt_gtk_refresh_selected(self);
}

/*
 * The shared folders group, for a computer that can have them.
 *
 * A host agent is left out: its computer is the machine itself, so there
 * is nothing to mount into -- what limits it there is confinement, not
 * a mount list.
 */
static void
build_mounts(ClawtWindow *self, const gchar *computer_type)
{
    static const gchar *const modes[] = { "ro", "rw", NULL };
    const gchar *agent = clawt_gtk_inspector_agent(self);
    g_autoptr(JsonNode) reply = NULL;
    GtkWidget *group;
    GtkWidget *add;
    JsonArray *mounts;
    guint i;

    self->mount_source_row = NULL;
    self->mount_target_row = NULL;
    self->mount_mode_row = NULL;
    self->mount_relabel_row = NULL;

    if (agent == NULL || !clawt_computer_type_takes_mounts(
            clawt_gtk_computer_type_from_nick(computer_type)))
        return;

    group = adw_preferences_group_new();
    adw_preferences_group_set_title(ADW_PREFERENCES_GROUP(group),
                                    SHARED_FOLDERS_TITLE);
    adw_preferences_group_set_description(
        ADW_PREFERENCES_GROUP(group),
        g_strcmp0(computer_type, "vm") == 0
            ? "Passed into the VM over virtiofs. Changes apply when it "
              "next starts."
            : "Bind-mounted into the container. Changes apply when it "
              "next starts.");

    reply = clawt_window_request(
        self, "agent.mount.list",
        clawt_build_payload("agent", agent, NULL));

    mounts = (reply != NULL)
             ? json_object_get_array_member(clawt_payload_of(reply), "mounts")
             : NULL;

    for (i = 0; mounts != NULL && i < json_array_get_length(mounts); i++) {
        JsonObject *mount = json_array_get_object_element(mounts, i);
        const gchar *target = clawt_json_string(mount, "target", "?");
        GtkWidget *row = adw_action_row_new();
        GtkWidget *remove;
        g_autofree gchar *subtitle = g_strdup_printf(
            "%s  (%s)", clawt_json_string(mount, "source", "-"),
            clawt_json_string(mount, "mode", "ro"));

        clawt_gtk_set_row_text(row, target, subtitle);

        remove = gtk_button_new_from_icon_name("user-trash-symbolic");
        gtk_widget_set_valign(remove, GTK_ALIGN_CENTER);
        gtk_widget_add_css_class(remove, "flat");
        gtk_widget_set_tooltip_text(remove, "Stop sharing this folder");
        g_object_set_data_full(G_OBJECT(remove), "target", g_strdup(target),
                               g_free);
        g_signal_connect(remove, "clicked", G_CALLBACK(on_remove_mount),
                         self);
        adw_action_row_add_suffix(ADW_ACTION_ROW(row), remove);

        adw_preferences_group_add(ADW_PREFERENCES_GROUP(group), row);
    }

    self->mount_source_row = entry_row("Folder on this machine", NULL);
    adw_preferences_group_add(ADW_PREFERENCES_GROUP(group),
                              self->mount_source_row);

    self->mount_target_row = entry_row("Where the agent sees it", NULL);
    adw_preferences_group_add(ADW_PREFERENCES_GROUP(group),
                              self->mount_target_row);

    self->mount_mode_row = combo_row("Access", modes, "ro");
    adw_preferences_group_add(ADW_PREFERENCES_GROUP(group),
                              self->mount_mode_row);

    /*
     * Walked from the library, never listed here.  The web client had
     * its own copy of these nicks and this window had no control at
     * all, so the setting that decides whether podman will start the
     * container was reachable from one client and the YAML only.
     */
    {
        g_autoptr(GPtrArray) relabels = g_ptr_array_new();
        guint r;

        for (r = 0; r < clawt_relabel_count(); r++)
            g_ptr_array_add(relabels,
                            (gpointer)clawt_relabel_nth_nick(r));

        g_ptr_array_add(relabels, NULL);

        self->mount_relabel_row = combo_row(
            "SELinux relabel", (const gchar *const *)relabels->pdata,
            clawt_enum_to_nick(CLAWT_TYPE_RELABEL, CLAWT_RELABEL_SHARED));
        adw_action_row_set_subtitle(
            ADW_ACTION_ROW(self->mount_relabel_row),
            "Relabelling walks every file under the folder at each "
            "start. Pick none for a folder you do not own.");
        adw_preferences_group_add(ADW_PREFERENCES_GROUP(group),
                                  self->mount_relabel_row);
    }

    add = gtk_button_new_with_label("Share this folder");
    gtk_widget_set_margin_top(add, 6);
    g_signal_connect(add, "clicked", G_CALLBACK(on_add_mount), self);
    adw_preferences_group_add(ADW_PREFERENCES_GROUP(group), add);

    append_edited(self, group);
}

/* ── Opening a workspace file ────────────────────────────────────── */

/*
 * One attempt at running an editor, so a failed one can be retried
 * differently.
 *
 * Holds a reference to the window: this outlives the click that started
 * it, and an editor the user leaves open for an hour would otherwise be
 * writing its result into freed memory when they finally quit it.
 */
typedef struct {
    ClawtWindow *window;
    gchar       *path;
    gchar       *name;
    gboolean     in_terminal;
    gint64       started;
} EditorLaunch;

static void editor_launch(EditorLaunch *launch);

static void
editor_launch_free(EditorLaunch *launch)
{
    g_clear_object(&launch->window);
    g_free(launch->path);
    g_free(launch->name);
    g_free(launch);
}

/*
 * $CLAWT_EDITOR first, so this can be pointed somewhere else without
 * changing what every other program on the machine does.
 */
const gchar *
clawt_gtk_editor_command(void)
{
    const gchar *editor = g_getenv("CLAWT_EDITOR");

    if (editor == NULL || editor[0] == '\0')
        editor = g_getenv("VISUAL");

    if (editor == NULL || editor[0] == '\0')
        editor = g_getenv("EDITOR");

    return (editor != NULL && editor[0] != '\0') ? editor : NULL;
}

/*
 * A terminal to run a terminal-only editor inside.
 *
 * There is no way to ask an editor whether it needs one, so this is
 * only reached after running it bare has already failed -- which is
 * exactly what a curses editor does when it is started without a
 * terminal, and quickly. The flag differs per terminal: some take the
 * command straight after the binary, some want a separator first.
 */
static gboolean
terminal_prefix(GPtrArray *argv)
{
    static const struct {
        const gchar *binary;
        const gchar *flag;
    } terminals[] = {
        { "xdg-terminal-exec", NULL },
        { "gst",               "-e" },
        { "foot",              NULL },
        { "kitty",             NULL },
        { "wezterm",           "start" },
        { "alacritty",         "-e" },
        { "gnome-terminal",    "--" },
        { "xterm",             "-e" }
    };
    const gchar *configured = g_getenv("TERMINAL");
    gsize i;

    if (configured != NULL && configured[0] != '\0') {
        g_ptr_array_add(argv, g_strdup(configured));
        g_ptr_array_add(argv, g_strdup("-e"));
        return TRUE;
    }

    for (i = 0; i < G_N_ELEMENTS(terminals); i++) {
        g_autofree gchar *found = g_find_program_in_path(terminals[i].binary);

        if (found == NULL)
            continue;

        g_ptr_array_add(argv, g_steal_pointer(&found));

        if (terminals[i].flag != NULL)
            g_ptr_array_add(argv, g_strdup(terminals[i].flag));

        return TRUE;
    }

    return FALSE;
}

static void
on_editor_finished(GObject *source, GAsyncResult *result, gpointer user_data)
{
    EditorLaunch *launch = user_data;
    g_autoptr(GError) error = NULL;

    if (g_subprocess_wait_check_finish(G_SUBPROCESS(source), result, &error)) {
        editor_launch_free(launch);
        return;
    }

    /*
     * A terminal editor started without a terminal fails immediately,
     * and there is no way to know in advance which kind $EDITOR is --
     * emacsclient opens a window here and vi does not. So the bare run
     * is the test, and this is the second attempt.
     *
     * Only when it failed straight away, though: an editor the user
     * spent ten minutes in and then quit with a non-zero status has
     * already done its job, and popping a terminal open at that point
     * would be baffling.
     */
    if (!launch->in_terminal &&
        g_get_monotonic_time() - launch->started < 2 * G_USEC_PER_SEC) {
        launch->in_terminal = TRUE;
        editor_launch(launch);
        return;
    }

    {
        g_autofree gchar *message =
            g_strdup_printf("could not open %s: %s", launch->name,
                            error->message);

        clawt_window_toast(launch->window, message);
    }

    editor_launch_free(launch);
}

static void
editor_launch(EditorLaunch *launch)
{
    g_autoptr(GPtrArray) argv = g_ptr_array_new_with_free_func(g_free);
    g_autoptr(GSubprocess) process = NULL;
    g_autoptr(GError) error = NULL;
    g_auto(GStrv) parts = NULL;
    const gchar *editor = clawt_gtk_editor_command();
    gint i;

    if (launch->in_terminal && !terminal_prefix(argv)) {
        clawt_window_toast(launch->window,
                           "no terminal found to run $EDITOR in");
        editor_launch_free(launch);
        return;
    }

    /*
     * $EDITOR is a command line, not a program name: "emacsclient -nw"
     * and "code --wait" are both ordinary settings, so it is parsed
     * rather than exec'd whole.
     */
    if (editor == NULL || !g_shell_parse_argv(editor, NULL, &parts, &error)) {
        g_autofree gchar *message =
            g_strdup_printf("$EDITOR (%s) could not be parsed: %s",
                            editor != NULL ? editor : "unset",
                            error != NULL ? error->message : "it is not set");

        clawt_window_toast(launch->window, message);
        editor_launch_free(launch);
        return;
    }

    for (i = 0; parts[i] != NULL; i++)
        g_ptr_array_add(argv, g_strdup(parts[i]));

    g_ptr_array_add(argv, g_strdup(launch->path));
    g_ptr_array_add(argv, NULL);

    process = g_subprocess_newv((const gchar *const *)argv->pdata,
                                G_SUBPROCESS_FLAGS_STDOUT_SILENCE |
                                G_SUBPROCESS_FLAGS_STDERR_SILENCE,
                                &error);

    if (process == NULL) {
        g_autofree gchar *message =
            g_strdup_printf("could not run %s: %s", editor, error->message);

        clawt_window_toast(launch->window, message);
        editor_launch_free(launch);
        return;
    }

    launch->started = g_get_monotonic_time();
    g_subprocess_wait_check_async(process, NULL, on_editor_finished, launch);
}

void
clawt_gtk_open_path_in_editor(ClawtWindow *self, const gchar *path, const gchar *name)
{
    EditorLaunch *launch;

    if (path == NULL || path[0] == '\0')
        return;

    if (clawt_gtk_editor_command() == NULL) {
        g_autofree gchar *message =
            g_strdup_printf("no editor set; try `clawtilla agent edit %s %s`",
                            clawt_gtk_inspector_agent(self) != NULL
                                ? clawt_gtk_inspector_agent(self) : "<agent>",
                            name != NULL ? name : "<file>");

        clawt_window_toast(self, message);
        return;
    }

    launch = g_new0(EditorLaunch, 1);
    launch->window = g_object_ref(self);
    launch->path = g_strdup(path);
    launch->name = g_strdup(name);

    editor_launch(launch);
}

static void
on_open_file(GtkButton *button, gpointer user_data)
{
    clawt_gtk_open_path_in_editor(user_data,
                                  g_object_get_data(G_OBJECT(button), "path"),
                                  g_object_get_data(G_OBJECT(button), "name"));
}

static void on_agent_integration_toggled(GObject *row, GParamSpec *spec,
                                         gpointer user_data);

/*
 * Puts a switch back where it was: what it asked for did not happen, and
 * a switch showing otherwise says the agent lost something it still has.
 */
static void
integration_switch_back(ClawtWindow *self, GObject *row, gboolean wanted)
{
    /* the page was drawn again: its new row was drawn from the daemon */
    if (gtk_widget_get_root(GTK_WIDGET(row)) == NULL)
        return;

    g_signal_handlers_block_by_func(row, on_agent_integration_toggled, self);
    adw_switch_row_set_active(ADW_SWITCH_ROW(row), !wanted);
    g_signal_handlers_unblock_by_func(row, on_agent_integration_toggled,
                                      self);
}

/*
 * Which integrations this agent has, and a switch for each shared one.
 *
 * The switch edits the instance's `agents` list rather than writing
 * anything into the agent, because that is where the scope lives -- and
 * the alternative, an inline copy per agent, is the duplication the
 * shared instances exist to end.
 *
 * Whose list it is comes from the row.  Read off the selection after the
 * first request, a click followed by a click on another agent switched
 * the integration for that one (VENTURE #1034).
 *
 * Returns: whether the daemon took it
 */
static gboolean
switch_agent_integration(ClawtWindow *self, GObject *row)
{
    const gchar *name = g_object_get_data(row, "integration");
    const gchar *agent = g_object_get_data(row, "agent-id");
    g_autoptr(JsonNode) list = NULL;
    g_autoptr(JsonNode) reply = NULL;
    g_autoptr(JsonBuilder) builder = json_builder_new();
    gboolean wanted = adw_switch_row_get_active(ADW_SWITCH_ROW(row));
    JsonObject *integration;
    JsonArray *agents;
    guint i;

    if (agent == NULL || name == NULL || self->client == NULL)
        return FALSE;

    list = clawt_window_request(self, "integration.list", NULL);
    integration = clawt_gtk_find_integration(list, name);

    /* none of this name any more */
    if (integration == NULL) {
        integration_switch_back(self, row, wanted);
        return FALSE;
    }

    /*
     * `all` is left alone.  Switching one agent off an integration
     * everybody has is a decision about the whole fleet, and quietly
     * turning it into a list of everyone-but-this-one is not what the
     * switch appears to say.  The row is drawn greyed for it, so this is
     * a scope changed since.
     */
    if (g_strcmp0(clawt_json_string(integration, "scope", ""), "all") == 0) {
        integration_switch_back(self, row, wanted);
        clawt_window_toast(self,
                           "That one is set to every agent. Change its "
                           "scope in Settings to pick agents.");
        return FALSE;
    }

    agents = json_object_get_array_member(integration, "agents");

    json_builder_begin_object(builder);
    json_builder_set_member_name(builder, "name");
    json_builder_add_string_value(builder, name);
    json_builder_set_member_name(builder, "scope");
    json_builder_add_string_value(builder, "selected");
    json_builder_set_member_name(builder, "agents");
    json_builder_begin_array(builder);

    for (i = 0; i < json_array_get_length(agents); i++) {
        const gchar *id = json_array_get_string_element(agents, i);

        if (g_strcmp0(id, agent) != 0)
            json_builder_add_string_value(builder, id);
    }

    if (wanted)
        json_builder_add_string_value(builder, agent);

    json_builder_end_array(builder);
    json_builder_end_object(builder);

    reply = clawt_window_request(self, "integration.update",
                                 json_builder_get_root(builder));

    if (reply == NULL) {
        integration_switch_back(self, row, wanted);
        return FALSE;
    }

    return TRUE;
}

/*
 * The rows whose switches have been flipped and not sent, oldest first.
 *
 * One job at a time.  Each reads the integration's list of agents and
 * writes it back whole, waiting for the daemon in between: a second flip
 * started inside the first one's wait was answered first, and the first
 * then wrote its older choice over it.
 */
static GPtrArray *
integration_queue(ClawtWindow *self)
{
    GPtrArray *queue = g_object_get_data(G_OBJECT(self),
                                         "clawt-integration-switches");

    if (queue == NULL) {
        queue = g_ptr_array_new_with_free_func(g_object_unref);
        g_object_set_data_full(G_OBJECT(self), "clawt-integration-switches",
                               queue, (GDestroyNotify)g_ptr_array_unref);
    }

    return queue;
}

/* The same integration of the same agent, on whichever drawing of it. */
static gboolean
same_integration_row(gconstpointer one, gconstpointer other)
{
    GObject *a = (GObject *)one;
    GObject *b = (GObject *)other;

    return g_strcmp0(g_object_get_data(a, "integration"),
                     g_object_get_data(b, "integration")) == 0 &&
           g_strcmp0(g_object_get_data(a, "agent-id"),
                     g_object_get_data(b, "agent-id")) == 0;
}

static gboolean
on_integration_switch_idle(gpointer user_data)
{
    ClawtWindow *self = user_data;
    GPtrArray *queue = integration_queue(self);
    gboolean changed = FALSE;

    if (self->integration_switching)
        return G_SOURCE_REMOVE;

    self->integration_switching = TRUE;

    /* a flip made while one of these waits joins the end */
    while (queue->len > 0) {
        g_autoptr(GObject) row = g_ptr_array_steal_index(queue, 0);

        changed |= switch_agent_integration(self, row);
    }

    self->integration_switching = FALSE;

    if (changed)
        clawt_gtk_refresh_selected(self);

    return G_SOURCE_REMOVE;
}

/*
 * From an idle, not from inside the switch's own notification: the work
 * waits for the daemon, draws the page again and may put the switch back.
 * Done there, the first took the switch away while GTK was still setting
 * it, and the second went round for ever.
 *
 * The switch is read when its turn comes, so one flipped again before
 * then is sent once, as it stands.
 */
static void
on_agent_integration_toggled(GObject *row, GParamSpec *spec,
                             gpointer user_data)
{
    ClawtWindow *self = CLAWT_WINDOW(user_data);
    GPtrArray *queue = integration_queue(self);
    guint at;

    (void)spec;

    if (g_ptr_array_find_with_equal_func(queue, row, same_integration_row,
                                         &at))
        g_ptr_array_remove_index(queue, at);

    g_ptr_array_add(queue, g_object_ref(row));
    g_idle_add_full(G_PRIORITY_DEFAULT, on_integration_switch_idle,
                    g_object_ref(self), g_object_unref);
}

static void
build_agent_integrations(ClawtWindow *self)
{
    g_autofree gchar *agent = g_strdup(clawt_gtk_inspector_agent(self));
    g_autoptr(JsonNode) reply = NULL;
    GtkWidget *group;
    JsonObject *root;
    JsonArray *integrations;
    JsonArray *bindings;
    guint i;

    if (agent == NULL)
        return;

    reply = clawt_window_request(
        self, "integration.list",
        clawt_build_payload("agent", agent, NULL));

    if (reply == NULL)
        return;

    root = clawt_payload_of(reply);
    integrations = json_object_get_array_member(root, "integrations");
    bindings = json_object_has_member(root, "bindings")
        ? json_object_get_array_member(root, "bindings") : NULL;

    group = adw_preferences_group_new();
    adw_preferences_group_set_title(ADW_PREFERENCES_GROUP(group),
                                    "Integrations");
    adw_preferences_group_set_description(
        ADW_PREFERENCES_GROUP(group),
        "What reaches this agent from outside the fleet. Add and configure "
        "them in Settings; here you choose which ones this agent gets.");

    for (i = 0; i < json_array_get_length(integrations); i++) {
        JsonObject *integration =
            json_array_get_object_element(integrations, i);
        const gchar *name = clawt_json_string(integration, "name", "?");
        gboolean covers = json_object_has_member(integration, "covers") &&
                          json_object_get_boolean_member(integration,
                                                         "covers");
        gboolean everyone = g_strcmp0(
            clawt_json_string(integration, "scope", ""), "all") == 0;
        GtkWidget *row = adw_switch_row_new();
        g_autofree gchar *subtitle = NULL;

        /*
         * One set to every agent is not this agent's to switch, so the
         * row does not offer to, and says where it can be.
         */
        subtitle = g_strdup_printf(
            "%s%s", clawt_json_string(integration, "type", "?"),
            everyone ? " \342\200\224 every agent. Change its scope in "
                       "Settings to pick agents." : "");
        gtk_widget_set_sensitive(row, !everyone);

        adw_preferences_row_set_use_markup(ADW_PREFERENCES_ROW(row), FALSE);
        adw_preferences_row_set_title(ADW_PREFERENCES_ROW(row), name);
        adw_action_row_set_subtitle(ADW_ACTION_ROW(row), subtitle);
        adw_switch_row_set_active(ADW_SWITCH_ROW(row), covers);

        g_object_set_data_full(G_OBJECT(row), "integration", g_strdup(name),
                               g_free);
        g_object_set_data_full(G_OBJECT(row), "agent-id", g_strdup(agent),
                               g_free);

        /*
         * Connected after the initial state is set, so building the
         * inspector does not look like somebody flipping every switch.
         */
        g_signal_connect(row, "notify::active",
                         G_CALLBACK(on_agent_integration_toggled), self);

        adw_preferences_group_add(ADW_PREFERENCES_GROUP(group), row);
    }

    /*
     * The agent's own inline blocks are not instances and have no switch:
     * they were written inside this agent and belong to it. Shown anyway,
     * because an agent with a Matrix block of its own would otherwise
     * look like it had no Matrix at all.
     */
    for (i = 0; bindings != NULL && i < json_array_get_length(bindings); i++) {
        JsonObject *binding = json_array_get_object_element(bindings, i);
        g_autofree gchar *subtitle = NULL;

        if (json_object_get_boolean_member(binding, "shared"))
            continue;

        subtitle = g_strdup_printf(
            "%s \342\200\224 configured inside this agent%s%s",
            clawt_json_string(binding, "type", "?"),
            json_object_get_boolean_member(binding, "valid") ? "" : ": ",
            json_object_get_boolean_member(binding, "valid")
                ? "" : clawt_json_string(binding, "problem", ""));

        adw_preferences_group_add(
            ADW_PREFERENCES_GROUP(group),
            info_row(clawt_json_string(binding, "name", "?"), subtitle));
    }

    if (json_array_get_length(integrations) == 0 &&
        (bindings == NULL || json_array_get_length(bindings) == 0))
        adw_preferences_group_set_description(
            ADW_PREFERENCES_GROUP(group),
            "None yet. Settings \342\206\222 Integrations adds one -- a "
            "Matrix account to talk to this agent from your phone, or an "
            "MCP server to give it tools.");

    gtk_box_append(self->inspector, group);
}

/* ── Waiting for ─────────────────────────────────────────────────── */

static void
on_wait_cancel(
	GtkButton *button,
	gpointer   user_data
){
	ClawtWindow *self = user_data;
	const gchar *id = g_object_get_data(G_OBJECT(button), "clawt-wait");
	g_autoptr(JsonNode) reply = NULL;

	if (id == NULL)
		return;

	reply = clawt_window_request(self, "wait.cancel",
	                             clawt_build_payload("wait", id, NULL));

	if (reply != NULL)
		clawt_window_toast(self, "Cancelled. The agent has been told it "
		                   "is no longer waiting.");

	clawt_gtk_refresh_waits(self);
}

/*
 * One row per pending wait: the agent's own words as the title, then
 * the condition, the schedule and what the last look saw.  The schedule
 * line is clawt_wait_schedule_label()'s, so it reads the same in all
 * three clients.
 */
void
clawt_gtk_refresh_waits(
	ClawtWindow *self
){
	g_autoptr(JsonNode) reply = NULL;
	const gchar *agent = clawt_gtk_inspector_agent(self);
	GtkListBox *list = self->inspector_waits;
	JsonObject *root;
	JsonArray *waits;
	gint64 now = g_get_real_time();
	guint i;

	if (list == NULL || agent == NULL)
		return;

	reply = clawt_window_request(
		self, "wait.list", clawt_build_payload("agent", agent, NULL));

	/*
	 * The request iterates the loop.  The page may have gone, or be
	 * another agent's by now, which has asked for its own.
	 */
	if (self->inspector_waits != list)
		return;

	gtk_list_box_remove_all(self->inspector_waits);

	root = clawt_ipc_reply_object(reply);
	waits = (root != NULL && json_object_has_member(root, "waits"))
	        ? json_object_get_array_member(root, "waits") : NULL;

	if (waits == NULL || json_array_get_length(waits) == 0) {
		GtkWidget *row = adw_action_row_new();

		clawt_gtk_set_row_text(row, "Nothing",
		                       "When this agent sets a wait with "
		                       "clawtilla_wait_until, it shows here until "
		                       "it ends.");
		gtk_list_box_append(self->inspector_waits, row);
		return;
	}

	for (i = 0; i < json_array_get_length(waits); i++) {
		JsonObject *wait = json_array_get_object_element(waits, i);
		GtkWidget *row = adw_action_row_new();
		GtkWidget *cancel = gtk_button_new_with_label("Cancel");
		g_autofree gchar *schedule = clawt_wait_schedule_label(
			clawt_json_int(wait, "last_check_at", 0),
			clawt_json_int(wait, "next_check_at", 0),
			clawt_json_int(wait, "expires_at", 0), now);
		g_autofree gchar *subtitle = NULL;
		const gchar *seen = clawt_json_string(wait, "last_result", NULL);

		subtitle = g_strdup_printf(
			"%s\n%s%s%s", clawt_json_string(wait, "condition", "?"),
			schedule, seen != NULL ? "\nLast check saw: " : "",
			seen != NULL ? seen : "");

		adw_preferences_row_set_use_markup(ADW_PREFERENCES_ROW(row), FALSE);
		adw_preferences_row_set_title(ADW_PREFERENCES_ROW(row),
		                              clawt_json_string(wait, "label", "?"));
		adw_action_row_set_subtitle(ADW_ACTION_ROW(row), subtitle);

		gtk_widget_set_valign(cancel, GTK_ALIGN_CENTER);
		gtk_widget_add_css_class(cancel, "flat");
		g_object_set_data_full(G_OBJECT(cancel), "clawt-wait",
		                       g_strdup(clawt_json_string(wait, "id", "")),
		                       g_free);
		g_signal_connect(cancel, "clicked", G_CALLBACK(on_wait_cancel), self);
		adw_action_row_add_suffix(ADW_ACTION_ROW(row), cancel);

		gtk_list_box_append(self->inspector_waits, row);
	}
}

/*
 * What this agent is waiting for: conditions clawtilla checks by code
 * on its behalf, each ending in one notice.  Shown because a wait is
 * work that is happening while nothing appears to be -- an agent that
 * looks idle and is in fact waiting on a deploy is not one somebody
 * should nudge.
 */
static void
build_waits(
	ClawtWindow *self
){
	GtkWidget *group = adw_preferences_group_new();
	GtkWidget *list = gtk_list_box_new();

	adw_preferences_group_set_title(ADW_PREFERENCES_GROUP(group),
	                                "Waiting for");
	adw_preferences_group_set_description(
		ADW_PREFERENCES_GROUP(group),
		"Conditions clawtilla checks for this agent, by code -- a pending "
		"wait costs nothing. The agent gets one notice when each holds or "
		"expires; cancelling one tells it.");

	gtk_list_box_set_selection_mode(GTK_LIST_BOX(list), GTK_SELECTION_NONE);
	gtk_widget_add_css_class(list, "boxed-list");
	adw_preferences_group_add(ADW_PREFERENCES_GROUP(group), list);

	if (self->inspector_waits != NULL)
		g_object_remove_weak_pointer(G_OBJECT(self->inspector_waits),
		                             (gpointer *)&self->inspector_waits);

	self->inspector_waits = GTK_LIST_BOX(list);
	g_object_add_weak_pointer(G_OBJECT(list),
	                          (gpointer *)&self->inspector_waits);

	gtk_box_append(self->inspector, group);
	clawt_gtk_refresh_waits(self);
}

/*
 * The agent's workspace files, each openable in $EDITOR.
 *
 * These are the files the agent reads as its system prompt, plus the
 * .mcp.json that decides which MCP servers it can call -- so this is
 * where an agent is actually configured, as opposed to merely wired up.
 */
static void
build_files(ClawtWindow *self)
{
    g_autoptr(JsonNode) reply = NULL;
    GtkWidget *group;
    JsonArray *files;
    guint i;

    if (clawt_gtk_inspector_agent(self) == NULL)
        return;

    reply = clawt_window_request(
        self, "agent.files",
        clawt_build_payload("agent", clawt_gtk_inspector_agent(self), NULL));

    if (reply == NULL)
        return;

    files = json_object_get_array_member(clawt_payload_of(reply), "files");

    group = adw_preferences_group_new();
    adw_preferences_group_set_title(ADW_PREFERENCES_GROUP(group), "Files");
    adw_preferences_group_set_description(
        ADW_PREFERENCES_GROUP(group),
        "Opened in $EDITOR. The ones marked \"prompt\" are read into every "
        "turn; .mcp.json is the list of MCP servers this agent may call, "
        "and clawtilla only ever rewrites its own entry in it.");

    for (i = 0; files != NULL && i < json_array_get_length(files); i++) {
        JsonObject *file = json_array_get_object_element(files, i);
        const gchar *name = clawt_json_string(file, "name", "?");
        const gchar *path = clawt_json_string(file, "path", "");
        GtkWidget *row = adw_action_row_new();
        GtkWidget *open;
        g_autofree gchar *subtitle = NULL;

        subtitle = json_object_get_boolean_member(file, "identity")
                   ? g_strdup_printf("prompt \xc2\xb7 %s",
                                     clawt_json_string(file, "title", ""))
                   : g_strdup(clawt_json_string(file, "title", ""));

        clawt_gtk_set_row_text(row, name, subtitle);
        gtk_widget_set_tooltip_text(row, path);

        /*
         * An explicit button rather than an activatable row: libadwaita
         * clears GtkListBoxRow:activatable on an AdwActionRow unless it
         * has an activatable-widget, so ::row-activated would never
         * fire and clicking would appear to do nothing.
         */
        open = gtk_button_new_from_icon_name("document-edit-symbolic");
        gtk_widget_set_valign(open, GTK_ALIGN_CENTER);
        gtk_widget_add_css_class(open, "flat");
        gtk_widget_set_tooltip_text(open, "Open in $EDITOR");
        g_object_set_data_full(G_OBJECT(open), "path", g_strdup(path),
                               g_free);
        g_object_set_data_full(G_OBJECT(open), "name", g_strdup(name),
                               g_free);
        g_signal_connect(open, "clicked", G_CALLBACK(on_open_file), self);
        adw_action_row_add_suffix(ADW_ACTION_ROW(row), open);

        adw_preferences_group_add(ADW_PREFERENCES_GROUP(group), row);
    }

    gtk_box_append(self->inspector, group);
}

/*
 * Rebuilding is the only way to apply anything cloud-init reads at first
 * boot -- the login, the desktop, the package list.  Those are fixed for
 * the life of the overlay, so changing them in the config and restarting
 * looks like it did nothing.
 */
static void
on_rebuild_confirmed(AdwAlertDialog *dialog, const gchar *response,
                     gpointer user_data)
{
    ClawtWindow *self = user_data;
    g_autoptr(JsonNode) reply = NULL;

    if (g_strcmp0(response, "rebuild") != 0)
        return;

    reply = clawt_window_request(
        self, "computer.rebuild",
        clawt_build_payload("agent",
                            asked_about(dialog), NULL));

    if (reply == NULL)
        return;

    clawt_window_toast(self, "Rebuilt. Its contents are gone, and "
                             "cloud-init runs again on the next start.");
    clawt_gtk_refresh_selected(self);
}

static void
on_rebuild_computer(GtkButton *button, gpointer user_data)
{
    ClawtWindow *self = user_data;
    AdwAlertDialog *ask;

    (void)button;

    ask = ADW_ALERT_DIALOG(adw_alert_dialog_new(
        "Rebuild this computer?",
        "Everything in it is destroyed and it is built again from the "
        "image.\n\n"
        "This is what applies settings cloud-init only reads at first "
        "boot -- the login, the desktop, the packages -- which are "
        "otherwise fixed for the life of the machine. It is also how to "
        "get one back that was deleted outside clawtilla.\n\n"
        "The agent has to be stopped."));

    adw_alert_dialog_add_response(ask, "cancel", "Cancel");
    adw_alert_dialog_add_response(ask, "rebuild", "Rebuild");
    adw_alert_dialog_set_response_appearance(ask, "rebuild",
                                             ADW_RESPONSE_DESTRUCTIVE);
    adw_alert_dialog_set_default_response(ask, "cancel");

    ask_about(ask, clawt_gtk_inspector_agent(self));
    g_signal_connect(ask, "response", G_CALLBACK(on_rebuild_confirmed), self);
    clawt_gtk_present_dialog(ADW_DIALOG(ask), GTK_WIDGET(self));
}

/* ── The profile picture ─────────────────────────────────────────── */

/*
 * The face picker changed: write whichever of agents.face and
 * agents.color is now different from what was saved, and only that --
 * picking a colour must not rewrite a face somebody set by hand in the
 * YAML a moment ago.  Saved at once, like the picture, rather than
 * waiting for the page's Save: a face is seen, and a choice that showed
 * in the preview but not the sidebar would look unsaved.
 */
static void
on_face_picked(ClawtGtkFacePicker *picker, gpointer user_data)
{
    ClawtWindow *self = user_data;
    const gchar *agent_id = g_object_get_data(G_OBJECT(picker), "agent-id");
    static const gchar *const keys[] = { "face", "color" };
    gboolean wrote = FALSE;
    guint i;

    if (agent_id == NULL)
        return;

    for (i = 0; i < G_N_ELEMENTS(keys); i++) {
        g_autofree gchar *data_key = g_strdup_printf("saved-%s", keys[i]);
        const gchar *saved = g_object_get_data(G_OBJECT(picker), data_key);
        const gchar *now = (i == 0) ? clawt_gtk_face_picker_get_face(picker)
                                    : clawt_gtk_face_picker_get_color(picker);
        g_autoptr(JsonNode) reply = NULL;

        if (g_strcmp0(saved != NULL ? saved : "", now) == 0)
            continue;

        reply = clawt_window_request(
            self, "agent.set",
            clawt_build_payload("agent", agent_id, "key", keys[i],
                                "value", now, NULL));
        if (reply == NULL)
            continue;

        g_object_set_data_full(G_OBJECT(picker), data_key, g_strdup(now),
                               g_free);
        wrote = TRUE;
    }

    /* the sidebar redraws from agent.list, which now carries the face */
    if (wrote)
        clawt_gtk_refresh_agents(self);
}


/*
 * Sends bytes, and only bytes, to agent.avatar_set.
 *
 * Not a path: the daemon writes them into the agent's own directory and
 * the extension it chooses comes from sniffing them, never from
 * anything this client claims. On success the cache clawt_gtk_avatar_texture()
 * keeps has to be told, or the sidebar and the transcript would go on
 * showing whatever they had -- an event with the same effect is on its
 * way from the daemon, but this window asked for the change and should
 * not wait for its own echo to draw it.
 */
static void
avatar_upload_bytes(ClawtWindow *self, const gchar *agent_id, GBytes *bytes)
{
    g_autoptr(JsonNode) reply = NULL;
    g_autofree gchar *encoded = NULL;
    gconstpointer data;
    gsize length = 0;

    data = g_bytes_get_data(bytes, &length);
    encoded = g_base64_encode(data, length);

    reply = clawt_window_request(
        self, "agent.avatar_set",
        clawt_build_payload("agent", agent_id, "data", encoded, NULL));

    if (reply == NULL)
        return;

    clawt_gtk_avatar_invalidate(self->client, agent_id);
    clawt_window_toast(self, "Profile picture updated.");
    clawt_gtk_refresh_selected(self);
    clawt_gtk_refresh_agents(self);
}

static void
on_avatar_file_chosen(GObject *source, GAsyncResult *result, gpointer user_data)
{
    ClawtWindow *self = user_data;
    g_autoptr(GFile) file = NULL;
    g_autoptr(GError) error = NULL;
    const gchar *agent_id = g_object_get_data(source, "agent-id");

    file = gtk_file_dialog_open_finish(GTK_FILE_DIALOG(source), result,
                                       &error);

    if (file == NULL) {
        /* Dismissing the dialog is not a failure worth a toast. */
        if (error != NULL &&
            !g_error_matches(error, GTK_DIALOG_ERROR, GTK_DIALOG_ERROR_DISMISSED))
            clawt_window_toast(self, error->message);

        g_object_unref(self);
        return;
    }

    if (g_object_get_data(source, "client") != self->client) {
        clawt_window_toast(self, "That agent is on another daemon, so its "
                                 "picture was not changed.");
        g_object_unref(self);
        return;
    }

    if (agent_id != NULL) {
        g_autofree gchar *contents = NULL;
        g_autoptr(GError) read_error = NULL;
        gsize length = 0;

        if (g_file_load_contents(file, NULL, &contents, &length, NULL,
                                 &read_error)) {
            g_autoptr(GBytes) bytes = g_bytes_new(contents, length);

            avatar_upload_bytes(self, agent_id, bytes);
        } else {
            clawt_window_toast(self, read_error->message);
        }
    }

    g_object_unref(self);
}

static void
on_avatar_choose_clicked(GtkButton *button, gpointer user_data)
{
    ClawtWindow *self = user_data;
    g_autoptr(GtkFileDialog) dialog = gtk_file_dialog_new();

    const gchar *agent = clawt_gtk_inspector_agent(self);

    (void)button;

    if (agent == NULL)
        return;

    /*
     * No filter set: the daemon sniffs the bytes and refuses anything
     * that is not png/jpeg/webp with a message this window turns into a
     * toast, which is a more honest answer than a filter guessing from
     * a name a file may not even have.
     */
    gtk_file_dialog_set_title(dialog, "Choose a profile picture");
    g_object_set_data_full(G_OBJECT(dialog), "agent-id",
                           g_strdup(agent), g_free);
    if (self->client != NULL)
        g_object_set_data_full(G_OBJECT(dialog), "client",
                               g_object_ref(self->client), g_object_unref);

    gtk_file_dialog_open(dialog, GTK_WINDOW(self), NULL,
                         on_avatar_file_chosen, g_object_ref(self));
}

/* One heap struct rather than object data on the window: two pastes in
 * flight at once (unlikely, but a double-click manages it) must not
 * clobber each other's agent id. */
typedef struct {
    ClawtWindow *window;
    ClawtClient *client;    /* the daemon @agent_id is on */
    gchar       *agent_id;
} AvatarPaste;

static void
avatar_paste_free(AvatarPaste *paste)
{
    g_object_unref(paste->window);
    g_clear_object(&paste->client);
    g_free(paste->agent_id);
    g_free(paste);
}

static void
on_avatar_texture_pasted(GObject *source, GAsyncResult *result, gpointer user_data)
{
    AvatarPaste *paste = user_data;
    g_autoptr(GdkTexture) texture = NULL;
    g_autoptr(GBytes) png = NULL;
    g_autoptr(GError) error = NULL;

    texture = gdk_clipboard_read_texture_finish(GDK_CLIPBOARD(source), result,
                                                &error);

    if (paste->window->client != paste->client) {
        clawt_window_toast(paste->window,
                           "That agent is on another daemon, so its picture "
                           "was not changed.");
    } else if (texture != NULL) {
        /*
         * PNG, because a pasted screenshot is a texture with no file
         * behind it, and clawt_avatar_sniff_mime_type() reads png, jpeg
         * and webp -- the composer's own paste path made the same
         * choice for the same reason.
         */
        png = gdk_texture_save_to_png_bytes(texture);
        avatar_upload_bytes(paste->window, paste->agent_id, png);
    } else if (error != NULL &&
              !g_error_matches(error, G_IO_ERROR, G_IO_ERROR_CANCELLED)) {
        clawt_window_toast(paste->window, error->message);
    }

    avatar_paste_free(paste);
}

static void
on_avatar_paste_clicked(GtkButton *button, gpointer user_data)
{
    ClawtWindow *self = user_data;
    GdkClipboard *clipboard = gtk_widget_get_clipboard(GTK_WIDGET(self));
    GdkContentFormats *formats = gdk_clipboard_get_formats(clipboard);
    const gchar *agent = clawt_gtk_inspector_agent(self);
    AvatarPaste *paste;

    (void)button;

    if (agent == NULL)
        return;

    if (!gdk_content_formats_contain_gtype(formats, GDK_TYPE_TEXTURE)) {
        clawt_window_toast(self, "the clipboard does not hold an image");
        return;
    }

    paste = g_new0(AvatarPaste, 1);
    paste->window = g_object_ref(self);
    paste->agent_id = g_strdup(agent);
    g_set_object(&paste->client, self->client);

    gdk_clipboard_read_texture_async(clipboard, NULL, on_avatar_texture_pasted,
                                     paste);
}

static gboolean
on_avatar_drop(GtkDropTarget *target, const GValue *value, gdouble x,
              gdouble y, gpointer user_data)
{
    ClawtWindow *self = user_data;
    GdkFileList *list;
    GSList *files;
    GFile *file;
    g_autofree gchar *agent = g_strdup(clawt_gtk_inspector_agent(self));
    g_autofree gchar *contents = NULL;
    g_autoptr(GError) error = NULL;
    gsize length = 0;

    (void)target;
    (void)x;
    (void)y;

    if (agent == NULL || !G_VALUE_HOLDS(value, GDK_TYPE_FILE_LIST))
        return FALSE;

    list = g_value_get_boxed(value);
    files = gdk_file_list_get_files(list);

    if (files == NULL)
        return FALSE;

    file = files->data;

    if (g_file_load_contents(file, NULL, &contents, &length, NULL, &error)) {
        g_autoptr(GBytes) bytes = g_bytes_new(contents, length);

        avatar_upload_bytes(self, agent, bytes);
    } else {
        clawt_window_toast(self, error->message);
    }

    g_slist_free(files);
    return TRUE;
}

static void
on_avatar_clear_clicked(GtkButton *button, gpointer user_data)
{
    ClawtWindow *self = user_data;
    g_autofree gchar *agent = g_strdup(clawt_gtk_inspector_agent(self));
    g_autoptr(JsonNode) reply = NULL;

    (void)button;

    if (agent == NULL)
        return;

    reply = clawt_window_request(
        self, "agent.avatar_clear",
        clawt_build_payload("agent", agent, NULL));

    if (reply == NULL)
        return;

    clawt_gtk_avatar_invalidate(self->client, agent);
    clawt_gtk_refresh_selected(self);
    clawt_gtk_refresh_agents(self);
}

/*
 * The face, and the three ways to change it.
 *
 * A dedicated group rather than a row among "Settings": a picture is not
 * a config value typed into an entry, it is dropped, pasted or chosen,
 * and the face itself is the preview -- there is nothing else worth
 * showing beside it.
 */
static void
build_avatar_group(ClawtWindow *self, JsonObject *agent)
{
    GtkWidget *group;
    GtkWidget *row;
    GtkWidget *avatar;
    GtkWidget *box;
    GtkWidget *choose;
    GtkWidget *paste;
    GtkWidget *clear;
    GtkDropTarget *drop;
    const gchar *agent_id = clawt_json_string(agent, "id", "");
    const gchar *name = clawt_json_string(agent, "name", agent_id);
    const gchar *configured = clawt_json_string(agent, "avatar", "");
    gboolean has_avatar = clawt_json_boolean(agent, "has_avatar", FALSE);

    group = adw_preferences_group_new();
    adw_preferences_group_set_title(ADW_PREFERENCES_GROUP(group), "Face");
    clawt_gtk_group_set_description(group,
        has_avatar
            ? ((configured != NULL && *configured != '\0')
                   ? "A picture from agents.avatar is shown in place of "
                     "the face below. Remove it to show the face again."
                   : "A picture (profile-picture.png, .jpg, .jpeg or "
                     ".webp in the agent's own directory) is shown in "
                     "place of the face below. Remove it to show the face "
                     "again.")
            : "A generated face that blinks and watches the pointer. "
              "Pick a shape and a colour, or drop, choose or paste a "
              "picture to use instead.");

    /*
     * The picker, in a row of its own: a preview that watches the
     * pointer, every shape, the colours.  Chosen values are what
     * agents.face and agents.color hold, so "automatic" shows as
     * selected when neither is set.
     */
    {
        GtkWidget *holder = adw_preferences_row_new();
        GtkWidget *picker = clawt_gtk_face_picker_new(
            agent_id, clawt_json_string(agent, "face_configured", NULL),
            clawt_json_string(agent, "color", NULL));

        gtk_widget_set_margin_top(picker, 12);
        gtk_widget_set_margin_bottom(picker, 12);
        gtk_widget_set_margin_start(picker, 12);
        gtk_widget_set_margin_end(picker, 12);
        gtk_list_box_row_set_activatable(GTK_LIST_BOX_ROW(holder), FALSE);
        gtk_list_box_row_set_child(GTK_LIST_BOX_ROW(holder), picker);

        g_object_set_data_full(G_OBJECT(picker), "agent-id",
                               g_strdup(agent_id), g_free);
        g_object_set_data_full(
            G_OBJECT(picker), "saved-face",
            g_strdup(clawt_gtk_face_picker_get_face(
                CLAWT_GTK_FACE_PICKER(picker))), g_free);
        g_object_set_data_full(
            G_OBJECT(picker), "saved-color",
            g_strdup(clawt_gtk_face_picker_get_color(
                CLAWT_GTK_FACE_PICKER(picker))), g_free);
        g_signal_connect(picker, "changed", G_CALLBACK(on_face_picked), self);
        adw_preferences_group_add(ADW_PREFERENCES_GROUP(group), holder);
    }

    row = adw_action_row_new();
    clawt_gtk_set_row_text(row, "Picture",
                          "PNG, JPEG or WebP -- the file's own bytes decide, "
                          "not its name.");

    avatar = clawt_gtk_build_avatar(
        self->client, name, agent_id, has_avatar,
        clawt_json_string(agent, "color", NULL), 64);
    gtk_widget_set_valign(avatar, GTK_ALIGN_CENTER);
    adw_action_row_add_prefix(ADW_ACTION_ROW(row), avatar);

    drop = gtk_drop_target_new(GDK_TYPE_FILE_LIST, GDK_ACTION_COPY);
    g_signal_connect(drop, "drop", G_CALLBACK(on_avatar_drop), self);
    gtk_widget_add_controller(avatar, GTK_EVENT_CONTROLLER(drop));

    box = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);
    gtk_widget_set_valign(box, GTK_ALIGN_CENTER);

    choose = gtk_button_new_from_icon_name("document-open-symbolic");
    gtk_widget_set_tooltip_text(choose, "Choose an image file");
    gtk_widget_add_css_class(choose, "flat");
    g_signal_connect(choose, "clicked", G_CALLBACK(on_avatar_choose_clicked),
                     self);
    gtk_box_append(GTK_BOX(box), choose);

    paste = gtk_button_new_from_icon_name("edit-paste-symbolic");
    gtk_widget_set_tooltip_text(paste, "Paste an image from the clipboard");
    gtk_widget_add_css_class(paste, "flat");
    g_signal_connect(paste, "clicked", G_CALLBACK(on_avatar_paste_clicked),
                     self);
    gtk_box_append(GTK_BOX(box), paste);

    clear = gtk_button_new_from_icon_name("edit-clear-symbolic");
    gtk_widget_set_tooltip_text(clear, "Remove the picture");
    gtk_widget_add_css_class(clear, "flat");
    gtk_widget_set_sensitive(clear, has_avatar);
    g_signal_connect(clear, "clicked", G_CALLBACK(on_avatar_clear_clicked),
                     self);
    gtk_box_append(GTK_BOX(box), clear);

    adw_action_row_add_suffix(ADW_ACTION_ROW(row), box);
    adw_preferences_group_add(ADW_PREFERENCES_GROUP(group), row);

    gtk_box_append(self->inspector, group);
}

/*
 * What has been changed on the page and not saved, when it is @agent's
 * that is about to be drawn again.  Another agent's page keeps nothing.
 */
static void
keep_edits(ClawtWindow *self, const gchar *agent)
{
    InspectorPage *page = self->inspector_page;
    InspectorEdits *edits;

    g_clear_pointer(&self->inspector_edits, edits_free);

    if (page == NULL || g_strcmp0(page->agent, agent) != 0)
        return;

    edits = g_new0(InspectorEdits, 1);
    edits->rows = g_hash_table_new_full(g_str_hash, g_str_equal, g_free,
                                        g_free);
    self->inspector_edits = edits;
    page_rows(self, keep_row, self);

    if (self->fallbacks_row != NULL && self->fallback_entries != NULL &&
        page->fallbacks != NULL) {
        g_autoptr(GPtrArray) list = fallback_editor_read(self);
        g_autofree gchar *now = clawt_model_fallback_list_to_string(list);

        if (g_strcmp0(now, page->fallbacks) != 0)
            edits->fallbacks = g_steal_pointer(&list);
    }
}

gboolean
clawt_gtk_inspector_is_edited(ClawtWindow *self)
{
    gboolean edited;

    if (self->inspector_page == NULL)
        return FALSE;

    /* read off the rows as a redraw would, then dropped again */
    keep_edits(self, self->inspector_page->agent);
    edited = self->inspector_edits != NULL &&
             (g_hash_table_size(self->inspector_edits->rows) > 0 ||
              self->inspector_edits->fallbacks != NULL);
    g_clear_pointer(&self->inspector_edits, edits_free);

    return edited;
}

/* Empties the page, and with it whose page it was. */
static void
inspector_empty(ClawtWindow *self)
{
    g_clear_pointer(&self->inspector_page, clawt_gtk_inspector_page_unref);
    g_ptr_array_set_size(self->schema_rows, 0);
    self->mount_source_row = NULL;
    self->mount_target_row = NULL;
    self->mount_mode_row = NULL;
    self->mount_relabel_row = NULL;

    if (self->inspector != NULL)
        clawt_gtk_clear_box(self->inspector);
}

/* The page is nobody's: an agent that went, or a daemon left behind. */
void
clawt_gtk_inspector_forget(ClawtWindow *self)
{
    inspector_empty(self);
    g_clear_pointer(&self->inspector_edits, edits_free);
}

/*
 * For a daemon left behind, and only there.  Each row in the queue names
 * its own agent, so a room opened, or another agent, changes nothing about
 * it: emptied with the page, the second of two quick flips was lost and
 * nothing said so (VENTURE #1034).
 */
void
clawt_gtk_inspector_forget_switches(ClawtWindow *self)
{
    g_ptr_array_set_size(integration_queue(self), 0);
}

/*
 * The page of the agent on screen is drawn again for every change to the
 * fleet, by anybody.  Emptying it takes the scroller to the top, and the
 * focus its rows had goes to one further up, which the scroller follows:
 * either way somebody reading the bottom of the page lost their place each
 * time the configuration was read again.  So the page keeps its height
 * while it is being drawn, and the scroller stops following the focus.
 * Another agent's page starts at its top.
 */
static void
hold_scroll(ClawtWindow *self, gboolean same_agent)
{
    GtkWidget *view = gtk_widget_get_ancestor(GTK_WIDGET(self->inspector),
                                              GTK_TYPE_VIEWPORT);

    if (view == NULL)
        return;

    if (!same_agent) {
        gtk_adjustment_set_value(
            gtk_scrollable_get_vadjustment(GTK_SCROLLABLE(view)), 0.0);
        return;
    }

    gtk_viewport_set_scroll_to_focus(GTK_VIEWPORT(view), FALSE);
    gtk_widget_set_size_request(GTK_WIDGET(self->inspector), -1,
                                gtk_widget_get_height(
                                    GTK_WIDGET(self->inspector)));
}

static void
release_scroll(ClawtWindow *self)
{
    GtkWidget *view = gtk_widget_get_ancestor(GTK_WIDGET(self->inspector),
                                              GTK_TYPE_VIEWPORT);

    gtk_widget_set_size_request(GTK_WIDGET(self->inspector), -1, -1);

    if (view != NULL)
        gtk_viewport_set_scroll_to_focus(GTK_VIEWPORT(view), TRUE);
}

void
clawt_gtk_build_inspector(ClawtWindow *self, JsonObject *agent, JsonObject *payload)
{
    static const gchar *const restarts[] = { "never", "on-failure",
                                             "always", NULL };
    GtkWidget *group;
    GtkWidget *actions;
    GtkWidget *save;
    GtkWidget *danger;
    GtkWidget *delete_button;
    const gchar *state = clawt_json_string(agent, "state", "stopped");
    const gchar *caps = clawt_json_string(agent, "caps", "");
    gboolean is_shadow = g_strcmp0(state, "shadow") == 0;
    gboolean confine_tools = clawt_json_boolean(agent, "confine_tools", FALSE);
    gboolean confined = g_strcmp0(clawt_json_string(agent, "confine", "none"),
                                  "bwrap") == 0;
    guint network_index = CLAWT_RUNTIME_NETWORK_OPEN;
    g_autoptr(InspectorPage) page =
        page_new(clawt_json_string(agent, "id", NULL));

    hold_scroll(self, g_strcmp0(page->agent,
                                clawt_gtk_inspector_agent(self)) == 0);
    keep_edits(self, page->agent);

    /* the old page's rows go below; a save still running holds its own */
    inspector_empty(self);
    self->inspector_page = page_ref(page);

    clawt_gtk_board_agent_reset(self);
    g_clear_pointer(&self->inspector_models.catalog, json_node_unref);

    /*
     * The image chooser is rebuilt with the inspector, so its catalogue
     * and its widget pointers are cleared together -- a stale row
     * pointer here is one the save handler would write through after
     * the widget had been destroyed.
     */
    g_clear_pointer(&self->inspector_image.catalog, json_node_unref);
    self->inspector_image.row = NULL;
    self->inspector_image.entry = NULL;

    /* ── What it is, and what it is doing ── */
    group = adw_preferences_group_new();
    adw_preferences_group_set_title(ADW_PREFERENCES_GROUP(group), "Agent");

    adw_preferences_group_add(ADW_PREFERENCES_GROUP(group),
                              info_row("Id", clawt_json_string(agent, "id",
                                                               "?")));
    adw_preferences_group_add(ADW_PREFERENCES_GROUP(group),
                              info_row("State", state));

    /*
     * Always built and hidden while the agent is on its own backend, so
     * the sidebar's refresh can show it in place when agent.failover
     * arrives -- rebuilding the page would throw away an edit somebody
     * was in the middle of.
     */
    {
        GtkWidget *row = adw_action_row_new();

        adw_action_row_set_subtitle_lines(ADW_ACTION_ROW(row), 0);
        gtk_widget_add_css_class(row, "warning");
        gtk_widget_add_css_class(row, "clawt-failover");
        adw_preferences_group_add(ADW_PREFERENCES_GROUP(group), row);
        set_weak(&self->failover_row, row);
        clawt_gtk_inspector_sync_failover(self, agent);
    }

    if (clawt_json_string(agent, "detail", NULL) != NULL)
        adw_preferences_group_add(
            ADW_PREFERENCES_GROUP(group),
            info_row("Why", clawt_json_string(agent, "detail", NULL)));

    adw_preferences_group_add(ADW_PREFERENCES_GROUP(group),
                              info_row("Can do", caps));

    /*
     * What the persona costs, and -- only when it is worth saying --
     * which files account for it.
     *
     * An agent whose identity files outgrow a single command-line
     * argument cannot start a fresh session on a backend that passes the
     * system prompt as one, and the kernel's refusal names neither the
     * files nor the limit.  It is silent right up to the cliff, so the
     * number belongs somewhere a person looks *before* anything fails.
     *
     * The warning row is drawn only past the threshold.  A byte count is
     * shown always, because a size somebody can watch is the whole point
     * and a row that appears only in trouble teaches nobody what normal
     * looks like.
     */
    if (json_object_has_member(payload, "identity")) {
        JsonObject *identity =
            json_object_get_object_member(payload, "identity");
        gint64 bytes = clawt_json_int(identity, "bytes", 0);
        gint64 limit = clawt_json_int(identity, "limit", 0);
        const gchar *verdict = clawt_json_string(identity, "verdict", NULL);

        if (bytes > 0) {
            g_autofree gchar *text = g_strdup_printf(
                "%" G_GINT64_FORMAT " bytes of %" G_GINT64_FORMAT,
                bytes, limit);

            adw_preferences_group_add(ADW_PREFERENCES_GROUP(group),
                                      info_row("Identity", text));
        }

        if (verdict != NULL) {
            GtkWidget *row = info_row("Too large", verdict);

            /*
             * Wrapped rather than ellipsised: the sentence names the
             * files to shorten, and a subtitle cut at the width of the
             * pane would hide exactly the half somebody needs.
             */
            adw_action_row_set_subtitle_lines(ADW_ACTION_ROW(row), 0);
            gtk_widget_add_css_class(row, (bytes >= limit) ? "error"
                                                           : "warning");
            gtk_widget_add_css_class(row, "clawt-identity-size");
            adw_preferences_group_add(ADW_PREFERENCES_GROUP(group), row);
        }
    }

    gtk_box_append(self->inspector, group);
    clawt_gtk_board_mount_agent(self);

    build_avatar_group(self, agent);

    /* ── Editable ── */
    group = adw_preferences_group_new();
    adw_preferences_group_set_title(ADW_PREFERENCES_GROUP(group), "Settings");
    adw_preferences_group_set_description(
        ADW_PREFERENCES_GROUP(group),
        "The model and the computer take effect when the agent next "
        "starts.");

    self->name_row = entry_row("Name", clawt_json_string(agent, "name", ""));
    adw_preferences_group_add(ADW_PREFERENCES_GROUP(group), self->name_row);

    self->description_row = entry_row(
        "Description", clawt_json_string(agent, "description", ""));
    adw_preferences_group_add(ADW_PREFERENCES_GROUP(group),
                              self->description_row);

    /*
     * Which skills this agent is assigned, on top of its team's and the
     * fleet's.
     *
     * Names, comma-separated, exactly as the web client's generic field
     * takes them -- the daemon dispatches on the schema type, so both
     * clients write a YAML sequence rather than a scalar. A name that
     * matches nothing is a warning on the Skills page rather than a
     * refusal here: a fleet is edited by hand and half-built states are
     * ordinary.
     */
    self->skills_row = entry_row(
        "Skills",
        (payload != NULL && json_object_has_member(payload, "settings"))
            ? clawt_json_string(
                  json_object_get_object_member(payload, "settings"),
                  "skills", "")
            : "");
    adw_preferences_group_add(ADW_PREFERENCES_GROUP(group),
                              self->skills_row);

    /*
     * What the agent may do without asking. A list of MATCH=MODE in one
     * line, as the web client's generic field takes it: the daemon
     * refuses a rule it cannot parse where it arrives, naming the mode it
     * expected, so the line cannot quietly mean less than it says.
     */
    self->policy_row = entry_row(
        "Action rules",
        (payload != NULL && json_object_has_member(payload, "settings"))
            ? clawt_json_string(
                  json_object_get_object_member(payload, "settings"),
                  "policy.rules", "")
            : "");
    clawt_gtk_set_row_hint(self->policy_row,
        "e.g. exec=ask, delete=deny, clawtilla_create_*=hand_back. First match "
        "wins; unmatched calls run.");
    adw_preferences_group_add(ADW_PREFERENCES_GROUP(group), self->policy_row);

    clawt_gtk_model_chooser_build(&self->inspector_models, self, group,
                                  clawt_json_string(agent, "provider", NULL),
                                  clawt_json_string(agent, "model", NULL));

    /*
     * From libclawt's list (0.51.3), with "the model's default" first:
     * the old row showed "medium" for an agent that had none and wrote
     * it back on every save.
     */
    self->effort_row = clawt_gtk_effort_row_new(
        clawt_json_string(agent, "effort", NULL));
    adw_preferences_group_add(ADW_PREFERENCES_GROUP(group), self->effort_row);

    /* Who checks this agent's work: fixed choices, then the fleet. */
    {
        g_autoptr(JsonNode) listed = clawt_window_request(self, "agent.list",
                                                          NULL);
        JsonObject *root = (listed != NULL) ? clawt_payload_of(listed) : NULL;
        JsonArray *agents = (root != NULL &&
                             json_object_has_member(root, "agents"))
            ? json_object_get_array_member(root, "agents") : NULL;
        g_autoptr(GStrvBuilder) ids = g_strv_builder_new();
        g_auto(GStrv) agent_ids = NULL;
        guint a;

        for (a = 0; agents != NULL && a < json_array_get_length(agents); a++)
            g_strv_builder_add(ids, clawt_json_string(
                json_array_get_object_element(agents, a), "id", ""));
        agent_ids = g_strv_builder_end(ids);

        self->review_by_row = clawt_gtk_review_by_row_new(
            (const gchar *const *)agent_ids, FALSE,
            (payload != NULL && json_object_has_member(payload, "settings"))
                ? clawt_json_string(
                      json_object_get_object_member(payload, "settings"),
                      "review_by", "")
                : "");
        adw_preferences_group_add(ADW_PREFERENCES_GROUP(group),
                                  self->review_by_row);
    }

    /* An acp agent's program, in libclawt's words (model.command). */
    self->acp_command_row = entry_row(
        clawt_model_catalog_acp_command_label(),
        (payload != NULL && json_object_has_member(payload, "settings"))
            ? clawt_json_string(
                  json_object_get_object_member(payload, "settings"),
                  "model.command", "")
            : "");
    clawt_gtk_set_row_hint(self->acp_command_row,
                           clawt_model_catalog_acp_command_hint());
    adw_preferences_group_add(ADW_PREFERENCES_GROUP(group),
                              self->acp_command_row);

    self->refused_drafts_row = refused_drafts_row_new(
        (payload != NULL && json_object_has_member(payload, "settings"))
            ? clawt_json_string(
                  json_object_get_object_member(payload, "settings"),
                  "model.refused_drafts", NULL)
            : NULL,
        clawt_json_string(agent, "provider", NULL));
    adw_preferences_group_add(ADW_PREFERENCES_GROUP(group),
                              self->refused_drafts_row);

    self->account_row = account_row_build(
        self,
        (payload != NULL && json_object_has_member(payload, "settings"))
            ? clawt_json_string(json_object_get_object_member(payload, "settings"),
                                "model.account", NULL)
            : NULL);
    adw_preferences_group_add(ADW_PREFERENCES_GROUP(group), self->account_row);

    page->provider = g_strdup(clawt_json_string(agent, "provider", NULL));
    page->account = g_strdup(
        (payload != NULL && json_object_has_member(payload, "settings"))
            ? clawt_json_string(json_object_get_object_member(payload, "settings"),
                                "model.account", "")
            : "");
    page->model = g_strdup(
        (payload != NULL && json_object_has_member(payload, "settings"))
            ? clawt_json_string(json_object_get_object_member(payload, "settings"),
                                "model.model", NULL)
            : NULL);

    build_fallbacks(self,
                    group,
                    (payload != NULL && json_object_has_member(payload, "settings"))
                        ? json_object_get_object_member(payload, "settings")
                        : NULL);

    {
        const gchar *use = (payload != NULL && json_object_has_member(payload, "settings"))
            ? clawt_json_string(json_object_get_object_member(payload, "settings"),
                                "computer.use", NULL)
            : NULL;

        self->use_row = use_row_build(self, use);
        adw_preferences_group_add(ADW_PREFERENCES_GROUP(group), self->use_row);

        self->computer_row = combo_row("Computer", clawt_gtk_computer_type_nicks(),
                                       clawt_json_string(agent, "computer",
                                                         "none"));
        adw_preferences_group_add(ADW_PREFERENCES_GROUP(group),
                                  self->computer_row);

        /* Shown, so the machine's type is visible; edited under computers:. */
        if (use != NULL && *use != '\0') {
            gtk_widget_set_sensitive(self->computer_row, FALSE);
            clawt_gtk_set_row_hint(self->computer_row,
                "Set by the shared computer. Choose \"Its own machine\" above "
                "to give this agent one of its own.");
        }
    }

    /*
     * Confining the agent's own tools to this computer (VENTURE #431).
     * Beside the computer it confines them to.  The label, the help and
     * the reason it cannot be turned on all come from the library and
     * the daemon, so the three clients say the same thing.  Off with a
     * refusal: greyed, the reason under it.  On with one (the agent is a
     * shadow because of it): left live, so it can be turned off.
     */
    {
        const gchar *refusal = clawt_json_string(agent,
                                                 "confine_tools_refusal",
                                                 NULL);

        self->confine_tools_row = switch_row(clawt_agent_confine_tools_label(),
                                             clawt_agent_confine_tools_explanation(),
                                             confine_tools);
        adw_action_row_set_subtitle_lines(
            ADW_ACTION_ROW(self->confine_tools_row), 0);
        adw_preferences_group_add(ADW_PREFERENCES_GROUP(group),
                                  self->confine_tools_row);

        if (refusal != NULL) {
            GtkWidget *row = info_row(confine_tools
                                          ? "Disabled because of this"
                                          : "Cannot be confined here",
                                      refusal);

            if (!confine_tools)
                gtk_widget_set_sensitive(self->confine_tools_row, FALSE);
            adw_action_row_set_subtitle_lines(ADW_ACTION_ROW(row), 0);
            gtk_widget_add_css_class(row, "warning");
            adw_preferences_group_add(ADW_PREFERENCES_GROUP(group), row);
        }
    }

    /*
     * The image, for a container agent.  Built only when there is one:
     * an agent that is not a container has nothing to show, and the
     * inspector is rebuilt whenever the selection changes, so switching
     * the computer type and saving brings the row in on the next
     * refresh.
     */
    g_free(self->inspector_computer);
    self->inspector_computer =
        g_strdup(clawt_json_string(agent, "computer", "none"));

    /* On a shared machine these are the machine's: not drawn, not saved. */
    if (*use_row_value(self) == '\0' &&
        clawt_computer_type_takes_image(
            clawt_gtk_computer_type_from_nick(self->inspector_computer)))
        clawt_gtk_image_chooser_build(&self->inspector_image, self, group,
                                      clawt_json_string(agent, "image", NULL));
    else
        self->inspector_image.row = NULL;

    /*
     * CPU and memory, in the same group as the image.  A shared machine
     * does not draw them: those keys belong to the machine.
     */
    if (*use_row_value(self) == '\0')
        container_limit_rows(self, group, agent);
    else {
        self->container_cpus_row = NULL;
        self->container_cpu_weight_row = NULL;
        self->container_cpuset_row = NULL;
        self->container_pids_row = NULL;
        self->container_memory_row = NULL;
        self->container_swap_row = NULL;
    }

    /*
     * The VM's disk, size and address.  Only shown for a VM: no other
     * backend reads these, and a row that quietly does nothing is worse
     * than no row.
     */
    self->inspector_disk.row = NULL;
    self->vm_cpus_row = NULL;
    self->vm_memory_row = NULL;
    self->vm_disk_row = NULL;
    self->vm_resolution_row = NULL;
    self->vm_ssh_host_row = NULL;
    self->vm_desktop_row = NULL;
    self->vm_desktop_input_row = NULL;

    if (*use_row_value(self) == '\0' && g_strcmp0(self->inspector_computer, "vm") == 0) {
        clawt_gtk_disk_chooser_build(&self->inspector_disk, self, group,
                                     clawt_json_string(agent, "vm_image", NULL));

        self->vm_cpus_row = entry_row(
            "Cores", clawt_json_string(agent, "vm_cpus", ""));
        adw_preferences_group_add(ADW_PREFERENCES_GROUP(group),
                                  self->vm_cpus_row);

        self->vm_memory_row = entry_row(
            "Memory (MB)", clawt_json_string(agent, "vm_memory_mb", ""));
        adw_preferences_group_add(ADW_PREFERENCES_GROUP(group),
                                  self->vm_memory_row);

        self->vm_disk_row = entry_row(
            "Disk (GB)", clawt_json_string(agent, "vm_disk_gb", ""));
        adw_preferences_group_add(ADW_PREFERENCES_GROUP(group),
                                  self->vm_disk_row);

        /*
         * Beside the other things the machine is made of, because that is
         * what it is -- and unlike almost everything else about a VM it
         * is not baked into the cloud-init seed, so it applies at the
         * guest's next boot rather than needing the machine rebuilt.
         */
        self->vm_resolution_row = resolution_row(
            clawt_json_string(agent, "vm_resolution", "1280x800"));
        adw_preferences_group_add(ADW_PREFERENCES_GROUP(group),
                                  self->vm_resolution_row);

        /*
         * A cloud image has no desktop at all, so this installs one --
         * GNOME, GDM and an autologin -- on the guest's first boot. It
         * takes a while and it wants the memory and disk above.
         */
        self->vm_desktop_row = switch_row(
            "Desktop in the VM",
            "Installs GNOME and logs it in, then lets this agent see it. "
            "Built on first boot, so give it time.",
            json_object_has_member(agent, "desktop_enabled")
                ? json_object_get_boolean_member(agent, "desktop_enabled")
                : FALSE);
        adw_preferences_group_add(ADW_PREFERENCES_GROUP(group),
                                  self->vm_desktop_row);

        /*
         * Separate from seeing it, and off by default.  An agent that can
         * screenshot but not click is a genuinely useful amount of access
         * and a much smaller grant.
         */
        self->vm_desktop_input_row = switch_row(
            "Let it click and type",
            "Without this the agent can take screenshots and list windows "
            "but cannot act.",
            json_object_has_member(agent, "desktop_input")
                ? json_object_get_boolean_member(agent, "desktop_input")
                : FALSE);
        adw_preferences_group_add(ADW_PREFERENCES_GROUP(group),
                                  self->vm_desktop_input_row);

        /*
         * Left empty, clawtilla forwards a port to the guest itself.  It
         * is here for the VM that lives somewhere clawtilla did not put
         * it.
         */
        self->vm_ssh_host_row = entry_row(
            "SSH address (optional)",
            clawt_json_string(agent, "vm_ssh_host", ""));
        adw_preferences_group_add(ADW_PREFERENCES_GROUP(group),
                                  self->vm_ssh_host_row);
    }

    /*
     * A virtual display's server and size (0.51.0), as drop-downs: the
     * backend from its enumeration, the size from libclawt's list.  The
     * web and lrg clients draw these from the schema; GTK had no row.
     */
    self->display_backend_row = NULL;
    self->display_resolution_row = NULL;

    if (g_strcmp0(self->inspector_computer, "display") == 0) {
        JsonObject *settings =
            (payload != NULL && json_object_has_member(payload, "settings"))
                ? json_object_get_object_member(payload, "settings") : NULL;
        GEnumClass *klass = g_type_class_ref(CLAWT_TYPE_DISPLAY_BACKEND);
        g_autoptr(GPtrArray) nicks = g_ptr_array_new();
        guint b;

        for (b = 0; b < klass->n_values; b++)
            g_ptr_array_add(nicks, (gpointer)klass->values[b].value_nick);
        g_ptr_array_add(nicks, NULL);

        self->display_backend_row = clawt_gtk_value_row_new(
            "Display server", (const gchar *const *)nicks->pdata, NULL,
            settings != NULL ? clawt_json_string(
                                   settings, "computer.display.backend",
                                   "auto")
                             : "auto");
        g_type_class_unref(klass);
        clawt_gtk_set_row_hint(self->display_backend_row,
                               "auto takes gowl, then Xvnc, then Xvfb");
        adw_preferences_group_add(ADW_PREFERENCES_GROUP(group),
                                  self->display_backend_row);

        self->display_resolution_row = clawt_gtk_resolution_row_new(
            settings != NULL ? clawt_json_string(
                                   settings, "computer.display.resolution",
                                   "1280x800")
                             : "1280x800");
        adw_preferences_group_add(ADW_PREFERENCES_GROUP(group),
                                  self->display_resolution_row);
    }

    /*
     * When the machine starts, the podman limits and the wake command.
     * Each is drawn from the member the daemon reports for it, and the
     * daemon reports one only for the types that read it -- so a row is
     * never offered for a setting nothing would read.  Not on a shared
     * machine: those keys are the machine's.
     */
    self->computer_start_row = NULL;
    self->ssh_wake_row = NULL;

    if (*use_row_value(self) == '\0' &&
        json_object_has_member(agent, "computer_start")) {
        self->computer_start_row = computer_start_row_build(
            clawt_json_string(agent, "computer_start", NULL));
        adw_preferences_group_add(ADW_PREFERENCES_GROUP(group),
                                  self->computer_start_row);
    }

    if (*use_row_value(self) == '\0' &&
        json_object_has_member(agent, "ssh_wake_command")) {
        GtkWidget *note;

        self->ssh_wake_row = hinted_entry_row(
            "Wake command",
            clawt_json_string(agent, "ssh_wake_command", ""),
            "e.g. wakeonlan aa:bb:cc:dd:ee:ff -- empty for none");
        adw_preferences_group_add(ADW_PREFERENCES_GROUP(group),
                                  self->ssh_wake_row);

        note = info_row("Waking the machine",
            "Run when the machine does not answer, to wake it -- e.g. "
            "wakeonlan aa:bb:cc:dd:ee:ff. A program and its arguments, not "
            "a shell line; it gets up to 2 minutes and runs once however "
            "many commands are waiting.");
        adw_action_row_set_subtitle_lines(ADW_ACTION_ROW(note), 0);
        adw_preferences_group_add(ADW_PREFERENCES_GROUP(group), note);
    }

    self->restart_row = combo_row("Restart", restarts,
                                  clawt_json_string(agent, "restart",
                                                    "on-failure"));
    adw_preferences_group_add(ADW_PREFERENCES_GROUP(group),
                              self->restart_row);

    self->autostart_row = switch_row(
        "Start with the daemon", NULL,
        json_object_has_member(agent, "autostart")
            ? json_object_get_boolean_member(agent, "autostart") : TRUE);
    adw_preferences_group_add(ADW_PREFERENCES_GROUP(group),
                              self->autostart_row);

    /*
     * Whether the agent's own tools are sandboxed.  The label and the
     * sentence under it come from the library, so all three clients say
     * the same thing; the warning row under it appears only when the
     * daemon cannot give what is asked -- no bubblewrap, or an embedded
     * runtime -- and says the agent is a shadow because of it, which is
     * otherwise a state with its reason somewhere else on the page.
     */
    {
        const gchar *notice;

        self->confine_row = switch_row(clawt_agent_confine_label(),
                                       clawt_agent_confine_explanation(),
                                       confined);
        adw_action_row_set_subtitle_lines(ADW_ACTION_ROW(self->confine_row),
                                          0);
        adw_preferences_group_add(ADW_PREFERENCES_GROUP(group),
                                  self->confine_row);

        notice = clawt_agent_confine_notice(
            clawt_json_string(agent, "confine", "none"),
            clawt_json_string(agent, "runtime_type", "process"),
            clawt_json_boolean(agent, "confine_available", TRUE));

        if (notice != NULL) {
            GtkWidget *row = info_row("Cannot be sandboxed here", notice);

            adw_action_row_set_subtitle_lines(ADW_ACTION_ROW(row), 0);
            gtk_widget_add_css_class(row, "warning");
            adw_preferences_group_add(ADW_PREFERENCES_GROUP(group), row);
        }
    }

    /*
     * Where it may connect: Open, through clawtilla's gate, or none,
     * named and explained by the library and walked from the enum.
     * Greyed, with the reason, while the sandbox is off -- outside it a
     * CLI can ignore the gate -- and kept in step with the switch above
     * as it is flipped, before anything is saved.
     */
    {
        g_autoptr(GEnumClass) klass =
            g_type_class_ref(CLAWT_TYPE_RUNTIME_NETWORK);
        g_autoptr(GtkStringList) labels = gtk_string_list_new(NULL);
        const gchar *current =
            clawt_json_string(agent, "network", "open");
        guint i;

        for (i = 0; i < klass->n_values; i++) {
            gtk_string_list_append(
                labels, clawt_egress_network_choice_label(
                            klass->values[i].value_nick));

            if (g_strcmp0(klass->values[i].value_nick, current) == 0)
                network_index = i;
        }

        self->network_row = clawt_gtk_combo_row_new();
        adw_preferences_row_set_title(ADW_PREFERENCES_ROW(self->network_row),
                                      clawt_egress_network_label());
        adw_combo_row_set_model(ADW_COMBO_ROW(self->network_row),
                                G_LIST_MODEL(labels));
        adw_combo_row_set_selected(ADW_COMBO_ROW(self->network_row),
                                   network_index);
        adw_action_row_set_subtitle_lines(ADW_ACTION_ROW(self->network_row),
                                          0);
        adw_preferences_group_add(ADW_PREFERENCES_GROUP(group),
                                  self->network_row);

        /*
         * A gated network on an agent whose sandbox is off is a shadow;
         * the row says so in the library's words rather than being reset.
         */
        if (!confined &&
            network_index != CLAWT_RUNTIME_NETWORK_OPEN) {
            GtkWidget *row = info_row(
                "Cannot be gated here",
                clawt_egress_network_notice(current,
                                            clawt_json_string(agent,
                                                              "confine",
                                                              "none")));

            adw_action_row_set_subtitle_lines(ADW_ACTION_ROW(row), 0);
            gtk_widget_add_css_class(row, "warning");
            adw_preferences_group_add(ADW_PREFERENCES_GROUP(group), row);
        } else {
            sync_network_row(self);
        }

        g_signal_connect(self->confine_row, "notify::active",
                         G_CALLBACK(on_network_inputs_changed), self);
        g_signal_connect(self->network_row, "notify::selected",
                         G_CALLBACK(on_network_inputs_changed), self);
    }

    /*
     * Which team, and what standing on it. Beside the chief switch
     * because the three answer one question between them: who this
     * agent may hand work to.
     */
    {
        GtkStringList *choices;

        g_clear_pointer(&self->team_ids, g_strfreev);
        choices = clawt_gtk_team_choices(self, clawt_json_string(agent, "team", ""),
                                         &self->team_ids);

        self->team_row = clawt_gtk_combo_row_new();
        adw_preferences_row_set_title(ADW_PREFERENCES_ROW(self->team_row),
                                      "Team");
        adw_combo_row_set_model(ADW_COMBO_ROW(self->team_row),
                                G_LIST_MODEL(choices));
        adw_combo_row_set_selected(
            ADW_COMBO_ROW(self->team_row),
            clawt_gtk_team_index_of(self->team_ids,
                                    clawt_json_string(agent, "team", "")));
        adw_preferences_group_add(ADW_PREFERENCES_GROUP(group),
                                  self->team_row);
    }

    {
        static const gchar *const roles[] = { "member", "lead", NULL };

        self->team_role_row = combo_row(
            "Role on that team", roles,
            clawt_json_string(agent, "team_role", "member"));
        adw_action_row_set_subtitle(
            ADW_ACTION_ROW(self->team_role_row),
            "A lead assigns work inside its own team. A member talks to "
            "anyone and assigns to nobody.");
        adw_preferences_group_add(ADW_PREFERENCES_GROUP(group),
                                  self->team_role_row);
    }

    self->steer_row = steer_row_new(clawt_json_string(agent, "steer",
                                                      "delegator"));
    adw_preferences_group_add(ADW_PREFERENCES_GROUP(group), self->steer_row);

    self->crosstalk_row = crosstalk_row_new(
        clawt_json_string(agent, "crosstalk_summary", "chief"));
    adw_preferences_group_add(ADW_PREFERENCES_GROUP(group),
                              self->crosstalk_row);

    self->crosstalk_to_row = crosstalk_to_row_new(
        clawt_json_string(agent, "crosstalk_summary_to", "source"));
    adw_preferences_group_add(ADW_PREFERENCES_GROUP(group),
                              self->crosstalk_to_row);

    self->chief_row = switch_row(
        "Chief of staff", "Hands work to the other agents",
        json_object_has_member(agent, "chief_of_staff") &&
        json_object_get_boolean_member(agent, "chief_of_staff"));
    adw_preferences_group_add(ADW_PREFERENCES_GROUP(group), self->chief_row);

    /*
     * Beside the chief-of-staff switch, because that is where somebody
     * looking for it goes.
     *
     * Being the chief of staff and being allowed to create agents are
     * two settings, and the first is the one with the obvious name -- a
     * person enabled it, asked their chief to make an agent, and was
     * told it had no such tool. Which was true: the tool is gated on
     * this one, and nothing on screen said so.
     */
    self->manage_fleet_row = switch_row(
        "May create agents",
        "Adds clawtilla_create_agent. It can give a new agent a container "
        "or a VM, which is a machine that runs code.",
        json_object_has_member(agent, "manage_fleet") &&
        json_object_get_boolean_member(agent, "manage_fleet"));
    adw_preferences_group_add(ADW_PREFERENCES_GROUP(group),
                              self->manage_fleet_row);

    save = gtk_button_new_with_label("Save changes");
    gtk_widget_add_css_class(save, "suggested-action");
    gtk_widget_set_margin_top(save, 12);
    g_signal_connect(save, "clicked", G_CALLBACK(on_save_agent), self);
    adw_preferences_group_add(ADW_PREFERENCES_GROUP(group), save);

    /*
     * Noted before the rows are on screen, so nothing typed while the
     * rest of the page is still being asked for is taken for what the
     * agent already had.
     */
    {
        g_autoptr(GPtrArray) drawn = collect_settings(self);

        page->fallbacks = g_strdup(self->fallbacks_saved);
        page_note_drawn(page, drawn);
    }

    if (self->inspector_edits != NULL &&
        self->inspector_edits->fallbacks != NULL &&
        self->fallback_entries != NULL) {
        fallback_editor_draw(self, self->inspector_edits->fallbacks);
        adw_expander_row_set_expanded(ADW_EXPANDER_ROW(self->fallbacks_row),
                                      TRUE);
    }

    append_edited(self, group);

    /* Credentials: named, never valued. */
    if (json_object_has_member(agent, "credentials")) {
        JsonObject *credentials = json_object_get_object_member(agent,
                                                                "credentials");
        g_autoptr(GList) names = json_object_get_members(credentials);
        GtkWidget *creds = adw_preferences_group_new();
        GList *l;

        adw_preferences_group_set_title(ADW_PREFERENCES_GROUP(creds),
                                        "Credentials");
        adw_preferences_group_set_description(
            ADW_PREFERENCES_GROUP(creds),
            "Shown by reference. clawtilla never sends the values to a "
            "client, so nothing secret can end up in a screenshot.");

        for (l = names; l != NULL; l = l->next)
            adw_preferences_group_add(
                ADW_PREFERENCES_GROUP(creds),
                info_row(l->data,
                         json_object_get_string_member(credentials,
                                                       l->data)));

        if (names != NULL)
            gtk_box_append(self->inspector, creds);
    }

    build_waits(self);
    clawt_gtk_build_memory_review(self);
    clawt_gtk_build_memory_proposals(self);
    build_agent_integrations(self);

    /*
     * What the agent is told is written to the agent -- "You have no
     * computer..." -- so the page shows the operator's sentence instead
     * when there is no computer, and otherwise the agent's words under a
     * caption saying whose they are.  The choice is the library's, so
     * the three clients and the CLI say it the same way.
     */
    {
        const gchar *caption = NULL;
        const gchar *said = clawt_agent_computer_text_for_operator(
            clawt_json_string(agent, "computer", "none"),
            clawt_json_string(payload, "computer_detail", NULL), &caption);

        if (said != NULL) {
            GtkWidget *detail = adw_preferences_group_new();
            GtkWidget *label = gtk_label_new(said);

            adw_preferences_group_set_title(ADW_PREFERENCES_GROUP(detail),
                                            "Computer");
            /* The agent cannot touch the host with its own tools. */
            if (clawt_json_boolean(agent, "confine_tools", FALSE))
                adw_preferences_group_set_header_suffix(
                    ADW_PREFERENCES_GROUP(detail),
                    clawt_gtk_badge(clawt_agent_confine_tools_badge(),
                                    "success",
                                    clawt_agent_confine_tools_explanation()));
            if (caption != NULL)
                clawt_gtk_group_set_description(detail, caption);
            gtk_label_set_wrap(GTK_LABEL(label), TRUE);
            gtk_label_set_xalign(GTK_LABEL(label), 0.0f);
            gtk_label_set_selectable(GTK_LABEL(label), TRUE);
            gtk_widget_set_margin_top(label, 6);
            adw_preferences_group_add(ADW_PREFERENCES_GROUP(detail), label);

            gtk_box_append(self->inspector, detail);
        }
    }

    /*
     * Offered whenever there is a computer configured, not only when one
     * currently exists -- the case it is most wanted for is a guest that
     * has gone, where there is nothing left to report on above.
     */
    if (g_strcmp0(clawt_json_string(agent, "computer", "none"),
                  "none") != 0) {
        GtkWidget *rebuild_group = adw_preferences_group_new();
        GtkWidget *rebuild = gtk_button_new_with_label("Rebuild computer");

        adw_preferences_group_set_description(
            ADW_PREFERENCES_GROUP(rebuild_group),
            "Destroys it and builds it again from the image. The only way "
            "to apply the login, the desktop or the package list, which "
            "are read once at first boot.");

        gtk_widget_add_css_class(rebuild, "destructive-action");
        gtk_widget_set_halign(rebuild, GTK_ALIGN_CENTER);
        gtk_widget_set_margin_top(rebuild, 6);

        /* Destroying the machine underneath a running agent is not a
         * thing to do carefully; it is a thing not to offer. */
        gtk_widget_set_sensitive(
            rebuild, g_strcmp0(clawt_json_string(agent, "state", ""),
                               "stopped") == 0);

        g_signal_connect(rebuild, "clicked",
                         G_CALLBACK(on_rebuild_computer), self);
        adw_preferences_group_add(ADW_PREFERENCES_GROUP(rebuild_group),
                                  rebuild);

        gtk_box_append(self->inspector, rebuild_group);
    }

    /* ── Running it ── */
    actions = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);
    gtk_widget_set_margin_top(GTK_WIDGET(actions), 12);
    gtk_widget_set_halign(actions, GTK_ALIGN_CENTER);

    /*
     * Every control's sensitivity comes from what the agent can actually
     * do, so nothing here offers something that would fail.
     */
    gtk_box_append(GTK_BOX(actions),
                   action_button(self, "Start", "agent.start",
                                 !is_shadow &&
                                 g_strcmp0(state, "running") != 0,
                                 is_shadow
                                     ? "this agent's configuration could "
                                       "not be understood"
                                     : "already running"));
    gtk_box_append(GTK_BOX(actions),
                   action_button(self, "Stop", "agent.stop",
                                 g_strcmp0(state, "stopped") != 0 &&
                                 !is_shadow, "not running"));
    gtk_box_append(GTK_BOX(actions),
                   action_button(self, "Restart", "agent.restart",
                                 !is_shadow,
                                 "this agent cannot start"));

    /*
     * Rehearse opens a form rather than sending a verb, so it is not an
     * action_button(): the agent id rides on the button, read when it
     * is clicked, since a refresh may have chosen another agent since.
     */
    {
        GtkWidget *rehearse = gtk_button_new_with_label("Rehearse\342\200\246");

        g_object_set_data_full(G_OBJECT(rehearse), "agent-id",
                               g_strdup(clawt_json_string(agent, "id", "")),
                               g_free);
        g_signal_connect(rehearse, "clicked", G_CALLBACK(on_rehearse_agent),
                         self);
        gtk_widget_set_sensitive(rehearse, !is_shadow);
        gtk_widget_set_tooltip_text(rehearse,
                                    is_shadow
                                        ? "this agent cannot start"
                                        : "Run a brief against a throwaway "
                                          "copy of this agent");
        gtk_box_append(GTK_BOX(actions), rehearse);
    }

    gtk_box_append(self->inspector, actions);

    build_egress(self, payload);
    build_mounts(self, self->inspector_computer);
    build_files(self);

    /* ── Removing it ── */
    /*
     * Built here rather than in the "Settings" group above, so the
     * generated rows sit apart from the hand-written ones and nobody
     * has to wonder which is which.
     */
    build_schema_rows(self,
                      (payload != NULL &&
                       json_object_has_member(payload, "settings"))
                      ? json_object_get_object_member(payload, "settings")
                      : NULL);

    danger = adw_preferences_group_new();
    adw_preferences_group_set_title(ADW_PREFERENCES_GROUP(danger),
                                    "Danger zone");
    adw_preferences_group_set_description(
        ADW_PREFERENCES_GROUP(danger),
        "Removing an agent stops it and takes it out of every room. Its "
        "mailbox and transcripts stay on disk.");

    /*
     * A helper is reaped, not deleted: the same daemon path either way,
     * but the word says it was always meant to go.
     */
    {
        g_autofree gchar *helper = NULL;

        if (clawt_ephemeral_badge_for(agent, NULL, &helper)) {
            clawt_gtk_group_set_description(danger, helper);
            delete_button = gtk_button_new_with_label("Reap this helper");
            g_signal_connect(delete_button, "clicked", G_CALLBACK(on_reap_agent),
                             self);
        } else {
            delete_button = gtk_button_new_with_label("Delete this agent");
            g_signal_connect(delete_button, "clicked", G_CALLBACK(on_delete_agent),
                             self);
        }
    }
    gtk_widget_add_css_class(delete_button, "destructive-action");
    gtk_widget_set_margin_top(delete_button, 6);
    adw_preferences_group_add(ADW_PREFERENCES_GROUP(danger), delete_button);

    gtk_box_append(self->inspector, danger);

    /* Nobody is typing anywhere else: back to the field they were in. */
    if (self->inspector_edits != NULL &&
        self->inspector_edits->focused != NULL &&
        gtk_widget_get_mapped(GTK_WIDGET(self->inspector)) &&
        !GTK_IS_EDITABLE(gtk_root_get_focus(GTK_ROOT(self))) &&
        !GTK_IS_TEXT_VIEW(gtk_root_get_focus(GTK_ROOT(self))))
        page_rows(self, focus_row, self->inspector_edits);

    g_clear_pointer(&self->inspector_edits, edits_free);

    release_scroll(self);

    /* The agent went while this was being drawn. */
    if (self->inspector_page != page)
        inspector_empty(self);
}

GtkWidget *
clawt_gtk_build_inspector_page(ClawtWindow *self)
{
    GtkWidget *scroll = gtk_scrolled_window_new();

    self->inspector = GTK_BOX(gtk_box_new(GTK_ORIENTATION_VERTICAL, 12));
    gtk_widget_set_margin_top(GTK_WIDGET(self->inspector), 12);
    gtk_widget_set_margin_bottom(GTK_WIDGET(self->inspector), 12);
    gtk_widget_set_margin_start(GTK_WIDGET(self->inspector), 12);
    gtk_widget_set_margin_end(GTK_WIDGET(self->inspector), 12);

    gtk_scrolled_window_set_child(GTK_SCROLLED_WINDOW(scroll),
                                  GTK_WIDGET(self->inspector));

    return scroll;
}
