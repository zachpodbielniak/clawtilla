/*
 * web-rehearsals.c - The Rehearsals page
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * A rehearsal runs a piece of work against throwaway copies of the
 * agents it involves and reports what would have happened (VENTURE #148,
 * docs/rehearsals.org).  This page lists them (`rehearsal.list`), shows
 * one report (`rehearsal.get`), starts one from a brief
 * (`rehearsal.start`), and cancels or removes one (`rehearsal.cancel`,
 * `rehearsal.delete`).  It also answers the Rehearse actions the
 * routines, triggers, task and agent pages carry, so every way of
 * starting one lives in one file and lands on the same page.
 *
 * The state is the URL: `/a/<agent>/rehearsals?id=<rehearsal>` opens
 * one report under the list.  The agent in the path is only where the
 * sidebar and the tabs stay; rehearsals are fleet-wide.
 *
 * LIVE, WITH ONE LISTENER EACH.  The list and an open running report
 * re-fetch themselves on `sse:rehearsal`, which web-app.c sends for
 * every daemon event whose kind starts with "rehearsal." -- undotted,
 * because a dot in an hx-trigger is a class selector, and separate from
 * the `fleet` umbrella so an unrelated event does not redraw a report
 * somebody is reading.  Both hosts swap outerHTML, so a report that has
 * finished comes back without the trigger and stops refreshing: its
 * open <details> are not snapped shut by somebody else's rehearsal.
 * The Rehearse form is outside both hosts, so typing is never lost.
 *
 * Every string the daemon supplies -- ids, tool names, labels, the JSON
 * a call would have sent, diffs, conclusions -- is untrusted.  It
 * reaches the page only through htmx_node_set_text_content() (and the
 * *_new_with_text() constructors built on it) or through
 * htmx_element_set_attribute(), both of which escape.  Nothing from the
 * daemon is ever placed in a script.
 *
 * The POST routes sit behind the same-origin middleware in main.c like
 * every other write, which is the CSRF protection the other forms have.
 */

#include "web-pages.h"
#include "web-ui.h"

#include <string.h>

/* The ids the two live hosts carry, and how long htmx coalesces. */
#define RH_LIST_ID     "rehearsal-list"
#define RH_DETAIL_ID   "rehearsal-detail"
#define RH_TRIGGER     "sse:rehearsal delay:400ms"

/* ── Small readers ───────────────────────────────────────────────── */

/*
 * A number member, which the daemon sends as a double (`spent_usd`,
 * `budget_usd`).  json-glib's _with_default reader answers the default
 * for anything that is not a value, so an array or an absent member
 * reads as 0 rather than tripping a critical.
 */
static gdouble
rh_double(JsonObject *object, const gchar *key)
{
	if (object == NULL)
		return 0.0;

	return json_object_get_double_member_with_default(object, key, 0.0);
}

/* The i-th element of an array of strings, or NULL for anything else. */
static const gchar *
rh_string_at(JsonArray *array, guint i)
{
	JsonNode *node = json_array_get_element(array, i);

	if (node == NULL || !JSON_NODE_HOLDS_VALUE(node) ||
	    json_node_get_value_type(node) != G_TYPE_STRING)
		return NULL;

	return json_node_get_string(node);
}

/*
 * A state's badge tone.  Running is information, finished is the good
 * end, and every way of being stopped early is bad except a person
 * cancelling it, which is only worth a second look.
 */
static const gchar *
rh_tone(const gchar *state)
{
	if (clawt_rehearsal_state_is_running(state))
		return "info";

	if (g_strcmp0(state, "finished") == 0)
		return "good";

	if (g_strcmp0(state, "cancelled") == 0)
		return "warn";

	return "bad";
}

/* "$0.42 of $2.00": spend against the rehearsal's own budget. */
static gchar *
rh_spend(JsonObject *summary)
{
	return g_strdup_printf("$%.2f of $%.2f",
	                       rh_double(summary, "spent_usd"),
	                       rh_double(summary, "budget_usd"));
}

/*
 * Where one report is: the page under @page_agent with ?id=, or /rehearsals
 * when there is no agent to hang it under (that route sends the browser on
 * to the first agent's page, query and all).  Both parts are
 * percent-encoded: an id is daemon data, and a "#" or "&" in one would
 * otherwise take the rest of the address with it.
 */
static gchar *
rh_page_url(const gchar *page_agent, const gchar *id)
{
	g_autofree gchar *base = NULL;
	g_autofree gchar *escaped = NULL;

	base = (page_agent != NULL)
	       ? clawt_web_agent_url(page_agent, CLAWT_PAGE_REHEARSALS)
	       : g_strdup("/rehearsals");

	if (id == NULL || *id == '\0')
		return g_steal_pointer(&base);

	escaped = g_uri_escape_string(id, NULL, FALSE);

	return g_strdup_printf("%s?id=%s", base, escaped);
}

/*
 * A fragment route's address: @path with page= and id= in its query.  An
 * empty member is left out rather than sent empty, so the fragment reads
 * "no selection" the same way the page does.
 */
static gchar *
rh_fragment_url(const gchar *path, const gchar *page_agent, const gchar *id)
{
	GString *url = g_string_new(path);
	gchar sep = '?';

	if (page_agent != NULL && *page_agent != '\0') {
		g_autofree gchar *escaped = g_uri_escape_string(page_agent, NULL,
		                                                FALSE);

		g_string_append_printf(url, "%cpage=%s", sep, escaped);
		sep = '&';
	}

	if (id != NULL && *id != '\0') {
		g_autofree gchar *escaped = g_uri_escape_string(id, NULL, FALSE);

		g_string_append_printf(url, "%cid=%s", sep, escaped);
	}

	return g_string_free(url, FALSE);
}

