/*
 * gtk-routine-builder.c - The conditional routine builder
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * New routine asks simple or conditional.  Conditional is this dialog:
 * the check cadence, the condition rows, the firing policy and the
 * instructions, plus a YAML view of the same routine.  Both views go
 * through the engine's parse and serialize.  Test now calls
 * routine.test and, for a file content check, prints the count and
 * the first matching lines.  A regex the engine refuses is drawn on
 * that row.  Checks calls routine.history.  Neither wakes anyone.
 *
 * The rows themselves are clients/lrg/lrg-condition-model.c, which lrg
 * and the tests use too.  GtkSourceView is not a dependency of this
 * client, so a command or a snippet is a monospace text view.
 */

#include "gtk-routine-builder.h"

#include "../lrg/clawt-lrg-condition-model.h"

static void
bind_closure_free(gpointer data, GClosure *closure)
{
	(void)closure;
	g_free(data);
}

typedef struct {
	ClawtWindow		*window;
	AdwDialog		*dialog;
	gboolean		 creating;
	gboolean		 busy;
	gchar			*id;
	ClawtLrgCondNode	*when;
	GStrv			 agents;
	GStrv			 connectors;

	GtkWidget		*id_row;
	GtkWidget		*description_row;
	GtkTextView		*instructions;
	GtkWidget		*agent_row;
	GtkWidget		*directory_row;
	GtkWidget		*model_row;
	GtkWidget		*schedule_row;
	GtkWidget		*at_row;
	GtkWidget		*weekday_row;
	GtkWidget		*cron_row;
	GtkWidget		*every_row;
	GtkWidget		*fire_row;
	GtkWidget		*cooldown_row;
	GtkWidget		*expires_row;
	GtkWidget		*max_runs_row;
	GtkWidget		*error_limit_row;
	GtkWidget		*jitter_row;
	GtkWidget		*max_failures_row;
	GtkWidget		*worktree_row;
	GtkWidget		*enabled_row;
	GtkWidget		*catch_up_row;
	GtkWidget		*read_only_row;
	GtkWidget		*proactive_row;
	GtkWidget		*locked_row;
	GtkWidget		*once_row;
	GtkWidget		*tree_box;
	GtkWidget		*error_label;
	GtkWidget		*test_label;
	GtkTextView		*yaml;
	GtkStack		*stack;
	JsonNode		*before;	/* the payload it opened with */
} CondBuilder;

typedef struct {
	CondBuilder		*builder;
	ClawtLrgCondNode	*node;
	ClawtLrgCondNode	*parent;
	guint			 index;
} RowBind;

typedef struct {
	CondBuilder		*builder;
	ClawtLrgCondNode	*node;
	const ClawtLrgCondField	*field;
	GtkWidget		*error;
} FieldBind;

static void rebuild_tree(CondBuilder *builder);
static void fill_form(CondBuilder *builder, ClawtLrgCondForm *form);
static void on_choice_field(GtkDropDown *drop, GParamSpec *pspec,
			    gpointer user_data);

static void
builder_free(gpointer data)
{
	CondBuilder *builder = data;

	if (builder == NULL)
		return;

	clawt_lrg_condition_node_free(builder->when);
	g_strfreev(builder->agents);
	g_strfreev(builder->connectors);
	g_clear_pointer(&builder->before, json_node_unref);
	g_free(builder->id);
	g_free(builder);
}

static gchar *
view_text(GtkTextView *view)
{
	GtkTextBuffer *buffer = gtk_text_view_get_buffer(view);
	GtkTextIter start;
	GtkTextIter end;

	gtk_text_buffer_get_bounds(buffer, &start, &end);

	return gtk_text_buffer_get_text(buffer, &start, &end, FALSE);
}

static void
set_view_text(GtkTextView *view, const gchar *text)
{
	gtk_text_buffer_set_text(gtk_text_view_get_buffer(view),
				 text != NULL ? text : "", -1);
}

static const gchar *
entry_text(GtkWidget *row)
{
	const gchar *text = gtk_editable_get_text(GTK_EDITABLE(row));

	return text != NULL ? text : "";
}

static guint
combo_index(GtkWidget *row)
{
	return adw_combo_row_get_selected(ADW_COMBO_ROW(row));
}

static const gchar *
schedule_id(guint selected)
{
	return clawt_schedule_nth(MIN(selected, clawt_schedule_count() - 1));
}

static const gchar *
weekday_id(guint selected)
{
	return clawt_weekday_nth(MIN(selected, clawt_weekday_count() - 1));
}

static GtkWidget *
mono_view(const gchar *text)
{
	GtkWidget *view = gtk_text_view_new();
	GtkWidget *scroll = gtk_scrolled_window_new();

	gtk_text_view_set_monospace(GTK_TEXT_VIEW(view), TRUE);
	gtk_text_view_set_wrap_mode(GTK_TEXT_VIEW(view), GTK_WRAP_WORD_CHAR);
	gtk_widget_add_css_class(view, "monospace");
	gtk_widget_set_size_request(view, -1, 72);
	set_view_text(GTK_TEXT_VIEW(view), text);
	gtk_scrolled_window_set_child(GTK_SCROLLED_WINDOW(scroll), view);
	gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(scroll),
				       GTK_POLICY_AUTOMATIC,
				       GTK_POLICY_AUTOMATIC);
	gtk_widget_add_css_class(scroll, "card");

	return scroll;
}

static GtkTextView *
mono_text(GtkWidget *scroll)
{
	return GTK_TEXT_VIEW(gtk_scrolled_window_get_child(
		GTK_SCROLLED_WINDOW(scroll)));
}

static void
show_row_error(CondBuilder *builder)
{
	g_autofree gchar *text = clawt_lrg_condition_error_text(builder->when);

	gtk_label_set_text(GTK_LABEL(builder->error_label),
			   text != NULL ? text : "");
	gtk_widget_set_visible(builder->error_label, text != NULL);
}

/*
 * Shows @agent as the one that runs it.
 *
 * One that has left the fleet is added as itself: a combo cannot show a
 * value it does not have, so it showed the first agent, and saving any
 * other field moved the routine there.
 */
static void
select_agent(CondBuilder *builder, const gchar *agent)
{
	GListModel *labels;
	g_autofree gchar *label = NULL;
	guint n = (builder->agents != NULL) ? g_strv_length(builder->agents) : 0;
	guint i;

	if (*agent == '\0')
		return;

	for (i = 0; i < n; i++) {
		if (g_strcmp0(builder->agents[i], agent) == 0) {
			adw_combo_row_set_selected(
				ADW_COMBO_ROW(builder->agent_row), i);
			return;
		}
	}

	builder->agents = g_renew(gchar *, builder->agents, n + 2);
	builder->agents[n] = g_strdup(agent);
	builder->agents[n + 1] = NULL;

	label = g_strdup_printf("%s (not in the fleet)", agent);
	labels = adw_combo_row_get_model(ADW_COMBO_ROW(builder->agent_row));
	gtk_string_list_append(GTK_STRING_LIST(labels), label);
	adw_combo_row_set_selected(ADW_COMBO_ROW(builder->agent_row), n);
}

