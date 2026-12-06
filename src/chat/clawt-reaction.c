/*
 * clawt-reaction.c - One emoji reaction on a message
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 */

#include "clawtilla.h"

struct _ClawtReaction
{
	gchar  *sender_id;
	gchar  *sender_name;
	gchar  *emoji;
	gint64  timestamp;
};

G_DEFINE_BOXED_TYPE(ClawtReaction, clawt_reaction,
                    clawt_reaction_copy, clawt_reaction_free)

ClawtReaction *
clawt_reaction_new(
	const gchar *sender_id,
	const gchar *sender_name,
	const gchar *emoji,
	gint64       timestamp
){
	ClawtReaction *self;

	g_return_val_if_fail(sender_id != NULL, NULL);
	g_return_val_if_fail(emoji != NULL, NULL);

	self = g_new0(ClawtReaction, 1);
	self->sender_id = g_strdup(sender_id);
	self->sender_name = (sender_name != NULL && *sender_name != '\0')
		? g_strdup(sender_name) : NULL;
	self->emoji = g_strdup(emoji);
	self->timestamp = timestamp > 0 ? timestamp
	                                : g_get_real_time() / G_USEC_PER_SEC;
	return self;
}

ClawtReaction *
clawt_reaction_copy(const ClawtReaction *self)
{
	g_return_val_if_fail(self != NULL, NULL);

	return clawt_reaction_new(self->sender_id, self->sender_name,
	                          self->emoji, self->timestamp);
}

void
clawt_reaction_free(ClawtReaction *self)
{
	if (self == NULL)
		return;

	g_free(self->sender_id);
	g_free(self->sender_name);
	g_free(self->emoji);
	g_free(self);
}

const gchar *
clawt_reaction_get_sender_id(const ClawtReaction *self)
{
	g_return_val_if_fail(self != NULL, NULL);
	return self->sender_id;
}

const gchar *
clawt_reaction_get_sender_name(const ClawtReaction *self)
{
	g_return_val_if_fail(self != NULL, NULL);
	return self->sender_name != NULL ? self->sender_name : self->sender_id;
}

const gchar *
clawt_reaction_get_emoji(const ClawtReaction *self)
{
	g_return_val_if_fail(self != NULL, NULL);
	return self->emoji;
}

gint64
clawt_reaction_get_timestamp(const ClawtReaction *self)
{
	g_return_val_if_fail(self != NULL, 0);
	return self->timestamp;
}

gchar *
clawt_reaction_summary(GPtrArray *reactions)
{
	g_autoptr(GPtrArray) order = NULL;   /* distinct emoji, first seen first */
	GString *out;
	guint i;

	if (reactions == NULL || reactions->len == 0)
		return NULL;

	/* 1. The distinct emoji in the order they were first put on. */
	order = g_ptr_array_new();
	for (i = 0; i < reactions->len; i++) {
		const gchar *emoji =
			clawt_reaction_get_emoji(g_ptr_array_index(reactions, i));
		guint j;
		gboolean seen = FALSE;

		for (j = 0; j < order->len; j++)
			if (g_strcmp0(g_ptr_array_index(order, j), emoji) == 0)
				seen = TRUE;
		if (!seen)
			g_ptr_array_add(order, (gpointer)emoji);
	}

	/* 2. One "emoji count (who, who)" per emoji, two spaces apart. */
	out = g_string_new(NULL);
	for (i = 0; i < order->len; i++) {
		const gchar *emoji = g_ptr_array_index(order, i);
		GString *who = g_string_new(NULL);
		guint count = 0;
		guint j;

		for (j = 0; j < reactions->len; j++) {
			ClawtReaction *r = g_ptr_array_index(reactions, j);

			if (g_strcmp0(clawt_reaction_get_emoji(r), emoji) != 0)
				continue;
			if (who->len > 0)
				g_string_append(who, ", ");
			g_string_append(who, clawt_reaction_get_sender_name(r));
			count++;
		}

		if (out->len > 0)
			g_string_append(out, "  ");
		g_string_append_printf(out, "%s %u (%s)", emoji, count, who->str);
		g_string_free(who, TRUE);
	}
	return g_string_free(out, FALSE);
}

JsonNode *
clawt_reactions_to_json(GPtrArray *reactions)
{
	JsonArray *array;
	JsonNode *node;
	guint i;

	if (reactions == NULL || reactions->len == 0)
		return NULL;

	array = json_array_new();
	for (i = 0; i < reactions->len; i++) {
		ClawtReaction *r = g_ptr_array_index(reactions, i);
		JsonObject *o = json_object_new();

		json_object_set_string_member(o, "from", r->sender_id);
		if (r->sender_name != NULL)
			json_object_set_string_member(o, "name", r->sender_name);
		json_object_set_string_member(o, "emoji", r->emoji);
		json_object_set_int_member(o, "ts", r->timestamp);
		json_array_add_object_element(array, o);
	}

	node = json_node_new(JSON_NODE_ARRAY);
	json_node_take_array(node, array);
	return node;
}

GPtrArray *
clawt_reactions_from_json(JsonNode *node)
{
	GPtrArray *out = g_ptr_array_new_with_free_func(
		(GDestroyNotify)clawt_reaction_free);
	JsonArray *array;
	guint i;

	if (node == NULL || !JSON_NODE_HOLDS_ARRAY(node))
		return out;

	array = json_node_get_array(node);
	for (i = 0; i < json_array_get_length(array); i++) {
		JsonNode *e = json_array_get_element(array, i);
		JsonObject *o;
		const gchar *from;
		const gchar *emoji;

		if (!JSON_NODE_HOLDS_OBJECT(e))
			continue;
		o = json_node_get_object(e);
		from = json_object_get_string_member_with_default(o, "from", NULL);
		emoji = json_object_get_string_member_with_default(o, "emoji", NULL);
		if (from == NULL || emoji == NULL || *emoji == '\0')
			continue;
		g_ptr_array_add(out, clawt_reaction_new(from,
			json_object_get_string_member_with_default(o, "name", NULL),
			emoji, json_object_get_int_member_with_default(o, "ts", 0)));
	}
	return out;
}

gboolean
clawt_reaction_turn_is_human_facing(
	const gchar *sender_id,
	const gchar *task_id
){
	if (sender_id == NULL || (task_id != NULL && *task_id != '\0'))
		return FALSE;

	return clawt_sender_kind_of(sender_id) == CLAWT_SENDER_OPERATOR;
}
