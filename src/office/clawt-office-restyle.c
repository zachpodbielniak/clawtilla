/*
 * clawt-office-restyle.c - A world pack redrawn in another style: the pure half
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * `clawtilla office world restyle BASE NAME --style "..."` makes a new
 * pack with the base's layout -- the same map, zones and anchors -- and
 * new art: each tile kind the base uses redrawn by PixelLab into its own
 * slot of the tile sheet, and each piece of furniture the 3D level draws
 * as one node replaced by a model Meshy made.  Nothing here touches the
 * network or the daemon: what kinds there are, the sheet, the level and
 * the manifest are worked out from the base pack's text, so each is
 * tested on its own.  The paid half is core/daemon-office-restyle.c.
 *
 * What a node is comes from the map, not the level: the shipped levels
 * name a tile's node `T<x>-<y>`, its cell, and the map says what is in
 * that cell.  The names come from the manifest's `tiles:` list, which
 * tools/clawt-office-genworld.c writes beside the enum they come from.
 */

#include "clawtilla.h"

#include <yaml-glib.h>
#include <stdlib.h>
#include <string.h>

#ifdef CLAWT_HAVE_POPPLER
#include <cairo.h>
#endif

/* Tiled keeps flip flags in a gid's top bits. */
#define GID_MASK (0x1FFFFFFFu)

/* ── Reading the base ────────────────────────────────────────────── */

static JsonNode *
yaml_to_json(
	const gchar  *text,
	GError      **error
){
	g_autoptr(YamlParser) parser = yaml_parser_new();
	YamlNode *root;

	if (text == NULL || !yaml_parser_load_from_data(parser, text, -1, error))
		return NULL;
	root = yaml_parser_get_root(parser);
	if (root == NULL) {
		g_set_error_literal(error, CLAWT_ERROR, CLAWT_ERROR_INVALID_ARGUMENT,
		                    "the document is empty");
		return NULL;
	}
	/*
	 * The _full form: since yaml-glib 1.0.2 a tree whose aliases would
	 * expand past its budget converts to NULL, and the plain form says
	 * why only in a log line -- a NULL with no error set is a failure no
	 * caller here can report.
	 */
	return yaml_node_to_json_node_full(root, error);
}

static gchar *
json_to_yaml(
	JsonNode  *node,
	GError   **error
){
	g_autoptr(YamlGenerator) generator = yaml_generator_new();
	g_autoptr(YamlNode) root = yaml_node_from_json_node(node);

	yaml_generator_set_root(generator, root);
	return yaml_generator_to_data(generator, NULL, error);
}

/* The map's tile layers in order (floor first), with its size. */
typedef struct {
	gint      width;
	gint      height;
	JsonArray *floor;      /* borrowed */
	JsonArray *furniture;  /* borrowed, or NULL */
} Map;

static gboolean
read_map(
	JsonNode  *tmj,
	Map       *map,
	GError   **error
){
	JsonObject *root = JSON_NODE_HOLDS_OBJECT(tmj) ? json_node_get_object(tmj) : NULL;
	JsonArray *layers;
	guint i;

	memset(map, 0, sizeof(*map));
	if (root == NULL || !json_object_has_member(root, "layers")) {
		g_set_error_literal(error, CLAWT_ERROR, CLAWT_ERROR_INVALID_ARGUMENT,
		                    "the map has no layers");
		return FALSE;
	}

	map->width = (gint)json_object_get_int_member_with_default(root, "width", 0);
	map->height = (gint)json_object_get_int_member_with_default(root, "height", 0);
	layers = json_object_get_array_member(root, "layers");

	for (i = 0; i < json_array_get_length(layers); i++) {
		JsonObject *layer = json_array_get_object_element(layers, i);

		if (g_strcmp0(json_object_get_string_member_with_default(layer, "type", ""),
		              "tilelayer") != 0 ||
		    !json_object_has_member(layer, "data"))
			continue;
		if (map->floor == NULL)
			map->floor = json_object_get_array_member(layer, "data");
		else if (map->furniture == NULL)
			map->furniture = json_object_get_array_member(layer, "data");
	}

	if (map->floor == NULL || map->width <= 0 || map->height <= 0 ||
	    json_array_get_length(map->floor) < (guint)(map->width * map->height)) {
		g_set_error_literal(error, CLAWT_ERROR, CLAWT_ERROR_INVALID_ARGUMENT,
		                    "the map's tile layers do not match its size");
		return FALSE;
	}
	return TRUE;
}

static guint
gid_at(
	JsonArray *layer,
	gint       index
){
	if (layer == NULL || index < 0 || (guint)index >= json_array_get_length(layer))
		return 0;
	return (guint)json_array_get_int_element(layer, (guint)index) & GID_MASK;
}

