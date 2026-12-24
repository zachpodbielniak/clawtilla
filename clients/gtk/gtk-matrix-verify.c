/*
 * gtk-matrix-verify.c - Matrix device verification on the integration page
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * VENTURE #476.  A Matrix integration's editor gets one more group: for
 * an agent the integration serves, start a verification with somebody
 * (a user id, and a device id to name one device), bootstrap the
 * account's cross-signing with its password, and see where the recovery
 * key is kept.  The verification itself is then a card in the Decisions
 * inbox, and a dialog over the window while it runs
 * (gtk-verify-prompt.c, VENTURE #716); nothing here draws either.
 *
 * Every request here is asynchronous: start and bootstrap wait for the
 * agent and its homeserver, and the window's own loop is never held for
 * them.  The password is cleared from its row and this client's copy of
 * it wiped as it is sent; the recovery key comes back once, in the
 * bootstrap's answer, and is shown in a dialog.  Neither is wiped
 * everywhere it has been: GTK's entry and label buffers and json-glib's
 * nodes are freed as they are (docs/ipc-protocol.org).
 */

#include "clawt-window-private.h"

#include <string.h>

/* The group's widgets, owned by the group (g_object_set_data_full). */
typedef struct {
	GtkWidget *agent_row;     /* AdwComboRow; "ids" holds the agent ids */
	GtkWidget *user_row;      /* AdwEntryRow */
	GtkWidget *device_row;    /* AdwEntryRow */
	GtkWidget *start;
	GtkWidget *password_row;  /* AdwPasswordEntryRow */
	GtkWidget *reset_row;     /* AdwSwitchRow */
	GtkWidget *abandon_row;   /* AdwSwitchRow: abandon_late */
	GtkWidget *bootstrap;
	GtkWidget *key_row;       /* AdwActionRow: where the key is */
} VerifyPanel;

/*
 * One request in flight: the window, and the group by weak reference --
 * the integration editor may be closed before the answer comes back.
 */
typedef struct {
	ClawtWindow *window;      /* reffed */
	GWeakRef     group;
	gchar       *agent_id;
} PanelRequest;

static PanelRequest *
panel_request_new(ClawtWindow *window, GtkWidget *group, const gchar *agent)
{
	PanelRequest *request = g_new0(PanelRequest, 1);

	request->window = g_object_ref(window);
	g_weak_ref_init(&request->group, group);
	request->agent_id = g_strdup(agent);

	return request;
}

static void
panel_request_free(PanelRequest *request)
{
	g_object_unref(request->window);
	g_weak_ref_clear(&request->group);
	g_free(request->agent_id);
	g_free(request);
}

/* The panel, if its group is still there (a new reference to it). */
static VerifyPanel *
panel_of(PanelRequest *request, GtkWidget **out_group)
{
	GtkWidget *group = g_weak_ref_get(&request->group);

	*out_group = group;
	return group != NULL ? g_object_get_data(G_OBJECT(group), "verify-panel")
	                     : NULL;
}

/* The agent the combo names, or %NULL. */
static const gchar *
chosen_agent(VerifyPanel *panel)
{
	GStrv ids = g_object_get_data(G_OBJECT(panel->agent_row), "ids");
	guint selected = adw_combo_row_get_selected(
		ADW_COMBO_ROW(panel->agent_row));

	if (ids == NULL || selected == GTK_INVALID_LIST_POSITION ||
	    selected >= g_strv_length(ids))
		return NULL;

	return ids[selected];
}

/* ── Where the recovery key is ───────────────────────────────────── */

