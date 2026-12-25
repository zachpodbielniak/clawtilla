/*
 * daemon-fleet.c - fleet.export, fleet.import_preview, fleet.import
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * The daemon's side of a fleet pack (clawt-fleet-pack.h): written where
 * the operator says, read back with what it would change, and taken in
 * the way any edit is -- the merged config written, then reloaded, so
 * the import is a version in the history like any other save; then the
 * persona files and skills put in place.
 */

#include "clawtilla.h"
#include "core/clawt-daemon-private.h"

/*
 * What to do with each item: an object of `"<kind>:<id>": "skip" |
 * "replace" | "rename:<id>"`, or -- from a client whose payloads are
 * strings -- the same as `kind:id=what`, separated by commas or lines.
 *
 * FALSE with @error for one that cannot be read: an entry passed over is
 * an item imported that somebody asked to leave out.
 */
static gboolean
resolutions_of(JsonObject *payload, JsonObject **out, GError **error)
{
	JsonNode *node;
	g_autoptr(JsonObject) read = NULL;
	g_auto(GStrv) pairs = NULL;
	guint i;

	*out = NULL;

	if (payload == NULL || !json_object_has_member(payload, "resolutions"))
		return TRUE;

	node = json_object_get_member(payload, "resolutions");

	if (JSON_NODE_HOLDS_NULL(node))
		return TRUE;

	if (JSON_NODE_HOLDS_OBJECT(node)) {
		*out = json_object_ref(json_node_get_object(node));
		return TRUE;
	}

	if (!JSON_NODE_HOLDS_VALUE(node) ||
	    json_node_get_value_type(node) != G_TYPE_STRING) {
		g_set_error_literal(error, CLAWT_ERROR, CLAWT_ERROR_INVALID_ARGUMENT,
		                    "resolutions is an object, or KIND:ID=WHAT "
		                    "separated by commas");
		return FALSE;
	}

	read = json_object_new();
	pairs = g_strsplit_set(json_node_get_string(node), ",\r\n", -1);

	for (i = 0; pairs[i] != NULL; i++) {
		g_auto(GStrv) halves = NULL;

		if (*g_strstrip(pairs[i]) == '\0')
			continue;

		halves = g_strsplit(pairs[i], "=", 2);

		if (g_strv_length(halves) != 2 || *g_strstrip(halves[0]) == '\0' ||
		    *g_strstrip(halves[1]) == '\0') {
			g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_INVALID_ARGUMENT,
			            "'%s' does not say what to do with an item: write "
			            "KIND:ID=skip, =replace or =rename:<id>", pairs[i]);
			return FALSE;
		}

		if (json_object_has_member(read, halves[0]) &&
		    g_strcmp0(json_object_get_string_member(read, halves[0]),
		              halves[1]) != 0) {
			g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_INVALID_ARGUMENT,
			            "%s is given two answers: %s and %s", halves[0],
			            json_object_get_string_member(read, halves[0]),
			            halves[1]);
			return FALSE;
		}

		json_object_set_string_member(read, halves[0], halves[1]);
	}

	*out = g_steal_pointer(&read);
	return TRUE;
}

typedef struct {
	gchar *staging;
} FleetImport;

static void
fleet_import_free(gpointer data)
{
	FleetImport *import = data;

	g_free(import->staging);
	g_free(import);
}

/*
 * The configuration is on disk, or was refused: the pack's skills stay, or
 * go and the operator's come back.  A daemon that dies before this does it
 * at its next start.
 */
static void
fleet_import_saved(ClawtDaemon *self, const GError *refused, gpointer data)
{
	FleetImport *import = data;

	clawt_fleet_pack_install_finish(self->skills, import->staging,
	                                refused == NULL);
}

/* @items as the list @name. */
static void
add_strings(JsonBuilder *builder, const gchar *name, GPtrArray *items)
{
	guint i;

	json_builder_set_member_name(builder, name);
	json_builder_begin_array(builder);
	for (i = 0; i < items->len; i++)
		json_builder_add_string_value(builder, g_ptr_array_index(items, i));
	json_builder_end_array(builder);
}

/* A directory named over the wire must be absolute: the daemon's cwd is
 * nobody's business. */
static const gchar *
directory_of(JsonObject *payload, GError **error)
{
	const gchar *dir = clawt_ipc_payload_string(payload, "dir");

	if (dir == NULL || !g_path_is_absolute(dir)) {
		g_set_error_literal(error, CLAWT_ERROR, CLAWT_ERROR_INVALID_ARGUMENT,
		                    "dir must be an absolute path on the daemon's "
		                    "machine");
		return NULL;
	}

	return dir;
}

