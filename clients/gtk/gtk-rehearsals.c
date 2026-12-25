/*
 * gtk-rehearsals.c - The Rehearsals page: work run against throwaway copies
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * A rehearsal (VENTURE #148, docs/rehearsals.org) runs a brief, a
 * routine, a trigger or a task against copies of the agents it
 * involves, and records every call that would have left the fleet
 * instead of making it.  This page lists them (rehearsal.list), shows
 * one's report (rehearsal.get), and cancels or removes one
 * (rehearsal.cancel / rehearsal.delete).  It also owns the Rehearse
 * form and the one helper every other page's Rehearse action goes
 * through, so a routine, a trigger, a task and an agent all report a
 * start the same way.
 *
 * What a report says is clawt_rehearsal_render_text() in libclawt, the
 * same text ~clawtilla rehearsal show~ prints: this file only draws it,
 * monospaced, and marks the held lines.  Writing the report here a
 * second time would be a second place for GTK and the CLI to disagree.
 */

#include "clawt-window-private.h"

#include <string.h>

/*
 * The page's widgets and what it is showing.  One per window, hung on
 * it: one for the process belonged to whichever window was built last,
 * and the others' pages drew into nothing (#1001).
 */
typedef struct {
	GtkWidget	       *list;
	GtkWidget	       *banner;
	GtkWidget	       *empty;
	GtkWidget	       *heading;
	GtkWidget	       *view;
	GtkTextBuffer	       *buffer;
	GtkWidget	       *cancel;
	GtkWidget	       *remove;
	gchar		       *selected;
	gchar		       *state;
	gboolean		filling;
	gboolean		loading;
} Rehearsals;

static void
rehearsals_free(gpointer data)
{
	Rehearsals *reh = data;

	g_free(reh->selected);
	g_free(reh->state);
	g_free(reh);
}

/* @self's own page state, made the first time it is asked for. */
static Rehearsals *
reh_of(ClawtWindow *self)
{
	Rehearsals *reh = g_object_get_data(G_OBJECT(self),
					    "clawt-rehearsals");

	if (reh == NULL) {
		reh = g_new0(Rehearsals, 1);
		g_object_set_data_full(G_OBJECT(self), "clawt-rehearsals",
				       reh, rehearsals_free);
	}

	return reh;
}

/* The page has gone with its window: nothing may draw into it now. */
static void
on_rehearsals_destroy(GtkWidget *widget, gpointer user_data)
{
	Rehearsals *reh = user_data;

	(void)widget;

	reh->list = NULL;
}

/*
 * The Rehearse form.  Freed with the dialog, as the routine and trigger
 * editors free theirs.
 */
typedef struct {
	ClawtWindow	       *window;
	AdwDialog	       *dialog;
	GtkWidget	       *agent_row;
	GStrv			agent_ids;
	GtkTextView	       *brief;
	GtkWidget	       *budget_row;
} RehearseForm;

static void
rehearse_form_free(gpointer data)
{
	RehearseForm *form = data;

	if (form == NULL)
		return;

	g_strfreev(form->agent_ids);
	g_free(form);
}

/* ── Drawing ─────────────────────────────────────────────────────── */

/* The daemon's own sentence for a failed read, in place of the list. */
static void
set_banner(Rehearsals *reh, const gchar *text)
{
	gboolean show = text != NULL && *text != '\0';

	gtk_label_set_text(GTK_LABEL(reh->banner), show ? text : "");
	gtk_widget_set_visible(reh->banner, show);
}

/*
 * Cancel only while it runs, Remove only once it has stopped: the
 * daemon refuses the other two (NOT_FOUND for cancelling a finished
 * one, AGENT_STATE for deleting a running one), and a button that can
 * only fail should not be offered.
 */
static void
sync_buttons(Rehearsals *reh)
{
	gboolean have = reh->selected != NULL;
	gboolean running = have && clawt_rehearsal_state_is_running(reh->state);

	gtk_widget_set_sensitive(reh->cancel, have && running);
	gtk_widget_set_sensitive(reh->remove, have && !running);
}

