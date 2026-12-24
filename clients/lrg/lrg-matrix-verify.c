/*
 * lrg-matrix-verify.c - Matrix device verification from the integration editor
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * VENTURE #476.  Mirrors clients/gtk/gtk-matrix-verify.c: a Matrix
 * integration's editor has a "Device verification…" button, and its
 * dialog starts a verification with somebody (a user id, and a device id
 * to name one device), bootstraps the account's cross-signing with its
 * password, and says where the recovery key is kept.  The comparison
 * itself is a modal over any page (lrg-verify-prompt.c, VENTURE #716)
 * and a card in Decisions (lrg-decisions.c).
 *
 * Every request goes through clawt_lrg_request(), which never waits in a
 * frame.  The password is cleared from its entry and wiped from this
 * client's copy as it is sent; the recovery key arrives once, is shown
 * in a read-only dialog, and the reply's copy is wiped.
 */

#include "clawt-lrg.h"

#include <string.h>

/* The dialog's inputs, kept for its buttons and its response. */
typedef struct {
	LrgWidget *agent;      /* combo */
	LrgWidget *user;
	LrgWidget *device;
} VerifyForm;

static void
verify_form_free(gpointer data)
{
	VerifyForm *form = data;

	g_object_unref(form->agent);
	g_object_unref(form->user);
	g_object_unref(form->device);
	g_free(form);
}

/* ── Where the recovery key is ───────────────────────────────────── */

static void
on_status(ClawtLrgApp *app, JsonNode *reply, const GError *error,
          gpointer user_data)
{
	JsonObject *root = clawt_ipc_reply_object(reply);
	g_autofree gchar *text = NULL;

	(void)user_data;

	if (root == NULL || error != NULL)
		return;

	/* The path only: the daemon never sends the key a second time. */
	if (!clawt_ipc_payload_boolean(root, "can_verify", FALSE))
		text = g_strdup(clawt_ipc_payload_boolean(root, "linked", FALSE)
			? "This agent has no encrypted Matrix channel: it needs "
			  "libreclaw built with MATRIX_GLIB=1 and encryption on."
			: "This agent is not running.");
	else if (clawt_ipc_payload_boolean(root, "recovery_key_saved", FALSE))
		text = g_strdup_printf("Its recovery key is kept at %s",
			clawt_ipc_payload_string(root, "recovery_key_file"));
	else
		text = g_strdup("No recovery key is kept yet: bootstrap "
		                "cross-signing to make one.");

	clawt_lrg_toast(app, text);
}

static void
on_status_clicked(LrgButton *button, gpointer user_data)
{
	VerifyForm *form = g_object_get_data(G_OBJECT(button), "form");
	ClawtLrgApp *app = user_data;
	const gchar *agent = clawt_lrg_combo_id(form->agent);

	if (agent == NULL) {
		clawt_lrg_toast(app, "Choose the agent first");
		return;
	}

	clawt_lrg_request(app, "matrix.verify.status",
		clawt_ipc_payload_new("agent", agent, NULL),
		CLAWT_LRG_REQUEST_NONE, on_status, NULL, NULL);
}

/* ── Cross-signing ───────────────────────────────────────────────── */

typedef struct {
	gchar     *agent;
	LrgWidget *password;
	LrgWidget *reset;
	LrgWidget *abandon;   /* abandon_late */
} BootstrapForm;

static void
bootstrap_form_free(gpointer data)
{
	BootstrapForm *form = data;

	g_free(form->agent);
	g_object_unref(form->password);
	g_object_unref(form->reset);
	g_object_unref(form->abandon);
	g_free(form);
}

static void
on_bootstrapped(ClawtLrgApp *app, JsonNode *reply, const GError *error,
                gpointer user_data)
{
	JsonObject *root = clawt_ipc_reply_object(reply);
	const gchar *key;
	const gchar *file;
	g_autofree gchar *where = NULL;

	(void)user_data;

	/* A refusal is the request's toast. */
	if (root == NULL || error != NULL)
		return;

	key = clawt_ipc_payload_string(root, "recovery_key");
	file = clawt_ipc_payload_string(root, "recovery_key_file");
	where = (file != NULL)
		? g_strdup_printf("Cross-signing is set up. Write this recovery key "
		                  "down now: it restores the agent's keys, and this "
		                  "is the only time it is shown. A copy is kept, "
		                  "0600, at %s", file)
		: g_strdup_printf("Cross-signing is set up. Write this recovery key "
		                  "down now: it restores the agent's keys, and this "
		                  "is the only time it is shown. No copy could be "
		                  "kept: %s",
		                  clawt_ipc_payload_string(root,
		                                           "recovery_key_file_error"));

	clawt_lrg_show_text(app, "Recovery key", where, key);

	/* The dialog has its own copy now; the reply's goes. */
	if (key != NULL)
		explicit_bzero((gchar *)key, strlen(key));
}