static gboolean
read_whole(CondBuilder *builder, gint64 *max_runs, gint64 *error_limit,
	   ClawtLrgCondForm *form)
{
	const gchar *runs = entry_text(builder->max_runs_row);
	const gchar *limit = entry_text(builder->error_limit_row);
	const gchar *failures = entry_text(builder->max_failures_row);
	gchar *end = NULL;
	guint agent = combo_index(builder->agent_row);
	guint fire = combo_index(builder->fire_row);

	memset(form, 0, sizeof(*form));
	form->creating = builder->creating;
	form->id = builder->creating ? entry_text(builder->id_row)
				     : builder->id;
	form->description = entry_text(builder->description_row);
	form->instructions = NULL;
	form->agent = (builder->agents != NULL && builder->agents[0] != NULL)
		? builder->agents[MIN(agent, g_strv_length(builder->agents) - 1)]
		: "";
	form->directory = entry_text(builder->directory_row);
	form->model = entry_text(builder->model_row);
	form->schedule = schedule_id(combo_index(builder->schedule_row));
	form->at = entry_text(builder->at_row);
	form->weekday = weekday_id(combo_index(builder->weekday_row));
	form->cron = entry_text(builder->cron_row);
	form->every = entry_text(builder->every_row);
	form->fire = (fire == 1) ? "while_true" : "on_change";
	form->cooldown = entry_text(builder->cooldown_row);
	form->expires = entry_text(builder->expires_row);
	form->jitter = entry_text(builder->jitter_row);
	form->worktree = adw_switch_row_get_active(
		ADW_SWITCH_ROW(builder->worktree_row));
	form->enabled = adw_switch_row_get_active(
		ADW_SWITCH_ROW(builder->enabled_row));
	form->catch_up = adw_switch_row_get_active(
		ADW_SWITCH_ROW(builder->catch_up_row));
	form->read_only = adw_switch_row_get_active(
		ADW_SWITCH_ROW(builder->read_only_row));
	form->proactive = adw_switch_row_get_active(
		ADW_SWITCH_ROW(builder->proactive_row));
	form->locked = adw_switch_row_get_active(
		ADW_SWITCH_ROW(builder->locked_row));
	form->once = adw_switch_row_get_active(
		ADW_SWITCH_ROW(builder->once_row));
	form->max_failures = g_ascii_strtoll(failures, &end, 10);

	if (*failures == '\0' || end == NULL || *end != '\0')
		form->max_failures = -1;

	*max_runs = -1;
	*error_limit = -1;

	if (*runs != '\0') {
		end = NULL;
		*max_runs = g_ascii_strtoll(runs, &end, 10);

		if (end == NULL || *end != '\0')
			*max_runs = -2;
	}

	if (*limit != '\0') {
		end = NULL;
		*error_limit = g_ascii_strtoll(limit, &end, 10);

		if (end == NULL || *end != '\0')
			*error_limit = -2;
	}

	form->max_runs = *max_runs;
	form->error_limit = *error_limit;
	form->when = builder->when;

	return TRUE;
}

static void
fill_form(CondBuilder *builder, ClawtLrgCondForm *form)
{
	gint64 max_runs = -1;
	gint64 error_limit = -1;

	read_whole(builder, &max_runs, &error_limit, form);
}

static JsonNode *
payload_of(CondBuilder *builder, GError **error)
{
	ClawtLrgCondForm form;
	g_autofree gchar *instructions = view_text(builder->instructions);
	JsonNode *payload;

	fill_form(builder, &form);
	form.instructions = instructions;
	payload = clawt_lrg_condition_payload(&form, error);
	show_row_error(builder);

	return payload;
}

static void
select_string(GtkWidget *row, const gchar *const *ids, const gchar *want,
	      const gchar *fallback)
{
	guint i;
	guint fallback_at = 0;

	if (ids == NULL)
		return;

	for (i = 0; ids[i] != NULL; i++) {
		if (g_strcmp0(ids[i], fallback) == 0)
			fallback_at = i;

		if (want != NULL && g_strcmp0(ids[i], want) == 0) {
			adw_combo_row_set_selected(ADW_COMBO_ROW(row), i);
			return;
		}
	}

	adw_combo_row_set_selected(ADW_COMBO_ROW(row), fallback_at);
}

