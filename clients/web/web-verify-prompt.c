/*
 * web-verify-prompt.c - The Matrix verification prompt over any page
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * VENTURE #716.  Starting a verification from the integration page used
 * to end in "Asked. The verification is in Decisions": the emoji reached
 * the operator only as one line of a card's question on a page they had
 * not opened, for a string that times out in minutes.  Now every full
 * page carries an empty slot (clawt_web_verify_slot_new(), web-ui.c),
 * every `decision.*` event about a verification card goes out as
 * `verify` (web-app.c), and the slot answers it by asking /verify/prompt,
 * which draws a dialog over whatever page is open: Accept for a request,
 * a wait while the two sides get ready, the seven emoji large with their
 * names and the three numbers to compare, and when it ends, how.
 *
 * What the dialog shows and when it opens or closes is the library's
 * (ClawtVerifyPrompt, ClawtVerifyPrompts), shared with GTK, lrg and the
 * CLI.  What is this file's is where the tracker lives: one per page,
 * named by a token the page was drawn with.  Not one per web app --
 * two tabs would then share one "shown" set, and the tab that asked
 * second would be told nothing had changed and draw nothing.  Not one
 * per SSE connection either: the fragment is an ordinary GET, and
 * nothing in it says which stream the browser is holding.  Pages are
 * forgotten when nobody has asked for them for half an hour, and only so
 * many are kept.
 *
 * Every daemon call here is asynchronous and the page is a deferred
 * response, so the web server's loop never waits on the daemon for a
 * prompt.  Every peer string -- the user and device ids, the emoji and
 * their names, the hint -- is set as text on a typed element, never
 * appended to markup.
 */

#include "web-pages.h"

#include <string.h>

/* A page not asked about for this long is forgotten. */
#define WEB_VERIFY_PAGE_IDLE_US (30 * 60 * G_USEC_PER_SEC)

/* The most pages whose prompts are kept at once. */
#define WEB_VERIFY_PAGES_MAX (32)

/* A prompt that ended, drawn once with how it ended. */
typedef struct {
	gchar *heading;
	gchar *outcome;
} VerifyClosing;

static void
verify_closing_free(gpointer data)
{
	VerifyClosing *closing = data;

	g_free(closing->heading);
	g_free(closing->outcome);
	g_free(closing);
}

/* One page's prompts. */
typedef struct {
	ClawtVerifyPrompts *tracker;
	GPtrArray          *shown;    /* decision ids, in the order opened */
	GPtrArray          *closing;  /* VerifyClosing, not drawn yet */
	gchar              *notice;   /* a refused answer, drawn once */
	gint64              touched;
} VerifyPage;

static void
verify_page_free(gpointer data)
{
	VerifyPage *page = data;

	clawt_verify_prompts_free(page->tracker);
	g_ptr_array_unref(page->shown);
	g_ptr_array_unref(page->closing);
	g_free(page->notice);
	g_free(page);
}

/* The pages, on the app: token -> VerifyPage. */
static GHashTable *
verify_pages(ClawtWebApp *app)
{
	GHashTable *pages = g_object_get_data(G_OBJECT(app), "verify-pages");

	if (pages == NULL) {
		pages = g_hash_table_new_full(g_str_hash, g_str_equal, g_free,
		                              verify_page_free);
		g_object_set_data_full(G_OBJECT(app), "verify-pages", pages,
		                       (GDestroyNotify)g_hash_table_unref);
	}

	return pages;
}

/*
 * The page @token names, made on first use.  A token is what the page
 * was drawn with, a UUID; anything else is not one of ours and names no
 * page, so a request cannot grow the table with keys of its choosing.
 */
