/*
 * lrg-routine-builder.c - The conditional routine builder in lrg
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * The same rows as the GTK builder (lrg-condition-model.c).  lrg leaves
 * out the agent and connector pickers: those fields are entries.  It
 * has no GtkSourceView; a command, a snippet and the YAML view are
 * clawt_lrg_editor() with a language when one fits.  Test now calls
 * routine.test and, for a file content check, prints the count and
 * the first matching lines.  A regex the engine refuses is drawn on
 * that row.  Checks calls routine.history.  Nothing here wakes an
 * agent.
 */

#include "lrg-routine-builder.h"

#include "clawt-lrg-condition-model.h"
#include "clawt-lrg-work-model.h"

typedef struct _CondEditor CondEditor;

typedef struct {
	CondEditor		*editor;
	ClawtLrgCondNode	*node;
	const ClawtLrgCondField	*field;
	LrgWidget		*control;
	gboolean		 editor_control;
	gboolean		 combo;
} LiveField;

typedef struct {
	ClawtLrgCondNode	*node;
	LrgWidget		*spin;
} ForSpin;

struct _CondEditor {
	ClawtLrgApp		*app;
	LrgDialog		*dialog;
	gboolean		 creating;
	gboolean		 busy;		/* a request is out */
	gboolean		 filling;	/* the form is being drawn */
	gboolean		 form_dirty;
	gchar			*id;
	gchar			*yaml_snapshot;
	ClawtLrgCondNode	*when;
	LrgWidget		*content;
	LrgWidget		*id_entry;
	LrgWidget		*description;
	LrgWidget		*instructions;
	LrgWidget		*agent;
	LrgWidget		*directory;
	LrgWidget		*model;
	LrgWidget		*schedule;
	LrgWidget		*at;
	LrgWidget		*weekday;
	LrgWidget		*cron;
	LrgWidget		*every;
	LrgWidget		*fire;
	LrgWidget		*cooldown;
	LrgWidget		*expires;
	LrgWidget		*max_runs;
	LrgWidget		*error_limit;
	LrgWidget		*jitter;
	LrgWidget		*max_failures;
	LrgWidget		*worktree;
	LrgWidget		*enabled;
	LrgWidget		*catch_up;
	LrgWidget		*read_only;
	LrgWidget		*proactive;
	LrgWidget		*locked;
	LrgWidget		*once;
	LrgWidget		*tree;
	LrgWidget		*error_line;
	LrgWidget		*test_line;
	LrgWidget		*yaml;
	GPtrArray		*live;
	GPtrArray		*fors;
	JsonNode		*before;	/* the payload it opened with */
};

static CondEditor *editor_ref(CondEditor *editor);
static void editor_unref(CondEditor *editor);
static void rebuild(CondEditor *editor);
static void sync_for(CondEditor *editor);

static void
editor_free(CondEditor *editor)
{
	if (editor == NULL)
		return;

	clawt_lrg_condition_node_free(editor->when);
	g_clear_pointer(&editor->live, g_ptr_array_unref);
	g_clear_pointer(&editor->fors, g_ptr_array_unref);
	g_clear_pointer(&editor->before, json_node_unref);
	g_free(editor->id);
	g_free(editor->yaml_snapshot);
	g_clear_weak_pointer(&editor->dialog);

	if (editor->content != NULL)
		g_object_unref(editor->content);
}

static CondEditor *
editor_ref(CondEditor *editor)
{
	return g_rc_box_acquire(editor);
}

static void
editor_unref(CondEditor *editor)
{
	g_rc_box_release_full(editor, (GDestroyNotify)editor_free);
}

static void
mark_form(GObject *control, gpointer user_data)
{
	CondEditor *editor = user_data;

	(void)control;

	if (editor->filling)
		return;

	editor->form_dirty = TRUE;
}

/* The same for a switch, whose signal carries what it now is. */
static void
mark_form_toggled(LrgCheckbox *toggle, gboolean active, gpointer user_data)
{
	(void)active;
	mark_form(G_OBJECT(toggle), user_data);
}

static void
pull_live(CondEditor *editor)
{
	guint i;

	sync_for(editor);

	for (i = 0; editor->live != NULL && i < editor->live->len; i++) {
		LiveField *live = g_ptr_array_index(editor->live, i);
		g_autoptr(GError) error = NULL;
		g_autofree gchar *owned = NULL;
		const gchar *text = "";

		if (live->field == NULL)
			continue;

		if (live->editor_control)
			owned = clawt_lrg_editor_text(live->control);
		else if (live->combo)
			text = clawt_lrg_combo_id(live->control);
		else
			text = clawt_lrg_entry_text(live->control);

		if (owned != NULL)
			text = owned;

		clawt_lrg_condition_field_set(live->node, live->field,
					      text != NULL ? text : "",
					      &error);
	}
}