static void
apply_document(CondBuilder *builder, JsonObject *document)
{
	JsonNode *when;
	const gchar *const fire_ids[] = { "on_change", "while_true", NULL };
	g_autofree gchar *runs = NULL;
	g_autofree gchar *limit = NULL;
	g_autofree gchar *jitter = NULL;
	g_autofree gchar *failures = NULL;
	guint i;

	if (document == NULL)
		return;

	if (builder->creating)
		gtk_editable_set_text(GTK_EDITABLE(builder->id_row),
				      clawt_json_string(document, "id", ""));

	gtk_editable_set_text(GTK_EDITABLE(builder->description_row),
			      clawt_json_string(document, "description", ""));
	set_view_text(builder->instructions,
		      clawt_json_string(document, "instructions", ""));
	gtk_editable_set_text(GTK_EDITABLE(builder->directory_row),
			      clawt_json_string(document, "directory", ""));
	gtk_editable_set_text(GTK_EDITABLE(builder->model_row),
			      clawt_json_string(document, "model", ""));
	gtk_editable_set_text(GTK_EDITABLE(builder->at_row),
			      clawt_json_string(document, "at", ""));
	gtk_editable_set_text(GTK_EDITABLE(builder->cron_row),
			      clawt_json_string(document, "cron", ""));
	gtk_editable_set_text(GTK_EDITABLE(builder->every_row),
			      clawt_json_string(document, "every", ""));
	gtk_editable_set_text(GTK_EDITABLE(builder->cooldown_row),
			      clawt_json_string(document, "cooldown", ""));
	gtk_editable_set_text(GTK_EDITABLE(builder->expires_row),
			      clawt_json_string(document, "expires", ""));
	for (i = 0; i < clawt_schedule_count(); i++) {
		if (g_strcmp0(clawt_schedule_nth(i),
			      clawt_json_string(document, "schedule",
						"daily")) == 0)
			adw_combo_row_set_selected(
				ADW_COMBO_ROW(builder->schedule_row), i);
	}

	for (i = 0; i < clawt_weekday_count(); i++) {
		if (g_ascii_strcasecmp(clawt_weekday_nth(i),
				       clawt_json_string(document, "weekday",
							 "monday")) == 0)
			adw_combo_row_set_selected(
				ADW_COMBO_ROW(builder->weekday_row), i);
	}

	select_string(builder->fire_row, fire_ids,
		      clawt_json_string(document, "fire", "on_change"),
		      "on_change");

	select_agent(builder, clawt_json_string(document, "agent", ""));

	adw_switch_row_set_active(ADW_SWITCH_ROW(builder->worktree_row),
				  clawt_json_boolean(document, "worktree",
						     FALSE));
	adw_switch_row_set_active(ADW_SWITCH_ROW(builder->enabled_row),
				  clawt_json_boolean(document, "enabled",
						     TRUE));
	adw_switch_row_set_active(ADW_SWITCH_ROW(builder->catch_up_row),
				  clawt_json_boolean(document, "catch_up",
						     FALSE));
	adw_switch_row_set_active(ADW_SWITCH_ROW(builder->read_only_row),
				  clawt_json_boolean(document, "read_only",
						     FALSE));
	adw_switch_row_set_active(ADW_SWITCH_ROW(builder->proactive_row),
				  clawt_json_boolean(document, "proactive",
						     FALSE));
	adw_switch_row_set_active(ADW_SWITCH_ROW(builder->locked_row),
				  clawt_json_boolean(document, "locked",
						     FALSE));
	adw_switch_row_set_active(ADW_SWITCH_ROW(builder->once_row),
				  clawt_json_boolean(document, "once", FALSE));

	if (json_object_has_member(document, "max_runs_per_day"))
		runs = g_strdup_printf("%" G_GINT64_FORMAT,
				       clawt_json_int(document,
						      "max_runs_per_day", 0));

	if (json_object_has_member(document, "error_limit"))
		limit = g_strdup_printf("%" G_GINT64_FORMAT,
					clawt_json_int(document, "error_limit",
						       3));

	jitter = g_strdup_printf("%" G_GINT64_FORMAT,
				 clawt_json_int(document, "jitter_seconds", 0));
	failures = g_strdup_printf("%" G_GINT64_FORMAT,
				   clawt_json_int(document,
						  "max_start_failures", 3));
	gtk_editable_set_text(GTK_EDITABLE(builder->max_runs_row),
			      runs != NULL ? runs : "");
	gtk_editable_set_text(GTK_EDITABLE(builder->error_limit_row),
			      limit != NULL ? limit : "");
	gtk_editable_set_text(GTK_EDITABLE(builder->jitter_row), jitter);
	gtk_editable_set_text(GTK_EDITABLE(builder->max_failures_row),
			      failures);

	when = json_object_has_member(document, "when")
		? json_object_get_member(document, "when") : NULL;
	clawt_lrg_condition_node_free(builder->when);
	builder->when = clawt_lrg_condition_from_json(when);
	rebuild_tree(builder);
}

static gboolean
yaml_into_form(CondBuilder *builder)
{
	g_autofree gchar *text = view_text(builder->yaml);
	g_autoptr(GError) error = NULL;
	g_autoptr(JsonNode) document = NULL;

	document = clawt_lrg_condition_document_from_yaml(text, &error);

	if (document == NULL) {
		clawt_window_toast(builder->window,
				   error != NULL ? error->message
						 : "That YAML could not be read.");
		return FALSE;
	}

	apply_document(builder, json_node_get_object(document));

	return TRUE;
}

static gboolean
form_into_yaml(CondBuilder *builder)
{
	g_autoptr(GError) error = NULL;
	g_autoptr(JsonNode) payload = NULL;
	g_autofree gchar *yaml = NULL;

	payload = payload_of(builder, &error);

	if (payload == NULL) {
		gboolean held = builder->busy;

		/* The row is drawn from node->error, which payload just set. */
		rebuild_tree(builder);
		builder->busy = held;
		clawt_window_toast(builder->window,
				   error != NULL ? error->message
						 : "That routine is not ready.");
		return FALSE;
	}

	yaml = clawt_lrg_condition_document_to_yaml(
		json_node_get_object(payload), &error);

	if (yaml == NULL) {
		clawt_window_toast(builder->window,
				   error != NULL ? error->message
						 : "That routine could not be written.");
		return FALSE;
	}

	builder->busy = TRUE;
	set_view_text(builder->yaml, yaml);
	builder->busy = FALSE;

	return TRUE;
}

static void
on_stack(GtkStack *stack, GParamSpec *pspec, gpointer user_data)
{
	CondBuilder *builder = user_data;
	const gchar *name;

	(void)pspec;

	if (builder->busy)
		return;

	name = gtk_stack_get_visible_child_name(stack);
	builder->busy = TRUE;

	if (g_strcmp0(name, "yaml") == 0) {
		if (!form_into_yaml(builder))
			gtk_stack_set_visible_child_name(stack, "form");
	} else if (!yaml_into_form(builder)) {
		gtk_stack_set_visible_child_name(stack, "yaml");
	}

	builder->busy = FALSE;
}

static void
on_shape(GtkDropDown *drop, GParamSpec *pspec, gpointer user_data)
{
	RowBind *bind = user_data;
	const gchar *const *ids = NULL;
	guint selected;

	(void)pspec;

	if (bind->builder->busy)
		return;

	clawt_lrg_condition_shapes(&ids, NULL);
	selected = gtk_drop_down_get_selected(drop);

	if (ids == NULL || ids[selected] == NULL)
		return;

	clawt_lrg_condition_set_shape(bind->node, ids[selected]);
	rebuild_tree(bind->builder);
}

static void
on_not(GtkButton *button, gpointer user_data)
{
	RowBind *bind = user_data;

	(void)button;

	if (bind->parent == NULL)
		clawt_lrg_condition_toggle_not(&bind->builder->when);
	else
		clawt_lrg_condition_toggle_child(bind->parent, bind->index);

	rebuild_tree(bind->builder);
}

static void
on_remove(GtkButton *button, gpointer user_data)
{
	RowBind *bind = user_data;

	(void)button;

	if (bind->parent == NULL)
		return;

	clawt_lrg_condition_remove_child(bind->parent, bind->index);
	rebuild_tree(bind->builder);
}

static void
on_add_child(GtkButton *button, gpointer user_data)
{
	RowBind *bind = user_data;

	(void)button;
	clawt_lrg_condition_add_leaf(bind->node);
	rebuild_tree(bind->builder);
}

static void
on_for(GtkSpinButton *spin, gpointer user_data)
{
	RowBind *bind = user_data;

	if (bind->builder->busy)
		return;

	bind->node->for_n = gtk_spin_button_get_value_as_int(spin);
}