static VerifyPage *
verify_page_get(ClawtWebApp *app, const gchar *token)
{
	GHashTable *pages;
	VerifyPage *page;
	GHashTableIter iter;
	gpointer key;
	gpointer value;
	gint64 now = g_get_monotonic_time();

	if (token == NULL || !g_uuid_string_is_valid(token))
		return NULL;

	pages = verify_pages(app);

	/* Forgotten: closed tabs say nothing at the HTTP level. */
	g_hash_table_iter_init(&iter, pages);
	while (g_hash_table_iter_next(&iter, &key, &value)) {
		if (now - ((VerifyPage *)value)->touched > WEB_VERIFY_PAGE_IDLE_US)
			g_hash_table_iter_remove(&iter);
	}

	page = g_hash_table_lookup(pages, token);

	if (page == NULL) {
		/* At the limit, the page asked about longest ago goes. */
		while (g_hash_table_size(pages) >= WEB_VERIFY_PAGES_MAX) {
			gpointer oldest = NULL;
			gint64 when = G_MAXINT64;

			g_hash_table_iter_init(&iter, pages);
			while (g_hash_table_iter_next(&iter, &key, &value)) {
				if (((VerifyPage *)value)->touched < when) {
					when = ((VerifyPage *)value)->touched;
					oldest = key;
				}
			}
			g_hash_table_remove(pages, oldest);
		}

		page = g_new0(VerifyPage, 1);
		page->tracker = clawt_verify_prompts_new();
		page->shown = g_ptr_array_new_with_free_func(g_free);
		page->closing = g_ptr_array_new_with_free_func(verify_closing_free);
		g_hash_table_insert(pages, g_strdup(token), page);
	}

	page->touched = now;

	return page;
}

static void
verify_page_drop_shown(VerifyPage *page, const gchar *decision_id)
{
	guint i;

	for (i = 0; i < page->shown->len; i++) {
		if (g_strcmp0(g_ptr_array_index(page->shown, i), decision_id) == 0) {
			g_ptr_array_remove_index(page->shown, i);
			return;
		}
	}
}

/* One change from the tracker, applied to what the page draws. */
static void
verify_page_apply(VerifyPage *page, ClawtVerifyChange *change)
{
	const gchar *id = clawt_verify_prompt_get_decision_id(change->prompt);

	switch (change->kind) {
	case CLAWT_VERIFY_CHANGE_OPEN:
		g_ptr_array_add(page->shown, g_strdup(id));
		break;
	case CLAWT_VERIFY_CHANGE_UPDATE:
		/* drawn from the tracker, which already holds the new one */
		break;
	case CLAWT_VERIFY_CHANGE_CLOSE: {
		VerifyClosing *closing = g_new0(VerifyClosing, 1);

		closing->heading = clawt_verify_prompt_heading(change->prompt);
		closing->outcome = g_strdup(change->outcome_text);
		g_ptr_array_add(page->closing, closing);
		verify_page_drop_shown(page, id);
		break;
	}
	}
}

/*
 * What the daemon says now: first how cards ended (the settled answers
 * the app kept from the event stream), then the listing.  Settled first,
 * so a card that closed is closed saying how, not opened again by a
 * listing read just before it closed.
 */
static void
verify_page_take(ClawtWebApp *app, VerifyPage *page, JsonArray *decisions)
{
	GHashTable *settled = clawt_web_app_verify_settled(app);
	GHashTableIter iter;
	gpointer key;
	gpointer value;
	g_autoptr(GPtrArray) changes = NULL;
	guint i;

	g_hash_table_iter_init(&iter, settled);
	while (g_hash_table_iter_next(&iter, &key, &value)) {
		const gchar *answer = value;
		ClawtVerifyChange *close = clawt_verify_prompts_take_settled(
			page->tracker, key,
			(answer != NULL && answer[0] != '\0') ? answer : NULL);

		if (close != NULL) {
			verify_page_apply(page, close);
			clawt_verify_change_free(close);
		}
	}

	changes = clawt_verify_prompts_take_list(page->tracker, decisions, NULL);

	for (i = 0; i < changes->len; i++)
		verify_page_apply(page, g_ptr_array_index(changes, i));
}

/* ── Drawing ─────────────────────────────────────────────────────── */

/* A text element of @tag with @css_class, set as text: never markup. */
static HtmxElement *
verify_text(HtmxElement *element, const gchar *text, const gchar *css_class)
{
	htmx_node_set_text_content(HTMX_NODE(element), text != NULL ? text : "");

	if (css_class != NULL)
		htmx_element_add_class(element, css_class);

	return element;
}

