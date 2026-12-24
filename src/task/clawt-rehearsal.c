/*
 * clawt-rehearsal.c - A rehearsal's report, as every client reads it
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * See clawt-rehearsal.h.  Plain readers of the JSON the daemon answers
 * with: nothing here knows how a rehearsal runs, only how its report
 * is put in front of a person.
 */

#include "clawtilla.h"

#include <string.h>

/* A string member, or @fallback. */
static const gchar *
member(JsonObject *object, const gchar *name, const gchar *fallback)
{
	JsonNode *node;

	if (object == NULL || !json_object_has_member(object, name))
		return fallback;

	node = json_object_get_member(object, name);
	if (!JSON_NODE_HOLDS_VALUE(node) ||
	    json_node_get_value_type(node) != G_TYPE_STRING)
		return fallback;

	return json_node_get_string(node);
}

static JsonArray *
array(JsonObject *object, const gchar *name)
{
	if (object == NULL || !json_object_has_member(object, name) ||
	    !JSON_NODE_HOLDS_ARRAY(json_object_get_member(object, name)))
		return NULL;

	return json_object_get_array_member(object, name);
}

gboolean
clawt_rehearsal_disposition_is_held(const gchar *disposition)
{
	return g_strcmp0(disposition, "stub") == 0 ||
	       g_strcmp0(disposition, "contained") == 0;
}

gboolean
clawt_rehearsal_state_is_running(const gchar *state)
{
	return g_strcmp0(state, "running") == 0 ||
	       g_strcmp0(state, "preparing") == 0;
}

gint64
clawt_rehearsal_call_count(JsonObject *summary)
{
	JsonNode *node;
	JsonArray *calls;

	if (summary == NULL || !json_object_has_member(summary, "calls"))
		return 0;

	/* a summary: the count the daemon made */
	node = json_object_get_member(summary, "calls");
	if (!JSON_NODE_HOLDS_ARRAY(node))
		return json_object_get_int_member_with_default(summary, "calls", 0);

	/* a report: the calls kept, and the ones past the cap that were not */
	calls = json_node_get_array(node);
	return (gint64)json_array_get_length(calls) +
	       MAX(json_object_get_int_member_with_default(summary,
	                                                   "calls_dropped", 0),
	           0);
}

gchar *
clawt_rehearsal_summary_line(JsonObject *summary)
{
	JsonObject *source = NULL;

	g_return_val_if_fail(summary != NULL, NULL);

	if (json_object_has_member(summary, "source") &&
	    JSON_NODE_HOLDS_OBJECT(json_object_get_member(summary, "source")))
		source = json_object_get_object_member(summary, "source");

	return g_strdup_printf(
		"%-12s %-11s %-8s %-14s $%.2f/$%.2f  %3" G_GINT64_FORMAT
		" calls  %3" G_GINT64_FORMAT " stubbed  %3" G_GINT64_FORMAT
		" contained",
		member(summary, "id", "?"), member(summary, "state", "?"),
		member(source, "kind", "?"), member(source, "agent", "?"),
		json_object_get_double_member_with_default(summary, "spent_usd", 0),
		json_object_get_double_member_with_default(summary, "budget_usd", 0),
		clawt_rehearsal_call_count(summary),
		json_object_get_int_member_with_default(summary, "stubbed", 0),
		json_object_get_int_member_with_default(summary, "contained", 0));
}

/* What a held call would have sent, clipped for a line of text. */
static gchar *
would_have(JsonObject *call)
{
	g_autofree gchar *text = NULL;

	if (!json_object_has_member(call, "would_have"))
		return NULL;

	text = json_to_string(json_object_get_member(call, "would_have"), FALSE);
	if (strlen(text) > 400) {
		g_autofree gchar *head = clawt_utf8_cap(text, 397);

		g_free(text);
		text = g_strconcat(head, "...", NULL);
	}

	return g_steal_pointer(&text);
}