/* `T<x>-<y>` exactly: the cell, or FALSE for any other name. */
static gboolean
parse_cell(
	const gchar *name,
	gint        *x,
	gint        *y
){
	gchar *end = NULL;
	glong a;
	glong b;

	if (name == NULL || name[0] != 'T' || !g_ascii_isdigit(name[1]))
		return FALSE;
	a = strtol(name + 1, &end, 10);
	if (end == NULL || *end != '-' || !g_ascii_isdigit(end[1]))
		return FALSE;
	b = strtol(end + 1, &end, 10);
	if (end == NULL || *end != '\0')
		return FALSE;
	*x = (gint)a;
	*y = (gint)b;
	return TRUE;
}

/*
 * `T<x>-<y>` or `T<x>-<y>-<part>`: the cell a node, or a part of a
 * node, stands in.  A booth is drawn as three parts (`-back`, `-left`,
 * `-right`), and colouring only exact cells left every booth in the
 * base pack's blue on every hd world.  Only colouring asks this: a
 * kind made of parts is never one a single model stands in for.
 */
static gboolean
parse_cell_or_part(
	const gchar *name,
	gint        *x,
	gint        *y
){
	g_autofree gchar *cell = NULL;
	const gchar *dash;

	if (parse_cell(name, x, y))
		return TRUE;
	if (name == NULL || name[0] != 'T')
		return FALSE;
	dash = strchr(name, '-');
	dash = dash != NULL ? strchr(dash + 1, '-') : NULL;
	if (dash == NULL || !g_ascii_isalpha(dash[1]))
		return FALSE;
	cell = g_strndup(name, (gsize)(dash - name));
	return parse_cell(cell, x, y);
}

/* darker than this in every channel is an object's outline, not its colour */
#define OUTLINE_MAX (0x50u)

/* The gid drawn at a cell: the furniture on it, else its floor. */
static guint
gid_for_cell(
	const Map *map,
	gint       x,
	gint       y
){
	gint index = y * map->width + x;
	guint top = gid_at(map->furniture, index);

	return top != 0 ? top : gid_at(map->floor, index);
}

/* The level's nodes array, or NULL. */
static JsonArray *
level_nodes(
	JsonNode *level
){
	JsonObject *root = JSON_NODE_HOLDS_OBJECT(level) ? json_node_get_object(level) : NULL;

	if (root == NULL || !json_object_has_member(root, "nodes") ||
	    !JSON_NODE_HOLDS_ARRAY(json_object_get_member(root, "nodes")))
		return NULL;
	return json_object_get_array_member(root, "nodes");
}

/*
 * Kinds that are the building rather than what is in it.  The level
 * draws each wall cell as its own node, so a model would be repeated
 * cell by cell into a wall of separate objects; these keep their
 * primitives and are redrawn only as tiles.
 */
static gboolean
is_structure(
	const gchar *name
){
	static const gchar *const structure[] = { "wall", "glass", "door", "thatch wall", NULL };
	guint i;

	for (i = 0; structure[i] != NULL; i++)
		if (g_strcmp0(name, structure[i]) == 0)
			return TRUE;
	return FALSE;
}

JsonArray *
clawt_office_restyle_kinds(
	const gchar  *manifest_yaml,
	const gchar  *tmj_json,
	const gchar  *rlevel_yaml,
	GError      **error
){
	g_autoptr(JsonNode) manifest = yaml_to_json(manifest_yaml, error);
	g_autoptr(JsonNode) tmj = NULL;
	g_autoptr(JsonNode) level = NULL;
	g_autoptr(GHashTable) floor = g_hash_table_new(g_direct_hash, g_direct_equal);
	g_autoptr(GHashTable) top = g_hash_table_new(g_direct_hash, g_direct_equal);
	g_autoptr(GHashTable) modelled = g_hash_table_new(g_direct_hash, g_direct_equal);
	JsonArray *names;
	JsonArray *out;
	JsonArray *nodes;
	Map map;
	guint i;

	if (manifest == NULL)
		return NULL;
	if (!JSON_NODE_HOLDS_OBJECT(manifest) ||
	    !json_object_has_member(json_node_get_object(manifest), "tiles")) {
		g_set_error_literal(error, CLAWT_ERROR, CLAWT_ERROR_INVALID_ARGUMENT,
		                    "the pack's manifest names no tiles (`tiles:`), so there "
		                    "is nothing to say what to draw; a pack made by "
		                    "`make office-worlds` since 0.77.0 has them");
		return NULL;
	}
	names = json_object_get_array_member(json_node_get_object(manifest), "tiles");

	tmj = json_from_string(tmj_json, error);
	if (tmj == NULL || !read_map(tmj, &map, error))
		return NULL;

	for (i = 0; i < (guint)(map.width * map.height); i++) {
		guint f = gid_at(map.floor, (gint)i);
		guint t = gid_at(map.furniture, (gint)i);

		if (f != 0)
			g_hash_table_add(floor, GUINT_TO_POINTER(f));
		if (t != 0)
			g_hash_table_add(top, GUINT_TO_POINTER(t));
	}

	/* which kinds the level draws as one node a model can stand in for */
	if (rlevel_yaml != NULL) {
		level = yaml_to_json(rlevel_yaml, NULL);
		nodes = level != NULL ? level_nodes(level) : NULL;
		for (i = 0; nodes != NULL && i < json_array_get_length(nodes); i++) {
			JsonObject *node = json_array_get_object_element(nodes, i);
			gint x = 0;
			gint y = 0;

			if (node != NULL &&
			    parse_cell(json_object_get_string_member_with_default(node, "name",
			                                                          NULL), &x, &y) &&
			    x < map.width && y < map.height)
				g_hash_table_add(modelled,
				                 GUINT_TO_POINTER(gid_at(map.furniture,
				                                         y * map.width + x)));
		}
	}

	out = json_array_new();
	for (i = 0; i < json_array_get_length(names); i++) {
		guint gid = i + 1;
		gboolean on_floor = g_hash_table_contains(floor, GUINT_TO_POINTER(gid));
		gboolean on_top = g_hash_table_contains(top, GUINT_TO_POINTER(gid));
		JsonObject *kind;

		if (!on_floor && !on_top)
			continue;

		kind = json_object_new();
		json_object_set_int_member(kind, "gid", gid);
		json_object_set_string_member(kind, "name",
		                              json_array_get_string_element(names, i));
		json_object_set_boolean_member(kind, "floor", on_floor && !on_top);
		/* walls, glass and doors fill their cell as a floor does */
		json_object_set_boolean_member(kind, "structure",
		                               is_structure(json_array_get_string_element(names, i)));
		json_object_set_boolean_member(kind, "model",
		                               on_top && g_hash_table_contains(modelled,
		                                   GUINT_TO_POINTER(gid)) &&
		                               !is_structure(json_array_get_string_element(names,
		                                                                           i)));
		json_array_add_object_element(out, kind);
	}

	return out;
}