/* A hidden input, its value escaped by the element. */
static HtmxElement *
verify_hidden(const gchar *name, const gchar *value)
{
	HtmxInput *input = htmx_input_new(HTMX_INPUT_HIDDEN);

	htmx_input_set_name(input, name);
	htmx_input_set_value(input, value != NULL ? value : "");

	return HTMX_ELEMENT(input);
}

/*
 * A one-button form that posts to @action and swaps the slot with the
 * answer.  A form with hidden inputs rather than hx-vals, so the decision
 * id and the page token are escaped by the elements that carry them and
 * no JSON is ever spelled out in an attribute.
 */
static HtmxElement *
verify_button_form(const gchar *action, const gchar *token,
                   const gchar *decision, const gchar *answer,
                   const gchar *label, const gchar *variant)
{
	HtmxForm *form = htmx_form_new();
	HtmxButton *button = clawt_web_button(label, variant);
	g_autofree gchar *target = g_strconcat("#", CLAWT_WEB_VERIFY_SLOT_ID,
	                                       NULL);

	htmx_element_set_attribute(HTMX_ELEMENT(form), "hx-post", action);
	htmx_element_set_attribute(HTMX_ELEMENT(form), "hx-target", target);
	htmx_element_set_attribute(HTMX_ELEMENT(form), "hx-swap", "outerHTML");
	htmx_element_add_class(HTMX_ELEMENT(form), "verify-action");
	clawt_web_add(form, verify_hidden("page", token));
	clawt_web_add(form, verify_hidden("decision", decision));
	if (answer != NULL)
		clawt_web_add(form, verify_hidden("answer", answer));
	htmx_element_set_attribute(HTMX_ELEMENT(button), "type", "submit");
	clawt_web_add(form, button);

	return HTMX_ELEMENT(form);
}

/* The seven emoji, large, each over its name. */
static HtmxElement *
verify_emoji_grid(ClawtVerifyPrompt *prompt)
{
	HtmxDiv *grid = htmx_div_new();
	guint i;

	htmx_element_add_class(HTMX_ELEMENT(grid), "verify-emoji");

	for (i = 0; i < clawt_verify_prompt_get_emoji_count(prompt); i++) {
		HtmxDiv *cell = htmx_div_new();

		htmx_element_add_class(HTMX_ELEMENT(cell), "verify-emoji-cell");
		clawt_web_add(cell, verify_text(HTMX_ELEMENT(htmx_span_new()),
			clawt_verify_prompt_get_emoji_symbol(prompt, i),
			"verify-symbol"));
		clawt_web_add(cell, verify_text(HTMX_ELEMENT(htmx_span_new()),
			clawt_verify_prompt_get_emoji_name(prompt, i), "verify-name"));
		clawt_web_add(grid, cell);
	}

	return HTMX_ELEMENT(grid);
}

