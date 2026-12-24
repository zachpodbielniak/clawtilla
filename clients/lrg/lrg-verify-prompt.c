/*
 * lrg-verify-prompt.c - The Matrix verification prompt, over whatever page is open
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * VENTURE #716.  Starting a verification from a Matrix integration's
 * editor used to end with a toast pointing at Decisions, where the seven
 * emoji were one line inside the card's question -- on a page nobody had
 * open, for a string that times out in minutes.  A verification card now
 * opens a modal of its own on whatever page is showing: the emoji large,
 * with their names, the three numbers beside them, and only the answers
 * the card offers.  Earlier states draw in the same modal (Accept for a
 * request, a bar while waiting), it redraws on every republish, and it
 * closes by itself saying how the flow ended.  The Decisions card stays,
 * for a window opened later.
 *
 * When to open, redraw and close is the library's ClawtVerifyPrompts, the
 * same tracker the GTK, web and CLI clients follow.  The list behind it
 * is one async decision.list per verification event (clawt_lrg_request,
 * never a wait in a frame), and the answers are async decision.answer.
 * Every peer string -- the user id, the device, an emoji's name -- is an
 * LrgLabel or an escaped paragraph: text, never markdown.
 */

#include "clawt-lrg.h"
#include "clawt-lrg-work-model.h"

/* The prompts this window shows, and the dialog drawing each. */
static struct {
	ClawtVerifyPrompts *tracker;
	GHashTable         *dialogs;   /* decision id -> LrgDialog (reffed) */
} verify;

/* How large an emoji is drawn: big enough to compare across a room. */
#define VERIFY_EMOJI_SIZE (44.0f)

/* Set while a close is the tracker's, so the response is not a dismissal. */
static gboolean closing_from_tracker = FALSE;

static void
ensure_state(void)
{
	if (verify.tracker != NULL)
		return;

	verify.tracker = clawt_verify_prompts_new();
	verify.dialogs = g_hash_table_new_full(g_str_hash, g_str_equal, g_free,
	                                       g_object_unref);
}

/* ── Answering ────────────────────────────────────────────────────── */

static void
on_answered(ClawtLrgApp *app, JsonNode *reply, const GError *error,
            gpointer user_data)
{
	LrgWidget *button = user_data;

	(void)error;

	/*
	 * A refusal is the request's own toast, and the button comes back:
	 * no card is redrawn for an answer the daemon did not take, so it
	 * would have stayed grey.  An answer that took is drawn when the
	 * card comes back with it as `sent`, or when the flow ends -- the
	 * daemon's word, not this client's guess.
	 */
	if (reply != NULL)
		return;

	lrg_widget_set_enabled(button, TRUE);
	clawt_lrg_app_wake(app);
}

static void
on_answer_clicked(LrgButton *button, gpointer user_data)
{
	ClawtLrgApp *app = user_data;
	const gchar *id = g_object_get_data(G_OBJECT(button), "decision");
	const gchar *wire = g_object_get_data(G_OBJECT(button), "answer");

	if (id == NULL || wire == NULL)
		return;

	lrg_widget_set_enabled(LRG_WIDGET(button), FALSE);
	clawt_lrg_request(app, "decision.answer",
	                  clawt_ipc_payload_new("decision", id,
	                                        "answer", wire,
	                                        "via", CLAWT_DECISION_VIA_INBOX,
	                                        NULL),
	                  CLAWT_LRG_REQUEST_NONE, on_answered,
	                  g_object_ref(button), g_object_unref);
}

/* ── Drawing ──────────────────────────────────────────────────────── */

/* One emoji over its name, both as plain labels. */
static LrgWidget *
emoji_cell(const gchar *symbol, const gchar *name)
{
	LrgWidget *cell = clawt_lrg_vbox(4.0f);
	LrgWidget *glyph = clawt_lrg_label(symbol, NULL);
	LrgWidget *label = clawt_lrg_label(name, "caption");

	lrg_label_set_font_size(LRG_LABEL(glyph), VERIFY_EMOJI_SIZE);
	lrg_widget_set_halign(glyph, LRG_ALIGN_CENTER);
	lrg_widget_set_halign(label, LRG_ALIGN_CENTER);
	clawt_lrg_take(cell, glyph);
	clawt_lrg_take(cell, label);

	return cell;
}

/*
 * The seven in two rows, four and three: seven across overflows a narrow
 * window, and a row of emoji that wraps by itself would put them out of
 * order.
 */