/*
 * Marks the lines a person reads the report for: what would have left
 * the fleet.  A line is held when its first word is a held disposition
 * (stub or contained, clawt_rehearsal_disposition_is_held()) -- in the
 * "What would have left the fleet" section and in "Every call" alike --
 * and, inside the first section, the indented line under a held call
 * that quotes what it would have sent belongs to it too.
 *
 * Read back off the buffer rather than decided while writing: the text
 * is libclawt's, and re-deriving the layout here would tie this file to
 * a format it does not own.  Only the first word and the section title
 * are relied on, and both are the documented contract.
 */
static void
highlight_held(Rehearsals *reh)
{
	GtkTextIter start;
	GtkTextIter end;
	gint lines;
	gint i;
	gboolean in_section = FALSE;
	gboolean after_held = FALSE;

	gtk_text_buffer_get_bounds(reh->buffer, &start, &end);
	gtk_text_buffer_remove_tag_by_name(reh->buffer, "held", &start, &end);
	lines = gtk_text_buffer_get_line_count(reh->buffer);

	for (i = 0; i < lines; i++) {
		g_autofree gchar *text = NULL;
		g_autofree gchar *word = NULL;
		const gchar *p;
		gboolean held;

		gtk_text_buffer_get_iter_at_line(reh->buffer, &start, i);
		end = start;
		/*
		 * forward_to_line_end() on an empty line moves on to the end
		 * of the next one, which would tag the line after a blank.
		 */
		if (!gtk_text_iter_ends_line(&end))
			gtk_text_iter_forward_to_line_end(&end);
		text = gtk_text_buffer_get_text(reh->buffer, &start, &end, FALSE);

		/* A section starts at its title and ends at a blank line. */
		if (g_str_has_prefix(text, "What would have left the fleet")) {
			in_section = TRUE;
			after_held = FALSE;
			continue;
		}
		if (*text == '\0') {
			in_section = FALSE;
			after_held = FALSE;
			continue;
		}

		p = text;
		while (*p == ' ')
			p++;
		word = g_strndup(p, strcspn(p, " "));
		held = clawt_rehearsal_disposition_is_held(word);

		/*
		 * The quoted body under a held call is indented further than
		 * any call line, so a deep indent right after one is its own.
		 */
		if (!held && in_section && after_held &&
		    g_str_has_prefix(text, "            "))
			held = TRUE;
		else
			after_held = held;

		if (held)
			gtk_text_buffer_apply_tag_by_name(reh->buffer, "held",
							  &start, &end);
	}
}

/* Empties the report side, with a sentence saying why it is empty. */
static void
clear_report(Rehearsals *reh, const gchar *text)
{
	g_clear_pointer(&reh->state, g_free);
	gtk_label_set_text(GTK_LABEL(reh->heading),
			   text != NULL ? text : "");
	gtk_text_buffer_set_text(reh->buffer, "", -1);
	sync_buttons(reh);
}

void
clawt_gtk_rehearsals_forget(ClawtWindow *self)
{
	Rehearsals *reh = reh_of(self);

	g_clear_pointer(&reh->selected, g_free);

	if (reh->list == NULL)
		return;

	reh->filling = TRUE;
	clawt_gtk_clear_list(GTK_LIST_BOX(reh->list));
	reh->filling = FALSE;
	set_banner(reh, NULL);
	clear_report(reh, "Choose a rehearsal to read its report.");
}

/* One report, as libclawt writes it, with its held lines marked. */
static void
show_report(Rehearsals *reh, JsonObject *report)
{
	g_autofree gchar *text = NULL;
	g_autofree gchar *line = NULL;

	g_free(reh->state);
	reh->state = g_strdup(clawt_json_string(report, "state", NULL));

	line = clawt_rehearsal_summary_line(report);
	gtk_label_set_text(GTK_LABEL(reh->heading), line);

	text = clawt_rehearsal_render_text(report);
	gtk_text_buffer_set_text(reh->buffer, text != NULL ? text : "", -1);
	highlight_held(reh);
	sync_buttons(reh);
}

/*
 * Asks for the selected rehearsal's report and draws it.
 *
 * Through clawt_gtk_request() rather than clawt_window_request(): a
 * rehearsal removed by another client answers NOT_FOUND, and that is
 * said in place of the report rather than toasted every time a step
 * event refreshes the page.  Guarded, because the request iterates the
 * main loop and a rehearsal.step arriving meanwhile refreshes the page,
 * which would ask again from inside this call.
 */