/* A <pre class="console"> holding @text as text. */
static HtmxElement *
rh_pre(const gchar *text)
{
	HtmxElement *pre = HTMX_ELEMENT(htmx_pre_new());

	htmx_element_add_class(pre, "console");
	htmx_node_set_text_content(HTMX_NODE(pre), text != NULL ? text : "");

	return pre;
}

/* A <details> with @label as its summary and @body inside it. */
static HtmxElement *
rh_details(const gchar *label, HtmxElement *body)
{
	HtmxElement *details = HTMX_ELEMENT(htmx_details_new());
	HtmxElement *summary = HTMX_ELEMENT(htmx_summary_new());

	htmx_node_set_text_content(HTMX_NODE(summary), label);
	clawt_web_add(details, summary);
	clawt_web_add(details, body);

	return details;
}

/* ── Cancel and Remove ───────────────────────────────────────────── */

/*
 * Cancel for a running rehearsal, Remove for any other -- the library's
 * rule, so the button and the daemon's refusal (`AGENT_STATE` for
 * removing a running one, `NOT_FOUND` for cancelling one that is not)
 * cannot disagree.  A small form rather than a bare post button, so the
 * page the browser comes back to (`page`) rides along as a field and the
 * action works with scripting off.
 */
static HtmxElement *
rh_action_form(const gchar *id, const gchar *state, const gchar *page_agent)
{
	gboolean running = clawt_rehearsal_state_is_running(state);
	g_autofree gchar *escaped = g_uri_escape_string(id, NULL, FALSE);
	g_autofree gchar *action = g_strdup_printf(
		running ? "/rehearsals/%s/cancel" : "/rehearsals/%s/delete",
		escaped);
	g_autoptr(HtmxForm) form = clawt_web_form(action);
	g_autoptr(HtmxButton) button = clawt_web_button(
		running ? "Cancel" : "Remove", "danger");

	htmx_element_add_class(HTMX_ELEMENT(form), "rehearsal-action");
	htmx_element_set_hx_confirm(HTMX_ELEMENT(form),
	                            running
	                            ? "Cancel this rehearsal? Its copies are "
	                              "stopped and removed, and its report is "
	                              "written as it stands."
	                            : "Remove this rehearsal's report and "
	                              "transcripts?");

	if (page_agent != NULL)
		clawt_web_add(form, clawt_web_hidden("page", page_agent));

	htmx_element_set_attribute(HTMX_ELEMENT(button), "type", "submit");
	clawt_web_add(form, g_steal_pointer(&button));

	return HTMX_ELEMENT(g_steal_pointer(&form));
}

/* ── The Rehearse form ───────────────────────────────────────────── */

HtmxElement *
clawt_web_rehearse_card(ClawtWebApp *app, const gchar *agent_id)
{
	g_autoptr(JsonNode) reply = clawt_web_app_call(app, "agent.list", NULL);
	JsonArray *agents = clawt_web_member_array(clawt_web_root(reply),
	                                           "agents");
	g_autoptr(GPtrArray) values = g_ptr_array_new();
	g_autoptr(GPtrArray) labels = g_ptr_array_new();
	g_autoptr(HtmxDiv) card = clawt_web_card(
		"Rehearse",
		"Run a brief against a throwaway copy of an agent and see what "
		"would have happened. Reads run for real; anything that would "
		"leave the fleet is recorded and answered with a stub, never "
		"sent.");
	HtmxElement *body = clawt_web_card_body(card);
	g_autoptr(HtmxForm) form = clawt_web_form("/rehearsals/start");
	g_autoptr(HtmxDiv) row = htmx_div_new();
	g_autoptr(HtmxButton) submit = clawt_web_button("Rehearse", "primary");
	guint i;

	/*
	 * The fleet's agents, borrowed from @reply, which outlives the select
	 * (htmx-glib copies each option's strings).  A rehearsal's own copy
	 * is a scratch agent the daemon may list while it runs; it carries a
	 * `rehearsal_id`, and rehearsing a copy is not something to offer.
	 */
	for (i = 0; agents != NULL && i < json_array_get_length(agents); i++) {
		JsonObject *agent = json_array_get_object_element(agents, i);
		const gchar *id = clawt_web_member(agent, "id", NULL);

		if (id == NULL ||
		    clawt_web_member(agent, "rehearsal_id", NULL) != NULL)
			continue;

		g_ptr_array_add(values, (gpointer)id);
		g_ptr_array_add(labels,
		                (gpointer)clawt_web_member(agent, "name", id));
	}

	g_ptr_array_add(values, NULL);
	g_ptr_array_add(labels, NULL);

	clawt_web_add(form, clawt_web_select_field(
		"Agent", "agent_id", (const gchar *const *)values->pdata,
		(const gchar *const *)labels->pdata, agent_id));
	clawt_web_add(form, clawt_web_textarea_field("Brief", "brief", NULL, 4));
	clawt_web_add(form, clawt_web_field(
		"Budget (USD, optional)", "budget_usd", NULL,
		"rehearsal.budget_usd when empty"));

	htmx_element_add_class(HTMX_ELEMENT(row), "btn-row");
	htmx_element_set_attribute(HTMX_ELEMENT(submit), "type", "submit");
	clawt_web_add(row, g_steal_pointer(&submit));
	clawt_web_add(form, g_steal_pointer(&row));
	clawt_web_add(body, g_steal_pointer(&form));

	return HTMX_ELEMENT(g_steal_pointer(&card));
}

/* ── The list ────────────────────────────────────────────────────── */