static LrgWidget *
emoji_grid(ClawtVerifyPrompt *prompt)
{
	LrgWidget *grid = clawt_lrg_vbox(12.0f);
	LrgWidget *row = NULL;
	guint i;

	for (i = 0; i < clawt_verify_prompt_get_emoji_count(prompt); i++) {
		if (i % 4 == 0) {
			row = clawt_lrg_hbox(20.0f);
			lrg_widget_set_halign(row, LRG_ALIGN_CENTER);
			clawt_lrg_take(grid, row);
		}

		clawt_lrg_take(row, emoji_cell(
			clawt_verify_prompt_get_emoji_symbol(prompt, i),
			clawt_verify_prompt_get_emoji_name(prompt, i)));
	}

	return grid;
}

/*
 * The modal's body for one state of the flow.  Built whole on each
 * change: a card moves on a handful of times, never per frame.
 */
LrgWidget *
clawt_lrg_verify_prompt_content(ClawtLrgApp       *app,
                                 ClawtVerifyPrompt *prompt)
{
	LrgWidget *box = clawt_lrg_vbox(14.0f);
	LrgWidget *buttons;
	g_autofree gchar *numbers = NULL;
	const gchar * const *answers;
	const gchar *hint;
	guint i;

	clawt_lrg_take(box, clawt_lrg_paragraph(
		clawt_verify_prompt_status(prompt), NULL));

	switch (clawt_verify_prompt_get_stage(prompt)) {
	case CLAWT_VERIFY_STAGE_COMPARE:
		clawt_lrg_take(box, emoji_grid(prompt));
		numbers = clawt_verify_prompt_decimals_line(prompt);
		if (numbers != NULL)
			clawt_lrg_take(box, clawt_lrg_paragraph(numbers, "muted"));
		break;
	case CLAWT_VERIFY_STAGE_WAITING:
		{
			LrgProgressBar *bar = lrg_progress_bar_new();

			lrg_progress_bar_set_indeterminate(bar, TRUE);
			clawt_lrg_take(box, LRG_WIDGET(bar));
		}
		break;
	case CLAWT_VERIFY_STAGE_REQUESTED:
	case CLAWT_VERIFY_STAGE_INCOMPLETE:
		break;
	}

	hint = clawt_verify_prompt_get_hint(prompt);
	if (hint != NULL)
		clawt_lrg_take(box, clawt_lrg_paragraph(hint, "muted"));

	/* Only what the card offers: the daemon would refuse anything else. */
	buttons = clawt_lrg_hbox(8.0f);
	lrg_widget_set_halign(buttons, LRG_ALIGN_END);
	answers = clawt_verify_prompt_get_answers(prompt);

	for (i = 0; answers != NULL && answers[i] != NULL; i++) {
		const gchar *style = NULL;
		LrgWidget *button;

		if (g_strcmp0(answers[i], "match") == 0 ||
		    g_strcmp0(answers[i], "accept") == 0)
			style = "primary";
		else if (g_strcmp0(answers[i], "mismatch") == 0)
			style = "danger";

		button = clawt_lrg_button(clawt_verify_answer_label(answers[i]),
		                          style, G_CALLBACK(on_answer_clicked), app);
		g_object_set_data_full(G_OBJECT(button), "decision",
			g_strdup(clawt_verify_prompt_get_decision_id(prompt)), g_free);
		g_object_set_data_full(G_OBJECT(button), "answer",
			g_strdup(answers[i]), g_free);

		/* An answer already on its way is not sent twice. */
		if (clawt_verify_prompt_get_sent(prompt) != NULL)
			lrg_widget_set_enabled(button, FALSE);

		clawt_lrg_take(buttons, button);
	}

	clawt_lrg_take(box, buttons);

	return box;
}

/*
 * Closed by the person (Escape, or Close) while the flow is still open:
 * not opened again for this flow.  The Decisions card stays.
 */
static void
on_prompt_response(LrgDialog *dialog, gint response, gpointer user_data)
{
	const gchar *id = g_object_get_data(G_OBJECT(dialog), "decision");

	(void)response;
	(void)user_data;

	if (id == NULL || closing_from_tracker)
		return;

	clawt_verify_prompts_dismiss(verify.tracker, id);
	g_hash_table_remove(verify.dialogs, id);
}

static void
clawt_lrg_verify_prompt_open(ClawtLrgApp *app, ClawtVerifyPrompt *prompt)
{
	g_autofree gchar *heading = clawt_verify_prompt_heading(prompt);
	const gchar *id = clawt_verify_prompt_get_decision_id(prompt);
	LrgDialog *dialog = lrg_dialog_new(heading, NULL);

	lrg_dialog_set_content(dialog, clawt_lrg_verify_prompt_content(app,
	                                                                prompt));
	lrg_dialog_add_button(dialog, "Close", LRG_DIALOG_RESPONSE_CLOSE, FALSE);
	g_object_set_data_full(G_OBJECT(dialog), "decision", g_strdup(id),
	                       g_free);
	g_signal_connect(dialog, "response", G_CALLBACK(on_prompt_response),
	                 NULL);
	g_hash_table_replace(verify.dialogs, g_strdup(id), dialog);

	lrg_widget_set_appear(LRG_WIDGET(dialog), LRG_APPEAR_POP, 0.0f);
	lrg_dialog_present(dialog, app->canvas);
	clawt_lrg_app_wake(app);
}