static void
read_form(CondEditor *editor, ClawtLrgCondForm *form, gchar **instructions)
{
	pull_live(editor);
	memset(form, 0, sizeof(*form));
	*instructions = clawt_lrg_editor_text(editor->instructions);
	form->creating = editor->creating;
	form->id = editor->creating ? clawt_lrg_entry_text(editor->id_entry)
				    : editor->id;
	form->description = clawt_lrg_entry_text(editor->description);
	form->instructions = *instructions;
	form->agent = clawt_lrg_entry_text(editor->agent);
	form->directory = clawt_lrg_entry_text(editor->directory);
	form->model = clawt_lrg_entry_text(editor->model);
	form->schedule = clawt_lrg_combo_id(editor->schedule);
	form->at = clawt_lrg_entry_text(editor->at);
	form->weekday = clawt_lrg_combo_id(editor->weekday);
	form->cron = clawt_lrg_entry_text(editor->cron);
	form->every = clawt_lrg_entry_text(editor->every);
	form->fire = clawt_lrg_combo_id(editor->fire);
	form->cooldown = clawt_lrg_entry_text(editor->cooldown);
	form->expires = clawt_lrg_entry_text(editor->expires);
	form->jitter = clawt_lrg_entry_text(editor->jitter);
	form->worktree = clawt_lrg_switch_active(editor->worktree);
	form->enabled = clawt_lrg_switch_active(editor->enabled);
	form->catch_up = clawt_lrg_switch_active(editor->catch_up);
	form->read_only = clawt_lrg_switch_active(editor->read_only);
	form->proactive = clawt_lrg_switch_active(editor->proactive);
	form->locked = clawt_lrg_switch_active(editor->locked);
	form->once = clawt_lrg_switch_active(editor->once);
	form->max_failures = (gint64)lrg_spin_box_get_value(
		LRG_SPIN_BOX(editor->max_failures));
	form->max_runs = -1;
	form->error_limit = -1;

	if (clawt_lrg_entry_text(editor->max_runs)[0] != '\0')
		form->max_runs = g_ascii_strtoll(
			clawt_lrg_entry_text(editor->max_runs), NULL, 10);

	if (clawt_lrg_entry_text(editor->error_limit)[0] != '\0')
		form->error_limit = g_ascii_strtoll(
			clawt_lrg_entry_text(editor->error_limit), NULL, 10);

	form->when = editor->when;
}

static void
show_error(CondEditor *editor)
{
	g_autofree gchar *text = clawt_lrg_condition_error_text(editor->when);

	clawt_lrg_paragraph_set_text(editor->error_line,
				     text != NULL ? text : "");
}

static void
on_shape(GObject *control, gpointer user_data)
{
	LiveField *live = user_data;

	(void)control;

	/*
	 * Not `busy`: with a save or a test out, the combo already shows the
	 * new shape, and a node left at the old one is what gets saved next.
	 */
	if (live->editor->filling)
		return;

	pull_live(live->editor);
	g_ptr_array_set_size(live->editor->fors, 0);
	clawt_lrg_condition_set_shape(live->node,
				      clawt_lrg_combo_id(live->control));
	live->editor->form_dirty = TRUE;
	rebuild(live->editor);
}

static void
on_not(LrgButton *button, gpointer user_data)
{
	LiveField *live = user_data;
	ClawtLrgCondNode *parent = g_object_get_data(G_OBJECT(button),
						     "parent");
	guint index = GPOINTER_TO_UINT(g_object_get_data(G_OBJECT(button),
							 "index"));

	pull_live(live->editor);
	g_ptr_array_set_size(live->editor->fors, 0);

	if (parent == NULL)
		clawt_lrg_condition_toggle_not(&live->editor->when);
	else
		clawt_lrg_condition_toggle_child(parent, index);

	live->editor->form_dirty = TRUE;
	rebuild(live->editor);
}

static void
on_remove(LrgButton *button, gpointer user_data)
{
	CondEditor *editor = user_data;
	ClawtLrgCondNode *parent = g_object_get_data(G_OBJECT(button),
						     "parent");
	guint index = GPOINTER_TO_UINT(g_object_get_data(G_OBJECT(button),
							 "index"));

	if (parent == NULL)
		return;

	pull_live(editor);
	g_ptr_array_set_size(editor->fors, 0);
	clawt_lrg_condition_remove_child(parent, index);
	editor->form_dirty = TRUE;
	rebuild(editor);
}

static void
on_add_child(LrgButton *button, gpointer user_data)
{
	ClawtLrgCondNode *node = user_data;
	CondEditor *editor = g_object_get_data(G_OBJECT(button), "editor");

	pull_live(editor);
	g_ptr_array_set_size(editor->fors, 0);
	clawt_lrg_condition_add_leaf(node);
	editor->form_dirty = TRUE;
	rebuild(editor);
}

static void
add_fields(CondEditor *editor, LrgWidget *card, ClawtLrgCondNode *node)
{
	const ClawtLrgCondField *fields;
	guint n = 0;
	guint i;

	fields = clawt_lrg_condition_fields(node, &n);

	for (i = 0; i < n; i++) {
		LiveField *live = g_new0(LiveField, 1);
		g_autofree gchar *text = clawt_lrg_condition_field_text(
			node, &fields[i]);
		LrgWidget *row = clawt_lrg_form_new();

		live->editor = editor;
		live->node = node;
		live->field = &fields[i];

		if (fields[i].kind == CLAWT_LRG_CF_CHOICE ||
		    fields[i].kind == CLAWT_LRG_CF_TRISTATE) {
			g_auto(GStrv) parts = g_strsplit(
				fields[i].kind == CLAWT_LRG_CF_TRISTATE
					? ",true,false"
					: fields[i].choices,
				",", -1);
			guint p;

			for (p = 0; parts[p] != NULL; p++)
				g_strstrip(parts[p]);

			live->control = clawt_lrg_combo(
				(const gchar *const *)parts,
				(const gchar *const *)parts, text);
			live->combo = TRUE;
			g_signal_connect(live->control, "changed",
					 G_CALLBACK(mark_form), editor);
		} else if (fields[i].kind == CLAWT_LRG_CF_MONO ||
			   fields[i].kind == CLAWT_LRG_CF_TEXT ||
			   fields[i].kind == CLAWT_LRG_CF_LINES ||
			   fields[i].kind == CLAWT_LRG_CF_FILTER) {
			const gchar *language = NULL;

			if (g_strcmp0(node->shape, "crispy") == 0 &&
			    g_strcmp0(fields[i].name, "code") == 0)
				language = "c";
			else if (g_strcmp0(fields[i].name, "command") == 0)
				language = NULL;

			live->control = clawt_lrg_editor(text, language);
			live->editor_control = TRUE;
			g_signal_connect(live->control, "changed",
					 G_CALLBACK(mark_form), editor);
		} else {
			live->control = clawt_lrg_entry(text, fields[i].hint);
			g_signal_connect(live->control, "text-changed",
					 G_CALLBACK(mark_form), editor);
		}

		clawt_lrg_form_add(row, fields[i].label, live->control,
				   fields[i].hint);
		clawt_lrg_take(card, row);
		g_ptr_array_add(editor->live, live);
	}
}