static void
on_status(GObject *source, GAsyncResult *result, gpointer user_data)
{
	PanelRequest *request = user_data;
	g_autoptr(GError) error = NULL;
	g_autoptr(JsonNode) reply = NULL;
	g_autoptr(GtkWidget) group = NULL;
	VerifyPanel *panel;
	JsonObject *root;
	g_autofree gchar *where = NULL;

	reply = clawt_client_request_finish(CLAWT_CLIENT(source), result, &error);
	panel = panel_of(request, &group);

	if (panel == NULL || g_strcmp0(chosen_agent(panel),
	                               request->agent_id) != 0) {
		panel_request_free(request);
		return;
	}

	if (reply == NULL) {
		adw_action_row_set_subtitle(ADW_ACTION_ROW(panel->key_row),
			error != NULL ? error->message : "not known");
		panel_request_free(request);
		return;
	}

	root = clawt_payload_of(reply);

	/*
	 * The path only: the daemon never sends the key again, and this is
	 * the row that says where it is.
	 */
	if (clawt_json_boolean(root, "recovery_key_saved", FALSE))
		where = g_strdup_printf("Kept at %s",
			clawt_json_string(root, "recovery_key_file", "?"));
	else
		where = g_strdup("None kept yet: bootstrap cross-signing to make one");

	adw_action_row_set_subtitle(ADW_ACTION_ROW(panel->key_row), where);

	gtk_widget_set_sensitive(panel->start,
		clawt_json_boolean(root, "can_verify", FALSE));
	gtk_widget_set_sensitive(panel->bootstrap,
		clawt_json_boolean(root, "can_verify", FALSE));

	if (!clawt_json_boolean(root, "can_verify", FALSE))
		adw_action_row_set_subtitle(ADW_ACTION_ROW(panel->key_row),
			clawt_json_boolean(root, "linked", FALSE)
			? "This agent has no encrypted Matrix channel: it needs "
			  "libreclaw built with MATRIX_GLIB=1 and encryption on"
			: "This agent is not running");

	panel_request_free(request);
}

static void
refresh_status(ClawtWindow *self, GtkWidget *group, VerifyPanel *panel)
{
	const gchar *agent = chosen_agent(panel);

	if (agent == NULL || self->client == NULL)
		return;

	clawt_client_request_async(self->client, "matrix.verify.status",
		clawt_build_payload("agent", agent, NULL), NULL, on_status,
		panel_request_new(self, group, agent));
}

static void
on_agent_chosen(GObject *row, GParamSpec *spec, gpointer user_data)
{
	GtkWidget *group = user_data;
	VerifyPanel *panel = g_object_get_data(G_OBJECT(group), "verify-panel");
	ClawtWindow *self = g_object_get_data(G_OBJECT(group), "window");

	(void)row;
	(void)spec;

	if (panel != NULL && self != NULL)
		refresh_status(self, group, panel);
}

/* ── The agents ──────────────────────────────────────────────────── */

static void
on_agents(GObject *source, GAsyncResult *result, gpointer user_data)
{
	PanelRequest *request = user_data;
	g_autoptr(GError) error = NULL;
	g_autoptr(JsonNode) reply = NULL;
	g_autoptr(GtkWidget) group = NULL;
	g_autoptr(GtkStringList) model = gtk_string_list_new(NULL);
	g_autoptr(GPtrArray) ids = g_ptr_array_new_with_free_func(g_free);
	VerifyPanel *panel;
	JsonArray *agents;
	guint i;

	reply = clawt_client_request_finish(CLAWT_CLIENT(source), result, &error);
	panel = panel_of(request, &group);

	if (panel == NULL || reply == NULL) {
		panel_request_free(request);
		return;
	}

	agents = json_object_get_array_member(clawt_payload_of(reply), "agents");

	for (i = 0; agents != NULL && i < json_array_get_length(agents); i++) {
		JsonObject *agent = json_array_get_object_element(agents, i);

		gtk_string_list_append(model, clawt_json_string(agent, "id", "?"));
		g_ptr_array_add(ids, g_strdup(clawt_json_string(agent, "id", "?")));
	}
	g_ptr_array_add(ids, NULL);

	g_object_set_data_full(G_OBJECT(panel->agent_row), "ids",
		g_ptr_array_steal(ids, NULL), (GDestroyNotify)g_strfreev);
	adw_combo_row_set_model(ADW_COMBO_ROW(panel->agent_row),
	                        G_LIST_MODEL(model));

	if (agents != NULL && json_array_get_length(agents) > 0)
		adw_combo_row_set_selected(ADW_COMBO_ROW(panel->agent_row), 0);

	refresh_status(request->window, group, panel);
	panel_request_free(request);
}

