/*
 * clawt-office-body.c - Which shipped default body an agent wears
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * clawtilla ships a few default bodies (data/office/characters/default-*),
 * each an outfit in one colour with a blank head.  An agent the custodial
 * team has not drawn wears the body nearest its own colour, with its face
 * on the head -- so a fleet of two hundred is two hundred people rather
 * than two hundred identical capsules.  The rule lives here so the drawn
 * office and the web canvas cannot dress the same agent differently.
 */

#include "clawtilla.h"

#include <math.h>
#include <string.h>

/* `#rrggbb` as three channels, or FALSE. */
static gboolean
parse_rgb(
	const gchar *hex,
	gint        *r,
	gint        *g,
	gint        *b
){
	gint i;

	if (hex == NULL || strlen(hex) != 7 || hex[0] != '#')
		return FALSE;
	for (i = 1; i < 7; i++)
		if (!g_ascii_isxdigit(hex[i]))
			return FALSE;
	*r = g_ascii_xdigit_value(hex[1]) * 16 + g_ascii_xdigit_value(hex[2]);
	*g = g_ascii_xdigit_value(hex[3]) * 16 + g_ascii_xdigit_value(hex[4]);
	*b = g_ascii_xdigit_value(hex[5]) * 16 + g_ascii_xdigit_value(hex[6]);
	return TRUE;
}

gdouble
clawt_office_body_distance(
	const gchar *a,
	const gchar *b
){
	gint r1;
	gint g1;
	gint b1;
	gint r2;
	gint g2;
	gint b2;
	gdouble mean;
	gdouble dr;
	gdouble dg;
	gdouble db;

	if (!parse_rgb(a, &r1, &g1, &b1) || !parse_rgb(b, &r2, &g2, &b2))
		return -1.0;

	/* red weighted by how red the pair is, blue the other way round */
	mean = (r1 + r2) / 2.0;
	dr = r1 - r2;
	dg = g1 - g2;
	db = b1 - b2;
	return sqrt((2.0 + mean / 256.0) * dr * dr + 4.0 * dg * dg +
	            (2.0 + (255.0 - mean) / 256.0) * db * db);
}

const gchar *
clawt_office_body_pick(
	const gchar *color,
	JsonArray   *bodies
){
	const gchar *best = NULL;
	const gchar *first = NULL;
	gdouble best_distance = G_MAXDOUBLE;
	guint i;

	if (bodies == NULL)
		return NULL;

	for (i = 0; i < json_array_get_length(bodies); i++) {
		JsonNode *node = json_array_get_element(bodies, i);
		JsonObject *body = JSON_NODE_HOLDS_OBJECT(node) ? json_node_get_object(node) : NULL;
		const gchar *id;
		const gchar *palette;
		gdouble d;

		if (body == NULL)
			continue;
		id = json_object_get_string_member_with_default(body, "agent", NULL);
		palette = json_object_get_string_member_with_default(body, "palette", NULL);
		if (id == NULL || palette == NULL || clawt_office_body_distance(palette,
		                                                                palette) < 0.0)
			continue;
		if (first == NULL)
			first = id;

		/* strictly closer, so the first listed wins a tie */
		d = clawt_office_body_distance(color, palette);
		if (d >= 0.0 && d < best_distance) {
			best_distance = d;
			best = id;
		}
	}

	/* an agent with no usable colour still gets dressed */
	return best != NULL ? best : first;
}