static void
load_report(ClawtWindow *self)
{
	Rehearsals *reh = reh_of(self);
	g_autoptr(GError) error = NULL;
	g_autoptr(JsonNode) reply = NULL;
	g_autofree gchar *id = NULL;
	JsonObject *report;

	if (reh->selected == NULL) {
		clear_report(reh, "Choose a rehearsal to read its report.");
		return;
	}

	if (reh->loading || self->client == NULL)
		return;

	reh->loading = TRUE;
	id = g_strdup(reh->selected);
	reply = clawt_gtk_request(self->client, "rehearsal.get",
				     clawt_build_payload("id", id, NULL),
				     &error);
	reh->loading = FALSE;

	/* Another one was chosen while this was in flight: not its report. */
	if (g_strcmp0(id, reh->selected) != 0)
		return;

	report = (reply != NULL) ? clawt_payload_of(reply) : NULL;
	if (report == NULL) {
		clear_report(reh, error != NULL ? error->message
					   : "The daemon sent no report.");
		return;
	}

	show_report(reh, report);
}

/*
 * One rehearsal's row: the summary line, monospaced so the columns
 * clawt_rehearsal_summary_line() pads line up down the list, and where
 * the work came from under it.
 */
static GtkWidget *
summary_row(JsonObject *summary)
{
	GtkWidget *row = adw_action_row_new();
	JsonObject *source = NULL;
	g_autofree gchar *line = clawt_rehearsal_summary_line(summary);
	g_autofree gchar *from = NULL;
	const gchar *reason = clawt_json_string(summary, "reason", NULL);

	if (json_object_has_member(summary, "source") &&
	    JSON_NODE_HOLDS_OBJECT(json_object_get_member(summary, "source")))
		source = json_object_get_object_member(summary, "source");

	from = g_strdup_printf("%s %s%s%s",
			       clawt_json_string(source, "kind", "?"),
			       clawt_json_string(source, "id", ""),
			       reason != NULL ? " -- " : "",
			       reason != NULL ? reason : "");

	/* Plain text: a reason and a source id are nobody's markup. */
	clawt_gtk_set_row_text(row, line, from);
	gtk_widget_add_css_class(row, "monospace");
	g_object_set_data_full(G_OBJECT(row), "rehearsal-id",
			       g_strdup(clawt_json_string(summary, "id", "")),
			       g_free);

	return row;
}

/*
 * Lists every rehearsal kept, newest first as the daemon sends them,
 * and keeps the one being read selected -- re-reading its report, which
 * a step or a finish has just changed.
 */
static void
load_list(ClawtWindow *self)
{
	Rehearsals *reh = reh_of(self);
	g_autoptr(GError) error = NULL;
	g_autoptr(JsonNode) reply = NULL;
	GtkListBoxRow *keep = NULL;
	JsonObject *root;
	JsonArray *rehearsals;
	guint count;
	guint i;

	if (self->client == NULL)
		return;

	reply = clawt_gtk_request(self->client, "rehearsal.list", NULL,
				     &error);

	/*
	 * The list is emptied with the selection handler muted: clearing
	 * selects nothing, and that is not somebody choosing nothing.
	 */
	reh->filling = TRUE;
	clawt_gtk_clear_list(GTK_LIST_BOX(reh->list));

	if (reply == NULL) {
		reh->filling = FALSE;
		set_banner(reh, error != NULL ? error->message
					 : "The daemon did not answer.");
		gtk_widget_set_visible(reh->empty, FALSE);
		return;
	}

	set_banner(reh, NULL);
	root = clawt_payload_of(reply);
	rehearsals = (root != NULL && json_object_has_member(root, "rehearsals") &&
		      JSON_NODE_HOLDS_ARRAY(json_object_get_member(root,
								   "rehearsals")))
		? json_object_get_array_member(root, "rehearsals") : NULL;
	count = rehearsals != NULL ? json_array_get_length(rehearsals) : 0;

	for (i = 0; i < count; i++) {
		JsonObject *summary = json_array_get_object_element(rehearsals,
								    i);
		GtkWidget *row;

		if (summary == NULL)
			continue;

		row = summary_row(summary);
		gtk_list_box_append(GTK_LIST_BOX(reh->list), row);

		if (reh->selected != NULL &&
		    g_strcmp0(clawt_json_string(summary, "id", NULL),
			      reh->selected) == 0)
			keep = GTK_LIST_BOX_ROW(row);
	}

	gtk_widget_set_visible(reh->empty, count == 0);

	if (keep != NULL)
		gtk_list_box_select_row(GTK_LIST_BOX(reh->list), keep);
	else
		g_clear_pointer(&reh->selected, g_free);

	reh->filling = FALSE;
	load_report(self);
}