gchar *
clawt_office_restyle_prompt(
	JsonObject  *kind,
	const gchar *style,
	gboolean     three_d
){
	const gchar *name = json_object_get_string_member_with_default(kind, "name", "thing");
	const gchar *look = style != NULL && *style != '\0' ? style : "cosy and friendly";

	if (three_d)
		return g_strdup_printf("A %s for an office, as one piece of furniture, "
		                       "%s, simple game-ready shapes", name, look);

	/*
	 * A tile is one thing, and the prompt has to say what it must not
	 * be.  The first live restyle asked for "a carpet seen from above, for
	 * a top-down pixel-art office game" in a style that itself said
	 * "office", and PixelLab drew a little office -- desk, window, plants
	 * -- in nearly every slot, so the floor repeated a room every cell.
	 */
	if (json_object_get_boolean_member_with_default(kind, "floor", FALSE))
		return g_strdup_printf("A flat, seamless %s floor texture filling the whole "
		                       "square, seen from directly above: only the floor "
		                       "surface, with no furniture, no objects and no walls. "
		                       "Style: %s", name, look);
	if (is_structure(name))
		return g_strdup_printf("A flat %s texture filling the whole square, seen from "
		                       "directly above, for one cell of a tile map: only the "
		                       "%s itself, with no furniture and no objects. Style: %s",
		                       name, name, look);
	return g_strdup_printf("One single %s seen from directly above, centred, alone: "
	                       "only this one object, with no room, no floor, no walls and "
	                       "no other furniture. Style: %s", name, look);
}

/* ── The sheet ───────────────────────────────────────────────────── */

#ifdef CLAWT_HAVE_POPPLER
typedef struct {
	const guchar *data;
	gsize         length;
	gsize         at;
} Reader;

static cairo_status_t
read_bytes(
	void          *closure,
	unsigned char *out,
	unsigned int   length
){
	Reader *reader = closure;

	if (reader->at + length > reader->length)
		return CAIRO_STATUS_READ_ERROR;
	memcpy(out, reader->data + reader->at, length);
	reader->at += length;
	return CAIRO_STATUS_SUCCESS;
}

static cairo_status_t
write_bytes(
	void                *closure,
	const unsigned char *data,
	unsigned int         length
){
	g_byte_array_append(closure, data, length);
	return CAIRO_STATUS_SUCCESS;
}

static cairo_surface_t *
surface_from(
	GBytes *png
){
	Reader reader = { NULL, 0, 0 };
	cairo_surface_t *surface;

	reader.data = g_bytes_get_data(png, &reader.length);
	surface = cairo_image_surface_create_from_png_stream(read_bytes, &reader);
	if (cairo_surface_status(surface) != CAIRO_STATUS_SUCCESS) {
		cairo_surface_destroy(surface);
		return NULL;
	}
	return surface;
}
#endif