/* ── Starting one ────────────────────────────────────────────────── */

static void
on_started(GObject *source, GAsyncResult *result, gpointer user_data)
{
	PanelRequest *request = user_data;
	g_autoptr(GError) error = NULL;
	g_autoptr(JsonNode) reply = NULL;
	g_autoptr(GtkWidget) group = NULL;
	g_autofree gchar *toast = NULL;
	VerifyPanel *panel;

	reply = clawt_client_request_finish(CLAWT_CLIENT(source), result, &error);
	toast = clawt_ipc_reply_toast_text(error, reply);
	panel = panel_of(request, &group);

	if (panel != NULL)
		gtk_widget_set_sensitive(panel->start, TRUE);

	if (toast != NULL)
		clawt_window_toast(request->window, toast);
	else if (reply != NULL)
		clawt_window_toast(request->window,
			"Asked. The verification opens over this window as it goes, "
			"and stays in Decisions.");

	panel_request_free(request);
}

static void
on_start(GtkButton *button, gpointer user_data)
{
	GtkWidget *group = user_data;
	VerifyPanel *panel = g_object_get_data(G_OBJECT(group), "verify-panel");
	ClawtWindow *self = g_object_get_data(G_OBJECT(group), "window");
	const gchar *agent = chosen_agent(panel);
	const gchar *user = gtk_editable_get_text(GTK_EDITABLE(panel->user_row));
	const gchar *device =
		gtk_editable_get_text(GTK_EDITABLE(panel->device_row));

	(void)button;

	if (self->client == NULL) {
		clawt_window_toast(self, "Not connected to the daemon");
		return;
	}

	if (agent == NULL || user == NULL || *user == '\0') {
		clawt_window_toast(self, "Choose the agent and name who to verify "
		                         "with");
		return;
	}

	gtk_widget_set_sensitive(panel->start, FALSE);
	clawt_client_request_async(self->client, "matrix.verify.start",
		(device != NULL && *device != '\0')
			? clawt_build_payload("agent", agent, "user", user,
			                      "device", device, NULL)
			: clawt_build_payload("agent", agent, "user", user, NULL),
		NULL, on_started, panel_request_new(self, group, agent));
}

/* ── Cross-signing ───────────────────────────────────────────────── */

/*
 * The recovery key, shown once.  The daemon said so; this dialog is the
 * only place this client keeps it, and closing it ends that.
 */
static void
show_recovery_key(ClawtWindow *self, JsonObject *root)
{
	AdwDialog *dialog = adw_dialog_new();
	GtkWidget *toolbar = adw_toolbar_view_new();
	GtkWidget *box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 12);
	GtkWidget *lead = gtk_label_new(NULL);
	GtkWidget *key = gtk_label_new(NULL);
	GtkWidget *where = gtk_label_new(NULL);
	g_autofree gchar *kept = NULL;

	adw_dialog_set_title(dialog, "Recovery key");
	adw_dialog_set_content_width(dialog, 560);

	gtk_label_set_text(GTK_LABEL(lead),
		"Cross-signing is set up. Write this recovery key down now: it "
		"restores the agent's keys, and this is the only time it is "
		"shown.");
	gtk_label_set_wrap(GTK_LABEL(lead), TRUE);
	gtk_label_set_xalign(GTK_LABEL(lead), 0.0f);

	gtk_label_set_text(GTK_LABEL(key),
	                   clawt_json_string(root, "recovery_key", "?"));
	gtk_label_set_selectable(GTK_LABEL(key), TRUE);
	gtk_label_set_wrap(GTK_LABEL(key), TRUE);
	gtk_widget_add_css_class(key, "monospace");
	gtk_widget_add_css_class(key, "title-3");

	if (clawt_json_string(root, "recovery_key_file", NULL) != NULL)
		kept = g_strdup_printf("A copy is kept, 0600, at %s",
			clawt_json_string(root, "recovery_key_file", "?"));
	else
		kept = g_strdup_printf("No copy could be kept: %s",
			clawt_json_string(root, "recovery_key_file_error",
			                  "the daemon did not say why"));
	gtk_label_set_text(GTK_LABEL(where), kept);
	gtk_label_set_wrap(GTK_LABEL(where), TRUE);
	gtk_label_set_xalign(GTK_LABEL(where), 0.0f);
	gtk_label_set_selectable(GTK_LABEL(where), TRUE);
	gtk_widget_add_css_class(where, "dim-label");

	gtk_widget_set_margin_top(box, 12);
	gtk_widget_set_margin_bottom(box, 12);
	gtk_widget_set_margin_start(box, 12);
	gtk_widget_set_margin_end(box, 12);
	gtk_box_append(GTK_BOX(box), lead);
	gtk_box_append(GTK_BOX(box), key);
	gtk_box_append(GTK_BOX(box), where);

	adw_toolbar_view_add_top_bar(ADW_TOOLBAR_VIEW(toolbar),
	                             adw_header_bar_new());
	adw_toolbar_view_set_content(ADW_TOOLBAR_VIEW(toolbar), box);
	adw_dialog_set_child(dialog, toolbar);
	clawt_gtk_present_dialog(dialog, GTK_WIDGET(self));
}