static void
add_node(CondEditor *editor, LrgWidget *parent, ClawtLrgCondNode *node,
	 ClawtLrgCondNode *owner, guint index)
{
	const gchar *const *ids = NULL;
	const gchar *const *labels = NULL;
	LrgWidget *card = clawt_lrg_vbox(4.0f);
	LrgWidget *head = clawt_lrg_hbox(6.0f);
	LiveField *shape_live = g_new0(LiveField, 1);
	LrgWidget *not_button;
	LrgWidget *spin;
	guint i;

	clawt_lrg_condition_shapes(&ids, &labels);
	shape_live->editor = editor;
	shape_live->node = node;
	shape_live->control = clawt_lrg_combo(ids, labels, node->shape);
	shape_live->combo = TRUE;
	g_signal_connect(shape_live->control, "changed", G_CALLBACK(on_shape),
			 shape_live);
	g_ptr_array_add(editor->live, shape_live);
	clawt_lrg_take(head, shape_live->control);
	not_button = clawt_lrg_button("Not", NULL, G_CALLBACK(on_not),
				      shape_live);
	g_object_set_data(G_OBJECT(not_button), "parent", owner);
	g_object_set_data(G_OBJECT(not_button), "index",
			  GUINT_TO_POINTER(index));
	clawt_lrg_take(head, not_button);

	if (!clawt_lrg_condition_is_group(node)) {
		spin = LRG_WIDGET(lrg_spin_box_new_with_range(1, 100000, 1));
		lrg_spin_box_set_value(LRG_SPIN_BOX(spin), node->for_n);
		g_object_set_data(G_OBJECT(spin), "node", node);
		g_signal_connect(spin, "value-changed", G_CALLBACK(mark_form),
				 editor);
		clawt_lrg_take(head, clawt_lrg_label("for N checks", NULL));
		clawt_lrg_take(head, spin);

		{
			ForSpin *held = g_new0(ForSpin, 1);

			held->node = node;
			held->spin = spin;
			g_ptr_array_add(editor->fors, held);
		}
	}

	if (owner != NULL) {
		LrgWidget *remove = clawt_lrg_button(
			"Remove", "danger", G_CALLBACK(on_remove), editor);

		g_object_set_data(G_OBJECT(remove), "parent", owner);
		g_object_set_data(G_OBJECT(remove), "index",
				  GUINT_TO_POINTER(index));
		clawt_lrg_take(head, remove);
	}

	clawt_lrg_take(card, head);

	/* The engine names the path. The same sentence GTK draws on the row. */
	if (node->error != NULL && node->error[0] != '\0')
		clawt_lrg_take(card, clawt_lrg_paragraph(node->error, "error"));

	add_fields(editor, card, node);

	if (clawt_lrg_condition_is_group(node)) {
		LrgWidget *add = clawt_lrg_button("Add a check", NULL,
						  G_CALLBACK(on_add_child),
						  node);

		g_object_set_data(G_OBJECT(add), "editor", editor);
		clawt_lrg_take(card, add);

		for (i = 0; node->children != NULL && i < node->children->len;
		     i++)
			add_node(editor, card,
				 g_ptr_array_index(node->children, i), node, i);
	}

	clawt_lrg_take(parent, clawt_lrg_card(card));
}

static void
sync_for(CondEditor *editor)
{
	guint i;

	/*
	 * The for-N spin is not a leaf field.  Read it before a rebuild
	 * throws the widgets away, and before save.
	 */
	for (i = 0; editor->fors != NULL && i < editor->fors->len; i++) {
		ForSpin *held = g_ptr_array_index(editor->fors, i);
		gint value = (gint)lrg_spin_box_get_value(
			LRG_SPIN_BOX(held->spin));

		held->node->for_n = value > 0 ? value : 1;
	}
}

static void
rebuild(CondEditor *editor)
{
	editor->filling = TRUE;
	sync_for(editor);
	g_ptr_array_set_size(editor->fors, 0);
	g_ptr_array_set_size(editor->live, 0);
	clawt_lrg_clear(editor->tree);

	if (editor->when != NULL)
		add_node(editor, editor->tree, editor->when, NULL, 0);

	editor->filling = FALSE;
	show_error(editor);
	clawt_lrg_app_wake(editor->app);
}

static void
on_add_alongside(LrgButton *button, gpointer user_data)
{
	CondEditor *editor = user_data;

	(void)button;
	pull_live(editor);
	g_ptr_array_set_size(editor->fors, 0);
	clawt_lrg_condition_add_alongside(&editor->when);
	editor->form_dirty = TRUE;
	rebuild(editor);
}

static const gchar *
json_text(JsonObject *object, const gchar *key, const gchar *fallback)
{
	const gchar *text = clawt_ipc_payload_string(object, key);

	return text != NULL ? text : fallback;
}