/* A right-aligned, monospaced cell for a number (`td.num`). */
static HtmxTd *
rh_num_cell(const gchar *text)
{
	HtmxTd *cell = htmx_td_new_with_text(text);

	htmx_element_add_class(HTMX_ELEMENT(cell), "num");

	return cell;
}

/* One row of the list: the summary rehearsal.list documents. */
static HtmxElement *
rh_list_row(JsonObject *summary, const gchar *page_agent,
            const gchar *selected)
{
	JsonObject *source = clawt_web_member_object(summary, "source");
	const gchar *id = clawt_web_member(summary, "id", "?");
	const gchar *state = clawt_web_member(summary, "state", "?");
	g_autofree gchar *href = rh_page_url(page_agent, id);
	g_autofree gchar *what = NULL;
	g_autofree gchar *spend = rh_spend(summary);
	g_autofree gchar *calls = NULL;
	g_autofree gchar *stubbed = NULL;
	g_autofree gchar *contained = NULL;
	g_autoptr(HtmxTr) tr = htmx_tr_new();
	g_autoptr(HtmxTd) id_cell = htmx_td_new();
	g_autoptr(HtmxTd) state_cell = htmx_td_new();
	g_autoptr(HtmxTd) action_cell = htmx_td_new();
	HtmxA *link = htmx_a_new_with_href(href);

	/* The source as "routine nightly", or just "brief" for a brief. */
	what = (clawt_web_member(source, "id", NULL) != NULL)
	       ? g_strdup_printf("%s %s", clawt_web_member(source, "kind", "?"),
	                         clawt_web_member(source, "id", ""))
	       : g_strdup(clawt_web_member(source, "kind", "?"));
	calls = g_strdup_printf("%" G_GINT64_FORMAT,
	                        clawt_web_member_int(summary, "calls", 0));
	stubbed = g_strdup_printf("%" G_GINT64_FORMAT,
	                          clawt_web_member_int(summary, "stubbed", 0));
	contained = g_strdup_printf("%" G_GINT64_FORMAT,
	                            clawt_web_member_int(summary, "contained",
	                                                 0));

	if (g_strcmp0(id, selected) == 0)
		htmx_element_add_class(HTMX_ELEMENT(tr), "rehearsal-selected");

	htmx_node_set_text_content(HTMX_NODE(link), id);
	clawt_web_add(id_cell, link);
	clawt_web_add(tr, g_steal_pointer(&id_cell));

	clawt_web_add(state_cell, clawt_web_badge(state, rh_tone(state)));
	clawt_web_add(tr, g_steal_pointer(&state_cell));

	clawt_web_add(tr, htmx_td_new_with_text(what));
	clawt_web_add(tr, htmx_td_new_with_text(
		clawt_web_member(source, "agent", "?")));

	clawt_web_add(tr, rh_num_cell(spend));
	clawt_web_add(tr, rh_num_cell(calls));
	clawt_web_add(tr, rh_num_cell(stubbed));
	clawt_web_add(tr, rh_num_cell(contained));

	clawt_web_add(action_cell, rh_action_form(id, state, page_agent));
	clawt_web_add(tr, g_steal_pointer(&action_cell));

	return HTMX_ELEMENT(g_steal_pointer(&tr));
}

/*
 * The live list: every rehearsal kept, newest first, as the daemon
 * orders them.  The host re-fetches itself on `sse:rehearsal`; see the
 * file's head for why that name and why outerHTML.
 */
static HtmxElement *
rh_list_host(ClawtWebApp *app, const gchar *page_agent, const gchar *selected)
{
	g_autoptr(JsonNode) reply = clawt_web_app_call(app, "rehearsal.list",
	                                               NULL);
	g_autofree gchar *failed = (reply == NULL)
	                           ? g_strdup(clawt_web_app_last_error(app))
	                           : NULL;
	JsonArray *list = clawt_web_member_array(clawt_web_root(reply),
	                                         "rehearsals");
	g_autoptr(HtmxDiv) host = htmx_div_new();
	g_autofree gchar *src = rh_fragment_url("/f/rehearsals", page_agent,
	                                        selected);
	guint i;

	htmx_element_set_id(HTMX_ELEMENT(host), RH_LIST_ID);
	htmx_element_set_attribute(HTMX_ELEMENT(host), "hx-get", src);
	htmx_element_set_attribute(HTMX_ELEMENT(host), "hx-trigger", RH_TRIGGER);
	htmx_element_set_attribute(HTMX_ELEMENT(host), "hx-swap", "outerHTML");
	htmx_element_set_attribute(HTMX_ELEMENT(host), "hx-sync",
	                           "this:replace");

	if (failed != NULL) {
		clawt_web_add(host, clawt_web_notice(failed, "bad"));
		return HTMX_ELEMENT(g_steal_pointer(&host));
	}

	if (list == NULL || json_array_get_length(list) == 0) {
		clawt_web_add(host, clawt_web_empty(
			"No rehearsals",
			"Start one below, or with Rehearse on a routine, a "
			"trigger, a task or an agent. Finished reports are kept "
			"for rehearsal.keep_days."));
		return HTMX_ELEMENT(g_steal_pointer(&host));
	}

	{
		g_autoptr(HtmxDiv) wrap = htmx_div_new();
		g_autoptr(HtmxTable) table = htmx_table_new();
		g_autoptr(HtmxThead) head = htmx_thead_new();
		g_autoptr(HtmxTbody) rows = htmx_tbody_new();
		g_autoptr(HtmxTr) heading = htmx_tr_new();

		clawt_web_add(heading, htmx_th_new_with_text("Id"));
		clawt_web_add(heading, htmx_th_new_with_text("State"));
		clawt_web_add(heading, htmx_th_new_with_text("Source"));
		clawt_web_add(heading, htmx_th_new_with_text("Agent"));
		clawt_web_add(heading, htmx_th_new_with_text("Spent"));
		clawt_web_add(heading, htmx_th_new_with_text("Calls"));
		clawt_web_add(heading, htmx_th_new_with_text("Stubbed"));
		clawt_web_add(heading, htmx_th_new_with_text("Contained"));
		clawt_web_add(heading, htmx_th_new_with_text(""));
		clawt_web_add(head, g_steal_pointer(&heading));

		for (i = 0; i < json_array_get_length(list); i++) {
			JsonObject *summary = json_array_get_object_element(list, i);

			if (summary == NULL)
				continue;

			clawt_web_add(rows, rh_list_row(summary, page_agent,
			                                selected));
		}

		clawt_web_add(table, g_steal_pointer(&head));
		clawt_web_add(table, g_steal_pointer(&rows));
		htmx_element_add_class(HTMX_ELEMENT(wrap), "table-wrap");
		clawt_web_add(wrap, g_steal_pointer(&table));
		clawt_web_add(host, g_steal_pointer(&wrap));
	}

	return HTMX_ELEMENT(g_steal_pointer(&host));
}