GBytes *
clawt_office_restyle_tiles(
	GBytes      *base_png,
	guint        tile,
	guint        columns,
	GHashTable  *drawn,
	GError     **error
){
#ifdef CLAWT_HAVE_POPPLER
	cairo_surface_t *base;
	cairo_surface_t *sheet;
	cairo_t *cr;
	GHashTableIter iter;
	gpointer key;
	gpointer value;
	GByteArray *out;
	gint w;
	gint h;

	g_return_val_if_fail(base_png != NULL && drawn != NULL, NULL);

	base = surface_from(base_png);
	if (base == NULL || tile == 0 || columns == 0) {
		if (base != NULL)
			cairo_surface_destroy(base);
		g_set_error_literal(error, CLAWT_ERROR, CLAWT_ERROR_INVALID_ARGUMENT,
		                    "the base pack's tile sheet is not a PNG");
		return NULL;
	}

	/* a copy as large as the base, so its other slots are kept as they are */
	w = cairo_image_surface_get_width(base);
	h = cairo_image_surface_get_height(base);
	sheet = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, w, h);
	cr = cairo_create(sheet);
	cairo_set_source_surface(cr, base, 0, 0);
	cairo_paint(cr);
	cairo_surface_destroy(base);

	g_hash_table_iter_init(&iter, drawn);
	while (g_hash_table_iter_next(&iter, &key, &value)) {
		guint gid = GPOINTER_TO_UINT(key);
		cairo_surface_t *art = surface_from(value);
		gdouble x = (gdouble)(((gid - 1) % columns) * tile);
		gdouble y = (gdouble)(((gid - 1) / columns) * tile);

		if (gid == 0 || art == NULL) {
			if (art != NULL)
				cairo_surface_destroy(art);
			continue;
		}

		/* the slot cleared, then the drawing scaled into it */
		cairo_save(cr);
		cairo_rectangle(cr, x, y, tile, tile);
		cairo_clip(cr);
		cairo_set_operator(cr, CAIRO_OPERATOR_CLEAR);
		cairo_paint(cr);
		cairo_set_operator(cr, CAIRO_OPERATOR_OVER);
		cairo_translate(cr, x, y);
		cairo_scale(cr, (gdouble)tile / cairo_image_surface_get_width(art),
		            (gdouble)tile / cairo_image_surface_get_height(art));
		cairo_set_source_surface(cr, art, 0, 0);
		/* pixel art stays pixels when it is scaled */
		cairo_pattern_set_filter(cairo_get_source(cr), CAIRO_FILTER_NEAREST);
		cairo_paint(cr);
		cairo_restore(cr);
		cairo_surface_destroy(art);
	}

	cairo_destroy(cr);
	out = g_byte_array_new();
	if (cairo_surface_write_to_png_stream(sheet, write_bytes, out) !=
	    CAIRO_STATUS_SUCCESS) {
		cairo_surface_destroy(sheet);
		g_byte_array_unref(out);
		g_set_error_literal(error, CLAWT_ERROR, CLAWT_ERROR_FAILED,
		                    "the tile sheet could not be written");
		return NULL;
	}
	cairo_surface_destroy(sheet);
	return g_byte_array_free_to_bytes(out);
#else
	(void)base_png;
	(void)tile;
	(void)columns;
	(void)drawn;
	g_set_error_literal(error, CLAWT_ERROR, CLAWT_ERROR_NOT_SUPPORTED,
	                    "this daemon was built without cairo (POPPLER=1), so it "
	                    "cannot redraw a tile sheet");
	return NULL;
#endif
}

GBytes *
clawt_office_restyle_cut(
	GBytes  *base_png,
	guint    tile,
	guint    columns,
	guint    gid,
	guint    size,
	GError **error
){
#ifdef CLAWT_HAVE_POPPLER
	cairo_surface_t *base;
	cairo_surface_t *cell;
	cairo_t *cr;
	GByteArray *out;

	g_return_val_if_fail(base_png != NULL, NULL);

	base = surface_from(base_png);
	if (base == NULL || tile == 0 || columns == 0 || gid == 0 || size == 0 ||
	    (gint)(((gid - 1) / columns + 1) * tile) > cairo_image_surface_get_height(base)) {
		if (base != NULL)
			cairo_surface_destroy(base);
		g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_INVALID_ARGUMENT,
		            "tile %u is not on the base pack's tile sheet", gid);
		return NULL;
	}

	/* the slot, scaled to @size with every pixel kept a square */
	cell = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, (gint)size, (gint)size);
	cr = cairo_create(cell);
	cairo_scale(cr, (gdouble)size / tile, (gdouble)size / tile);
	cairo_set_source_surface(cr, base, -(gdouble)(((gid - 1) % columns) * tile),
	                         -(gdouble)(((gid - 1) / columns) * tile));
	cairo_pattern_set_filter(cairo_get_source(cr), CAIRO_FILTER_NEAREST);
	cairo_rectangle(cr, 0, 0, tile, tile);
	cairo_fill(cr);
	cairo_destroy(cr);
	cairo_surface_destroy(base);

	out = g_byte_array_new();
	if (cairo_surface_write_to_png_stream(cell, write_bytes, out) != CAIRO_STATUS_SUCCESS) {
		cairo_surface_destroy(cell);
		g_byte_array_unref(out);
		g_set_error_literal(error, CLAWT_ERROR, CLAWT_ERROR_FAILED,
		                    "the tile could not be written");
		return NULL;
	}
	cairo_surface_destroy(cell);
	return g_byte_array_free_to_bytes(out);