/* ── Acting on one ───────────────────────────────────────────────── */

/* A row chosen: read its report. */
static void
on_row_selected(GtkListBox *list, GtkListBoxRow *row, gpointer user_data)
{
	Rehearsals *reh = reh_of(user_data);
	const gchar *id;

	(void)list;

	if (reh->filling)
		return;

	/*
	 * Copied before anything else: load_report() iterates the main loop,
	 * a refresh in there rebuilds the list, and that frees this row.
	 */
	id = row != NULL ? g_object_get_data(G_OBJECT(row), "rehearsal-id")
			 : NULL;
	g_free(reh->selected);
	reh->selected = (id != NULL && *id != '\0') ? g_strdup(id) : NULL;
	load_report(user_data);
}

/* Ends a running rehearsal now; its report is written as cancelled. */
static void
on_cancel(GtkButton *button, gpointer user_data)
{
	Rehearsals *reh = reh_of(user_data);
	ClawtWindow *self = user_data;
	g_autoptr(JsonNode) reply = NULL;
	g_autofree gchar *id = g_strdup(reh->selected);
	g_autofree gchar *said = NULL;

	(void)button;

	if (id == NULL)
		return;

	reply = clawt_window_request(self, "rehearsal.cancel",
				     clawt_build_payload("id", id, NULL));
	if (reply == NULL)
		return;

	said = g_strdup_printf("Cancelled rehearsal %s.", id);
	clawt_window_toast(self, said);
	clawt_gtk_refresh_rehearsals(self);
}

/* Removes a stopped rehearsal's directory: its report and transcripts. */
static void
on_remove(GtkButton *button, gpointer user_data)
{
	Rehearsals *reh = reh_of(user_data);
	ClawtWindow *self = user_data;
	g_autoptr(JsonNode) reply = NULL;
	g_autofree gchar *id = g_strdup(reh->selected);
	g_autofree gchar *said = NULL;

	(void)button;

	if (id == NULL)
		return;

	reply = clawt_window_request(self, "rehearsal.delete",
				     clawt_build_payload("id", id, NULL));
	if (reply == NULL)
		return;

	said = g_strdup_printf("Removed rehearsal %s.", id);
	clawt_window_toast(self, said);
	g_clear_pointer(&reh->selected, g_free);
	clawt_gtk_refresh_rehearsals(self);
}

/* The page's own "Rehearse..." button: the form with nobody chosen. */
static void
on_rehearse(GtkButton *button, gpointer user_data)
{
	(void)button;

	clawt_gtk_open_rehearse_form(user_data, NULL);
}

/* ── Starting one ────────────────────────────────────────────────── */

/**
 * clawt_gtk_rehearsal_start:
 * @self: a #ClawtWindow
 * @payload: (transfer full): the rehearsal.start body
 *
 * Starts a rehearsal, says its id, and opens the Rehearsals page on it.
 * Every Rehearse action in the client comes through here, so a start
 * reads the same whichever page it was asked from; a refusal is the
 * daemon's own sentence, toasted by clawt_window_request() (bubblewrap
 * missing, a computer it cannot hook, two sources at once).
 *
 * Returns: %TRUE when the daemon started it
 */
gboolean
clawt_gtk_rehearsal_start(ClawtWindow *self, JsonNode *payload)
{
	Rehearsals *reh = reh_of(self);
	g_autoptr(JsonNode) reply = NULL;
	g_autofree gchar *said = NULL;
	const gchar *id;

	reply = clawt_window_request(self, "rehearsal.start", payload);
	if (reply == NULL)
		return FALSE;

	id = clawt_json_string(clawt_payload_of(reply), "id", NULL);
	said = g_strdup_printf("Rehearsing as %s. Nothing it does leaves the "
			       "fleet.", id != NULL ? id : "a new rehearsal");
	clawt_window_toast(self, said);

	/* Selected before the page opens, so its first refresh reads it. */
	if (id != NULL) {
		g_free(reh->selected);
		reh->selected = g_strdup(id);
	}

	clawt_gtk_show_page(self, CLAWT_PAGE_REHEARSALS);
	clawt_gtk_refresh_rehearsals(self);

	return TRUE;
}