/* One open prompt: who, where it is, what to compare, and the answers. */
static HtmxElement *
verify_section(const gchar *token, ClawtVerifyPrompt *prompt)
{
	HtmxDiv *section = htmx_div_new();
	g_autofree gchar *heading = clawt_verify_prompt_heading(prompt);
	const gchar *const *answers = clawt_verify_prompt_get_answers(prompt);
	ClawtVerifyStage stage = clawt_verify_prompt_get_stage(prompt);
	HtmxDiv *row = htmx_div_new();
	guint i;

	htmx_element_add_class(HTMX_ELEMENT(section), "verify-flow");
	clawt_web_add(section, verify_text(HTMX_ELEMENT(htmx_heading_new(2)),
	                                   heading, "verify-heading"));

	if (stage == CLAWT_VERIFY_STAGE_WAITING &&
	    clawt_verify_prompt_get_sent(prompt) == NULL) {
		HtmxSpan *spinner = htmx_span_new();

		htmx_element_add_class(HTMX_ELEMENT(spinner), "verify-spinner");
		htmx_element_set_attribute(HTMX_ELEMENT(spinner), "aria-hidden",
		                           "true");
		clawt_web_add(section, spinner);
	}

	clawt_web_add(section, clawt_web_text(clawt_verify_prompt_status(prompt),
	                                      "verify-status"));

	if (stage == CLAWT_VERIFY_STAGE_COMPARE) {
		g_autofree gchar *numbers =
			clawt_verify_prompt_decimals_line(prompt);

		clawt_web_add(section, verify_emoji_grid(prompt));

		if (numbers != NULL)
			clawt_web_add(section, clawt_web_text(numbers,
			                                      "verify-decimals"));
	}

	if (clawt_verify_prompt_get_hint(prompt) != NULL)
		clawt_web_add(section, clawt_web_text(
			clawt_verify_prompt_get_hint(prompt), "small muted"));

	/* Only what the card offers now; the daemon would refuse the rest. */
	htmx_element_add_class(HTMX_ELEMENT(row), "btn-row");

	for (i = 0; answers != NULL && answers[i] != NULL; i++) {
		const gchar *variant = "secondary";

		if (g_strcmp0(answers[i], "match") == 0 ||
		    g_strcmp0(answers[i], "accept") == 0)
			variant = "primary";
		else if (g_strcmp0(answers[i], "mismatch") == 0)
			variant = "danger";

		clawt_web_add(row, verify_button_form("/verify/prompt/answer", token,
			clawt_verify_prompt_get_decision_id(prompt), answers[i],
			clawt_verify_answer_label(answers[i]), variant));
	}

	clawt_web_add(row, verify_button_form("/verify/prompt/dismiss", token,
		clawt_verify_prompt_get_decision_id(prompt), NULL,
		"Close; keep it in Decisions", "ghost"));
	clawt_web_add(section, row);

	return HTMX_ELEMENT(section);
}

/*
 * The slot, with the dialog in it when there is anything to say: each
 * open prompt, and each one that just ended with how.  What ended is
 * drawn once and then let go of; the dialog then asks again on its own
 * after a few seconds, which closes it when nothing else is open.
 *
 * The parity marker for this affordance: GTK and lrg draw the same
 * prompt from the same view model.
 */
static HtmxElement *
clawt_web_verify_prompt_fragment(const gchar *token, VerifyPage *page)
{
	HtmxElement *slot = clawt_web_verify_slot_new(token);
	HtmxDiv *backdrop;
	HtmxDialog *dialog;
	g_autofree gchar *again = NULL;
	guint i;

	if (page == NULL ||
	    (page->shown->len == 0 && page->closing->len == 0 &&
	     page->notice == NULL))
		return slot;

	backdrop = htmx_div_new();
	dialog = htmx_dialog_new();
	htmx_element_add_class(HTMX_ELEMENT(backdrop), "verify-backdrop");
	htmx_dialog_set_open(dialog, TRUE);
	htmx_element_add_class(HTMX_ELEMENT(dialog), "verify-prompt");
	htmx_element_set_attribute(HTMX_ELEMENT(dialog), "aria-modal", "true");
	htmx_element_set_attribute(HTMX_ELEMENT(dialog), "aria-label",
	                           "Matrix device verification");

	if (page->notice != NULL) {
		clawt_web_add(dialog, clawt_web_notice(page->notice, "bad"));
		g_clear_pointer(&page->notice, g_free);
	}

	for (i = 0; i < page->closing->len; i++) {
		VerifyClosing *closing = g_ptr_array_index(page->closing, i);
		HtmxDiv *ended = htmx_div_new();

		htmx_element_add_class(HTMX_ELEMENT(ended), "verify-outcome");
		clawt_web_add(ended, verify_text(HTMX_ELEMENT(htmx_heading_new(2)),
		                                 closing->heading, "verify-heading"));
		clawt_web_add(ended, clawt_web_text(closing->outcome,
		                                    "verify-outcome-text"));
		clawt_web_add(dialog, ended);
	}

	for (i = 0; i < page->shown->len; i++) {
		ClawtVerifyPrompt *prompt = clawt_verify_prompts_get(
			page->tracker, g_ptr_array_index(page->shown, i));

		if (prompt != NULL)
			clawt_web_add(dialog, verify_section(token, prompt));
	}

	/*
	 * An outcome is said, then the dialog asks again a few seconds later
	 * -- which, with nothing else open, closes it.  On the dialog's own
	 * element, so it is gone with the swap that answers it.
	 */
	if (page->closing->len > 0) {
		g_autofree gchar *escaped = g_uri_escape_string(token, NULL, FALSE);
		g_autofree gchar *target = g_strconcat("#", CLAWT_WEB_VERIFY_SLOT_ID,
		                                       NULL);
		HtmxDiv *later = htmx_div_new();

		again = g_strdup_printf("/verify/prompt?page=%s", escaped);
		htmx_element_set_attribute(HTMX_ELEMENT(later), "hx-get", again);
		htmx_element_set_attribute(HTMX_ELEMENT(later), "hx-trigger",
		                           "load delay:6s");
		htmx_element_set_attribute(HTMX_ELEMENT(later), "hx-target", target);
		htmx_element_set_attribute(HTMX_ELEMENT(later), "hx-swap",
		                           "outerHTML");
		clawt_web_add(dialog, later);
		g_ptr_array_set_size(page->closing, 0);
	}

	clawt_web_add(backdrop, dialog);
	clawt_web_add(slot, backdrop);

	return slot;
}