#else
	(void)base_png;
	(void)tile;
	(void)columns;
	(void)gid;
	(void)size;
	g_set_error_literal(error, CLAWT_ERROR, CLAWT_ERROR_NOT_SUPPORTED,
	                    "this daemon was built without cairo (POPPLER=1), so it "
	                    "cannot cut a tile");
	return NULL;
#endif
}

/* ── A model's size ─────────────────────────────────────────────── */

gboolean
clawt_office_restyle_model_size(
	GBytes   *glb,
	gdouble  *width,
	gdouble  *height,
	gdouble  *depth,
	GError  **error
){
	const guint8 *data;
	gsize length = 0;
	guint32 json_length;
	g_autoptr(JsonNode) root = NULL;
	JsonObject *gltf;
	JsonArray *meshes;
	JsonArray *accessors;
	gdouble lo[3] = { G_MAXDOUBLE, G_MAXDOUBLE, G_MAXDOUBLE };
	gdouble hi[3] = { -G_MAXDOUBLE, -G_MAXDOUBLE, -G_MAXDOUBLE };
	gboolean any = FALSE;
	guint m;

	g_return_val_if_fail(glb != NULL, FALSE);

	/* a GLB: "glTF", version, length, then the JSON chunk first */
	data = g_bytes_get_data(glb, &length);
	if (length < 20 || memcmp(data, "glTF", 4) != 0 ||
	    memcmp(data + 16, "JSON", 4) != 0) {
		g_set_error_literal(error, CLAWT_ERROR, CLAWT_ERROR_INVALID_ARGUMENT,
		                    "the model is not a binary glTF (.glb)");
		return FALSE;
	}
	json_length = (guint32)data[12] | ((guint32)data[13] << 8) |
	              ((guint32)data[14] << 16) | ((guint32)data[15] << 24);
	if ((gsize)json_length > length - 20) {
		g_set_error_literal(error, CLAWT_ERROR, CLAWT_ERROR_INVALID_ARGUMENT,
		                    "the model's JSON chunk runs past its end");
		return FALSE;
	}
	{
		g_autofree gchar *text = g_strndup((const gchar *)data + 20, json_length);

		root = json_from_string(text, error);
	}
	if (root == NULL || !JSON_NODE_HOLDS_OBJECT(root)) {
		if (error != NULL && *error == NULL)
			g_set_error_literal(error, CLAWT_ERROR, CLAWT_ERROR_INVALID_ARGUMENT,
			                    "the model's JSON chunk is not an object");
		return FALSE;
	}
	gltf = json_node_get_object(root);
	meshes = json_object_has_member(gltf, "meshes")
		? json_object_get_array_member(gltf, "meshes") : NULL;
	accessors = json_object_has_member(gltf, "accessors")
		? json_object_get_array_member(gltf, "accessors") : NULL;

	/*
	 * Every primitive's POSITION bounds, which glTF requires an exporter
	 * to write: the size without reading a single vertex.  Node
	 * transforms are not applied -- a generator's furniture has none,
	 * and a rigged character is measured by the renderer instead.
	 */
	for (m = 0; meshes != NULL && accessors != NULL && m < json_array_get_length(meshes); m++) {
		JsonObject *mesh = json_array_get_object_element(meshes, m);
		JsonArray *prims = mesh != NULL && json_object_has_member(mesh, "primitives")
			? json_object_get_array_member(mesh, "primitives") : NULL;
		guint p;

		for (p = 0; prims != NULL && p < json_array_get_length(prims); p++) {
			JsonObject *prim = json_array_get_object_element(prims, p);
			JsonObject *attrs = prim != NULL && json_object_has_member(prim, "attributes")
				? json_object_get_object_member(prim, "attributes") : NULL;
			JsonObject *acc;
			JsonArray *amin;
			JsonArray *amax;
			gint64 index;
			guint k;

			if (attrs == NULL || !json_object_has_member(attrs, "POSITION"))
				continue;
			index = json_object_get_int_member(attrs, "POSITION");
			if (index < 0 || (guint)index >= json_array_get_length(accessors))
				continue;
			acc = json_array_get_object_element(accessors, (guint)index);
			amin = acc != NULL && json_object_has_member(acc, "min")
				? json_object_get_array_member(acc, "min") : NULL;
			amax = acc != NULL && json_object_has_member(acc, "max")
				? json_object_get_array_member(acc, "max") : NULL;
			if (amin == NULL || amax == NULL || json_array_get_length(amin) != 3 ||
			    json_array_get_length(amax) != 3)
				continue;
			for (k = 0; k < 3; k++) {
				lo[k] = MIN(lo[k], json_array_get_double_element(amin, k));
				hi[k] = MAX(hi[k], json_array_get_double_element(amax, k));
			}
			any = TRUE;
		}
	}
	if (!any) {
		g_set_error_literal(error, CLAWT_ERROR, CLAWT_ERROR_INVALID_ARGUMENT,
		                    "the model has no positions with bounds");
		return FALSE;
	}
	*width = hi[0] - lo[0];
	*height = hi[1] - lo[1];
	*depth = hi[2] - lo[2];
	return TRUE;
}