static void
on_field(GtkEditable *editable, gpointer user_data)
{
	FieldBind *bind = user_data;
	g_autoptr(GError) error = NULL;
	const gchar *text = gtk_editable_get_text(editable);

	if (bind->builder->busy)
		return;

	if (!clawt_lrg_condition_field_set(bind->node, bind->field,
					   text != NULL ? text : "", &error))
		gtk_label_set_text(GTK_LABEL(bind->error),
				   error != NULL ? error->message : "");
	else
		gtk_label_set_text(GTK_LABEL(bind->error), "");

	if (g_strcmp0(bind->field->name, "measure") == 0)
		rebuild_tree(bind->builder);
}

static void
on_field_view(GtkTextBuffer *buffer, gpointer user_data)
{
	FieldBind *bind = user_data;
	g_autoptr(GError) error = NULL;
	GtkTextIter start;
	GtkTextIter end;
	g_autofree gchar *text = NULL;

	if (bind->builder->busy)
		return;

	gtk_text_buffer_get_bounds(buffer, &start, &end);
	text = gtk_text_buffer_get_text(buffer, &start, &end, FALSE);

	if (!clawt_lrg_condition_field_set(bind->node, bind->field, text,
					   &error))
		gtk_label_set_text(GTK_LABEL(bind->error),
				   error != NULL ? error->message : "");
	else
		gtk_label_set_text(GTK_LABEL(bind->error), "");
}

static GtkWidget *
choice_drop(const gchar *choices, const gchar *selected)
{
	g_auto(GStrv) parts = g_strsplit(choices != NULL ? choices : "",
					 ",", -1);
	GtkStringList *list = gtk_string_list_new(NULL);
	GtkWidget *drop;
	guint i;
	guint which = 0;

	for (i = 0; parts[i] != NULL; i++) {
		g_strstrip(parts[i]);
		gtk_string_list_append(list, parts[i]);

		if (g_strcmp0(parts[i], selected) == 0)
			which = i;
	}

	drop = gtk_drop_down_new(G_LIST_MODEL(list), NULL);
	gtk_drop_down_set_selected(GTK_DROP_DOWN(drop), which);

	return drop;
}

static void
add_field(CondBuilder *builder, GtkWidget *box, ClawtLrgCondNode *node,
	  const ClawtLrgCondField *field)
{
	FieldBind *bind = g_new0(FieldBind, 1);
	g_autofree gchar *text = clawt_lrg_condition_field_text(node, field);
	GtkWidget *label = gtk_label_new(field->label);
	GtkWidget *error = gtk_label_new("");
	GtkWidget *control;
	gboolean multi;

	bind->builder = builder;
	bind->node = node;
	bind->field = field;
	bind->error = error;
	gtk_label_set_xalign(GTK_LABEL(label), 0.0f);
	gtk_label_set_xalign(GTK_LABEL(error), 0.0f);
	gtk_widget_add_css_class(error, "error");
	multi = field->kind == CLAWT_LRG_CF_MONO ||
		field->kind == CLAWT_LRG_CF_TEXT ||
		field->kind == CLAWT_LRG_CF_LINES ||
		field->kind == CLAWT_LRG_CF_FILTER;

	if (g_strcmp0(field->name, "agent") == 0 && builder->agents != NULL &&
	    builder->agents[0] != NULL) {
		GtkStringList *list = gtk_string_list_new(NULL);
		guint n_ids;
		guint which = 0;

		gtk_string_list_append(list, "");

		for (n_ids = 0; builder->agents[n_ids] != NULL; n_ids++) {
			gtk_string_list_append(list, builder->agents[n_ids]);

			if (g_strcmp0(builder->agents[n_ids], text) == 0)
				which = n_ids + 1;
		}

		control = gtk_drop_down_new(G_LIST_MODEL(list), NULL);
		gtk_drop_down_set_selected(GTK_DROP_DOWN(control), which);
	} else if ((g_strcmp0(field->name, "connector") == 0 ||
		    g_strcmp0(field->name, "integration") == 0) &&
		   builder->connectors != NULL &&
		   builder->connectors[0] != NULL) {
		GtkStringList *list = gtk_string_list_new(NULL);
		guint i;
		guint which = 0;

		gtk_string_list_append(list, "");

		for (i = 0; builder->connectors[i] != NULL; i++) {
			gtk_string_list_append(list, builder->connectors[i]);

			if (g_strcmp0(builder->connectors[i], text) == 0)
				which = i + 1;
		}

		control = gtk_drop_down_new(G_LIST_MODEL(list), NULL);
		gtk_drop_down_set_selected(GTK_DROP_DOWN(control), which);
	} else if (field->kind == CLAWT_LRG_CF_TRISTATE) {
		control = choice_drop(",true,false", text);
	} else if (field->kind == CLAWT_LRG_CF_CHOICE) {
		control = choice_drop(field->choices, text);
	} else if (multi) {
		control = mono_view(text);
	} else {
		control = gtk_entry_new();
		gtk_editable_set_text(GTK_EDITABLE(control), text);
	}

	if (multi) {
		g_signal_connect_data(gtk_text_view_get_buffer(mono_text(control)),
				      "changed", G_CALLBACK(on_field_view),
				      bind, bind_closure_free, 0);
	} else if (GTK_IS_EDITABLE(control)) {
		g_signal_connect_data(control, "changed", G_CALLBACK(on_field),
				      bind, bind_closure_free, 0);
	} else {
		g_signal_connect_data(control, "notify::selected",
				      G_CALLBACK(on_choice_field), bind,
				      bind_closure_free, 0);
	}

	gtk_box_append(GTK_BOX(box), label);
	gtk_box_append(GTK_BOX(box), control);

	if (field->hint != NULL) {
		GtkWidget *hint = gtk_label_new(field->hint);

		gtk_label_set_xalign(GTK_LABEL(hint), 0.0f);
		gtk_label_set_wrap(GTK_LABEL(hint), TRUE);
		gtk_widget_add_css_class(hint, "dim-label");
		gtk_widget_add_css_class(hint, "caption");
		gtk_box_append(GTK_BOX(box), hint);
	}

	gtk_box_append(GTK_BOX(box), error);
}

static void
on_choice_field(GtkDropDown *drop, GParamSpec *pspec, gpointer user_data)
{
	FieldBind *bind = user_data;
	GtkStringObject *item;
	const gchar *text = "";
	g_autoptr(GError) error = NULL;

	(void)pspec;

	if (bind->builder->busy)
		return;

	item = gtk_drop_down_get_selected_item(drop);

	if (item != NULL)
		text = gtk_string_object_get_string(item);

	if (!clawt_lrg_condition_field_set(bind->node, bind->field, text,
					   &error))
		gtk_label_set_text(GTK_LABEL(bind->error),
				   error != NULL ? error->message : "");
	else
		gtk_label_set_text(GTK_LABEL(bind->error), "");

	if (g_strcmp0(bind->field->name, "measure") == 0)
		rebuild_tree(bind->builder);
}