/*
 * The form's Rehearse button.  A brief is the whole of what the copy is
 * asked, so an empty one is refused here rather than sent; a budget is
 * optional, sent as the string it was typed as (the daemon takes a
 * numeric string and caps it at rehearsal.budget_usd), and checked only
 * for being a number at all, so a typo is named on the form.
 */
static void
on_form_start(GtkButton *button, gpointer user_data)
{
	RehearseForm *form = user_data;
	g_autoptr(JsonBuilder) builder = json_builder_new();
	g_autofree gchar *brief = NULL;
	g_autofree gchar *budget = NULL;
	GtkTextBuffer *buffer;
	GtkTextIter start;
	GtkTextIter end;
	ClawtWindow *window = form->window;
	AdwDialog *dialog = form->dialog;
	const gchar *agent = NULL;
	guint selected;

	(void)button;

	selected = adw_combo_row_get_selected(ADW_COMBO_ROW(form->agent_row));
	if (form->agent_ids != NULL &&
	    selected < g_strv_length(form->agent_ids))
		agent = form->agent_ids[selected];

	if (agent == NULL || *agent == '\0') {
		clawt_window_toast(window, "Choose the agent whose copy does it.");
		return;
	}

	buffer = gtk_text_view_get_buffer(form->brief);
	gtk_text_buffer_get_bounds(buffer, &start, &end);
	brief = g_strstrip(gtk_text_buffer_get_text(buffer, &start, &end,
						    FALSE));
	if (*brief == '\0') {
		clawt_window_toast(window, "Write the brief the copy is given.");
		return;
	}

	budget = g_strstrip(g_strdup(gtk_editable_get_text(
		GTK_EDITABLE(form->budget_row))));
	if (*budget != '\0') {
		gchar *rest = NULL;
		gdouble value = g_ascii_strtod(budget, &rest);

		if (rest == budget || *rest != '\0' || value < 0.0) {
			clawt_window_toast(window, "Budget is a number of US "
						   "dollars, such as 0.50.");
			return;
		}
	}

	json_builder_begin_object(builder);
	json_builder_set_member_name(builder, "agent_id");
	json_builder_add_string_value(builder, agent);
	json_builder_set_member_name(builder, "brief");
	json_builder_add_string_value(builder, brief);
	if (*budget != '\0') {
		json_builder_set_member_name(builder, "budget_usd");
		json_builder_add_string_value(builder, budget);
	}
	json_builder_end_object(builder);

	if (clawt_gtk_rehearsal_start(window, json_builder_get_root(builder)))
		clawt_gtk_close_dialog(dialog);
}

/**
 * clawt_gtk_open_rehearse_form:
 * @self: a #ClawtWindow
 * @agent_id: (nullable): the agent to choose at first
 *
 * Opens the Rehearse form: the agent whose copy does the work, the
 * brief it is given, and an optional budget.  The page's button opens
 * it with nobody chosen; an agent's menu and its Overview open it on
 * that agent.
 */