JsonNode *
clawt_daemon_handle_fleet(
	ClawtDaemon  *self,
	const gchar  *kind,
	JsonNode     *request,
	JsonObject   *payload,
	gboolean     *handled
){
	g_autoptr(GError) error = NULL;
	g_autoptr(JsonObject) resolutions = NULL;
	const gchar *dir;

	if (!g_str_has_prefix(kind, "fleet.")) {
		*handled = FALSE;
		return NULL;
	}

	if (g_strcmp0(kind, "fleet.export") != 0 &&
	    g_strcmp0(kind, "fleet.import_preview") != 0 &&
	    g_strcmp0(kind, "fleet.import") != 0) {
		*handled = FALSE;
		return NULL;
	}

	*handled = TRUE;
	dir = directory_of(payload, &error);

	if (dir == NULL)
		return clawt_ipc_error_new(request, error->code, error->message);

	if (g_strcmp0(kind, "fleet.export") == 0) {
		JsonNode *report = clawt_fleet_pack_export(self->config, self->skills,
		                                           dir, &error);

		if (report == NULL)
			return clawt_ipc_error_new(request, error->code, error->message);

		return clawt_ipc_response_new(request, report);
	}

	if (!resolutions_of(payload, &resolutions, &error))
		return clawt_ipc_error_new(request, error->code, error->message);

	if (g_strcmp0(kind, "fleet.import_preview") == 0) {
		JsonNode *preview;

		if (!clawt_fleet_pack_check_resolutions(dir, resolutions, &error))
			return clawt_ipc_error_new(request, error->code, error->message);

		preview = clawt_fleet_pack_preview(self->config, self->skills, dir,
		                                   &error);

		if (preview == NULL)
			return clawt_ipc_error_new(request, error->code, error->message);

		return clawt_ipc_response_new(request, preview);
	}

	/* fleet.import */
	{
		g_autoptr(GPtrArray) taken = NULL;
		g_autoptr(GPtrArray) skipped = NULL;
		g_autoptr(GPtrArray) left_out = NULL;
		g_autofree gchar *staging = NULL;
		g_autoptr(JsonBuilder) builder = json_builder_new();
		g_autofree gchar *text = NULL;

		text = clawt_fleet_pack_merge(self->config, dir, resolutions,
		    clawt_ipc_payload_boolean(payload, "allow_dangerous", FALSE),
		    &taken, &error);

		if (text == NULL)
			return clawt_ipc_error_new(request, error->code, error->message);

		/* Before anything lands, or everything would be there already. */
		skipped = clawt_fleet_pack_skipped(self->config, self->skills, dir,
		                                   resolutions);
		left_out = clawt_fleet_pack_left_out(self->config, dir, resolutions);

		/*
		 * The persona files first, into the workspaces the merged config
		 * names: the reload scaffolds a new agent's workspace, and it only
		 * fills in files that are missing -- so the pack's own go in now,
		 * or the templates would be there before them.
		 */
		{
			g_autoptr(ClawtConfig) merged = clawt_config_load_from_string(
				text, &error);

			/*
			 * Every agent the merged config would leave unrenderable,
			 * refused before a persona file or the config is written
			 * (VENTURE #731), rather than saved and listed after.
			 */
			if (merged == NULL ||
			    !clawt_daemon_config_renders(self, merged, &error) ||
			    !clawt_fleet_pack_install_begin(merged, self->skills, dir,
			                                    text, taken, resolutions,
			                                    &staging, &error))
				return clawt_ipc_error_new(request, error->code,
				                           error->message);
		}

		/*
		 * Written on the config's writer thread, behind any save already
		 * queued, and kept in the history as the import's (VENTURE #252);
		 * the reload after it runs once it has landed, from the text it
		 * wrote, and starts nothing -- the agents arrived with autostart
		 * off.  The request is answered after both.
		 */
		{
			g_autofree gchar *note = g_strdup_printf(
				"imported from the fleet pack in %s", dir);
			gboolean saved;

			clawt_change_actor_push("import", NULL);
			saved = clawt_config_save_text(self->config, text, note, &error);
			clawt_change_actor_pop();

			/* Before the reload, which reads the skills again. */
			if (saved && staging != NULL && self->save_outcomes != NULL) {
				FleetImport *import = g_new0(FleetImport, 1);

				import->staging = g_steal_pointer(&staging);
				clawt_daemon_after_save(self, fleet_import_saved, import,
				                        fleet_import_free);
			}

			if (saved)
				saved = clawt_daemon_reload_after_save(self, NULL, NULL,
				                                       NULL, &error);
			clawt_fleet_pack_install_finish(self->skills, staging, saved);

			if (!saved)
				return clawt_ipc_error_new(request, error->code,
				                           error->message);
		}

		json_builder_begin_object(builder);
		add_strings(builder, "taken", taken);
		add_strings(builder, "skipped", skipped);
		add_strings(builder, "left_out", left_out);
		json_builder_end_object(builder);

		return clawt_ipc_response_new(request, json_builder_get_root(builder));
	}
}