static void
add_node(CondBuilder *builder, GtkWidget *parent, ClawtLrgCondNode *node,
	 ClawtLrgCondNode *owner, guint index)
{
	RowBind *bind = g_new0(RowBind, 1);
	GtkWidget *card = gtk_box_new(GTK_ORIENTATION_VERTICAL, 4);
	GtkWidget *head = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);
	GtkWidget *shape;
	GtkWidget *not_button;
	GtkStringList *labels = gtk_string_list_new(NULL);
	const gchar *const *ids = NULL;
	const gchar *const *names = NULL;
	const ClawtLrgCondField *fields;
	guint n = 0;
	guint i;
	guint selected = 0;

	bind->builder = builder;
	bind->node = node;
	bind->parent = owner;
	bind->index = index;
	gtk_widget_set_margin_start(card, owner != NULL ? 16 : 0);
	gtk_widget_add_css_class(card, "card");
	gtk_widget_set_margin_top(card, 4);
	gtk_widget_set_margin_bottom(card, 4);
	clawt_lrg_condition_shapes(&ids, &names);

	for (i = 0; ids != NULL && ids[i] != NULL; i++) {
		gtk_string_list_append(labels, names[i]);

		if (g_strcmp0(ids[i], node->shape) == 0)
			selected = i;
	}

	shape = gtk_drop_down_new(G_LIST_MODEL(labels), NULL);
	gtk_drop_down_set_selected(GTK_DROP_DOWN(shape), selected);
	g_signal_connect_data(shape, "notify::selected", G_CALLBACK(on_shape),
			      bind, NULL, 0);
	not_button = gtk_button_new_with_label("Not");
	g_signal_connect(not_button, "clicked", G_CALLBACK(on_not), bind);
	gtk_box_append(GTK_BOX(head), shape);
	gtk_box_append(GTK_BOX(head), not_button);

	if (!clawt_lrg_condition_is_group(node)) {
		GtkWidget *spin = gtk_spin_button_new_with_range(1, 100000, 1);
		GtkWidget *for_label = gtk_label_new("for N checks");

		gtk_spin_button_set_value(GTK_SPIN_BUTTON(spin), node->for_n);
		g_signal_connect(spin, "value-changed", G_CALLBACK(on_for),
				 bind);
		gtk_box_append(GTK_BOX(head), for_label);
		gtk_box_append(GTK_BOX(head), spin);
	}

	if (owner != NULL) {
		GtkWidget *remove = gtk_button_new_with_label("Remove");

		g_signal_connect(remove, "clicked", G_CALLBACK(on_remove),
				 bind);
		gtk_box_append(GTK_BOX(head), remove);
	}

	gtk_box_append(GTK_BOX(card), head);

	if (node->error != NULL) {
		GtkWidget *error = gtk_label_new(node->error);

		gtk_label_set_wrap(GTK_LABEL(error), TRUE);
		gtk_label_set_xalign(GTK_LABEL(error), 0.0f);
		gtk_widget_add_css_class(error, "error");
		gtk_box_append(GTK_BOX(card), error);
	}

	fields = clawt_lrg_condition_fields(node, &n);

	for (i = 0; i < n; i++)
		add_field(builder, card, node, &fields[i]);

	if (clawt_lrg_condition_is_group(node)) {
		GtkWidget *add = gtk_button_new_with_label("Add a check");

		g_signal_connect(add, "clicked", G_CALLBACK(on_add_child),
				 bind);
		gtk_box_append(GTK_BOX(card), add);

		for (i = 0; node->children != NULL && i < node->children->len;
		     i++)
			add_node(builder, card,
				 g_ptr_array_index(node->children, i), node, i);
	}

	g_object_set_data_full(G_OBJECT(card), "row-bind", bind, g_free);
	gtk_box_append(GTK_BOX(parent), card);
}

static void
rebuild_tree(CondBuilder *builder)
{
	GtkWidget *child;

	builder->busy = TRUE;

	while ((child = gtk_widget_get_first_child(builder->tree_box)) != NULL)
		gtk_box_remove(GTK_BOX(builder->tree_box), child);

	if (builder->when != NULL)
		add_node(builder, builder->tree_box, builder->when, NULL, 0);

	builder->busy = FALSE;
	show_row_error(builder);
}

static void
on_add_alongside(GtkButton *button, gpointer user_data)
{
	CondBuilder *builder = user_data;

	(void)button;
	clawt_lrg_condition_add_alongside(&builder->when);
	rebuild_tree(builder);
}

static JsonNode *
test_body(CondBuilder *builder)
{
	ClawtLrgCondForm form;
	g_autofree gchar *instructions = view_text(builder->instructions);
	JsonObject *object;
	JsonNode *when;
	JsonNode *node;

	fill_form(builder, &form);
	form.instructions = instructions;
	when = clawt_lrg_condition_to_json(builder->when);
	object = json_object_new();
	json_object_set_string_member(object, "agent",
				      form.agent != NULL ? form.agent : "");

	if (!builder->creating && builder->id != NULL)
		json_object_set_string_member(object, "id", builder->id);

	json_object_set_member(object, "when", when);
	node = json_node_new(JSON_NODE_OBJECT);
	json_node_take_object(node, object);

	return node;
}

static void
on_test(GtkButton *button, gpointer user_data)
{
	CondBuilder *builder = user_data;
	g_autoptr(JsonNode) reply = NULL;
	g_autofree gchar *lines = NULL;

	(void)button;

	if (g_strcmp0(gtk_stack_get_visible_child_name(builder->stack),
		      "yaml") == 0 &&
	    !yaml_into_form(builder))
		return;

	reply = clawt_window_request(builder->window, "routine.test",
				     test_body(builder));

	if (reply == NULL)
		return;

	lines = clawt_lrg_condition_test_lines(reply);
	gtk_label_set_text(GTK_LABEL(builder->test_label), lines);
	gtk_widget_set_visible(builder->test_label, TRUE);
}

static void
on_checks(GtkButton *button, gpointer user_data)
{
	CondBuilder *builder = user_data;
	g_autoptr(JsonNode) reply = NULL;
	g_autofree gchar *lines = NULL;
	JsonObject *object;
	JsonNode *node;

	(void)button;

	if (builder->creating || builder->id == NULL) {
		gtk_label_set_text(GTK_LABEL(builder->test_label),
				   "Save the routine before its checks exist.");
		gtk_widget_set_visible(builder->test_label, TRUE);
		return;
	}

	object = json_object_new();
	json_object_set_string_member(object, "id", builder->id);
	json_object_set_int_member(object, "limit", 200);
	node = json_node_new(JSON_NODE_OBJECT);
	json_node_take_object(node, object);
	reply = clawt_window_request(builder->window, "routine.history", node);

	if (reply == NULL)
		return;

	lines = clawt_lrg_condition_history_lines(reply);
	gtk_label_set_text(GTK_LABEL(builder->test_label), lines);
	gtk_widget_set_visible(builder->test_label, TRUE);
}