gdouble
clawt_office_restyle_fit_scale(
	gdouble width,
	gdouble depth,
	gdouble base_span
){
	gdouble span = MAX(width, depth);

	if (!(span > 0.0))
		return 1.0;
	/*
	 * A generator's "real-world size" is a guess, and it guesses wrong
	 * both ways: a 20 m palm and a 6 m lab bench, planted one a cell,
	 * roofed the island over; a 0.36 m desk and a 0.14 m flower pot all
	 * but vanished.  Furniture stands in one cell, so its wider side is
	 * held between half the base primitive's and a little over a cell.
	 */
	if (span > CLAWT_OFFICE_RESTYLE_MAX_SPAN)
		return CLAWT_OFFICE_RESTYLE_MAX_SPAN / span;
	if (base_span > 0.0 && span < base_span * 0.5)
		return base_span * 0.8 / span;
	return 1.0;
}

/* ── The level ───────────────────────────────────────────────────── */

gchar *
clawt_office_restyle_level(
	const gchar  *rlevel_yaml,
	const gchar  *tmj_json,
	JsonObject   *models,
	GError      **error
){
	g_autoptr(JsonNode) level = yaml_to_json(rlevel_yaml, error);
	g_autoptr(JsonNode) tmj = NULL;
	JsonArray *nodes;
	Map map;
	guint i;

	if (level == NULL)
		return NULL;
	tmj = json_from_string(tmj_json, error);
	if (tmj == NULL || !read_map(tmj, &map, error))
		return NULL;

	nodes = level_nodes(level);
	for (i = 0; nodes != NULL && i < json_array_get_length(nodes); i++) {
		JsonObject *node = json_array_get_object_element(nodes, i);
		g_autofree gchar *gid = NULL;
		const gchar *asset;
		JsonArray *size;
		gdouble fit;
		JsonObject *visual;
		JsonObject *transform;
		gint x = 0;
		gint y = 0;

		if (node == NULL ||
		    !parse_cell(json_object_get_string_member_with_default(node, "name", NULL),
		                &x, &y) ||
		    x >= map.width || y >= map.height)
			continue;

		gid = g_strdup_printf("%u", gid_for_cell(&map, x, y));
		if (!json_object_has_member(models, gid))
			continue;
		/* a path, or {asset, size: [w, h, d]} to fit it to this node */
		size = NULL;
		if (JSON_NODE_HOLDS_OBJECT(json_object_get_member(models, gid))) {
			JsonObject *spec = json_object_get_object_member(models, gid);

			asset = json_object_get_string_member_with_default(spec, "asset", NULL);
			size = json_object_has_member(spec, "size")
				? json_object_get_array_member(spec, "size") : NULL;
		} else {
			asset = json_object_get_string_member_with_default(models, gid, NULL);
		}
		if (asset == NULL)
			continue;

		/* what the base drew here, before the node is replaced */
		fit = 1.0;
		if (size != NULL && json_array_get_length(size) == 3 &&
		    json_object_has_member(node, "transform")) {
			JsonObject *t = json_object_get_object_member(node, "transform");
			JsonArray *was = t != NULL && json_object_has_member(t, "scale")
				? json_object_get_array_member(t, "scale") : NULL;
			gdouble base_span = was != NULL && json_array_get_length(was) == 3
				? MAX(json_array_get_double_element(was, 0),
				      json_array_get_double_element(was, 2)) : 1.0;

			fit = clawt_office_restyle_fit_scale(json_array_get_double_element(size, 0),
			                                     json_array_get_double_element(size, 2),
			                                     base_span);
		}

		visual = json_object_new();
		json_object_set_string_member(visual, "kind", "mesh-asset");
		json_object_set_string_member(visual, "asset", asset);
		json_object_set_object_member(node, "visual", visual);

		/* on the floor, at its own size: the model was made to scale */
		if (json_object_has_member(node, "transform")) {
			JsonArray *location;
			JsonArray *scale = json_array_new();

			transform = json_object_get_object_member(node, "transform");
			if (json_object_has_member(transform, "location")) {
				location = json_object_get_array_member(transform, "location");
				if (json_array_get_length(location) == 3) {
					JsonArray *grounded = json_array_new();

					json_array_add_double_element(grounded,
						json_array_get_double_element(location, 0));
					json_array_add_double_element(grounded, 0.0);
					json_array_add_double_element(grounded,
						json_array_get_double_element(location, 2));
					json_object_set_array_member(transform, "location", grounded);
				}
			}
			json_array_add_double_element(scale, fit);
			json_array_add_double_element(scale, fit);
			json_array_add_double_element(scale, fit);
			json_object_set_array_member(transform, "scale", scale);
		}
	}

	return json_to_yaml(level, error);
}