/* ── One report ──────────────────────────────────────────────────── */

/*
 * Every call, oldest first.  A held call -- stubbed or contained, which
 * clawt_rehearsal_disposition_is_held() decides so the three clients
 * agree -- is highlighted and carries what it would have sent, because
 * that is what a rehearsal exists to show.
 */
static void
rh_add_calls(HtmxElement *pad, JsonObject *report)
{
	JsonArray *calls = clawt_web_member_array(report, "calls");
	gint64 dropped = clawt_web_member_int(report, "calls_dropped", 0);
	g_autoptr(HtmxDiv) wrap = NULL;
	g_autoptr(HtmxTable) table = NULL;
	g_autoptr(HtmxThead) head = NULL;
	g_autoptr(HtmxTbody) rows = NULL;
	g_autoptr(HtmxTr) heading = NULL;
	guint i;

	clawt_web_add(pad, clawt_web_section_title("Calls"));

	if (calls == NULL || json_array_get_length(calls) == 0) {
		clawt_web_add(pad, clawt_web_text("No calls yet.", "small muted"));
		return;
	}

	wrap = htmx_div_new();
	table = htmx_table_new();
	head = htmx_thead_new();
	rows = htmx_tbody_new();
	heading = htmx_tr_new();

	clawt_web_add(heading, htmx_th_new_with_text("Disposition"));
	clawt_web_add(heading, htmx_th_new_with_text("Agent"));
	clawt_web_add(heading, htmx_th_new_with_text("Tool"));
	clawt_web_add(heading, htmx_th_new_with_text("Label"));
	clawt_web_add(heading, htmx_th_new_with_text("Would have sent"));
	clawt_web_add(head, g_steal_pointer(&heading));

	for (i = 0; i < json_array_get_length(calls); i++) {
		JsonObject *call = json_array_get_object_element(calls, i);
		const gchar *disposition = clawt_web_member(call, "disposition",
		                                            "run");
		gboolean held = clawt_rehearsal_disposition_is_held(disposition);
		g_autoptr(HtmxTr) tr = htmx_tr_new();
		g_autoptr(HtmxTd) sent = htmx_td_new();
		g_autofree gchar *tool = NULL;

		if (call == NULL)
			continue;

		if (held)
			htmx_element_add_class(HTMX_ELEMENT(tr), "rehearsal-held");

		/*
		 * A connector's tool is judged by its name alone, and every
		 * unknown name is stubbed (docs/rehearsals.org, "Open question
		 * 1"); saying so beside the tool is what lets a person read the
		 * stubbed unknowns.
		 */
		tool = (clawt_web_member(call, "judged", NULL) != NULL)
		       ? g_strdup_printf("%s (judged %s)",
		                         clawt_web_member(call, "tool", "?"),
		                         clawt_web_member(call, "judged", ""))
		       : g_strdup(clawt_web_member(call, "tool", "?"));

		clawt_web_add(tr, htmx_td_new_with_text(disposition));
		clawt_web_add(tr, htmx_td_new_with_text(
			clawt_web_member(call, "agent", "?")));
		clawt_web_add(tr, htmx_td_new_with_text(tool));
		clawt_web_add(tr, htmx_td_new_with_text(
			clawt_web_member(call, "label", "")));

		/* The JSON as the report carries it -- redacted -- pretty-printed. */
		if (json_object_has_member(call, "would_have")) {
			g_autofree gchar *json = json_to_string(
				json_object_get_member(call, "would_have"), TRUE);

			clawt_web_add(sent, rh_pre(json));
		}

		clawt_web_add(tr, g_steal_pointer(&sent));
		clawt_web_add(rows, g_steal_pointer(&tr));
	}

	clawt_web_add(table, g_steal_pointer(&head));
	clawt_web_add(table, g_steal_pointer(&rows));
	htmx_element_add_class(HTMX_ELEMENT(table), "rehearsal-calls");
	htmx_element_add_class(HTMX_ELEMENT(wrap), "table-wrap");
	clawt_web_add(wrap, g_steal_pointer(&table));
	clawt_web_add(pad, g_steal_pointer(&wrap));

	if (dropped > 0) {
		g_autofree gchar *said = g_strdup_printf(
			"... and %" G_GINT64_FORMAT " more, not kept.", dropped);

		clawt_web_add(pad, clawt_web_text(said, "small muted"));
	}
}

