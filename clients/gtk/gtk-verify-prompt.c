/*
 * gtk-verify-prompt.c - The Matrix verification prompt, as a dialog
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * VENTURE #716.  Starting a verification from the integration page
 * worked, and then the emoji never appeared: they were one line in the
 * question of a card on the Decisions page, which nobody had open, for a
 * string that times out in minutes.  Now a `decision.asked` about a
 * verification card opens a dialog over whatever page is showing -- the
 * seven emoji large, with their names, the three numbers beside them,
 * and only the answers the card offers -- which follows the flow through
 * its states and closes by itself when the card settles or goes, saying
 * how it ended.  The Decisions card stays, for a window opened later.
 *
 * What it shows and when is ClawtVerifyPrompts' to decide
 * (src/decision/clawt-verify-prompt.c); this file only draws it.  Every
 * request here is asynchronous: the listing and the answer both leave
 * the window's loop running.  Every peer string is a label with markup
 * off -- the emoji are sized with a Pango attribute, not with markup.
 */

#include "clawt-window-private.h"

/* One dialog's own state, owned by the dialog ("verify-prompt"). */
typedef struct {
	ClawtWindow *window;       /* borrowed: the dialog is the window's */
	gchar       *decision_id;
	GtkWidget   *body;         /* rebuilt on every redraw */
	gboolean     answering;    /* an answer is on its way */
} PromptDialog;

static void
prompt_dialog_free(gpointer data)
{
	PromptDialog *dialog = data;

	g_free(dialog->decision_id);
	g_free(dialog);
}

/* A label that is text and nothing else, whatever a peer put in it. */
static GtkWidget *
text_label(const gchar *text, gboolean wrap)
{
	GtkWidget *label = gtk_label_new(NULL);

	gtk_label_set_use_markup(GTK_LABEL(label), FALSE);
	gtk_label_set_text(GTK_LABEL(label), text != NULL ? text : "");
	gtk_label_set_wrap(GTK_LABEL(label), wrap);
	gtk_label_set_xalign(GTK_LABEL(label), 0.0f);

	return label;
}

/* Sized by attribute, so a glyph never passes through a markup parser. */
static void
label_scale(GtkWidget *label, gdouble scale)
{
	PangoAttrList *attrs = pango_attr_list_new();

	pango_attr_list_insert(attrs, pango_attr_scale_new(scale));
	gtk_label_set_attributes(GTK_LABEL(label), attrs);
	pango_attr_list_unref(attrs);
}

/* The seven, large, each with its name under it. */
static GtkWidget *
emoji_grid(ClawtVerifyPrompt *prompt)
{
	GtkWidget *grid = gtk_grid_new();
	guint i;

	gtk_grid_set_column_spacing(GTK_GRID(grid), 18);
	gtk_grid_set_row_spacing(GTK_GRID(grid), 4);
	gtk_widget_set_halign(grid, GTK_ALIGN_CENTER);
	gtk_widget_add_css_class(grid, "clawt-verify-emoji");

	for (i = 0; i < clawt_verify_prompt_get_emoji_count(prompt); i++) {
		GtkWidget *symbol = text_label(
			clawt_verify_prompt_get_emoji_symbol(prompt, i), FALSE);
		GtkWidget *name = text_label(
			clawt_verify_prompt_get_emoji_name(prompt, i), FALSE);

		label_scale(symbol, 3.0);
		gtk_label_set_xalign(GTK_LABEL(symbol), 0.5f);
		gtk_label_set_xalign(GTK_LABEL(name), 0.5f);
		gtk_widget_add_css_class(name, "caption");
		gtk_grid_attach(GTK_GRID(grid), symbol, (gint)i, 0, 1, 1);
		gtk_grid_attach(GTK_GRID(grid), name, (gint)i, 1, 1, 1);
	}

	return grid;
}

static void prompt_draw(PromptDialog *dialog, ClawtVerifyPrompt *prompt);

typedef struct {
	ClawtWindow *window;    /* reffed */
	GWeakRef     dialog;    /* the AdwDialog, gone if it was closed */
} AnswerCall;