static void
select_combo(LrgWidget *combo, const gchar *id)
{
	GPtrArray *kept = g_object_get_data(G_OBJECT(combo),
					     "clawt-lrg-combo-ids");
	guint i;

	if (id == NULL)
		id = "";

	if (kept == NULL)
		return;

	for (i = 0; i < kept->len; i++) {
		if (g_strcmp0(g_ptr_array_index(kept, i), id) == 0) {
			lrg_combo_box_set_selected(LRG_COMBO_BOX(combo),
						   (gint)i);
			return;
		}
	}

	if (*id == '\0')
		return;

	lrg_combo_box_append(LRG_COMBO_BOX(combo), id);
	g_ptr_array_add(kept, g_strdup(id));
	lrg_combo_box_set_selected(LRG_COMBO_BOX(combo), (gint)kept->len - 1);
}

static void
fill_form(CondEditor *editor, JsonObject *object)
{
	g_autofree gchar *runs = NULL;
	g_autofree gchar *limit = NULL;
	g_autofree gchar *jitter = NULL;

	editor->filling = TRUE;
	lrg_text_input_set_text(LRG_TEXT_INPUT(editor->id_entry),
				json_text(object, "id", ""));
	lrg_text_input_set_text(LRG_TEXT_INPUT(editor->description),
				json_text(object, "description", ""));
	lrg_text_editor_set_text(LRG_TEXT_EDITOR(editor->instructions),
				 json_text(object, "instructions", ""));
	lrg_text_input_set_text(LRG_TEXT_INPUT(editor->agent),
				json_text(object, "agent", ""));
	lrg_text_input_set_text(LRG_TEXT_INPUT(editor->directory),
				json_text(object, "directory", ""));
	lrg_text_input_set_text(LRG_TEXT_INPUT(editor->model),
				json_text(object, "model", ""));
	lrg_text_input_set_text(LRG_TEXT_INPUT(editor->every),
				json_text(object, "every", ""));
	lrg_text_input_set_text(LRG_TEXT_INPUT(editor->at),
				json_text(object, "at", ""));
	lrg_text_input_set_text(LRG_TEXT_INPUT(editor->cron),
				json_text(object, "cron", ""));
	lrg_text_input_set_text(LRG_TEXT_INPUT(editor->cooldown),
				json_text(object, "cooldown", ""));
	lrg_text_input_set_text(LRG_TEXT_INPUT(editor->expires),
				json_text(object, "expires", ""));
	select_combo(editor->schedule, json_text(object, "schedule", "daily"));
	select_combo(editor->weekday, json_text(object, "weekday", "monday"));
	select_combo(editor->fire, json_text(object, "fire", "on_change"));

	if (json_object_has_member(object, "max_runs_per_day"))
		runs = g_strdup_printf("%" G_GINT64_FORMAT,
				       clawt_ipc_payload_int(
					       object, "max_runs_per_day", 0));

	if (json_object_has_member(object, "error_limit"))
		limit = g_strdup_printf("%" G_GINT64_FORMAT,
					clawt_ipc_payload_int(object,
							      "error_limit",
							      3));

	jitter = g_strdup_printf("%" G_GINT64_FORMAT,
				 clawt_ipc_payload_int(object, "jitter_seconds",
						       0));
	lrg_text_input_set_text(LRG_TEXT_INPUT(editor->max_runs),
				runs != NULL ? runs : "");
	lrg_text_input_set_text(LRG_TEXT_INPUT(editor->error_limit),
				limit != NULL ? limit : "");
	lrg_text_input_set_text(LRG_TEXT_INPUT(editor->jitter), jitter);
	lrg_spin_box_set_value(LRG_SPIN_BOX(editor->max_failures),
			       (gdouble)clawt_ipc_payload_int(
				       object, "max_start_failures", 3));
	lrg_checkbox_set_checked(LRG_CHECKBOX(editor->worktree),
				 clawt_ipc_payload_boolean(object, "worktree",
							   FALSE));
	lrg_checkbox_set_checked(LRG_CHECKBOX(editor->enabled),
				 clawt_ipc_payload_boolean(object, "enabled",
							   TRUE));
	lrg_checkbox_set_checked(LRG_CHECKBOX(editor->catch_up),
				 clawt_ipc_payload_boolean(object, "catch_up",
							   FALSE));
	lrg_checkbox_set_checked(LRG_CHECKBOX(editor->read_only),
				 clawt_ipc_payload_boolean(object, "read_only",
							   FALSE));
	lrg_checkbox_set_checked(LRG_CHECKBOX(editor->proactive),
				 clawt_ipc_payload_boolean(object, "proactive",
							   FALSE));
	lrg_checkbox_set_checked(LRG_CHECKBOX(editor->locked),
				 clawt_ipc_payload_boolean(object, "locked",
							   FALSE));
	lrg_checkbox_set_checked(LRG_CHECKBOX(editor->once),
				 clawt_ipc_payload_boolean(object, "once",
							   FALSE));
	editor->filling = FALSE;
}

static gboolean
apply_yaml(CondEditor *editor)
{
	g_autofree gchar *text = clawt_lrg_editor_text(editor->yaml);
	g_autoptr(GError) error = NULL;
	g_autoptr(JsonNode) document = NULL;
	JsonObject *object;
	JsonNode *when;

	document = clawt_lrg_condition_document_from_yaml(text, &error);

	if (document == NULL) {
		clawt_lrg_toast(editor->app,
				error != NULL ? error->message
					      : "That YAML could not be read.");
		return FALSE;
	}

	object = json_node_get_object(document);
	when = json_object_has_member(object, "when")
		? json_object_get_member(object, "when") : NULL;
	pull_live(editor);
	g_ptr_array_set_size(editor->fors, 0);
	clawt_lrg_condition_node_free(editor->when);
	editor->when = clawt_lrg_condition_from_json(when);
	fill_form(editor, object);
	g_free(editor->yaml_snapshot);
	editor->yaml_snapshot = g_strdup(text);
	editor->form_dirty = FALSE;
	rebuild(editor);
	editor->form_dirty = FALSE;

	return TRUE;
}