/* What each copy concluded: its task, its state, and its result. */
static void
rh_add_conclusions(HtmxElement *pad, JsonArray *conclusions)
{
	guint i;

	if (conclusions == NULL || json_array_get_length(conclusions) == 0)
		return;

	clawt_web_add(pad, clawt_web_section_title("Conclusions"));

	for (i = 0; i < json_array_get_length(conclusions); i++) {
		JsonObject *one = json_array_get_object_element(conclusions, i);
		const gchar *state = clawt_web_member(one, "state", "?");
		g_autofree gchar *title = NULL;
		g_autoptr(HtmxDiv) row = htmx_div_new();

		if (one == NULL)
			continue;

		title = g_strdup_printf("%s, %s",
		                        clawt_web_member(one, "agent", "?"),
		                        clawt_web_member(one, "task", "?"));
		htmx_element_add_class(HTMX_ELEMENT(row), "btn-row");
		clawt_web_add(row, clawt_web_text(title, "list-item-title"));
		clawt_web_add(row, clawt_web_badge(state, "neutral"));
		clawt_web_add(pad, g_steal_pointer(&row));
		clawt_web_add(pad, rh_pre(clawt_web_member(one, "result",
		                                           "(no result)")));
	}
}

/*
 * What changed in each copy's workspace since the clone.  A diff can be
 * long (256 KiB across the report), so each file's is folded into a
 * <details> and the list of files is what shows.
 */
static void
rh_add_diffs(HtmxElement *pad, JsonArray *diffs)
{
	guint i;

	if (diffs == NULL || json_array_get_length(diffs) == 0)
		return;

	clawt_web_add(pad, clawt_web_section_title("Workspace changes"));

	for (i = 0; i < json_array_get_length(diffs); i++) {
		JsonObject *one = json_array_get_object_element(diffs, i);
		JsonArray *files = clawt_web_member_array(one, "files");
		g_autofree gchar *whose = NULL;
		guint j;

		if (one == NULL)
			continue;

		whose = g_strdup_printf("%s (copy %s)",
		                        clawt_web_member(one, "agent", "?"),
		                        clawt_web_member(one, "copy", "?"));
		clawt_web_add(pad, clawt_web_text(whose, "list-item-title"));

		if (files == NULL || json_array_get_length(files) == 0) {
			clawt_web_add(pad, clawt_web_text("Nothing changed.",
			                                  "small muted"));
			continue;
		}

		for (j = 0; j < json_array_get_length(files); j++) {
			JsonObject *file = json_array_get_object_element(files, j);
			g_autofree gchar *label = NULL;

			if (file == NULL)
				continue;

			label = g_strdup_printf("%s %s",
			                        clawt_web_member(file, "change", "?"),
			                        clawt_web_member(file, "path", "?"));
			clawt_web_add(pad, rh_details(
				label, rh_pre(clawt_web_member(file, "diff", ""))));
		}
	}
}

/* What the report says it must: each note, as written. */
static void
rh_add_notes(HtmxElement *pad, JsonArray *notes)
{
	guint i;

	if (notes == NULL || json_array_get_length(notes) == 0)
		return;

	clawt_web_add(pad, clawt_web_section_title("Notes"));

	for (i = 0; i < json_array_get_length(notes); i++) {
		const gchar *note = rh_string_at(notes, i);

		if (note != NULL)
			clawt_web_add(pad, clawt_web_notice(note, "info"));
	}
}

/* Spend, turns and copies against the rehearsal's limits. */
static void
rh_add_spend(HtmxElement *pad, JsonObject *report)
{
	g_autofree gchar *spend = rh_spend(report);
	g_autofree gchar *turns = g_strdup_printf(
		"%" G_GINT64_FORMAT " of %" G_GINT64_FORMAT,
		clawt_web_member_int(report, "turns", 0),
		clawt_web_member_int(report, "max_turns", 0));
	JsonArray *copies = clawt_web_member_array(report, "copies");
	g_autofree gchar *made = g_strdup_printf(
		"%u of %" G_GINT64_FORMAT,
		copies != NULL ? json_array_get_length(copies) : 0u,
		clawt_web_member_int(report, "max_agents", 0));

	clawt_web_add(pad, clawt_web_section_title("Spend"));
	clawt_web_add(pad, clawt_web_row("Spent", spend));
	clawt_web_add(pad, clawt_web_row("Turns", turns));
	clawt_web_add(pad, clawt_web_row("Copies", made));
}

/*
 * One report, from `rehearsal.get`: a running one is built fresh by the
 * daemon, a finished one read from its report.json.  The host carries
 * the live trigger only while the rehearsal runs; see the file's head.
 */