static void
on_bootstrapped(GObject *source, GAsyncResult *result, gpointer user_data)
{
	PanelRequest *request = user_data;
	g_autoptr(GError) error = NULL;
	g_autoptr(JsonNode) reply = NULL;
	g_autoptr(GtkWidget) group = NULL;
	g_autofree gchar *toast = NULL;
	VerifyPanel *panel;

	reply = clawt_client_request_finish(CLAWT_CLIENT(source), result, &error);
	toast = clawt_ipc_reply_toast_text(error, reply);
	panel = panel_of(request, &group);

	if (panel != NULL)
		gtk_widget_set_sensitive(panel->bootstrap, TRUE);

	if (toast != NULL)
		clawt_window_toast(request->window, toast);

	if (reply != NULL) {
		JsonObject *root = clawt_payload_of(reply);
		const gchar *key = clawt_json_string(root, "recovery_key", NULL);

		show_recovery_key(request->window, root);

		/* The dialog's label has its own copy; this one goes now. */
		if (key != NULL)
			explicit_bzero((gchar *)key, strlen(key));

		if (panel != NULL)
			refresh_status(request->window, group, panel);
	}

	panel_request_free(request);
}

static void
send_bootstrap(GtkWidget *group, gboolean reset)
{
	VerifyPanel *panel = g_object_get_data(G_OBJECT(group), "verify-panel");
	ClawtWindow *self = g_object_get_data(G_OBJECT(group), "window");
	const gchar *agent = chosen_agent(panel);
	g_autofree gchar *password = g_strdup(
		gtk_editable_get_text(GTK_EDITABLE(panel->password_row)));
	g_autoptr(JsonBuilder) builder = json_builder_new();

	if (self->client == NULL || agent == NULL || password == NULL ||
	    *password == '\0') {
		clawt_window_toast(self, "Choose the agent and give its Matrix "
		                         "account password");
		explicit_bzero(password, password != NULL ? strlen(password) : 0);
		return;
	}

	json_builder_begin_object(builder);
	json_builder_set_member_name(builder, "agent");
	json_builder_add_string_value(builder, agent);
	json_builder_set_member_name(builder, "password");
	json_builder_add_string_value(builder, password);
	if (reset) {
		json_builder_set_member_name(builder, "reset");
		json_builder_add_boolean_value(builder, TRUE);
	}
	if (adw_switch_row_get_active(ADW_SWITCH_ROW(panel->abandon_row))) {
		json_builder_set_member_name(builder, "abandon_late");
		json_builder_add_boolean_value(builder, TRUE);
	}
	json_builder_end_object(builder);

	gtk_widget_set_sensitive(panel->bootstrap, FALSE);
	clawt_client_request_async(self->client, "matrix.verify.bootstrap",
		json_builder_get_root(builder), NULL, on_bootstrapped,
		panel_request_new(self, group, agent));

	/*
	 * Entered once.  This copy is wiped and the row emptied; the
	 * request's serialised line is wiped by ClawtClient once written.
	 * Two copies are not reachable from here and are freed unwiped: the
	 * JSON node the request was built from, and whatever the entry's
	 * buffer had allocated (docs/ipc-protocol.org, "What the daemon
	 * cannot wipe").
	 */
	explicit_bzero(password, strlen(password));
	gtk_editable_set_text(GTK_EDITABLE(panel->password_row), "");
}