gchar *
clawt_rehearsal_render_text(JsonObject *report)
{
	GString *out = g_string_new(NULL);
	g_autofree gchar *line = NULL;
	JsonArray *calls;
	JsonArray *conclusions;
	JsonArray *diffs;
	JsonArray *notes;
	guint held = 0;
	guint i;

	g_return_val_if_fail(report != NULL, NULL);

	calls = array(report, "calls");
	conclusions = array(report, "conclusions");
	diffs = array(report, "workspace_diffs");
	notes = array(report, "notes");

	line = clawt_rehearsal_summary_line(report);
	g_string_append_printf(out, "%s\n", line);
	if (member(report, "reason", NULL) != NULL)
		g_string_append_printf(out, "  %s\n", member(report, "reason", ""));

	/* First, what the report is for: what would have left. */
	g_string_append(out, "\nWhat would have left the fleet:\n");
	for (i = 0; calls != NULL && i < json_array_get_length(calls); i++) {
		JsonObject *call = json_array_get_object_element(calls, i);
		const gchar *d = member(call, "disposition", "run");
		g_autofree gchar *sent = NULL;

		if (!clawt_rehearsal_disposition_is_held(d))
			continue;

		held++;
		g_string_append_printf(out, "  %-9s %-14s %s", d,
		                       member(call, "agent", "?"),
		                       member(call, "tool", "?"));
		if (member(call, "label", NULL) != NULL)
			g_string_append_printf(out, " -- %s", member(call, "label", ""));
		g_string_append_c(out, '\n');

		sent = would_have(call);
		if (sent != NULL)
			g_string_append_printf(out, "            %s\n", sent);
	}
	if (held == 0)
		g_string_append(out, "  nothing\n");

	g_string_append(out, "\nEvery call:\n");
	for (i = 0; calls != NULL && i < json_array_get_length(calls); i++) {
		JsonObject *call = json_array_get_object_element(calls, i);

		g_string_append_printf(out, "  %-9s %-14s %s%s%s\n",
		                       member(call, "disposition", "run"),
		                       member(call, "agent", "?"),
		                       member(call, "tool", "?"),
		                       member(call, "judged", NULL) != NULL
		                           ? "  (judged by name)" : "",
		                       g_strcmp0(member(call, "disposition", NULL),
		                                 "denied") == 0
		                           ? "  (refused, as it would have been)"
		                           : "");
	}
	if (json_object_get_int_member_with_default(report, "calls_dropped", 0)
	    > 0)
		g_string_append_printf(out, "  ... and %" G_GINT64_FORMAT
		                       " more, not kept\n",
		                       json_object_get_int_member_with_default(
		                           report, "calls_dropped", 0));

	if (conclusions != NULL && json_array_get_length(conclusions) > 0) {
		g_string_append(out, "\nWhat each copy concluded:\n");
		for (i = 0; i < json_array_get_length(conclusions); i++) {
			JsonObject *one = json_array_get_object_element(conclusions, i);

			g_string_append_printf(out, "  %s (%s, %s):\n    %s\n",
			                       member(one, "agent", "?"),
			                       member(one, "task", "?"),
			                       member(one, "state", "?"),
			                       member(one, "result", "(no result)"));
		}
	}

	if (diffs != NULL && json_array_get_length(diffs) > 0) {
		g_string_append(out, "\nWorkspace changes:\n");
		for (i = 0; i < json_array_get_length(diffs); i++) {
			JsonObject *one = json_array_get_object_element(diffs, i);
			JsonArray *files = array(one, "files");
			guint j;

			for (j = 0; files != NULL && j < json_array_get_length(files);
			     j++) {
				JsonObject *file = json_array_get_object_element(files, j);

				g_string_append_printf(out, "  %-8s %s: %s\n",
				                       member(file, "change", "?"),
				                       member(one, "agent", "?"),
				                       member(file, "path", "?"));
			}
		}
	}

	for (i = 0; notes != NULL && i < json_array_get_length(notes); i++)
		g_string_append_printf(out, "%s  %s\n", i == 0 ? "\nNotes:\n" : "",
		                       json_array_get_string_element(notes, i));

	return g_string_free(out, FALSE);
}