static HtmxElement *
rh_detail_host(ClawtWebApp *app, const gchar *page_agent, const gchar *id)
{
	g_autoptr(ClawtWebPayload) payload = clawt_web_payload_new();
	g_autoptr(JsonNode) reply = NULL;
	g_autofree gchar *failed = NULL;
	g_autoptr(HtmxDiv) host = htmx_div_new();
	JsonObject *report;
	const gchar *state;
	const gchar *reason;
	JsonObject *source;

	htmx_element_set_id(HTMX_ELEMENT(host), RH_DETAIL_ID);

	clawt_web_payload_set(payload, "id", id);
	reply = clawt_web_app_call(app, "rehearsal.get",
	                           clawt_web_payload_take(
	                               g_steal_pointer(&payload)));

	/* Copied at once: the next daemon call frees what it points at. */
	if (reply == NULL)
		failed = g_strdup(clawt_web_app_last_error(app));

	report = clawt_web_root(reply);

	if (report == NULL) {
		clawt_web_add(host, clawt_web_section_title(id));
		clawt_web_add(host, clawt_web_notice(
			failed != NULL ? failed : "The daemon did not answer.",
			"bad"));
		return HTMX_ELEMENT(g_steal_pointer(&host));
	}

	state = clawt_web_member(report, "state", "?");
	reason = clawt_web_member(report, "reason", NULL);
	source = clawt_web_member_object(report, "source");

	/* Live while it runs, and only then. */
	if (clawt_rehearsal_state_is_running(state)) {
		g_autofree gchar *src = rh_fragment_url("/f/rehearsals/detail",
		                                        page_agent, id);

		htmx_element_set_attribute(HTMX_ELEMENT(host), "hx-get", src);
		htmx_element_set_attribute(HTMX_ELEMENT(host), "hx-trigger",
		                           RH_TRIGGER);
		htmx_element_set_attribute(HTMX_ELEMENT(host), "hx-swap",
		                           "outerHTML");
		htmx_element_set_attribute(HTMX_ELEMENT(host), "hx-sync",
		                           "this:replace");
	}

	/* The heading, the state, and what ended it. */
	{
		g_autofree gchar *title = g_strdup_printf("Rehearsal %s", id);
		g_autofree gchar *line = clawt_rehearsal_summary_line(report);
		g_autoptr(HtmxDiv) row = htmx_div_new();

		clawt_web_add(host, clawt_web_section_title(title));
		htmx_element_add_class(HTMX_ELEMENT(row), "btn-row");
		clawt_web_add(row, clawt_web_badge(state, rh_tone(state)));
		clawt_web_add(row, rh_action_form(id, state, page_agent));
		clawt_web_add(host, g_steal_pointer(&row));
		clawt_web_add(host, clawt_web_text(line, "small muted"));

		/* A bad ending's reason reads as one; anything else is a note. */
		if (reason != NULL)
			clawt_web_add(host, clawt_web_notice(
				reason,
				g_strcmp0(rh_tone(state), "bad") == 0 ? "bad" : "info"));
	}

	/* What it was given, and by whom. */
	{
		g_autofree gchar *from = g_strdup_printf(
			"%s%s%s, given to a copy of %s, started by %s.",
			clawt_web_member(source, "kind", "?"),
			clawt_web_member(source, "id", NULL) != NULL ? " " : "",
			clawt_web_member(source, "id", ""),
			clawt_web_member(source, "agent", "?"),
			clawt_web_member(report, "started_by", "?"));

		clawt_web_add(host, clawt_web_text(from, "lede"));

		if (clawt_web_member(report, "prompt", NULL) != NULL)
			clawt_web_add(host, rh_details(
				"The work as the first copy was given it",
				rh_pre(clawt_web_member(report, "prompt", ""))));
	}

	rh_add_calls(HTMX_ELEMENT(host), report);
	rh_add_conclusions(HTMX_ELEMENT(host),
	                   clawt_web_member_array(report, "conclusions"));
	rh_add_diffs(HTMX_ELEMENT(host),
	             clawt_web_member_array(report, "workspace_diffs"));
	rh_add_notes(HTMX_ELEMENT(host),
	             clawt_web_member_array(report, "notes"));
	rh_add_spend(HTMX_ELEMENT(host), report);

	/*
	 * The library's own rendering, which the CLI's `rehearsal show`
	 * prints: one place to copy the whole report from as text.
	 */
	{
		g_autofree gchar *text = clawt_rehearsal_render_text(report);

		clawt_web_add(host, rh_details("The report as text",
		                               rh_pre(text)));
	}

	return HTMX_ELEMENT(g_steal_pointer(&host));
}

/* ── The page ────────────────────────────────────────────────────── */

HtmxElement *
clawt_web_rehearsals_body(ClawtWebApp *app, const gchar *agent_id,
                          HtmxRequest *request)
{
	g_autoptr(HtmxElement) view = HTMX_ELEMENT(htmx_main_new());
	g_autoptr(HtmxDiv) pad = htmx_div_new();
	const gchar *selected = (request != NULL)
	                        ? htmx_request_get_query_param(request, "id")
	                        : NULL;

	if (selected != NULL && *selected == '\0')
		selected = NULL;

	htmx_element_add_class(view, "view");
	htmx_element_add_class(HTMX_ELEMENT(pad), "view-pad");

	clawt_web_add(pad, clawt_web_section_title("Rehearsals"));
	clawt_web_add(pad, clawt_web_text(
		"A rehearsal runs a piece of work against throwaway copies of "
		"the agents it involves and tells you what would have happened. "
		"Held calls -- stubbed or contained -- are the ones that would "
		"have left the fleet or reached the live one.", "lede"));

	clawt_web_add(pad, rh_list_host(app, agent_id, selected));

	if (selected != NULL)
		clawt_web_add(pad, rh_detail_host(app, agent_id, selected));

	/* Preselects the agent the page is under; outside the live hosts. */
	clawt_web_add(pad, clawt_web_rehearse_card(app, agent_id));

	clawt_web_add(view, g_steal_pointer(&pad));

	return g_steal_pointer(&view);
}

/* ── Handlers ────────────────────────────────────────────────────── */

/*
 * The page agent a write came from: the form's `page` field when it
 * names something, the first agent otherwise.  Only ever used to build
 * an address with clawt_web_agent_url(), which percent-encodes it, so a
 * forged value can send the browser nowhere but a path on this site.
 */
static gchar *
rh_page_agent(ClawtWebApp *app, HtmxRequest *request)
{
	const gchar *page = clawt_web_form_value(request, "page");

	if (page != NULL && *page != '\0')
		return g_strdup(page);

	return clawt_web_first_agent(app);
}