static void
on_yaml_to_form(LrgButton *button, gpointer user_data)
{
	(void)button;
	apply_yaml(user_data);
}

static void
on_form_to_yaml(LrgButton *button, gpointer user_data)
{
	CondEditor *editor = user_data;
	ClawtLrgCondForm form;
	g_autofree gchar *instructions = NULL;
	g_autoptr(GError) error = NULL;
	g_autoptr(JsonNode) payload = NULL;
	g_autofree gchar *yaml = NULL;

	(void)button;
	read_form(editor, &form, &instructions);
	payload = clawt_lrg_condition_payload(&form, &error);

	if (payload == NULL) {
		/* Rebuild draws node->error on the row that owns the regex. */
		rebuild(editor);
		clawt_lrg_toast(editor->app,
				error != NULL ? error->message
					      : "That routine is not ready.");
		return;
	}

	yaml = clawt_lrg_condition_document_to_yaml(
		json_node_get_object(payload), &error);

	if (yaml == NULL) {
		clawt_lrg_toast(editor->app,
				error != NULL ? error->message
					      : "That routine could not be written.");
		return;
	}

	lrg_text_editor_set_text(LRG_TEXT_EDITOR(editor->yaml), yaml);
	g_free(editor->yaml_snapshot);
	editor->yaml_snapshot = g_strdup(yaml);
	editor->form_dirty = FALSE;
	/* A regex that used to fail is gone. Drop it off the row. */
	rebuild(editor);
}

static JsonNode *
current_payload(CondEditor *editor, GError **error)
{
	g_autofree gchar *yaml_text = clawt_lrg_editor_text(editor->yaml);
	ClawtLrgCondForm form;
	g_autofree gchar *instructions = NULL;
	gboolean yaml_edited = editor->yaml_snapshot != NULL &&
		g_strcmp0(yaml_text, editor->yaml_snapshot) != 0;

	if (yaml_edited && !editor->form_dirty) {
		g_autoptr(JsonNode) document = NULL;
		JsonObject *object;
		g_autoptr(ClawtLrgCondNode) parsed = NULL;

		document = clawt_lrg_condition_document_from_yaml(yaml_text,
								  error);

		if (document == NULL)
			return NULL;

		object = json_node_get_object(document);
		parsed = clawt_lrg_condition_from_json(
			json_object_has_member(object, "when")
				? json_object_get_member(object, "when")
				: NULL);
		memset(&form, 0, sizeof(form));
		form.id = clawt_ipc_payload_string(object, "id");
		form.description = clawt_ipc_payload_string(object,
							    "description");
		form.instructions = clawt_ipc_payload_string(object,
							     "instructions");
		form.agent = clawt_ipc_payload_string(object, "agent");
		form.directory = clawt_ipc_payload_string(object, "directory");
		form.model = clawt_ipc_payload_string(object, "model");
		form.schedule = clawt_ipc_payload_string(object, "schedule");
		form.at = clawt_ipc_payload_string(object, "at");
		form.weekday = clawt_ipc_payload_string(object, "weekday");
		form.cron = clawt_ipc_payload_string(object, "cron");
		form.every = clawt_ipc_payload_string(object, "every");
		form.fire = clawt_ipc_payload_string(object, "fire");
		form.cooldown = clawt_ipc_payload_string(object, "cooldown");
		form.expires = clawt_ipc_payload_string(object, "expires");
		/*
		 * A number in the YAML, so a number here: the string reader
		 * answered "0" for `jitter_seconds: 30` and the save wrote
		 * the jitter away (VENTURE #796).
		 */
		form.jitter = json_object_has_member(object, "jitter_seconds")
			? clawt_lrg_work_field_text(object, "jitter_seconds",
						    CLAWT_LRG_FIELD_NUMBER)
			: g_strdup("0");
		form.worktree = clawt_ipc_payload_boolean(object, "worktree",
							 FALSE);
		form.enabled = clawt_ipc_payload_boolean(object, "enabled",
							 TRUE);
		form.catch_up = clawt_ipc_payload_boolean(object, "catch_up",
							  FALSE);
		form.read_only = clawt_ipc_payload_boolean(object, "read_only",
							   FALSE);
		form.proactive = clawt_ipc_payload_boolean(object, "proactive",
							   FALSE);
		form.locked = clawt_ipc_payload_boolean(object, "locked",
							FALSE);
		form.once = clawt_ipc_payload_boolean(object, "once", FALSE);
		form.max_failures = clawt_ipc_payload_int(
			object, "max_start_failures", 3);
		form.max_runs = json_object_has_member(object,
						       "max_runs_per_day")
			? clawt_ipc_payload_int(object, "max_runs_per_day", 0)
			: -1;
		form.error_limit = json_object_has_member(object, "error_limit")
			? clawt_ipc_payload_int(object, "error_limit", 3) : -1;
		form.when = parsed;

		if (form.fire == NULL)
			form.fire = "on_change";

		{
			JsonNode *payload = clawt_lrg_condition_payload(&form,
									error);

			g_free((gchar *)form.jitter);

			return payload;
		}
	}

	read_form(editor, &form, &instructions);

	return clawt_lrg_condition_payload(&form, error);
}