/* ── The level's colours ─────────────────────────────────────────── */

gboolean
clawt_office_restyle_tile_color(
	GBytes   *png,
	guint32  *rgb,
	GError  **error
){
#ifdef CLAWT_HAVE_POPPLER
	g_autoptr(GHashTable) counts = NULL;
	cairo_surface_t *art;
	const guchar *data;
	GHashTableIter iter;
	gpointer key;
	gpointer value;
	guint best = 0;
	guint32 pick = 0;
	guint best_lit = 0;
	guint32 pick_lit = 0;
	gboolean object = FALSE;
	gint stride;
	gint w;
	gint h;
	gint x;
	gint y;

	g_return_val_if_fail(png != NULL && rgb != NULL, FALSE);

	art = surface_from(png);
	if (art == NULL) {
		g_set_error_literal(error, CLAWT_ERROR, CLAWT_ERROR_INVALID_ARGUMENT,
		                    "the tile is not a PNG");
		return FALSE;
	}

	/*
	 * The colour used most, not the average: a tile drawn to a palette
	 * averages to a mud no palette holds -- the neon office's navy wall
	 * with its cyan stripe came out slate -- and the 3D view was flat
	 * enough already.
	 */
	counts = g_hash_table_new(g_direct_hash, g_direct_equal);
	cairo_surface_flush(art);
	data = cairo_image_surface_get_data(art);
	stride = cairo_image_surface_get_stride(art);
	w = cairo_image_surface_get_width(art);
	h = cairo_image_surface_get_height(art);
	for (y = 0; y < h; y++) {
		for (x = 0; x < w; x++) {
			guint32 px = *(const guint32 *)(data + y * stride + x * 4);
			guint32 key32;

			/* premultiplied ARGB: only opaque pixels say what the colour is */
			if ((px >> 24) != 0xFF) {
				object = TRUE;
				continue;
			}
			key32 = px & 0xFFFFFFu;
			g_hash_table_insert(counts, GUINT_TO_POINTER(key32 + 1),
			                    GUINT_TO_POINTER(GPOINTER_TO_UINT(
			                        g_hash_table_lookup(counts,
			                                            GUINT_TO_POINTER(key32 + 1))) + 1));
		}
	}
	cairo_surface_destroy(art);

	g_hash_table_iter_init(&iter, counts);
	while (g_hash_table_iter_next(&iter, &key, &value)) {
		guint n = GPOINTER_TO_UINT(value);
		guint32 c = GPOINTER_TO_UINT(key) - 1;

		/* ties go to the lower value, so the answer does not hang on hashing */
		if (n > best || (n == best && c < pick)) {
			best = n;
			pick = c;
		}
		if (MAX(MAX((c >> 16) & 0xFF, (c >> 8) & 0xFF), c & 0xFF) >= OUTLINE_MAX &&
		    (n > best_lit || (n == best_lit && c < pick_lit))) {
			best_lit = n;
			pick_lit = c;
		}
	}
	/*
	 * An object drawn on a clear tile is mostly its outline: the hd
	 * booths came out charcoal, near-black and cream-on-nothing as the
	 * colour of their own ink.  A tile with clear pixels is an object,
	 * so its colour is the one it uses most that is not outline-dark;
	 * a fill (a floor, a wall) is opaque and keeps the plain answer.
	 */
	if (object && best_lit > 0)
		pick = pick_lit;
	if (best == 0) {
		g_set_error_literal(error, CLAWT_ERROR, CLAWT_ERROR_INVALID_ARGUMENT,
		                    "the tile has no opaque pixel");
		return FALSE;
	}
	*rgb = pick;
	return TRUE;
#else
	(void)png;
	(void)rgb;
	g_set_error_literal(error, CLAWT_ERROR, CLAWT_ERROR_NOT_SUPPORTED,
	                    "this build has no cairo (POPPLER=1), so it cannot read a tile");
	return FALSE;
#endif
}