static HtmxResponse *
verify_slot_response(const gchar *token, VerifyPage *page)
{
	g_autoptr(HtmxElement) slot = clawt_web_verify_prompt_fragment(token, page);
	g_autofree gchar *html = htmx_element_render(slot);

	return clawt_web_html_response(html);
}

/* ── The requests ────────────────────────────────────────────────── */

/*
 * One prompt request in flight: optionally an answer, then always a
 * listing, then the slot.  The page is a deferred response; the server
 * serves everything else meanwhile.
 */
typedef struct {
	ClawtWebApp  *app;        /* reffed */
	HtmxResponse *deferred;   /* reffed */
	gchar        *token;
} VerifyCall;

static void
verify_call_free(VerifyCall *call)
{
	g_object_unref(call->app);
	g_object_unref(call->deferred);
	g_free(call->token);
	g_free(call);
}

static void
verify_call_finish(VerifyCall *call, HtmxResponse *final)
{
	htmx_response_complete(call->deferred, final);
	g_object_unref(final);
	verify_call_free(call);
}

static void
on_verify_listed(GObject *source, GAsyncResult *result, gpointer user_data)
{
	VerifyCall *call = user_data;
	g_autoptr(GError) error = NULL;
	g_autoptr(JsonNode) reply = NULL;
	VerifyPage *page;

	reply = clawt_client_request_finish(CLAWT_CLIENT(source), result, &error);
	page = verify_page_get(call->app, call->token);

	/*
	 * No listing, no change: an open prompt stays as it was rather than
	 * closing on a daemon that merely did not answer this once.
	 */
	if (page != NULL && reply != NULL)
		verify_page_take(call->app, page,
		                 clawt_web_member_array(clawt_web_root(reply),
		                                        "decisions"));

	verify_call_finish(call, verify_slot_response(call->token, page));
}

static void
verify_call_list(VerifyCall *call)
{
	clawt_client_request_async(clawt_web_app_get_client(call->app),
	                           "decision.list", NULL, NULL, on_verify_listed,
	                           call);
}

static VerifyCall *
verify_call_new(ClawtWebApp *app, const gchar *token, HtmxResponse **deferred)
{
	VerifyCall *call = g_new0(VerifyCall, 1);

	*deferred = htmx_response_new_deferred();
	call->app = g_object_ref(app);
	call->deferred = g_object_ref(*deferred);
	call->token = g_strdup(token);

	return call;
}

/* The slot asks: what is open now, and what ended. */
static HtmxResponse *
verify_prompt_get(ClawtWebApp *app, const gchar *token)
{
	HtmxResponse *deferred = NULL;

	if (verify_page_get(app, token) == NULL)
		return verify_slot_response(token, NULL);

	verify_call_list(verify_call_new(app, token, &deferred));

	return deferred;
}