static void
on_reset_confirmed(AdwAlertDialog *confirm, gchar *response,
                   gpointer user_data)
{
	GtkWidget *group = user_data;

	(void)confirm;

	if (g_strcmp0(response, "reset") == 0)
		send_bootstrap(group, TRUE);

	g_object_unref(group);
}

static void
on_bootstrap(GtkButton *button, gpointer user_data)
{
	GtkWidget *group = user_data;
	VerifyPanel *panel = g_object_get_data(G_OBJECT(group), "verify-panel");
	ClawtWindow *self = g_object_get_data(G_OBJECT(group), "window");
	AdwAlertDialog *confirm;

	(void)button;

	if (!adw_switch_row_get_active(ADW_SWITCH_ROW(panel->reset_row))) {
		send_bootstrap(group, FALSE);
		return;
	}

	/* A reset gives the agent a new identity: asked, not assumed. */
	confirm = ADW_ALERT_DIALOG(adw_alert_dialog_new(
		"Reset cross-signing?",
		"The agent gets new cross-signing keys. Everyone who verified it "
		"sees its identity reset and has to verify it again."));
	adw_alert_dialog_add_response(confirm, "cancel", "Cancel");
	adw_alert_dialog_add_response(confirm, "reset", "Reset");
	adw_alert_dialog_set_response_appearance(confirm, "reset",
	                                         ADW_RESPONSE_DESTRUCTIVE);
	adw_alert_dialog_set_default_response(confirm, "cancel");
	adw_alert_dialog_set_close_response(confirm, "cancel");
	g_signal_connect(confirm, "response", G_CALLBACK(on_reset_confirmed),
	                 g_object_ref(group));
	clawt_gtk_present_dialog(ADW_DIALOG(confirm), GTK_WIDGET(self));
}

/* ── The group ───────────────────────────────────────────────────── */