/*
 * Sends one `rehearsal.start` and answers the browser: on to the report
 * when the daemon took it, or the page it came from with the daemon's
 * refusal -- which names the reason (no bubblewrap, a computer that
 * cannot be copied, an unknown routine) -- when it did not.
 *
 * @fallback_agent is where the report is shown when the reply does not
 * name the agent whose copy was given the work; @from is the page to
 * show a refusal on.  Takes @payload.
 */
static HtmxResponse *
rh_start(ClawtWebApp *app, HtmxRequest *request, JsonNode *payload,
         const gchar *fallback_agent, ClawtPage from)
{
	g_autoptr(JsonNode) reply = clawt_web_app_call(app, "rehearsal.start",
	                                               payload);
	JsonObject *root;
	g_autofree gchar *page_agent = NULL;
	g_autofree gchar *url = NULL;

	if (reply == NULL) {
		/* Copied before clawt_web_first_agent() asks the daemon again. */
		g_autofree gchar *why = g_strdup(clawt_web_app_last_error(app));
		g_autofree gchar *first = (fallback_agent != NULL)
		                          ? g_strdup(fallback_agent)
		                          : clawt_web_first_agent(app);

		return clawt_web_error_page(app, request, first, from,
		                            why != NULL ? why
		                                        : "The rehearsal did not "
		                                          "start.");
	}

	root = clawt_web_root(reply);
	page_agent = g_strdup(clawt_web_member(
		clawt_web_member_object(root, "source"), "agent", fallback_agent));

	if (page_agent == NULL)
		page_agent = clawt_web_first_agent(app);

	url = rh_page_url(page_agent, clawt_web_member(root, "id", NULL));

	return clawt_web_redirect(request, url);
}

/* The Rehearse form: a brief for an agent, with an optional budget. */
static HtmxResponse *
on_rehearsal_start(HtmxRequest *request, GHashTable *params,
                   gpointer user_data)
{
	ClawtWebApp *app = user_data;
	const gchar *agent = clawt_web_form_value(request, "agent_id");
	const gchar *brief = clawt_web_form_value(request, "brief");
	const gchar *budget = clawt_web_form_value(request, "budget_usd");
	g_autofree gchar *trimmed_brief = g_strstrip(g_strdup(
		brief != NULL ? brief : ""));
	g_autofree gchar *trimmed_budget = g_strstrip(g_strdup(
		budget != NULL ? budget : ""));
	g_autoptr(ClawtWebPayload) payload = clawt_web_payload_new();

	(void)params;

	if (agent == NULL || *agent == '\0') {
		g_autofree gchar *first = clawt_web_first_agent(app);

		return clawt_web_error_page(app, request, first,
		                            CLAWT_PAGE_REHEARSALS,
		                            "Pick the agent whose copy is given "
		                            "the brief.");
	}

	if (*trimmed_brief == '\0')
		return clawt_web_error_page(app, request, agent,
		                            CLAWT_PAGE_REHEARSALS,
		                            "A rehearsal needs a brief: the work, "
		                            "as a delegation would hand it over.");

	/*
	 * The budget is checked here only for being a positive number, so a
	 * typo is named on the form rather than as the daemon's parse error.
	 * Whether it is within rehearsal.budget_usd is the daemon's to say.
	 * Empty means "the fleet's", and is left out of the request.
	 */
	if (*trimmed_budget != '\0') {
		gchar *end = NULL;
		gdouble value = g_ascii_strtod(trimmed_budget, &end);

		if (end == trimmed_budget || *end != '\0' || !(value > 0.0))
			return clawt_web_error_page(app, request, agent,
			                            CLAWT_PAGE_REHEARSALS,
			                            "The budget is a number of "
			                            "dollars, like 0.50, or empty for "
			                            "rehearsal.budget_usd.");
	}

	clawt_web_payload_set(payload, "agent_id", agent);
	clawt_web_payload_set(payload, "brief", trimmed_brief);

	/* A numeric string, which rehearsal.start accepts as a number. */
	if (*trimmed_budget != '\0')
		clawt_web_payload_set(payload, "budget_usd", trimmed_budget);

	return rh_start(app, request,
	                clawt_web_payload_take(g_steal_pointer(&payload)),
	                agent, CLAWT_PAGE_REHEARSALS);
}

/* Rehearse on a routine: its instructions, given to a copy of its agent. */
static HtmxResponse *
on_routine_rehearse(HtmxRequest *request, GHashTable *params,
                    gpointer user_data)
{
	ClawtWebApp *app = user_data;
	g_autofree gchar *id = clawt_web_param(params, "routine");
	g_autoptr(ClawtWebPayload) payload = clawt_web_payload_new();

	clawt_web_payload_set(payload, "routine_id", id);

	return rh_start(app, request,
	                clawt_web_payload_take(g_steal_pointer(&payload)),
	                NULL, CLAWT_PAGE_ROUTINES);
}

/*
 * Rehearse on a trigger, with an empty JSON object as the sample
 * payload: the prompt the trigger would build, fenced as untrusted
 * exactly as for real.  A payload of one's own is the CLI's --payload.
 */
static HtmxResponse *
on_trigger_rehearse(HtmxRequest *request, GHashTable *params,
                    gpointer user_data)
{
	ClawtWebApp *app = user_data;
	g_autofree gchar *id = clawt_web_param(params, "trigger");
	g_autoptr(ClawtWebPayload) payload = clawt_web_payload_new();

	clawt_web_payload_set(payload, "trigger_id", id);
	clawt_web_payload_set(payload, "payload", "{}");

	return rh_start(app, request,
	                clawt_web_payload_take(g_steal_pointer(&payload)),
	                NULL, CLAWT_PAGE_TRIGGERS);
}