static void
on_verify_answered(GObject *source, GAsyncResult *result, gpointer user_data)
{
	VerifyCall *call = user_data;
	g_autoptr(GError) error = NULL;
	g_autoptr(JsonNode) reply = NULL;
	g_autofree gchar *refusal = NULL;
	VerifyPage *page;

	reply = clawt_client_request_finish(CLAWT_CLIENT(source), result, &error);
	refusal = clawt_ipc_reply_toast_text(error, reply);
	page = verify_page_get(call->app, call->token);

	if (page != NULL && refusal != NULL) {
		g_free(page->notice);
		page->notice = g_steal_pointer(&refusal);
	}

	/* And then what the card is now, which the answer moved on. */
	verify_call_list(call);
}

/*
 * A button in the dialog: the answer goes as decision.answer, the same
 * frame the Decisions page's own route sends, but asynchronously and
 * answered with the slot -- that route waits on the daemon and then
 * navigates to /decisions, which would take the person away from the
 * page they were on and from the prompt saying how it ended.  Only an
 * answer the prompt offers now is sent.
 */
static HtmxResponse *
verify_prompt_answer(ClawtWebApp *app, const gchar *token,
                     const gchar *decision, const gchar *answer)
{
	VerifyPage *page = verify_page_get(app, token);
	ClawtVerifyPrompt *prompt;
	ClawtWebPayload *payload;
	HtmxResponse *deferred = NULL;
	VerifyCall *call;

	if (page == NULL)
		return verify_slot_response(token, NULL);

	prompt = clawt_verify_prompts_get(page->tracker, decision);

	if (prompt == NULL || !clawt_verify_prompt_offers(prompt, answer)) {
		g_free(page->notice);
		page->notice = g_strdup("That answer is not on offer now.");
		return verify_slot_response(token, page);
	}

	call = verify_call_new(app, token, &deferred);
	payload = clawt_web_payload_new();
	clawt_web_payload_set(payload, "decision", decision);
	clawt_web_payload_set(payload, "answer",
	                      clawt_verify_answer_from_reply(answer));
	clawt_web_payload_set(payload, "via", CLAWT_DECISION_VIA_INBOX);
	clawt_client_request_async(clawt_web_app_get_client(app),
	                           "decision.answer",
	                           clawt_web_payload_take(payload), NULL,
	                           on_verify_answered, call);

	return deferred;
}

/*
 * Closed without an answer: not drawn again for this flow on this page,
 * however often the card is republished.  On the server rather than in
 * the browser, because the next `verify` event re-fetches the slot and a
 * browser-only close would be undone by it.  The card stays in Decisions.
 */
static HtmxResponse *
verify_prompt_dismiss(ClawtWebApp *app, const gchar *token,
                      const gchar *decision)
{
	VerifyPage *page = verify_page_get(app, token);

	if (page != NULL && decision != NULL) {
		clawt_verify_prompts_dismiss(page->tracker, decision);
		verify_page_drop_shown(page, decision);
	}

	return verify_slot_response(token, page);
}

static HtmxResponse *
on_prompt(HtmxRequest *request, GHashTable *params, gpointer user_data)
{
	(void)params;

	return verify_prompt_get(user_data,
	                         htmx_request_get_query_param(request, "page"));
}

static HtmxResponse *
on_answer(HtmxRequest *request, GHashTable *params, gpointer user_data)
{
	(void)params;

	return verify_prompt_answer(user_data,
	                            clawt_web_form_value(request, "page"),
	                            clawt_web_form_value(request, "decision"),
	                            clawt_web_form_value(request, "answer"));
}

static HtmxResponse *
on_dismiss(HtmxRequest *request, GHashTable *params, gpointer user_data)
{
	(void)params;

	return verify_prompt_dismiss(user_data,
	                             clawt_web_form_value(request, "page"),
	                             clawt_web_form_value(request, "decision"));
}

void
clawt_web_register_verify_prompt(HtmxRouter *router, ClawtWebApp *app)
{
	htmx_router_get(router, "/verify/prompt", on_prompt, app);
	htmx_router_post(router, "/verify/prompt/answer", on_answer, app);
	htmx_router_post(router, "/verify/prompt/dismiss", on_dismiss, app);
}