static void
on_save(GtkButton *button, gpointer user_data)
{
	CondBuilder *builder = user_data;
	g_autoptr(GError) error = NULL;
	g_autoptr(JsonNode) payload = NULL;
	g_autoptr(JsonNode) reply = NULL;
	JsonNode *changes;

	(void)button;

	if (g_strcmp0(gtk_stack_get_visible_child_name(builder->stack),
		      "yaml") == 0 &&
	    !yaml_into_form(builder))
		return;

	payload = payload_of(builder, &error);

	if (payload == NULL) {
		gboolean held = builder->busy;

		rebuild_tree(builder);
		builder->busy = held;
		clawt_window_toast(builder->window,
				   error != NULL ? error->message
						 : "That routine is not ready.");
		return;
	}

	/* Only what was changed here: the rest may have been, elsewhere. */
	changes = clawt_ipc_payload_changes(payload, builder->before, "id",
					    TRUE);

	if (changes == NULL) {
		clawt_window_toast(builder->window, "Nothing changed.");
		clawt_gtk_close_dialog(builder->dialog);
		return;
	}

	reply = clawt_window_request(builder->window,
				     builder->creating ? "routine.add"
						       : "routine.update",
				     changes);

	if (reply == NULL)
		return;

	clawt_gtk_refresh_routines(builder->window);
	clawt_gtk_close_dialog(builder->dialog);
}

static GtkStringList *
id_labels(guint (*count)(void), const gchar *(*nth_label)(guint))
{
	GtkStringList *labels = gtk_string_list_new(NULL);
	guint i;

	for (i = 0; i < count(); i++)
		gtk_string_list_append(labels, nth_label(i));

	return labels;
}

static GtkWidget *
switch_row(const gchar *title, const gchar *subtitle, gboolean active)
{
	GtkWidget *row = adw_switch_row_new();

	adw_preferences_row_set_use_markup(ADW_PREFERENCES_ROW(row), FALSE);
	adw_preferences_row_set_title(ADW_PREFERENCES_ROW(row), title);

	if (subtitle != NULL)
		adw_action_row_set_subtitle(ADW_ACTION_ROW(row), subtitle);

	adw_switch_row_set_active(ADW_SWITCH_ROW(row), active);

	return row;
}

static void
load_names(CondBuilder *builder, JsonNode *reply, const gchar *array_key,
	   const gchar *id_key, GStrv *out)
{
	JsonObject *root = (reply != NULL) ? clawt_payload_of(reply) : NULL;
	JsonArray *array = (root != NULL && json_object_has_member(root,
								   array_key))
		? json_object_get_array_member(root, array_key) : NULL;
	g_autoptr(GPtrArray) ids = g_ptr_array_new();
	guint i;

	for (i = 0; array != NULL && i < json_array_get_length(array); i++) {
		JsonObject *item = json_array_get_object_element(array, i);
		const gchar *id = clawt_json_string(item, id_key, NULL);

		if (id != NULL && *id != '\0')
			g_ptr_array_add(ids, g_strdup(id));
	}

	g_ptr_array_add(ids, NULL);
	*out = (GStrv)g_ptr_array_free(g_steal_pointer(&ids), FALSE);
}