static void
on_prompt_answered(GObject *source, GAsyncResult *result, gpointer user_data)
{
	AnswerCall *call = user_data;
	g_autoptr(GError) error = NULL;
	g_autoptr(JsonNode) reply = NULL;
	g_autoptr(AdwDialog) dialog = NULL;
	g_autofree gchar *toast = NULL;
	PromptDialog *state;

	reply = clawt_client_request_finish(CLAWT_CLIENT(source), result, &error);
	toast = clawt_ipc_reply_toast_text(error, reply);

	if (toast != NULL)
		clawt_window_toast(call->window, toast);

	dialog = g_weak_ref_get(&call->dialog);
	state = (dialog != NULL)
		? g_object_get_data(G_OBJECT(dialog), "verify-prompt") : NULL;

	/*
	 * Taken: the republish that follows says "sent" and redraws.  Not
	 * taken: the buttons come back, so the person can answer again.
	 */
	if (state != NULL) {
		state->answering = FALSE;

		if (reply == NULL) {
			ClawtVerifyPrompt *prompt = clawt_verify_prompts_get(
				call->window->verify_prompts, state->decision_id);

			if (prompt != NULL)
				prompt_draw(state, prompt);
		}
	}

	g_object_unref(call->window);
	g_weak_ref_clear(&call->dialog);
	g_free(call);
}

static void
on_prompt_answer(GtkButton *button, gpointer user_data)
{
	PromptDialog *state = user_data;
	const gchar *wire = g_object_get_data(G_OBJECT(button), "wire");
	AdwDialog *dialog;
	AnswerCall *call;

	if (state->answering || wire == NULL || state->window->client == NULL)
		return;

	dialog = ADW_DIALOG(gtk_widget_get_ancestor(GTK_WIDGET(button),
	                                            ADW_TYPE_DIALOG));
	state->answering = TRUE;
	gtk_widget_set_sensitive(state->body, FALSE);

	call = g_new0(AnswerCall, 1);
	call->window = g_object_ref(state->window);
	g_weak_ref_init(&call->dialog, dialog);

	clawt_client_request_async(state->window->client, "decision.answer",
		clawt_build_payload("decision", state->decision_id,
		                    "answer", wire,
		                    "via", CLAWT_DECISION_VIA_INBOX, NULL),
		NULL, on_prompt_answered, call);
}

/* Everything inside the dialog, drawn again from @prompt. */
static void
prompt_draw(PromptDialog *dialog, ClawtVerifyPrompt *prompt)
{
	GtkWidget *child;
	GtkWidget *buttons;
	g_autofree gchar *heading = clawt_verify_prompt_heading(prompt);
	g_autofree gchar *numbers = clawt_verify_prompt_decimals_line(prompt);
	const gchar * const *answers = clawt_verify_prompt_get_answers(prompt);
	ClawtVerifyStage stage = clawt_verify_prompt_get_stage(prompt);
	guint i;

	while ((child = gtk_widget_get_first_child(dialog->body)) != NULL)
		gtk_box_remove(GTK_BOX(dialog->body), child);

	child = text_label(heading, TRUE);
	gtk_widget_add_css_class(child, "heading");
	gtk_box_append(GTK_BOX(dialog->body), child);
	gtk_box_append(GTK_BOX(dialog->body),
	               text_label(clawt_verify_prompt_status(prompt), TRUE));

	if (stage == CLAWT_VERIFY_STAGE_COMPARE)
		gtk_box_append(GTK_BOX(dialog->body), emoji_grid(prompt));

	if (stage == CLAWT_VERIFY_STAGE_COMPARE && numbers != NULL) {
		child = text_label(numbers, TRUE);
		gtk_label_set_xalign(GTK_LABEL(child), 0.5f);
		gtk_widget_add_css_class(child, "dim-label");
		gtk_box_append(GTK_BOX(dialog->body), child);
	}

	if (stage == CLAWT_VERIFY_STAGE_WAITING ||
	    clawt_verify_prompt_get_sent(prompt) != NULL) {
		child = gtk_spinner_new();
		gtk_spinner_start(GTK_SPINNER(child));
		gtk_box_append(GTK_BOX(dialog->body), child);
	}

	if (clawt_verify_prompt_get_hint(prompt) != NULL) {
		g_autofree gchar *note = g_strdup_printf(
			"Note: %s", clawt_verify_prompt_get_hint(prompt));

		child = text_label(note, TRUE);
		gtk_widget_add_css_class(child, "dim-label");
		gtk_box_append(GTK_BOX(dialog->body), child);
	}

	buttons = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
	gtk_widget_set_halign(buttons, GTK_ALIGN_END);
	gtk_widget_set_margin_top(buttons, 8);

	/* An answer already sent waits for its acknowledgement: no buttons. */
	for (i = 0; answers != NULL && answers[i] != NULL &&
	            clawt_verify_prompt_get_sent(prompt) == NULL; i++) {
		GtkWidget *button = gtk_button_new_with_label(
			clawt_verify_answer_label(answers[i]));

		g_object_set_data_full(G_OBJECT(button), "wire",
		                       g_strdup(answers[i]), g_free);

		if (g_strcmp0(answers[i], "match") == 0 ||
		    g_strcmp0(answers[i], "accept") == 0)
			gtk_widget_add_css_class(button, "suggested-action");
		else if (g_strcmp0(answers[i], "mismatch") == 0)
			gtk_widget_add_css_class(button, "destructive-action");

		g_signal_connect(button, "clicked", G_CALLBACK(on_prompt_answer),
		                 dialog);
		gtk_box_append(GTK_BOX(buttons), button);
	}

	gtk_box_append(GTK_BOX(dialog->body), buttons);
	gtk_widget_set_sensitive(dialog->body, !dialog->answering);
}