GtkWidget *
clawt_gtk_matrix_verify_group(ClawtWindow *self)
{
	GtkWidget *group = adw_preferences_group_new();
	VerifyPanel *panel = g_new0(VerifyPanel, 1);
	GtkWidget *buttons = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);

	g_return_val_if_fail(CLAWT_IS_WINDOW(self), NULL);

	adw_preferences_group_set_title(ADW_PREFERENCES_GROUP(group),
	                                "Device verification");
	adw_preferences_group_set_description(ADW_PREFERENCES_GROUP(group),
		"Verify an agent's Matrix device with somebody, or set up its "
		"cross-signing. The comparison itself is a card in Decisions: "
		"match the emoji there.");

	/*
	 * Markup off on every row, constant titles included: a row whose
	 * text is ever set from a reply must never parse it, and one rule
	 * for all of them is the rule nobody forgets (VENTURE #476).
	 */
	panel->agent_row = clawt_gtk_combo_row_new();
	adw_preferences_row_set_use_markup(ADW_PREFERENCES_ROW(panel->agent_row),
	                                   FALSE);
	adw_preferences_row_set_title(ADW_PREFERENCES_ROW(panel->agent_row),
	                              "Agent");
	adw_preferences_group_add(ADW_PREFERENCES_GROUP(group),
	                          panel->agent_row);

	panel->user_row = adw_entry_row_new();
	adw_preferences_row_set_use_markup(ADW_PREFERENCES_ROW(panel->user_row),
	                                   FALSE);
	adw_preferences_row_set_title(ADW_PREFERENCES_ROW(panel->user_row),
	                              "Verify with (user id)");
	adw_preferences_group_add(ADW_PREFERENCES_GROUP(group), panel->user_row);

	panel->device_row = adw_entry_row_new();
	adw_preferences_row_set_use_markup(
		ADW_PREFERENCES_ROW(panel->device_row), FALSE);
	adw_preferences_row_set_title(ADW_PREFERENCES_ROW(panel->device_row),
	                              "Their device (optional)");
	clawt_gtk_set_row_hint(panel->device_row,
		"Without one, the request goes to an encrypted room you share");
	adw_preferences_group_add(ADW_PREFERENCES_GROUP(group),
	                          panel->device_row);

	panel->start = gtk_button_new_with_label("Start verification");
	g_signal_connect(panel->start, "clicked", G_CALLBACK(on_start), group);

	panel->password_row = adw_password_entry_row_new();
	adw_preferences_row_set_use_markup(
		ADW_PREFERENCES_ROW(panel->password_row), FALSE);
	adw_preferences_row_set_title(ADW_PREFERENCES_ROW(panel->password_row),
	                              "Account password (for cross-signing)");
	adw_preferences_group_add(ADW_PREFERENCES_GROUP(group),
	                          panel->password_row);

	panel->reset_row = adw_switch_row_new();
	adw_preferences_row_set_use_markup(ADW_PREFERENCES_ROW(panel->reset_row),
	                                   FALSE);
	adw_preferences_row_set_title(ADW_PREFERENCES_ROW(panel->reset_row),
	                              "Replace existing cross-signing keys");
	adw_preferences_group_add(ADW_PREFERENCES_GROUP(group),
	                          panel->reset_row);

	/*
	 * The daemon refuses a second bootstrap while one that timed out may
	 * still finish; this says to go ahead regardless, and a key the old
	 * one sends afterwards is then not written (VENTURE #476).
	 */
	panel->abandon_row = adw_switch_row_new();
	adw_preferences_row_set_use_markup(
		ADW_PREFERENCES_ROW(panel->abandon_row), FALSE);
	adw_preferences_row_set_title(ADW_PREFERENCES_ROW(panel->abandon_row),
	                              "Give up on a bootstrap that timed out");
	adw_action_row_set_subtitle(ADW_ACTION_ROW(panel->abandon_row),
		"Only when the last one timed out: a key it sends later is not "
		"written");
	adw_preferences_group_add(ADW_PREFERENCES_GROUP(group),
	                          panel->abandon_row);

	panel->bootstrap = gtk_button_new_with_label("Bootstrap cross-signing");
	g_signal_connect(panel->bootstrap, "clicked", G_CALLBACK(on_bootstrap),
	                 group);

	panel->key_row = adw_action_row_new();
	adw_preferences_row_set_use_markup(ADW_PREFERENCES_ROW(panel->key_row),
	                                   FALSE);
	adw_preferences_row_set_title(ADW_PREFERENCES_ROW(panel->key_row),
	                              "Recovery key");
	adw_action_row_set_subtitle(ADW_ACTION_ROW(panel->key_row), "\342\200\246");
	adw_preferences_group_add(ADW_PREFERENCES_GROUP(group), panel->key_row);

	gtk_widget_set_hexpand(panel->start, TRUE);
	gtk_widget_set_hexpand(panel->bootstrap, TRUE);
	gtk_box_append(GTK_BOX(buttons), panel->start);
	gtk_box_append(GTK_BOX(buttons), panel->bootstrap);
	gtk_widget_set_margin_top(buttons, 12);
	adw_preferences_group_add(ADW_PREFERENCES_GROUP(group), buttons);

	g_object_set_data_full(G_OBJECT(group), "verify-panel", panel, g_free);
	g_object_set_data_full(G_OBJECT(group), "window", g_object_ref(self),
	                       g_object_unref);
	g_signal_connect(panel->agent_row, "notify::selected",
	                 G_CALLBACK(on_agent_chosen), group);

	if (self->client != NULL)
		clawt_client_request_async(self->client, "agent.list", NULL, NULL,
			on_agents, panel_request_new(self, group, NULL));

	return group;
}