/* Rehearse on a past task: its prompt, given to a copy of its assignee. */
static HtmxResponse *
on_task_rehearse(HtmxRequest *request, GHashTable *params,
                 gpointer user_data)
{
	ClawtWebApp *app = user_data;
	g_autofree gchar *id = clawt_web_param(params, "task");
	g_autoptr(ClawtWebPayload) payload = clawt_web_payload_new();

	clawt_web_payload_set(payload, "task_id", id);

	return rh_start(app, request,
	                clawt_web_payload_take(g_steal_pointer(&payload)),
	                NULL, CLAWT_PAGE_TASKS);
}

/*
 * Cancel and Remove share everything but the kind and where they land:
 * a cancelled rehearsal's report is still there to read, a removed one
 * is not.
 */
static HtmxResponse *
rh_act(HtmxRequest *request, GHashTable *params, ClawtWebApp *app,
       const gchar *kind, gboolean keep_selected)
{
	g_autofree gchar *id = clawt_web_param(params, "rehearsal");
	g_autofree gchar *page_agent = NULL;
	g_autoptr(ClawtWebPayload) payload = clawt_web_payload_new();
	g_autoptr(JsonNode) reply = NULL;
	g_autofree gchar *url = NULL;

	clawt_web_payload_set(payload, "id", id);
	reply = clawt_web_app_call(app, kind,
	                           clawt_web_payload_take(
	                               g_steal_pointer(&payload)));

	if (reply == NULL) {
		g_autofree gchar *why = g_strdup(clawt_web_app_last_error(app));

		page_agent = rh_page_agent(app, request);

		return clawt_web_error_page(app, request, page_agent,
		                            CLAWT_PAGE_REHEARSALS, why);
	}

	page_agent = rh_page_agent(app, request);
	url = rh_page_url(page_agent, keep_selected ? id : NULL);

	return clawt_web_redirect(request, url);
}

static HtmxResponse *
on_rehearsal_cancel(HtmxRequest *request, GHashTable *params,
                    gpointer user_data)
{
	return rh_act(request, params, user_data, "rehearsal.cancel", TRUE);
}

static HtmxResponse *
on_rehearsal_delete(HtmxRequest *request, GHashTable *params,
                    gpointer user_data)
{
	return rh_act(request, params, user_data, "rehearsal.delete", FALSE);
}

/* The list alone, for htmx to swap. */
static HtmxResponse *
on_rehearsals_fragment(HtmxRequest *request, GHashTable *params,
                       gpointer user_data)
{
	g_autoptr(HtmxElement) host = NULL;
	const gchar *selected = htmx_request_get_query_param(request, "id");

	(void)params;

	host = rh_list_host(user_data,
	                    htmx_request_get_query_param(request, "page"),
	                    (selected != NULL && *selected != '\0')
	                    ? selected : NULL);

	return clawt_web_fragment_response(host);
}

/* One report alone, for htmx to swap while it runs. */
static HtmxResponse *
on_rehearsal_detail_fragment(HtmxRequest *request, GHashTable *params,
                             gpointer user_data)
{
	g_autoptr(HtmxElement) host = NULL;
	const gchar *id = htmx_request_get_query_param(request, "id");

	(void)params;

	if (id == NULL || *id == '\0') {
		host = HTMX_ELEMENT(htmx_div_new());
		htmx_element_set_id(host, RH_DETAIL_ID);
		return clawt_web_fragment_response(host);
	}

	host = rh_detail_host(user_data,
	                      htmx_request_get_query_param(request, "page"), id);

	return clawt_web_fragment_response(host);
}

/*
 * /rehearsals on its own: the Rehearsals page of the first agent,
 * because every tab lives under one.  Only ?id= is carried across, and
 * re-encoded, rather than the raw query string.
 */
static HtmxResponse *
on_rehearsals_root(HtmxRequest *request, GHashTable *params,
                   gpointer user_data)
{
	g_autofree gchar *first = clawt_web_first_agent(user_data);
	g_autofree gchar *url = NULL;

	(void)params;

	if (first == NULL)
		return clawt_web_redirect(request, "/");

	url = rh_page_url(first, htmx_request_get_query_param(request, "id"));

	return clawt_web_redirect(request, url);
}

void
clawt_web_register_rehearsals(HtmxRouter *router, ClawtWebApp *app)
{
	/*
	 * Under /rehearsals, /routines, /triggers and /tasks, never under
	 * /a/:id -- and registered before clawt_web_register_views() in any
	 * case, since "/a/:id/:view" swallows everything below an agent.
	 */
	htmx_router_get(router, "/rehearsals", on_rehearsals_root, app);
	htmx_router_get(router, "/f/rehearsals", on_rehearsals_fragment, app);
	htmx_router_get(router, "/f/rehearsals/detail",
	                on_rehearsal_detail_fragment, app);
	htmx_router_post(router, "/rehearsals/start", on_rehearsal_start, app);
	htmx_router_post(router, "/rehearsals/:rehearsal/cancel",
	                 on_rehearsal_cancel, app);
	htmx_router_post(router, "/rehearsals/:rehearsal/delete",
	                 on_rehearsal_delete, app);
	htmx_router_post(router, "/routines/:routine/rehearse",
	                 on_routine_rehearse, app);
	htmx_router_post(router, "/triggers/:trigger/rehearse",
	                 on_trigger_rehearse, app);
	htmx_router_post(router, "/tasks/:task/rehearse", on_task_rehearse, app);
}