/*
 * Closed by the person while the flow goes on: not opened again for it.
 * A close this file makes takes the dialog out of the table first, so
 * only the person's own close finds it still there.
 */
static void
on_prompt_closed(AdwDialog *dialog, gpointer user_data)
{
	ClawtWindow *self = user_data;
	PromptDialog *state = g_object_get_data(G_OBJECT(dialog),
	                                        "verify-prompt");

	if (state == NULL || self->verify_dialogs == NULL)
		return;

	if (g_hash_table_lookup(self->verify_dialogs, state->decision_id) !=
	    dialog)
		return;

	g_hash_table_remove(self->verify_dialogs, state->decision_id);
	clawt_verify_prompts_dismiss(self->verify_prompts, state->decision_id);
}

/**
 * clawt_gtk_verify_prompt_open:
 * @self: the window
 * @prompt: the card to prompt
 *
 * Opens the dialog for @prompt over whatever page is showing.
 */
void
clawt_gtk_verify_prompt_open(
	ClawtWindow       *self,
	ClawtVerifyPrompt *prompt
){
	AdwDialog *dialog = adw_dialog_new();
	GtkWidget *toolbar = adw_toolbar_view_new();
	PromptDialog *state = g_new0(PromptDialog, 1);

	state->window = self;
	state->decision_id = g_strdup(clawt_verify_prompt_get_decision_id(prompt));
	state->body = gtk_box_new(GTK_ORIENTATION_VERTICAL, 12);
	gtk_widget_set_margin_start(state->body, 24);
	gtk_widget_set_margin_end(state->body, 24);
	gtk_widget_set_margin_top(state->body, 12);
	gtk_widget_set_margin_bottom(state->body, 24);

	adw_dialog_set_title(dialog, "Verify a Matrix device");
	adw_dialog_set_content_width(dialog, 560);
	adw_toolbar_view_add_top_bar(ADW_TOOLBAR_VIEW(toolbar),
	                             adw_header_bar_new());
	adw_toolbar_view_set_content(ADW_TOOLBAR_VIEW(toolbar), state->body);
	adw_dialog_set_child(dialog, toolbar);
	g_object_set_data_full(G_OBJECT(dialog), "verify-prompt", state,
	                       prompt_dialog_free);
	g_signal_connect(dialog, "closed", G_CALLBACK(on_prompt_closed), self);

	prompt_draw(state, prompt);
	g_hash_table_replace(self->verify_dialogs, g_strdup(state->decision_id),
	                     dialog);
	clawt_gtk_present_dialog(dialog, GTK_WIDGET(self));
}