static void
prompt_redraw(ClawtLrgApp *app, ClawtVerifyPrompt *prompt)
{
	LrgDialog *dialog = g_hash_table_lookup(verify.dialogs,
		clawt_verify_prompt_get_decision_id(prompt));
	g_autofree gchar *heading = NULL;

	if (dialog == NULL) {
		clawt_lrg_verify_prompt_open(app, prompt);
		return;
	}

	heading = clawt_verify_prompt_heading(prompt);
	lrg_dialog_set_title(dialog, heading);
	lrg_dialog_set_content(dialog, clawt_lrg_verify_prompt_content(app,
	                                                                prompt));
	clawt_lrg_app_wake(app);
}

static void
prompt_close(ClawtLrgApp *app, ClawtVerifyChange *change)
{
	const gchar *id = clawt_verify_prompt_get_decision_id(change->prompt);
	LrgDialog *dialog = g_hash_table_lookup(verify.dialogs, id);
	g_autofree gchar *heading = clawt_verify_prompt_heading(change->prompt);
	g_autofree gchar *said = g_strdup_printf("%s: %s", heading,
	                                         change->outcome_text);

	if (dialog != NULL) {
		closing_from_tracker = TRUE;
		if (lrg_dialog_get_presented(dialog))
			clawt_lrg_dialog_close(dialog);
		closing_from_tracker = FALSE;
		g_hash_table_remove(verify.dialogs, id);
	}

	clawt_lrg_toast(app, said);
	clawt_lrg_app_wake(app);
}

static void
apply_change(ClawtLrgApp *app, ClawtVerifyChange *change)
{
	switch (change->kind) {
	case CLAWT_VERIFY_CHANGE_OPEN:
		clawt_lrg_verify_prompt_open(app, change->prompt);
		break;
	case CLAWT_VERIFY_CHANGE_UPDATE:
		prompt_redraw(app, change->prompt);
		break;
	case CLAWT_VERIFY_CHANGE_CLOSE:
		prompt_close(app, change);
		break;
	}
}

/* ── Following the cards ──────────────────────────────────────────── */

void
clawt_lrg_verify_prompt_take_list(ClawtLrgApp *app, JsonArray *decisions)
{
	g_autoptr(GPtrArray) changes = NULL;
	guint i;

	ensure_state();
	changes = clawt_verify_prompts_take_list(verify.tracker, decisions, NULL);

	for (i = 0; i < changes->len; i++)
		apply_change(app, g_ptr_array_index(changes, i));
}

void
clawt_lrg_verify_prompt_take_settled(ClawtLrgApp *app,
                                     const gchar *decision_id,
                                     const gchar *answer)
{
	ClawtVerifyChange *change;

	ensure_state();
	change = clawt_verify_prompts_take_settled(verify.tracker, decision_id,
	                                           answer);

	if (change == NULL)
		return;

	apply_change(app, change);
	clawt_verify_change_free(change);
}

static void
on_listed(ClawtLrgApp *app, JsonNode *reply, const GError *error,
          gpointer user_data)
{
	(void)user_data;

	/* No answer is no news: an unreachable daemon is the banner's. */
	if (reply == NULL || error != NULL)
		return;

	clawt_lrg_verify_prompt_take_list(app,
	                                  clawt_lrg_decision_items(reply, NULL));
}

void
clawt_lrg_verify_prompt_event(ClawtLrgApp *app, ClawtEvent *event)
{
	const gchar *kind = clawt_event_get_kind(event);
	const gchar *id = clawt_event_get_detail(event, "decision");

	if (!clawt_verify_decision_id_is_one(id))
		return;

	/*
	 * A settled card closes its prompt with the event's own answer;
	 * anything else about one (asked, which every republish is) is a
	 * reason to read the list again, off the frame.
	 */
	if (g_strcmp0(kind, "decision.settled") == 0) {
		clawt_lrg_verify_prompt_take_settled(
			app, id, clawt_event_get_detail(event, "answer"));
		return;
	}

	if (g_str_has_prefix(kind != NULL ? kind : "", "decision."))
		clawt_lrg_request(app, "decision.list", NULL, CLAWT_LRG_QUIET,
		                  on_listed, NULL, NULL);
}