void
clawt_gtk_open_rehearse_form(ClawtWindow *self, const gchar *agent_id)
{
	/*
	 * Whoever asked owns the name -- the sidebar's menu, a button on the
	 * Agent page -- and may let it go while the list below is fetched.
	 */
	g_autofree gchar *chosen = g_strdup(agent_id);
	RehearseForm *form = g_new0(RehearseForm, 1);
	AdwDialog *dialog = adw_dialog_new();
	GtkWidget *page = adw_preferences_page_new();
	GtkWidget *group = adw_preferences_group_new();
	GtkWidget *toolbar = adw_toolbar_view_new();
	GtkWidget *scroll = gtk_scrolled_window_new();
	GtkWidget *start;
	GtkStringList *labels = gtk_string_list_new(NULL);
	g_autoptr(GPtrArray) ids = g_ptr_array_new();
	g_autoptr(JsonNode) agents = NULL;
	JsonObject *root;
	JsonArray *array = NULL;
	guint i;

	form->window = self;
	form->dialog = dialog;

	adw_dialog_set_title(dialog, "Rehearse");
	adw_dialog_set_content_width(dialog, 560);
	adw_dialog_set_content_height(dialog, 520);

	adw_preferences_group_set_title(ADW_PREFERENCES_GROUP(group),
					"Rehearse a brief");
	adw_preferences_group_set_description(
		ADW_PREFERENCES_GROUP(group),
		"A throwaway copy of the agent does the work. Reads run for "
		"real; anything that would leave the fleet is recorded and "
		"stubbed, and the report says what it would have been.");

	/* The fleet's agents, as the routine and trigger editors list them. */
	agents = clawt_window_request(self, "agent.list", NULL);
	root = (agents != NULL) ? clawt_payload_of(agents) : NULL;
	if (root != NULL && json_object_has_member(root, "agents") &&
	    JSON_NODE_HOLDS_ARRAY(json_object_get_member(root, "agents")))
		array = json_object_get_array_member(root, "agents");

	for (i = 0; array != NULL && i < json_array_get_length(array); i++) {
		JsonObject *agent = json_array_get_object_element(array, i);
		const gchar *id = clawt_json_string(agent, "id", "");

		gtk_string_list_append(labels,
				       clawt_json_string(agent, "name", id));
		g_ptr_array_add(ids, g_strdup(id));
	}

	g_ptr_array_add(ids, NULL);
	form->agent_ids = (GStrv)g_ptr_array_free(g_steal_pointer(&ids),
						  FALSE);

	form->agent_row = clawt_gtk_combo_row_new();
	adw_preferences_row_set_title(ADW_PREFERENCES_ROW(form->agent_row),
				      "Agent");
	adw_combo_row_set_model(ADW_COMBO_ROW(form->agent_row),
				G_LIST_MODEL(labels));
	g_object_unref(labels);

	for (i = 0; chosen != NULL && form->agent_ids[i] != NULL; i++) {
		if (g_strcmp0(form->agent_ids[i], chosen) == 0)
			adw_combo_row_set_selected(
				ADW_COMBO_ROW(form->agent_row), i);
	}

	adw_preferences_group_add(ADW_PREFERENCES_GROUP(group),
				  form->agent_row);

	/*
	 * A text view rather than an entry, as a routine's instructions
	 * are: the brief is the whole prompt the copy is given.
	 */
	form->brief = GTK_TEXT_VIEW(gtk_text_view_new());
	gtk_text_view_set_wrap_mode(form->brief, GTK_WRAP_WORD_CHAR);
	gtk_text_view_set_top_margin(form->brief, 8);
	gtk_text_view_set_bottom_margin(form->brief, 8);
	gtk_text_view_set_left_margin(form->brief, 8);
	gtk_text_view_set_right_margin(form->brief, 8);
	gtk_widget_set_size_request(GTK_WIDGET(form->brief), -1, 160);
	gtk_scrolled_window_set_child(GTK_SCROLLED_WINDOW(scroll),
				      GTK_WIDGET(form->brief));
	gtk_widget_add_css_class(scroll, "card");
	gtk_widget_set_margin_top(scroll, 6);
	gtk_widget_set_margin_bottom(scroll, 6);
	adw_preferences_group_add(ADW_PREFERENCES_GROUP(group), scroll);

	form->budget_row = clawt_gtk_add_entry(group, "Budget (USD)", "");
	clawt_gtk_set_row_hint(
		form->budget_row,
		"Optional. Empty is the daemon's rehearsal.budget_usd, which "
		"is also the most a rehearsal may be given.");

	start = gtk_button_new_with_label("Rehearse");
	gtk_widget_add_css_class(start, "suggested-action");
	gtk_widget_set_margin_top(start, 12);
	g_signal_connect(start, "clicked", G_CALLBACK(on_form_start), form);
	adw_preferences_group_add(ADW_PREFERENCES_GROUP(group), start);

	adw_preferences_page_add(ADW_PREFERENCES_PAGE(page),
				 ADW_PREFERENCES_GROUP(group));
	adw_toolbar_view_add_top_bar(ADW_TOOLBAR_VIEW(toolbar),
				     adw_header_bar_new());
	adw_toolbar_view_set_content(ADW_TOOLBAR_VIEW(toolbar), page);
	adw_dialog_set_child(dialog, toolbar);

	g_object_set_data_full(G_OBJECT(dialog), "form", form,
			       rehearse_form_free);
	clawt_gtk_present_dialog(dialog, GTK_WIDGET(self));
}