void
clawt_gtk_verify_prompts_forget(
	ClawtWindow *self
){
	g_hash_table_remove_all(self->verify_dialogs);
	g_clear_pointer(&self->verify_prompts, clawt_verify_prompts_free);
	self->verify_prompts = clawt_verify_prompts_new();
}

/* One thing the tracker said to do. */
static void
apply_change(ClawtWindow *self, ClawtVerifyChange *change)
{
	const gchar *id = clawt_verify_prompt_get_decision_id(change->prompt);
	AdwDialog *dialog = g_hash_table_lookup(self->verify_dialogs, id);

	switch (change->kind) {
	case CLAWT_VERIFY_CHANGE_OPEN:
		if (dialog == NULL)
			clawt_gtk_verify_prompt_open(self, change->prompt);
		break;
	case CLAWT_VERIFY_CHANGE_UPDATE:
		if (dialog != NULL)
			prompt_draw(g_object_get_data(G_OBJECT(dialog), "verify-prompt"),
			            change->prompt);
		break;
	case CLAWT_VERIFY_CHANGE_CLOSE:
		{
			g_autofree gchar *heading =
				clawt_verify_prompt_heading(change->prompt);
			g_autofree gchar *said = g_strdup_printf("%s: %s", heading,
				change->outcome_text);

			if (dialog != NULL) {
				g_object_ref(dialog);
				g_hash_table_remove(self->verify_dialogs, id);
				adw_dialog_force_close(dialog);
				g_object_unref(dialog);
			}

			clawt_window_toast(self, said);
		}
		break;
	}
}

static void
on_verify_listed(GObject *source, GAsyncResult *result, gpointer user_data)
{
	g_autoptr(ClawtWindow) self = user_data;
	g_autoptr(GError) error = NULL;
	g_autoptr(JsonNode) reply = NULL;
	g_autoptr(GPtrArray) changes = NULL;
	JsonObject *root;
	JsonArray *decisions = NULL;
	guint i;

	reply = clawt_client_request_finish(CLAWT_CLIENT(source), result, &error);

	/*
	 * A window closed meanwhile has no prompts to draw, and one that has
	 * gone to another daemon has none of this one's.
	 */
	if (reply == NULL || self->verify_prompts == NULL ||
	    (gpointer)self->client != (gpointer)source)
		return;

	root = clawt_payload_of(reply);

	if (root != NULL && json_object_has_member(root, "decisions") &&
	    JSON_NODE_HOLDS_ARRAY(json_object_get_member(root, "decisions")))
		decisions = json_object_get_array_member(root, "decisions");

	changes = clawt_verify_prompts_take_list(self->verify_prompts, decisions,
	                                         NULL);

	for (i = 0; i < changes->len; i++)
		apply_change(self, g_ptr_array_index(changes, i));
}

/**
 * clawt_gtk_verify_prompt_on_event:
 * @self: the window
 * @event: a `decision.*` event
 *
 * A verification card asked or moved on: the open decisions are read,
 * asynchronously, and the prompts follow.  One settled: its prompt
 * closes with how it ended.  Any other decision is not this file's.
 */
void
clawt_gtk_verify_prompt_on_event(
	ClawtWindow *self,
	ClawtEvent  *event
){
	const gchar *kind = clawt_event_get_kind(event);
	const gchar *id = clawt_event_get_detail(event, "decision");

	if (!clawt_verify_decision_id_is_one(id) || self->verify_prompts == NULL)
		return;

	if (g_strcmp0(kind, "decision.settled") == 0) {
		ClawtVerifyChange *change = clawt_verify_prompts_take_settled(
			self->verify_prompts, id,
			clawt_event_get_detail(event, "answer"));

		if (change != NULL) {
			apply_change(self, change);
			clawt_verify_change_free(change);
		}
		return;
	}

	if (g_strcmp0(kind, "decision.asked") != 0 || self->client == NULL)
		return;

	clawt_client_request_async(self->client, "decision.list", NULL, NULL,
	                           on_verify_listed, g_object_ref(self));
}