static void
on_tested(ClawtLrgApp *app, JsonNode *reply, const GError *error,
	  gpointer user_data)
{
	CondEditor *editor = user_data;
	g_autofree gchar *lines = NULL;

	editor->busy = FALSE;

	if (reply == NULL) {
		clawt_lrg_toast(app, error != NULL ? error->message
						   : "Test failed.");
		return;
	}

	lines = clawt_lrg_condition_test_lines(reply);
	clawt_lrg_paragraph_set_text(editor->test_line, lines);
	clawt_lrg_app_wake(app);
}

static void
on_test(LrgButton *button, gpointer user_data)
{
	CondEditor *editor = user_data;
	JsonObject *body;
	JsonNode *node;
	JsonNode *when;

	(void)button;

	if (editor->busy)
		return;

	pull_live(editor);
	when = clawt_lrg_condition_to_json(editor->when);
	body = json_object_new();
	json_object_set_string_member(body, "agent",
				      clawt_lrg_entry_text(editor->agent));

	if (!editor->creating && editor->id != NULL)
		json_object_set_string_member(body, "id", editor->id);

	json_object_set_member(body, "when", when);
	node = json_node_new(JSON_NODE_OBJECT);
	json_node_take_object(node, body);
	editor->busy = TRUE;
	clawt_lrg_request(editor->app, "routine.test", node,
			  CLAWT_LRG_REQUEST_NONE, on_tested,
			  editor_ref(editor), (GDestroyNotify)editor_unref);
}

static void
on_checks_done(ClawtLrgApp *app, JsonNode *reply, const GError *error,
	       gpointer user_data)
{
	CondEditor *editor = user_data;
	g_autofree gchar *lines = NULL;

	editor->busy = FALSE;

	if (reply == NULL) {
		clawt_lrg_toast(app, error != NULL ? error->message
						   : "History failed.");
		return;
	}

	lines = clawt_lrg_condition_history_lines(reply);
	clawt_lrg_paragraph_set_text(editor->test_line, lines);
	clawt_lrg_app_wake(app);
}

static void
on_checks(LrgButton *button, gpointer user_data)
{
	CondEditor *editor = user_data;
	JsonObject *body;
	JsonNode *node;

	(void)button;

	if (editor->busy)
		return;

	if (editor->creating || editor->id == NULL) {
		clawt_lrg_toast(editor->app,
				"Save the routine before its checks exist.");
		return;
	}

	body = json_object_new();
	json_object_set_string_member(body, "id", editor->id);
	json_object_set_int_member(body, "limit", 200);
	node = json_node_new(JSON_NODE_OBJECT);
	json_node_take_object(node, body);
	editor->busy = TRUE;
	clawt_lrg_request(editor->app, "routine.history", node,
			  CLAWT_LRG_QUIET, on_checks_done,
			  editor_ref(editor), (GDestroyNotify)editor_unref);
}

static void
on_saved(ClawtLrgApp *app, JsonNode *reply, const GError *error,
	 gpointer user_data)
{
	CondEditor *editor = user_data;

	(void)error;
	editor->busy = FALSE;

	if (reply == NULL)
		return;

	clawt_lrg_toast(app, editor->creating ? "Routine created"
					      : "Routine saved");
	clawt_lrg_routines_refresh(app);

	if (editor->dialog != NULL && lrg_dialog_get_presented(editor->dialog))
		clawt_lrg_dialog_close(editor->dialog);
}

static gboolean
on_save(ClawtLrgApp *app, LrgDialog *dialog, gint response, gpointer user_data)
{
	CondEditor *editor = user_data;
	g_autoptr(GError) error = NULL;
	g_autoptr(JsonNode) payload = NULL;
	JsonNode *changes;

	(void)response;

	if (editor->busy)
		return FALSE;

	payload = current_payload(editor, &error);

	if (payload == NULL) {
		rebuild(editor);
		clawt_lrg_toast(app, error != NULL ? error->message
						   : "That routine is not ready.");
		return FALSE;
	}

	/* Only what was changed here: the rest may have been, elsewhere. */
	changes = clawt_ipc_payload_changes(payload, editor->before, "id",
					    TRUE);

	if (changes == NULL) {
		clawt_lrg_toast(app, "Nothing changed.");
		clawt_lrg_dialog_close(dialog);
		return FALSE;
	}

	editor->busy = TRUE;
	clawt_lrg_request(app, editor->creating ? "routine.add"
						: "routine.update",
			  changes, CLAWT_LRG_REQUEST_NONE, on_saved,
			  editor_ref(editor), (GDestroyNotify)editor_unref);

	return FALSE;
}

static const gchar *const FIRE_IDS[] = { "on_change", "while_true", NULL };
static const gchar *const FIRE_LABELS[] = {
	"When it becomes true", "While it stays true", NULL
};

static void
add_entry(LrgWidget *form, CondEditor *editor, const gchar *label,
	  LrgWidget **slot, const gchar *text, const gchar *hint)
{
	*slot = clawt_lrg_entry(text, NULL);
	g_signal_connect(*slot, "text-changed", G_CALLBACK(mark_form), editor);
	clawt_lrg_form_add(form, label, *slot, hint);
}