/* ── The page ────────────────────────────────────────────────────── */

/**
 * clawt_gtk_refresh_rehearsals:
 * @self: a #ClawtWindow
 *
 * Reads the list again, and the selected report with it.  Called when
 * the page is shown and on every rehearsal.* event while it is up.
 */
void
clawt_gtk_refresh_rehearsals(ClawtWindow *self)
{
	Rehearsals *reh = reh_of(self);

	if (reh->list == NULL)
		return;

	if (!clawt_gtk_refresh_enter(self, CLAWT_REFRESH_REHEARSALS))
		return;

	do {
		load_list(self);
	} while (clawt_gtk_refresh_repeat(self, CLAWT_REFRESH_REHEARSALS));
}

/**
 * clawt_gtk_build_rehearsals_page:
 * @self: a #ClawtWindow
 *
 * The list of rehearsals on the left, the chosen one's report on the
 * right, with Cancel and Remove above it.
 *
 * Returns: (transfer floating): the page
 */
GtkWidget *
clawt_gtk_build_rehearsals_page(ClawtWindow *self)
{
	Rehearsals *reh = reh_of(self);
	GtkWidget *box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 8);
	GtkWidget *top = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);
	GtkWidget *title = gtk_label_new("Rehearsals");
	GtkWidget *rehearse = gtk_button_new_with_label("Rehearse\342\200\246");
	GtkWidget *paned = gtk_paned_new(GTK_ORIENTATION_HORIZONTAL);
	GtkWidget *left = gtk_box_new(GTK_ORIENTATION_VERTICAL, 6);
	GtkWidget *list_scroll = gtk_scrolled_window_new();
	GtkWidget *right = gtk_box_new(GTK_ORIENTATION_VERTICAL, 6);
	GtkWidget *buttons = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);
	GtkWidget *view_scroll = gtk_scrolled_window_new();

	g_clear_pointer(&reh->selected, g_free);
	g_clear_pointer(&reh->state, g_free);

	gtk_widget_set_margin_top(box, 12);
	gtk_widget_set_margin_bottom(box, 12);
	gtk_widget_set_margin_start(box, 12);
	gtk_widget_set_margin_end(box, 12);

	/* ── The heading and Rehearse... ── */
	gtk_widget_add_css_class(title, "title-2");
	gtk_label_set_xalign(GTK_LABEL(title), 0.0f);
	gtk_widget_set_hexpand(title, TRUE);
	gtk_box_append(GTK_BOX(top), title);
	gtk_widget_add_css_class(rehearse, "suggested-action");
	gtk_widget_set_tooltip_text(rehearse, "Run a brief against a "
					      "throwaway copy of an agent");
	g_signal_connect(rehearse, "clicked", G_CALLBACK(on_rehearse), self);
	gtk_box_append(GTK_BOX(top), rehearse);
	gtk_box_append(GTK_BOX(box), top);

	reh->banner = gtk_label_new("");
	gtk_label_set_wrap(GTK_LABEL(reh->banner), TRUE);
	gtk_label_set_xalign(GTK_LABEL(reh->banner), 0.0f);
	gtk_widget_add_css_class(reh->banner, "error");
	gtk_widget_set_visible(reh->banner, FALSE);
	gtk_box_append(GTK_BOX(box), reh->banner);

	/* ── The list ── */
	reh->empty = gtk_label_new("No rehearsals yet. Rehearse a routine, a "
				  "trigger, a task or a brief to see what it "
				  "would do.");
	gtk_label_set_wrap(GTK_LABEL(reh->empty), TRUE);
	gtk_label_set_xalign(GTK_LABEL(reh->empty), 0.0f);
	gtk_widget_add_css_class(reh->empty, "dim-label");
	gtk_widget_set_visible(reh->empty, FALSE);
	gtk_box_append(GTK_BOX(left), reh->empty);

	reh->list = gtk_list_box_new();
	gtk_list_box_set_selection_mode(GTK_LIST_BOX(reh->list),
					GTK_SELECTION_SINGLE);
	gtk_widget_add_css_class(reh->list, "boxed-list");
	gtk_widget_set_valign(reh->list, GTK_ALIGN_START);
	g_signal_connect(reh->list, "row-selected",
			 G_CALLBACK(on_row_selected), self);
	gtk_scrolled_window_set_child(GTK_SCROLLED_WINDOW(list_scroll),
				      reh->list);
	gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(list_scroll),
				       GTK_POLICY_NEVER, GTK_POLICY_AUTOMATIC);
	gtk_widget_set_vexpand(list_scroll, TRUE);
	gtk_box_append(GTK_BOX(left), list_scroll);
	gtk_widget_set_size_request(left, 320, -1);

	/* ── The report ── */
	reh->heading = gtk_label_new("");
	gtk_label_set_xalign(GTK_LABEL(reh->heading), 0.0f);
	gtk_label_set_selectable(GTK_LABEL(reh->heading), TRUE);
	gtk_label_set_ellipsize(GTK_LABEL(reh->heading), PANGO_ELLIPSIZE_END);
	gtk_widget_add_css_class(reh->heading, "monospace");
	gtk_widget_set_hexpand(reh->heading, TRUE);
	gtk_box_append(GTK_BOX(buttons), reh->heading);

	reh->cancel = gtk_button_new_with_label("Cancel");
	gtk_widget_set_tooltip_text(reh->cancel, "Stop it now; the report is "
						"kept, marked cancelled");
	g_signal_connect(reh->cancel, "clicked", G_CALLBACK(on_cancel), self);
	gtk_box_append(GTK_BOX(buttons), reh->cancel);

	reh->remove = gtk_button_new_with_label("Remove");
	gtk_widget_add_css_class(reh->remove, "destructive-action");
	gtk_widget_set_tooltip_text(reh->remove, "Delete its report and "
						"transcripts");
	g_signal_connect(reh->remove, "clicked", G_CALLBACK(on_remove), self);
	gtk_box_append(GTK_BOX(buttons), reh->remove);
	gtk_box_append(GTK_BOX(right), buttons);

	reh->view = gtk_text_view_new();
	reh->buffer = gtk_text_view_get_buffer(GTK_TEXT_VIEW(reh->view));
	gtk_text_view_set_editable(GTK_TEXT_VIEW(reh->view), FALSE);
	gtk_text_view_set_cursor_visible(GTK_TEXT_VIEW(reh->view), FALSE);
	gtk_text_view_set_monospace(GTK_TEXT_VIEW(reh->view), TRUE);
	gtk_text_view_set_wrap_mode(GTK_TEXT_VIEW(reh->view), GTK_WRAP_WORD_CHAR);
	gtk_text_view_set_top_margin(GTK_TEXT_VIEW(reh->view), 8);
	gtk_text_view_set_bottom_margin(GTK_TEXT_VIEW(reh->view), 8);
	gtk_text_view_set_left_margin(GTK_TEXT_VIEW(reh->view), 8);
	gtk_text_view_set_right_margin(GTK_TEXT_VIEW(reh->view), 8);

	/*
	 * A translucent wash rather than a foreground colour, so the held
	 * lines read on the light and the dark palette alike.
	 */
	gtk_text_buffer_create_tag(reh->buffer, "held",
				   "weight", PANGO_WEIGHT_BOLD,
				   "paragraph-background",
				   "rgba(229,165,10,0.25)",
				   NULL);

	gtk_scrolled_window_set_child(GTK_SCROLLED_WINDOW(view_scroll),
				      reh->view);
	gtk_widget_add_css_class(view_scroll, "card");
	gtk_widget_set_vexpand(view_scroll, TRUE);
	gtk_widget_set_hexpand(view_scroll, TRUE);
	gtk_box_append(GTK_BOX(right), view_scroll);

	gtk_paned_set_start_child(GTK_PANED(paned), left);
	gtk_paned_set_end_child(GTK_PANED(paned), right);
	gtk_paned_set_resize_start_child(GTK_PANED(paned), FALSE);
	gtk_paned_set_shrink_start_child(GTK_PANED(paned), FALSE);
	gtk_paned_set_shrink_end_child(GTK_PANED(paned), FALSE);
	gtk_widget_set_vexpand(paned, TRUE);
	gtk_box_append(GTK_BOX(box), paned);

	clear_report(reh, "Choose a rehearsal to read its report.");

	g_signal_connect(box, "destroy", G_CALLBACK(on_rehearsals_destroy),
			 reh);

	return box;
}