/* A node's primitive material colour set to @rgb, its alpha kept. */
static void
paint_node(
	JsonObject *node,
	guint32     rgb
){
	JsonObject *visual;
	JsonObject *material;
	JsonArray *old;
	JsonArray *color;
	gdouble alpha = 1.0;

	if (!json_object_has_member(node, "visual"))
		return;
	visual = json_object_get_object_member(node, "visual");
	if (visual == NULL ||
	    g_strcmp0(json_object_get_string_member_with_default(visual, "kind", ""),
	              "primitive") != 0)
		return;
	if (!json_object_has_member(visual, "material"))
		json_object_set_object_member(visual, "material", json_object_new());
	material = json_object_get_object_member(visual, "material");
	old = json_object_has_member(material, "color")
		? json_object_get_array_member(material, "color") : NULL;
	if (old != NULL && json_array_get_length(old) == 4)
		alpha = json_array_get_double_element(old, 3);

	color = json_array_new();
	json_array_add_double_element(color, (gdouble)((rgb >> 16) & 0xFF) / 255.0);
	json_array_add_double_element(color, (gdouble)((rgb >> 8) & 0xFF) / 255.0);
	json_array_add_double_element(color, (gdouble)(rgb & 0xFF) / 255.0);
	json_array_add_double_element(color, alpha);
	json_object_set_array_member(material, "color", color);
}

/* The cell under a node's location, from its transform. */
static gboolean
node_cell(
	JsonObject *node,
	gint       *x,
	gint       *y
){
	JsonObject *transform;
	JsonArray *location;

	if (!json_object_has_member(node, "transform"))
		return FALSE;
	transform = json_object_get_object_member(node, "transform");
	if (transform == NULL || !json_object_has_member(transform, "location"))
		return FALSE;
	location = json_object_get_array_member(transform, "location");
	if (location == NULL || json_array_get_length(location) != 3)
		return FALSE;
	/* one unit a tile, map x as x and map y as z */
	*x = (gint)json_array_get_double_element(location, 0);
	*y = (gint)json_array_get_double_element(location, 2);
	return TRUE;
}

gchar *
clawt_office_restyle_level_colors(
	const gchar  *rlevel_yaml,
	const gchar  *tmj_json,
	GHashTable   *colors,
	GError      **error
){
	g_autoptr(JsonNode) level = yaml_to_json(rlevel_yaml, error);
	g_autoptr(JsonNode) tmj = NULL;
	JsonArray *nodes;
	Map map;
	guint i;

	g_return_val_if_fail(colors != NULL, NULL);

	if (level == NULL)
		return NULL;
	tmj = json_from_string(tmj_json, error);
	if (tmj == NULL || !read_map(tmj, &map, error))
		return NULL;

	nodes = level_nodes(level);
	for (i = 0; nodes != NULL && i < json_array_get_length(nodes); i++) {
		JsonObject *node = json_array_get_object_element(nodes, i);
		const gchar *name = node != NULL
			? json_object_get_string_member_with_default(node, "name", NULL) : NULL;
		guint gid = 0;
		gpointer rgb;
		gint x = 0;
		gint y = 0;

		if (name == NULL)
			continue;
		if (g_strcmp0(name, "Ground") == 0) {
			/* the ground is whatever the map's corner is: grass, sea, carpet */
			gid = gid_at(map.floor, 0);
		} else if (g_str_has_prefix(name, "Floor-")) {
			/* a room's floor is the floor tile under its middle */
			if (node_cell(node, &x, &y) && x >= 0 && y >= 0 &&
			    x < map.width && y < map.height)
				gid = gid_at(map.floor, y * map.width + x);
		} else if (parse_cell_or_part(name, &x, &y) && x < map.width && y < map.height) {
			/* a wall, a window, a door, a booth's side: whatever the cell is drawn as */
			gid = gid_for_cell(&map, x, y);
		}
		if (gid == 0 ||
		    !g_hash_table_lookup_extended(colors, GUINT_TO_POINTER(gid), NULL, &rgb))
			continue;
		paint_node(node, GPOINTER_TO_UINT(rgb));
	}

	return json_to_yaml(level, error);
}

/* ── The manifest ────────────────────────────────────────────────── */

gchar *
clawt_office_restyle_manifest(
	const gchar  *manifest_yaml,
	const gchar  *name,
	const gchar  *style,
	JsonArray    *assets,
	GError      **error
){
	g_autoptr(JsonNode) manifest = yaml_to_json(manifest_yaml, error);
	g_autofree gchar *description = NULL;
	JsonObject *root;

	if (manifest == NULL)
		return NULL;
	if (!JSON_NODE_HOLDS_OBJECT(manifest)) {
		g_set_error_literal(error, CLAWT_ERROR, CLAWT_ERROR_INVALID_ARGUMENT,
		                    "the base manifest is not a mapping");
		return NULL;
	}
	root = json_node_get_object(manifest);

	description = g_strdup_printf("%s, redrawn: %s",
	                              json_object_get_string_member_with_default(root, "name",
	                                                                         "a pack"),
	                              style != NULL ? style : "");
	json_object_set_string_member(root, "name", name);
	json_object_set_string_member(root, "description", description);
	/* never the base's CC0: the new art is the services', on their terms */
	json_object_set_string_member(root, "license",
	                              "LicenseRef-generated: art drawn by PixelLab and Meshy "
	                              "for clawtilla, on their terms (see provenance.yaml); "
	                              "layout from the base pack");
	json_object_set_array_member(root, "assets", json_array_ref(assets));

	return json_to_yaml(manifest, error);
}