/*
 * With @dialog, the form it came from, which a refusal leaves up; without
 * one after the reset's own question, by when that form has gone.
 */
static void
send_bootstrap(ClawtLrgApp *app, LrgDialog *dialog, const gchar *agent,
               const gchar *password, gboolean reset, gboolean abandon)
{
	g_autoptr(JsonBuilder) builder = json_builder_new();

	json_builder_begin_object(builder);
	json_builder_set_member_name(builder, "agent");
	json_builder_add_string_value(builder, agent);
	json_builder_set_member_name(builder, "password");
	json_builder_add_string_value(builder, password);
	if (reset) {
		json_builder_set_member_name(builder, "reset");
		json_builder_add_boolean_value(builder, TRUE);
	}
	if (abandon) {
		json_builder_set_member_name(builder, "abandon_late");
		json_builder_add_boolean_value(builder, TRUE);
	}
	json_builder_end_object(builder);

	if (dialog != NULL)
		clawt_lrg_dialog_request(app, dialog, "matrix.verify.bootstrap",
			json_builder_get_root(builder), on_bootstrapped, NULL, NULL);
	else
		clawt_lrg_request(app, "matrix.verify.bootstrap",
			json_builder_get_root(builder), CLAWT_LRG_REQUEST_NONE,
			on_bootstrapped, NULL, NULL);
}

/* The reset, once confirmed: carries the password until then. */
typedef struct {
	gchar    *agent;
	gchar    *password;
	gboolean  abandon;
} ResetAsk;

static void
reset_ask_free(gpointer data)
{
	ResetAsk *ask = data;

	explicit_bzero(ask->password, strlen(ask->password));
	g_free(ask->password);
	g_free(ask->agent);
	g_free(ask);
}

static void
on_reset_confirmed(ClawtLrgApp *app, gpointer user_data)
{
	ResetAsk *ask = user_data;

	send_bootstrap(app, NULL, ask->agent, ask->password, TRUE, ask->abandon);
}

static gboolean
on_bootstrap_response(ClawtLrgApp *app, LrgDialog *dialog, gint response,
                      gpointer user_data)
{
	BootstrapForm *form = user_data;
	g_autofree gchar *password = g_strdup(
		clawt_lrg_entry_text(form->password));
	gboolean reset = clawt_lrg_switch_active(form->reset);
	gboolean abandon = clawt_lrg_switch_active(form->abandon);

	(void)response;

	/* Entered once: cleared from the entry whatever happens next. */
	lrg_text_input_set_text(LRG_TEXT_INPUT(form->password), "");

	if (password == NULL || *password == '\0') {
		clawt_lrg_toast(app, "Give the agent's Matrix account password");
		return FALSE;
	}

	if (reset) {
		ResetAsk *ask = g_new0(ResetAsk, 1);

		ask->agent = g_strdup(form->agent);
		ask->password = g_strdup(password);
		ask->abandon = abandon;
		clawt_lrg_confirm(app, "Reset cross-signing?",
			"The agent gets new cross-signing keys. Everyone who verified "
			"it sees its identity reset and has to verify it again.",
			"Reset", TRUE, on_reset_confirmed, ask, reset_ask_free);
	} else {
		send_bootstrap(app, dialog, form->agent, password, FALSE, abandon);
	}

	explicit_bzero(password, strlen(password));

	/* closed by the reply, unless the reset's question took over */
	return reset;
}

static void
on_bootstrap_clicked(LrgButton *button, gpointer user_data)
{
	VerifyForm *verify = g_object_get_data(G_OBJECT(button), "form");
	ClawtLrgApp *app = user_data;
	const gchar *agent = clawt_lrg_combo_id(verify->agent);
	BootstrapForm *form;
	LrgWidget *content;
	g_autofree gchar *title = NULL;

	if (agent == NULL) {
		clawt_lrg_toast(app, "Choose the agent first");
		return;
	}

	form = g_new0(BootstrapForm, 1);
	form->agent = g_strdup(agent);
	form->password = g_object_ref(clawt_lrg_entry(NULL, "Password"));
	lrg_text_input_set_password_mode(LRG_TEXT_INPUT(form->password), TRUE);
	form->reset = g_object_ref(clawt_lrg_switch(
		"Replace existing cross-signing keys", FALSE));
	form->abandon = g_object_ref(clawt_lrg_switch(
		"Give up on a bootstrap that timed out", FALSE));

	content = clawt_lrg_form_new();
	clawt_lrg_form_add(content, "Account password", form->password,
		"Used once, for this, and never stored");
	clawt_lrg_form_add(content, NULL, form->reset,
		"Everyone who verified the agent sees its identity reset");
	clawt_lrg_form_add(content, NULL, form->abandon,
		"Only when the last one timed out: a key it sends later is not "
		"written");

	title = g_strdup_printf("Cross-signing for %s", agent);
	g_object_unref(clawt_lrg_dialog(app, title,
		"Makes the account's cross-signing keys and a recovery key. The "
		"recovery key is shown once and kept 0600 on the daemon's machine.",
		content, "Bootstrap", FALSE, on_bootstrap_response, form,
		bootstrap_form_free));
	g_object_unref(content);
}