void
clawt_lrg_open_conditional(ClawtLrgApp *app, JsonObject *existing)
{
	CondEditor *editor = g_rc_box_new0(CondEditor);
	LrgWidget *content = clawt_lrg_vbox(8.0f);
	LrgWidget *scroll = LRG_WIDGET(lrg_scroll_box_new());
	LrgWidget *form;
	LrgDialog *dialog;
	g_auto(GStrv) schedule_ids = NULL;
	g_auto(GStrv) schedule_labels = NULL;
	g_auto(GStrv) weekday_ids = NULL;
	g_auto(GStrv) weekday_labels = NULL;
	g_autofree gchar *runs = NULL;
	g_autofree gchar *limit = NULL;
	g_autofree gchar *jitter = NULL;
	guint i;

	editor->app = app;
	editor->creating = existing == NULL;
	editor->id = g_strdup(existing != NULL
				? clawt_ipc_payload_string(existing, "id")
				: "");
	editor->when = clawt_lrg_condition_from_json(
		existing != NULL && json_object_has_member(existing, "when")
			? json_object_get_member(existing, "when") : NULL);
	editor->live = g_ptr_array_new_with_free_func(g_free);
	editor->fors = g_ptr_array_new_with_free_func(g_free);
	editor->content = g_object_ref(content);

	clawt_lrg_take(content, clawt_lrg_section("What it does"));
	form = clawt_lrg_form_new();
	add_entry(form, editor, "Name", &editor->id_entry,
		  editor->id != NULL ? editor->id : "", NULL);
	add_entry(form, editor, "Description", &editor->description,
		  existing != NULL ? clawt_ipc_payload_string(existing,
							      "description")
				   : "",
		  NULL);
	editor->instructions = clawt_lrg_editor(
		existing != NULL ? clawt_ipc_payload_string(existing,
							    "instructions")
				 : "",
		NULL);
	g_signal_connect(editor->instructions, "changed", G_CALLBACK(mark_form),
			 editor);
	clawt_lrg_form_add(form, "Instructions", editor->instructions,
			   "What the agent is asked when the condition fires.");
	clawt_lrg_take(content, form);

	clawt_lrg_take(content, clawt_lrg_section("Who and where"));
	form = clawt_lrg_form_new();
	add_entry(form, editor, "Agent", &editor->agent,
		  existing != NULL ? clawt_ipc_payload_string(existing, "agent")
				   : "",
		  "Typed, not a picker.");
	add_entry(form, editor, "Folder", &editor->directory,
		  existing != NULL
			  ? clawt_ipc_payload_string(existing, "directory")
			  : "",
		  NULL);
	add_entry(form, editor, "Model", &editor->model,
		  existing != NULL ? clawt_ipc_payload_string(existing, "model")
				   : "",
		  NULL);
	editor->worktree = clawt_lrg_switch(
		"Use a git worktree",
		existing != NULL && clawt_ipc_payload_boolean(existing,
							      "worktree",
							      FALSE));
	clawt_lrg_form_add(form, "Worktree", editor->worktree, NULL);
	clawt_lrg_take(content, form);

	clawt_lrg_take(content, clawt_lrg_section("Check cadence"));
	form = clawt_lrg_form_new();
	add_entry(form, editor, "Every", &editor->every,
		  existing != NULL ? clawt_ipc_payload_string(existing, "every")
				   : "",
		  "30s, 5m, 1h. Empty uses the schedule.");
	clawt_lrg_schedule_choices(&schedule_ids, &schedule_labels);
	editor->schedule = clawt_lrg_combo(
		(const gchar *const *)schedule_ids,
		(const gchar *const *)schedule_labels,
		existing != NULL ? clawt_ipc_payload_string(existing, "schedule")
				 : "daily");
	g_signal_connect(editor->schedule, "changed", G_CALLBACK(mark_form),
			 editor);
	clawt_lrg_form_add(form, "Schedule", editor->schedule, NULL);
	add_entry(form, editor, "At", &editor->at,
		  existing != NULL ? clawt_ipc_payload_string(existing, "at")
				   : "09:00",
		  NULL);
	clawt_lrg_weekday_choices(&weekday_ids, &weekday_labels);
	editor->weekday = clawt_lrg_combo(
		(const gchar *const *)weekday_ids,
		(const gchar *const *)weekday_labels,
		existing != NULL ? clawt_ipc_payload_string(existing, "weekday")
				 : "monday");
	g_signal_connect(editor->weekday, "changed", G_CALLBACK(mark_form),
			 editor);
	clawt_lrg_form_add(form, "Day", editor->weekday, NULL);
	add_entry(form, editor, "Cron", &editor->cron,
		  existing != NULL ? clawt_ipc_payload_string(existing, "cron")
				   : "",
		  NULL);
	clawt_lrg_take(content, form);

	clawt_lrg_take(content, clawt_lrg_section("Firing"));
	form = clawt_lrg_form_new();
	editor->fire = clawt_lrg_combo(
		FIRE_IDS, FIRE_LABELS,
		existing != NULL ? clawt_ipc_payload_string(existing, "fire")
				 : "on_change");
	g_signal_connect(editor->fire, "changed", G_CALLBACK(mark_form), editor);
	clawt_lrg_form_add(form, "Wake", editor->fire, NULL);
	add_entry(form, editor, "Cooldown", &editor->cooldown,
		  existing != NULL
			  ? clawt_ipc_payload_string(existing, "cooldown")
			  : "",
		  NULL);
	add_entry(form, editor, "Expires", &editor->expires,
		  existing != NULL
			  ? clawt_ipc_payload_string(existing, "expires")
			  : "",
		  "YYYY-MM-DD");

	if (existing != NULL &&
	    json_object_has_member(existing, "max_runs_per_day"))
		runs = g_strdup_printf("%" G_GINT64_FORMAT,
				       clawt_ipc_payload_int(
					       existing, "max_runs_per_day", 0));

	if (existing != NULL && json_object_has_member(existing, "error_limit"))
		limit = g_strdup_printf("%" G_GINT64_FORMAT,
					clawt_ipc_payload_int(existing,
							      "error_limit",
							      3));

	jitter = g_strdup_printf("%" G_GINT64_FORMAT,
				 existing != NULL
					 ? clawt_ipc_payload_int(
						   existing, "jitter_seconds", 0)
					 : 0);
	add_entry(form, editor, "Max runs a day", &editor->max_runs,
		  runs != NULL ? runs : "", "Empty leaves it unset.");
	add_entry(form, editor, "Error limit", &editor->error_limit,
		  limit != NULL ? limit : "", NULL);
	add_entry(form, editor, "Jitter seconds", &editor->jitter, jitter,
		  NULL);
	editor->max_failures = LRG_WIDGET(lrg_spin_box_new_with_range(
		0, 100000, 1));
	lrg_spin_box_set_value(
		LRG_SPIN_BOX(editor->max_failures),
		existing != NULL
			? (gdouble)clawt_ipc_payload_int(existing,
							 "max_start_failures",
							 3)
			: 3);
	g_signal_connect(editor->max_failures, "value-changed",
			 G_CALLBACK(mark_form), editor);
	clawt_lrg_form_add(form, "Turn off after failed starts",
			   editor->max_failures, NULL);
	editor->once = clawt_lrg_switch(
		"Once", existing != NULL &&
			    clawt_ipc_payload_boolean(existing, "once", FALSE));
	editor->enabled = clawt_lrg_switch(
		"Enabled",
		existing == NULL ||
			clawt_ipc_payload_boolean(existing, "enabled", TRUE));
	editor->catch_up = clawt_lrg_switch(
		"Run a missed one at startup",
		existing != NULL &&
			clawt_ipc_payload_boolean(existing, "catch_up", FALSE));
	editor->read_only = clawt_lrg_switch(
		"Read-only",
		existing != NULL &&
			clawt_ipc_payload_boolean(existing, "read_only", FALSE));
	editor->proactive = clawt_lrg_switch(
		"Proactive",
		existing != NULL &&
			clawt_ipc_payload_boolean(existing, "proactive", FALSE));
	editor->locked = clawt_lrg_switch(
		"Locked", existing != NULL &&
			      clawt_ipc_payload_boolean(existing, "locked",
							FALSE));

	/* every control says so, or a YAML edit beside it wins and drops it */
	{
		LrgWidget *const switches[] = {
			editor->worktree, editor->once, editor->enabled,
			editor->catch_up, editor->read_only, editor->proactive,
			editor->locked
		};

		for (i = 0; i < G_N_ELEMENTS(switches); i++)
			g_signal_connect(switches[i], "toggled",
					 G_CALLBACK(mark_form_toggled), editor);
	}

	clawt_lrg_form_add(form, "Once", editor->once, NULL);
	clawt_lrg_form_add(form, "Enabled", editor->enabled, NULL);
	clawt_lrg_form_add(form, "Catch up", editor->catch_up,
			   "A conditional check does not catch up.");
	clawt_lrg_form_add(form, "Read-only", editor->read_only, NULL);
	clawt_lrg_form_add(form, "Proactive", editor->proactive, NULL);
	clawt_lrg_form_add(form, "Locked", editor->locked, NULL);
	clawt_lrg_take(content, form);

	clawt_lrg_take(content, clawt_lrg_section("Condition"));
	editor->error_line = clawt_lrg_paragraph("", "error");
	editor->tree = clawt_lrg_vbox(6.0f);
	editor->test_line = clawt_lrg_paragraph("", NULL);
	clawt_lrg_take(content, editor->error_line);
	clawt_lrg_take(content, editor->tree);
	clawt_lrg_take(content, clawt_lrg_button("Add condition", NULL,
						 G_CALLBACK(on_add_alongside),
						 editor));
	clawt_lrg_take(content, clawt_lrg_button("Test now", NULL,
						 G_CALLBACK(on_test), editor));
	clawt_lrg_take(content, clawt_lrg_button("Checks", NULL,
						 G_CALLBACK(on_checks),
						 editor));
	clawt_lrg_take(content, editor->test_line);
	rebuild(editor);

	clawt_lrg_take(content, clawt_lrg_section("YAML"));
	editor->yaml = clawt_lrg_editor("", "yaml");
	clawt_lrg_take(content, editor->yaml);
	clawt_lrg_take(content,
		       clawt_lrg_button("Form to YAML", NULL,
					G_CALLBACK(on_form_to_yaml), editor));
	clawt_lrg_take(content,
		       clawt_lrg_button("YAML to form", NULL,
					G_CALLBACK(on_yaml_to_form), editor));
	editor->yaml_snapshot = g_strdup("");

	/* read back off the controls, so it is what they would say unmoved */
	if (!editor->creating)
		editor->before = current_payload(editor, NULL);

	lrg_scroll_box_set_hscroll(LRG_SCROLL_BOX(scroll), FALSE);
	lrg_scroll_box_set_vscroll(LRG_SCROLL_BOX(scroll), TRUE);
	lrg_scroll_box_set_child(LRG_SCROLL_BOX(scroll), content);
	lrg_widget_set_min_size(scroll, 640.0f, 560.0f);
	dialog = clawt_lrg_dialog(app,
				  editor->creating ? "New conditional routine"
						   : editor->id,
				  "Checked on a schedule, runs only when the "
				  "condition holds.",
				  scroll, editor->creating ? "Create" : "Save",
				  FALSE, on_save, editor,
				  (GDestroyNotify)editor_unref);
	g_set_weak_pointer(&editor->dialog, dialog);
	g_object_unref(dialog);
	g_object_unref(content);
}