void
clawt_gtk_open_conditional_routine(ClawtWindow *self, JsonObject *existing)
{
	CondBuilder *builder = g_new0(CondBuilder, 1);
	AdwDialog *window = adw_dialog_new();
	GtkWidget *toolbar = adw_toolbar_view_new();
	GtkWidget *stack = gtk_stack_new();
	GtkWidget *switcher = gtk_stack_switcher_new();
	GtkWidget *form_page = adw_preferences_page_new();
	GtkWidget *yaml_page = gtk_box_new(GTK_ORIENTATION_VERTICAL, 6);
	GtkWidget *what = adw_preferences_group_new();
	GtkWidget *where = adw_preferences_group_new();
	GtkWidget *cadence = adw_preferences_group_new();
	GtkWidget *policy = adw_preferences_group_new();
	GtkWidget *tree = adw_preferences_group_new();
	GtkWidget *save;
	GtkWidget *test;
	GtkWidget *checks;
	GtkWidget *add;
	GtkWidget *yaml_scroll;
	GtkStringList *agent_labels = gtk_string_list_new(NULL);
	g_autoptr(JsonNode) agents = NULL;
	g_autoptr(JsonNode) connectors = NULL;
	const gchar *const fire_ids[] = { "on_change", "while_true", NULL };
	const gchar *const fire_labels[] = {
		"When it becomes true", "While it stays true", NULL
	};
	GtkStringList *fires = gtk_string_list_new(fire_labels);
	guint i;

	builder->window = self;
	builder->dialog = window;
	builder->creating = existing == NULL;
	builder->id = g_strdup(existing != NULL
				? clawt_json_string(existing, "id", "") : "");
	builder->when = clawt_lrg_condition_from_json(
		existing != NULL ? json_object_get_member(existing, "when")
				 : NULL);
	agents = clawt_window_request(self, "agent.list", NULL);
	connectors = clawt_window_request_quiet(self, "connector.list", NULL);
	load_names(builder, agents, "agents", "id", &builder->agents);
	load_names(builder, connectors, "connectors", "name",
		   &builder->connectors);

	adw_dialog_set_title(window, builder->creating
					? "New conditional routine"
					: builder->id);
	adw_dialog_set_content_width(window, 760);
	adw_dialog_set_content_height(window, 860);
	g_object_set_data_full(G_OBJECT(window), "builder", builder,
			       builder_free);

	adw_preferences_group_set_title(ADW_PREFERENCES_GROUP(what),
					"What it does");
	adw_preferences_group_set_description(
		ADW_PREFERENCES_GROUP(what),
		"Checked on a schedule, runs only when the condition holds. "
		"A check does not wake the agent.");
	builder->id_row = clawt_gtk_add_entry(what, "Name",
					      builder->id != NULL ? builder->id
								  : "");
	gtk_widget_set_sensitive(builder->id_row, builder->creating);
	builder->description_row = clawt_gtk_add_entry(
		what, "Description",
		existing != NULL ? clawt_json_string(existing, "description",
						     "") : "");
	builder->instructions = GTK_TEXT_VIEW(gtk_text_view_new());
	gtk_text_view_set_wrap_mode(builder->instructions, GTK_WRAP_WORD_CHAR);
	gtk_widget_set_size_request(GTK_WIDGET(builder->instructions), -1, 120);
	set_view_text(builder->instructions,
		      existing != NULL
			  ? clawt_json_string(existing, "instructions", "")
			  : "");
	{
		GtkWidget *scroll = gtk_scrolled_window_new();

		gtk_scrolled_window_set_child(GTK_SCROLLED_WINDOW(scroll),
					      GTK_WIDGET(builder->instructions));
		gtk_widget_add_css_class(scroll, "card");
		adw_preferences_group_add(ADW_PREFERENCES_GROUP(what), scroll);
	}

	adw_preferences_group_set_title(ADW_PREFERENCES_GROUP(where),
					"Who and where");

	for (i = 0; builder->agents != NULL && builder->agents[i] != NULL; i++)
		gtk_string_list_append(agent_labels, builder->agents[i]);

	builder->agent_row = clawt_gtk_combo_row_new();
	adw_preferences_row_set_title(ADW_PREFERENCES_ROW(builder->agent_row),
				      "Agent");
	adw_combo_row_set_model(ADW_COMBO_ROW(builder->agent_row),
				G_LIST_MODEL(agent_labels));

	if (existing != NULL)
		select_agent(builder,
			     clawt_json_string(existing, "agent", ""));

	adw_preferences_group_add(ADW_PREFERENCES_GROUP(where),
				  builder->agent_row);
	builder->directory_row = clawt_gtk_add_entry(
		where, "Folder",
		existing != NULL ? clawt_json_string(existing, "directory", "")
				 : "");
	builder->model_row = clawt_gtk_add_entry(
		where, "Model",
		existing != NULL ? clawt_json_string(existing, "model", "")
				 : "");
	builder->worktree_row = switch_row(
		"Use a git worktree", NULL,
		existing != NULL && clawt_json_boolean(existing, "worktree",
						       FALSE));
	adw_preferences_group_add(ADW_PREFERENCES_GROUP(where),
				  builder->worktree_row);

	adw_preferences_group_set_title(ADW_PREFERENCES_GROUP(cadence),
					"Check cadence");
	adw_preferences_group_set_description(
		ADW_PREFERENCES_GROUP(cadence),
		"every replaces the schedule as the check clock. Leave it "
		"empty to check on the schedule.");
	builder->every_row = clawt_gtk_add_entry(
		cadence, "Every",
		existing != NULL ? clawt_json_string(existing, "every", "")
				 : "");
	builder->schedule_row = clawt_gtk_combo_row_new();
	adw_preferences_row_set_title(ADW_PREFERENCES_ROW(builder->schedule_row),
				      "Schedule");
	adw_combo_row_set_model(ADW_COMBO_ROW(builder->schedule_row),
				G_LIST_MODEL(id_labels(clawt_schedule_count,
						       clawt_schedule_nth_label)));

	for (i = 0; i < clawt_schedule_count(); i++) {
		const gchar *want = existing != NULL
			? clawt_json_string(existing, "schedule", "daily")
			: "daily";

		if (g_strcmp0(clawt_schedule_nth(i), want) == 0)
			adw_combo_row_set_selected(
				ADW_COMBO_ROW(builder->schedule_row), i);
	}

	adw_preferences_group_add(ADW_PREFERENCES_GROUP(cadence),
				  builder->schedule_row);
	builder->at_row = clawt_gtk_add_entry(
		cadence, "At",
		existing != NULL ? clawt_json_string(existing, "at", "09:00")
				 : "09:00");
	builder->weekday_row = clawt_gtk_combo_row_new();
	adw_preferences_row_set_title(ADW_PREFERENCES_ROW(builder->weekday_row),
				      "Day");
	adw_combo_row_set_model(
		ADW_COMBO_ROW(builder->weekday_row),
		G_LIST_MODEL(id_labels(clawt_weekday_count,
				       clawt_weekday_nth_label)));

	for (i = 0; i < clawt_weekday_count(); i++) {
		const gchar *want = existing != NULL
			? clawt_json_string(existing, "weekday", "monday")
			: "monday";

		if (g_ascii_strcasecmp(clawt_weekday_nth(i), want) == 0)
			adw_combo_row_set_selected(
				ADW_COMBO_ROW(builder->weekday_row), i);
	}

	adw_preferences_group_add(ADW_PREFERENCES_GROUP(cadence),
				  builder->weekday_row);
	builder->cron_row = clawt_gtk_add_entry(
		cadence, "Cron expression",
		existing != NULL ? clawt_json_string(existing, "cron", "")
				 : "");

	adw_preferences_group_set_title(ADW_PREFERENCES_GROUP(policy),
					"Firing");
	builder->fire_row = clawt_gtk_combo_row_new();
	adw_preferences_row_set_title(ADW_PREFERENCES_ROW(builder->fire_row),
				      "Wake");
	adw_combo_row_set_model(ADW_COMBO_ROW(builder->fire_row),
				G_LIST_MODEL(fires));
	select_string(builder->fire_row, fire_ids,
		      existing != NULL
			  ? clawt_json_string(existing, "fire", "on_change")
			  : "on_change",
		      "on_change");
	adw_preferences_group_add(ADW_PREFERENCES_GROUP(policy),
				  builder->fire_row);
	builder->cooldown_row = clawt_gtk_add_entry(
		policy, "Cooldown",
		existing != NULL ? clawt_json_string(existing, "cooldown", "")
				 : "");
	builder->expires_row = clawt_gtk_add_entry(
		policy, "Expires",
		existing != NULL ? clawt_json_string(existing, "expires", "")
				 : "");
	builder->max_runs_row = clawt_gtk_add_entry(policy, "Max runs a day",
						   "");

	if (existing != NULL &&
	    json_object_has_member(existing, "max_runs_per_day")) {
		g_autofree gchar *text = g_strdup_printf(
			"%" G_GINT64_FORMAT,
			clawt_json_int(existing, "max_runs_per_day", 0));

		gtk_editable_set_text(GTK_EDITABLE(builder->max_runs_row),
				      text);
	}

	builder->error_limit_row = clawt_gtk_add_entry(policy, "Error limit",
						       "");

	if (existing != NULL &&
	    json_object_has_member(existing, "error_limit")) {
		g_autofree gchar *text = g_strdup_printf(
			"%" G_GINT64_FORMAT,
			clawt_json_int(existing, "error_limit", 3));

		gtk_editable_set_text(GTK_EDITABLE(builder->error_limit_row),
				      text);
	}

	builder->once_row = switch_row(
		"Once", "Turn it off after the first wake.",
		existing != NULL && clawt_json_boolean(existing, "once",
						       FALSE));
	adw_preferences_group_add(ADW_PREFERENCES_GROUP(policy),
				  builder->once_row);
	/* An integer on the wire, so the int reader (VENTURE #796). */
	{
		g_autofree gchar *text = g_strdup_printf(
			"%" G_GINT64_FORMAT,
			existing != NULL
				? clawt_json_int(existing, "jitter_seconds", 0)
				: (gint64)0);

		builder->jitter_row = clawt_gtk_add_entry(policy,
							  "Jitter seconds",
							  text);
	}

	builder->max_failures_row = clawt_gtk_add_entry(
		policy, "Turn off after failed starts", "3");

	if (existing != NULL) {
		g_autofree gchar *text = g_strdup_printf(
			"%" G_GINT64_FORMAT,
			clawt_json_int(existing, "max_start_failures", 3));

		gtk_editable_set_text(GTK_EDITABLE(builder->max_failures_row),
				      text);
	}

	builder->enabled_row = switch_row(
		"Enabled", NULL,
		existing == NULL || clawt_json_boolean(existing, "enabled",
						       TRUE));
	builder->catch_up_row = switch_row(
		"Run a missed one at startup",
		"Kept on an edit. A conditional check does not catch up.",
		existing != NULL && clawt_json_boolean(existing, "catch_up",
						       FALSE));
	builder->read_only_row = switch_row(
		"Read-only", NULL,
		existing != NULL && clawt_json_boolean(existing, "read_only",
						       FALSE));
	builder->proactive_row = switch_row(
		"Proactive", NULL,
		existing != NULL && clawt_json_boolean(existing, "proactive",
						       FALSE));
	builder->locked_row = switch_row(
		"Locked", NULL,
		existing != NULL && clawt_json_boolean(existing, "locked",
						       FALSE));
	adw_preferences_group_add(ADW_PREFERENCES_GROUP(policy),
				  builder->enabled_row);
	adw_preferences_group_add(ADW_PREFERENCES_GROUP(policy),
				  builder->catch_up_row);
	adw_preferences_group_add(ADW_PREFERENCES_GROUP(policy),
				  builder->read_only_row);
	adw_preferences_group_add(ADW_PREFERENCES_GROUP(policy),
				  builder->proactive_row);
	adw_preferences_group_add(ADW_PREFERENCES_GROUP(policy),
				  builder->locked_row);

	adw_preferences_group_set_title(ADW_PREFERENCES_GROUP(tree),
					"Condition");
	builder->error_label = gtk_label_new("");
	gtk_label_set_wrap(GTK_LABEL(builder->error_label), TRUE);
	gtk_label_set_xalign(GTK_LABEL(builder->error_label), 0.0f);
	gtk_widget_add_css_class(builder->error_label, "error");
	gtk_widget_set_visible(builder->error_label, FALSE);
	builder->tree_box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 6);
	builder->test_label = gtk_label_new("");
	gtk_label_set_wrap(GTK_LABEL(builder->test_label), TRUE);
	gtk_label_set_xalign(GTK_LABEL(builder->test_label), 0.0f);
	gtk_label_set_selectable(GTK_LABEL(builder->test_label), TRUE);
	gtk_widget_set_visible(builder->test_label, FALSE);
	add = gtk_button_new_with_label("Add condition");
	test = gtk_button_new_with_label("Test now");
	checks = gtk_button_new_with_label("Checks");
	g_signal_connect(add, "clicked", G_CALLBACK(on_add_alongside),
			 builder);
	g_signal_connect(test, "clicked", G_CALLBACK(on_test), builder);
	g_signal_connect(checks, "clicked", G_CALLBACK(on_checks), builder);
	adw_preferences_group_add(ADW_PREFERENCES_GROUP(tree),
				  builder->error_label);
	adw_preferences_group_add(ADW_PREFERENCES_GROUP(tree),
				  builder->tree_box);
	adw_preferences_group_add(ADW_PREFERENCES_GROUP(tree), add);
	adw_preferences_group_add(ADW_PREFERENCES_GROUP(tree), test);
	adw_preferences_group_add(ADW_PREFERENCES_GROUP(tree), checks);
	adw_preferences_group_add(ADW_PREFERENCES_GROUP(tree),
				  builder->test_label);
	rebuild_tree(builder);

	adw_preferences_page_add(ADW_PREFERENCES_PAGE(form_page),
				 ADW_PREFERENCES_GROUP(what));
	adw_preferences_page_add(ADW_PREFERENCES_PAGE(form_page),
				 ADW_PREFERENCES_GROUP(where));
	adw_preferences_page_add(ADW_PREFERENCES_PAGE(form_page),
				 ADW_PREFERENCES_GROUP(cadence));
	adw_preferences_page_add(ADW_PREFERENCES_PAGE(form_page),
				 ADW_PREFERENCES_GROUP(policy));
	adw_preferences_page_add(ADW_PREFERENCES_PAGE(form_page),
				 ADW_PREFERENCES_GROUP(tree));

	builder->yaml = GTK_TEXT_VIEW(gtk_text_view_new());
	gtk_text_view_set_monospace(builder->yaml, TRUE);
	gtk_widget_add_css_class(GTK_WIDGET(builder->yaml), "monospace");
	yaml_scroll = gtk_scrolled_window_new();
	gtk_scrolled_window_set_child(GTK_SCROLLED_WINDOW(yaml_scroll),
				      GTK_WIDGET(builder->yaml));
	gtk_widget_set_vexpand(yaml_scroll, TRUE);
	gtk_box_append(GTK_BOX(yaml_page), yaml_scroll);
	gtk_widget_set_margin_top(yaml_page, 12);
	gtk_widget_set_margin_bottom(yaml_page, 12);
	gtk_widget_set_margin_start(yaml_page, 12);
	gtk_widget_set_margin_end(yaml_page, 12);

	gtk_stack_add_titled(GTK_STACK(stack), form_page, "form", "Form");
	gtk_stack_add_titled(GTK_STACK(stack), yaml_page, "yaml", "YAML");
	builder->stack = GTK_STACK(stack);
	gtk_stack_switcher_set_stack(GTK_STACK_SWITCHER(switcher),
				     GTK_STACK(stack));
	g_signal_connect(stack, "notify::visible-child-name",
			 G_CALLBACK(on_stack), builder);

	save = gtk_button_new_with_label(builder->creating ? "Create" : "Save");
	gtk_widget_add_css_class(save, "suggested-action");
	g_signal_connect(save, "clicked", G_CALLBACK(on_save), builder);

	{
		GtkWidget *bar = adw_header_bar_new();

		adw_header_bar_pack_start(ADW_HEADER_BAR(bar), switcher);
		adw_header_bar_pack_end(ADW_HEADER_BAR(bar), save);
		adw_toolbar_view_add_top_bar(ADW_TOOLBAR_VIEW(toolbar), bar);
	}

	adw_toolbar_view_set_content(ADW_TOOLBAR_VIEW(toolbar), stack);
	adw_dialog_set_child(window, toolbar);

	/* read back off the controls, so it is what they would say unmoved */
	if (!builder->creating)
		builder->before = payload_of(builder, NULL);

	clawt_gtk_present_dialog(window, GTK_WIDGET(self));
}