/* ── Starting one ────────────────────────────────────────────────── */

static void
on_started(ClawtLrgApp *app, JsonNode *reply, const GError *error,
           gpointer user_data)
{
	(void)user_data;

	if (reply == NULL || error != NULL)
		return;

	/*
	 * The prompt opens on the card's decision.asked
	 * (lrg-verify-prompt.c), over whatever page is showing.
	 */
	clawt_lrg_toast(app, "Asked. The emoji open here when they arrive; the "
	                     "card is in Decisions too.");
}

static gboolean
on_start_response(ClawtLrgApp *app, LrgDialog *dialog, gint response,
                  gpointer user_data)
{
	VerifyForm *form = user_data;
	const gchar *agent = clawt_lrg_combo_id(form->agent);
	const gchar *user = clawt_lrg_entry_text(form->user);
	const gchar *device = clawt_lrg_entry_text(form->device);

	(void)response;

	if (agent == NULL || user == NULL || *user == '\0') {
		clawt_lrg_toast(app, "Choose the agent and name who to verify with");
		return FALSE;
	}

	return clawt_lrg_dialog_request(app, dialog, "matrix.verify.start",
		(device != NULL && *device != '\0')
			? clawt_ipc_payload_new("agent", agent, "user", user,
			                        "device", device, NULL)
			: clawt_ipc_payload_new("agent", agent, "user", user, NULL),
		on_started, NULL, NULL);
}

static void
on_agents(ClawtLrgApp *app, JsonNode *reply, const GError *error,
          gpointer user_data)
{
	JsonObject *root = clawt_ipc_reply_object(reply);
	JsonArray *agents;
	g_autoptr(GPtrArray) ids = g_ptr_array_new_with_free_func(g_free);
	VerifyForm *form;
	LrgWidget *content;
	LrgWidget *buttons;
	LrgWidget *bootstrap;
	LrgWidget *status;
	guint i;

	(void)user_data;

	if (root == NULL || error != NULL)
		return;

	agents = json_object_get_array_member(root, "agents");
	for (i = 0; agents != NULL && i < json_array_get_length(agents); i++)
		g_ptr_array_add(ids, g_strdup(clawt_ipc_payload_string(
			json_array_get_object_element(agents, i), "id")));
	g_ptr_array_add(ids, NULL);

	form = g_new0(VerifyForm, 1);
	form->agent = g_object_ref(clawt_lrg_combo(
		(const gchar *const *)ids->pdata, NULL,
		ids->len > 1 ? g_ptr_array_index(ids, 0) : NULL));
	form->user = g_object_ref(clawt_lrg_entry(NULL, "@someone:example.org"));
	form->device = g_object_ref(clawt_lrg_entry(NULL, "ABCDEFGHIJ"));

	content = clawt_lrg_vbox(12.0f);
	{
		LrgWidget *fields = clawt_lrg_form_new();

		clawt_lrg_form_add(fields, "Agent", form->agent, NULL);
		clawt_lrg_form_add(fields, "Verify with (user id)", form->user,
			NULL);
		clawt_lrg_form_add(fields, "Their device (optional)", form->device,
			"Without one, the request goes to an encrypted room you share");
		clawt_lrg_take(content, fields);
	}

	buttons = clawt_lrg_hbox(8.0f);
	bootstrap = clawt_lrg_button("Bootstrap cross-signing…", NULL,
	                             G_CALLBACK(on_bootstrap_clicked), app);
	status = clawt_lrg_button("Where is its recovery key?", NULL,
	                          G_CALLBACK(on_status_clicked), app);
	g_object_set_data(G_OBJECT(bootstrap), "form", form);
	g_object_set_data(G_OBJECT(status), "form", form);
	clawt_lrg_take(buttons, bootstrap);
	clawt_lrg_take(buttons, status);
	clawt_lrg_take(content, buttons);

	g_object_unref(clawt_lrg_dialog(app, "Device verification",
		"Verify an agent's Matrix device with somebody, or set up its "
		"cross-signing. When the emoji arrive they open over this "
		"window to compare; the card is in Decisions too.",
		content, "Start verification", FALSE, on_start_response, form,
		verify_form_free));
	g_object_unref(content);
}

void
clawt_lrg_matrix_verify_clicked(LrgButton *button, gpointer user_data)
{
	ClawtLrgApp *app = user_data;

	(void)button;

	clawt_lrg_request(app, "agent.list", NULL, CLAWT_LRG_REQUEST_NONE,
	                  on_agents, NULL, NULL);
}
