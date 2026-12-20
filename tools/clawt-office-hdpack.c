/*
 * clawt-office-hdpack.c - Assemble a shipped `-hd` office world pack
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * The `-hd` packs in data/office/worlds are a base pack's layout with
 * art drawn by PixelLab (tiles) and Meshy (models).  The drawing is done
 * by hand, by whoever holds the subscriptions, through the services' own
 * tools; this program does the parts that must match the daemon's own
 * restyle exactly, by calling the same functions
 * (src/office/clawt-office-restyle.c):
 *
 *   kinds BASE                   what the base uses, as JSON
 *   cut BASE OUT SIZE            each kind's base tile, OUT/<gid>.png
 *   assemble BASE WORK OUT NAME  the pack, from WORK/tiles/<gid>.png,
 *                                WORK/models/<slug>.glb and
 *                                WORK/provenance.yaml
 *   body FRAMES OUT PALETTE      a default body (data/office/characters/),
 *                                from FRAMES/south.png and
 *                                FRAMES/walk/<direction>/frame_*.png
 *
 * `assemble` refuses to leave a pack that does not load with every
 * checksum holding, the same check a pack synced from another fleet has
 * to pass.  See docs/office-world-packs.org, "The hd packs".
 */

#include "clawtilla.h"

#include <yaml-glib.h>
#include <glib/gstdio.h>
#ifdef CLAWT_HAVE_POPPLER
#include <cairo.h>
#endif
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define HD_LICENSE "CC-BY-4.0"

/* ── Reading a pack ──────────────────────────────────────────────── */

typedef struct {
	gchar     *dir;
	gchar     *manifest;
	gchar     *tmj;
	gchar     *rlevel;
	gchar     *tiles_path;
	guint      tile;
	guint      columns;
	JsonArray *kinds;
} Base;

static void
base_free(
	Base *base
){
	if (base == NULL)
		return;
	g_free(base->dir);
	g_free(base->manifest);
	g_free(base->tmj);
	g_free(base->rlevel);
	g_free(base->tiles_path);
	if (base->kinds != NULL)
		json_array_unref(base->kinds);
	g_free(base);
}

G_DEFINE_AUTOPTR_CLEANUP_FUNC(Base, base_free)

static gchar *
read_in(
	const gchar  *dir,
	const gchar  *name,
	GError      **error
){
	g_autofree gchar *path = g_build_filename(dir, name, NULL);
	gchar *text = NULL;

	if (!g_file_get_contents(path, &text, NULL, error))
		return NULL;
	return text;
}

/* The base pack, read the way the daemon's restyle reads it. */
static Base *
base_load(
	const gchar  *dir,
	GError      **error
){
	g_autoptr(Base) base = g_new0(Base, 1);
	g_autoptr(JsonNode) tmj = NULL;
	JsonArray *tilesets;
	JsonObject *tileset;

	base->dir = g_strdup(dir);
	base->manifest = read_in(dir, "office.yaml", error);
	if (base->manifest == NULL)
		return NULL;
	base->tmj = read_in(dir, "map.tmj", error);
	if (base->tmj == NULL)
		return NULL;
	base->rlevel = read_in(dir, "office.rlevel", NULL);

	tmj = json_from_string(base->tmj, error);
	if (tmj == NULL)
		return NULL;
	tilesets = JSON_NODE_HOLDS_OBJECT(tmj) &&
	           json_object_has_member(json_node_get_object(tmj), "tilesets")
		? json_object_get_array_member(json_node_get_object(tmj), "tilesets") : NULL;
	tileset = tilesets != NULL && json_array_get_length(tilesets) == 1
		? json_array_get_object_element(tilesets, 0) : NULL;
	if (tileset == NULL || !json_object_has_member(tileset, "image")) {
		g_set_error_literal(error, CLAWT_ERROR, CLAWT_ERROR_INVALID_ARGUMENT,
		                    "the map needs one embedded tileset");
		return NULL;
	}
	base->tiles_path = g_strdup(json_object_get_string_member(tileset, "image"));
	base->tile = (guint)json_object_get_int_member_with_default(tileset, "tilewidth", 32);
	base->columns = (guint)json_object_get_int_member_with_default(tileset, "columns", 8);

	base->kinds = clawt_office_restyle_kinds(base->manifest, base->tmj, base->rlevel,
	                                         error);
	if (base->kinds == NULL)
		return NULL;
	return g_steal_pointer(&base);
}

static GBytes *
file_bytes(
	const gchar  *path,
	GError      **error
){
	gchar *data = NULL;
	gsize length = 0;

	if (!g_file_get_contents(path, &data, &length, error))
		return NULL;
	return g_bytes_new_take(data, length);
}

/* `coffee machine` -> `coffee-machine`, as the daemon names a model. */
static gchar *
slug(
	const gchar *name
){
	gchar *out = g_ascii_strdown(name != NULL ? name : "thing", -1);
	gchar *p;

	for (p = out; *p != '\0'; p++)
		if (!g_ascii_isalnum(*p))
			*p = '-';
	return out;
}

static gboolean
write_in(
	const gchar   *dir,
	const gchar   *relative,
	gconstpointer  data,
	gsize          length,
	GError       **error
){
	g_autofree gchar *path = g_build_filename(dir, relative, NULL);
	g_autofree gchar *parent = g_path_get_dirname(path);

	if (g_mkdir_with_parents(parent, 0755) != 0) {
		g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_FAILED, "cannot make %s", parent);
		return FALSE;
	}
	return g_file_set_contents(path, data, (gssize)length, error);
}

/* ── kinds, cut ──────────────────────────────────────────────────── */

static gint
cmd_kinds(
	Base *base
){
	g_autoptr(JsonNode) node = json_node_new(JSON_NODE_ARRAY);
	g_autofree gchar *text = NULL;

	json_node_set_array(node, base->kinds);
	text = json_to_string(node, TRUE);
	g_print("%s\n", text);
	return 0;
}

static gint
cmd_cut(
	Base        *base,
	const gchar *out,
	guint        size
){
	g_autofree gchar *path = g_build_filename(base->dir, base->tiles_path, NULL);
	g_autoptr(GError) error = NULL;
	g_autoptr(GBytes) sheet = file_bytes(path, &error);
	guint i;

	if (sheet == NULL) {
		g_printerr("cut: %s\n", error->message);
		return 1;
	}
	for (i = 0; i < json_array_get_length(base->kinds); i++) {
		JsonObject *kind = json_array_get_object_element(base->kinds, i);
		guint gid = (guint)json_object_get_int_member(kind, "gid");
		g_autofree gchar *name = g_strdup_printf("%u.png", gid);
		g_autoptr(GBytes) cell = clawt_office_restyle_cut(sheet, base->tile,
		                                                  base->columns, gid, size,
		                                                  &error);

		if (cell == NULL ||
		    !write_in(out, name, g_bytes_get_data(cell, NULL), g_bytes_get_size(cell),
		              &error)) {
			g_printerr("cut: gid %u: %s\n", gid, error->message);
			return 1;
		}
	}
	return 0;
}

/* ── assemble ────────────────────────────────────────────────────── */

static void
add_asset(
	JsonArray   *assets,
	const gchar *dir,
	const gchar *relative,
	const gchar *source,
	const gchar *license
){
	g_autofree gchar *path = g_build_filename(dir, relative, NULL);
	g_autofree gchar *data = NULL;
	g_autofree gchar *sum = NULL;
	gsize length = 0;
	JsonObject *asset;

	if (!g_file_get_contents(path, &data, &length, NULL))
		return;
	sum = g_compute_checksum_for_data(G_CHECKSUM_SHA256, (const guchar *)data, length);
	asset = json_object_new();
	json_object_set_string_member(asset, "path", relative);
	json_object_set_string_member(asset, "sha256", sum);
	json_object_set_string_member(asset, "source", source);
	if (license != NULL)
		json_object_set_string_member(asset, "license", license);
	json_array_add_object_element(assets, asset);
}

/*
 * The manifest the daemon's restyle writes, with this pack's own name,
 * description and licence put back over its generic ones: a shipped pack
 * says what it is, and its art is CC-BY-4.0 with provenance.yaml naming
 * each job and the service's terms.
 */
static gchar *
hd_manifest(
	Base         *base,
	const gchar  *name,
	const gchar  *description,
	JsonArray    *assets,
	GError      **error
){
	g_autofree gchar *made = clawt_office_restyle_manifest(base->manifest, name,
	                                                       description, assets, error);
	g_autoptr(YamlParser) parser = yaml_parser_new();
	g_autoptr(YamlGenerator) generator = yaml_generator_new();
	g_autoptr(JsonNode) json = NULL;
	g_autoptr(YamlNode) root = NULL;
	g_autofree gchar *body = NULL;
	JsonObject *object;

	if (made == NULL || !yaml_parser_load_from_data(parser, made, -1, error))
		return NULL;
	json = yaml_parser_get_root(parser) != NULL
		? yaml_node_to_json_node_full(yaml_parser_get_root(parser), error)
		: NULL;
	if (json == NULL || !JSON_NODE_HOLDS_OBJECT(json) ||
	    (object = json_node_get_object(json)) == NULL) {
		if (error != NULL && *error == NULL)
			g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_INVALID_DATA,
			                    "the assembled manifest is not a mapping");
		return NULL;
	}
	json_object_set_string_member(object, "description", description);
	json_object_set_string_member(object, "license", HD_LICENSE);

	root = yaml_node_from_json_node(json);
	yaml_generator_set_root(generator, root);
	body = yaml_generator_to_data(generator, NULL, error);
	if (body == NULL)
		return NULL;
	return g_strconcat("# ", name, " - assembled by tools/clawt-office-hdpack.c "
	                   "(`make office-hdpack`).\n"
	                   "# Tiles drawn by PixelLab and models made by Meshy, CC-BY-4.0;\n"
	                   "# provenance.yaml names every job, prompt and the service's "
	                   "terms.\n", body, NULL);
}

static gint
cmd_assemble(
	Base        *base,
	const gchar *work,
	const gchar *out,
	const gchar *name,
	const gchar *description
){
	g_autoptr(GHashTable) drawn = g_hash_table_new_full(g_direct_hash, g_direct_equal,
	                                                    NULL,
	                                                    (GDestroyNotify)g_bytes_unref);
	g_autoptr(JsonObject) models = json_object_new();
	g_autoptr(JsonArray) assets = json_array_new();
	g_autoptr(GError) error = NULL;
	g_autoptr(ClawtOfficeWorld) made = NULL;
	g_autofree gchar *sheet_path = g_build_filename(base->dir, base->tiles_path, NULL);
	g_autofree gchar *prov_path = g_build_filename(work, "provenance.yaml", NULL);
	g_autoptr(GBytes) base_png = NULL;
	g_autoptr(GBytes) sheet = NULL;
	g_autoptr(GBytes) provenance = NULL;
	g_autofree gchar *level = NULL;
	g_autofree gchar *manifest = NULL;
	GList *members;
	GList *l;
	guint i;

	/* what was drawn and made, by kind */
	for (i = 0; i < json_array_get_length(base->kinds); i++) {
		JsonObject *kind = json_array_get_object_element(base->kinds, i);
		guint gid = (guint)json_object_get_int_member(kind, "gid");
		g_autofree gchar *file = slug(json_object_get_string_member(kind, "name"));
		g_autofree gchar *tile = g_strdup_printf("%s/tiles/%u.png", work, gid);
		g_autofree gchar *model = g_strdup_printf("%s/models/%s.glb", work, file);
		GBytes *art = file_bytes(tile, NULL);

		if (art != NULL)
			g_hash_table_insert(drawn, GUINT_TO_POINTER(gid), art);
		else
			g_printerr("assemble: %s (gid %u) keeps the base tile\n",
			           json_object_get_string_member(kind, "name"), gid);

		if (json_object_get_boolean_member_with_default(kind, "model", FALSE) &&
		    g_file_test(model, G_FILE_TEST_IS_REGULAR)) {
			g_autofree gchar *key = g_strdup_printf("%u", gid);
			g_autofree gchar *relative = g_strdup_printf("models/%s.glb", file);
			g_autoptr(GBytes) glb = file_bytes(model, &error);

			JsonObject *spec;
			JsonArray *size;
			gdouble w = 0.0;
			gdouble h = 0.0;
			gdouble d = 0.0;

			if (glb == NULL ||
			    !write_in(out, relative, g_bytes_get_data(glb, NULL),
			              g_bytes_get_size(glb), &error) ||
			    !clawt_office_restyle_model_size(glb, &w, &h, &d, &error))
				goto failed;
			/* with its size, so each node fits it to the cell it stands in */
			spec = json_object_new();
			json_object_set_string_member(spec, "asset", relative);
			size = json_array_new();
			json_array_add_double_element(size, w);
			json_array_add_double_element(size, h);
			json_array_add_double_element(size, d);
			json_object_set_array_member(spec, "size", size);
			json_object_set_object_member(models, key, spec);
		}
	}

	/* the sheet: each drawing in its own slot, so map.tmj is the base's */
	base_png = file_bytes(sheet_path, &error);
	if (base_png == NULL)
		goto failed;
	sheet = clawt_office_restyle_tiles(base_png, base->tile, base->columns, drawn,
	                                   &error);
	if (sheet == NULL ||
	    !write_in(out, base->tiles_path, g_bytes_get_data(sheet, NULL),
	              g_bytes_get_size(sheet), &error) ||
	    !write_in(out, "map.tmj", base->tmj, strlen(base->tmj), &error))
		goto failed;

	/*
	 * The level: each furniture node of a modelled kind becomes its
	 * model, and the building keeps its primitives in the new tiles'
	 * colours -- the daemon's restyle does exactly the same.
	 */
	if (base->rlevel != NULL) {
		g_autoptr(GHashTable) colors = g_hash_table_new(g_direct_hash, g_direct_equal);
		g_autofree gchar *modelled = clawt_office_restyle_level(base->rlevel, base->tmj,
		                                                        models, &error);
		GHashTableIter iter;
		gpointer key;
		gpointer value;

		g_hash_table_iter_init(&iter, drawn);
		while (g_hash_table_iter_next(&iter, &key, &value)) {
			guint32 rgb = 0;

			if (clawt_office_restyle_tile_color(value, &rgb, NULL))
				g_hash_table_insert(colors, key, GUINT_TO_POINTER(rgb));
		}
		if (modelled != NULL)
			level = clawt_office_restyle_level_colors(modelled, base->tmj, colors,
			                                          &error);
		if (level == NULL ||
		    !write_in(out, "office.rlevel", level, strlen(level), &error))
			goto failed;
	}

	provenance = file_bytes(prov_path, &error);
	if (provenance == NULL ||
	    !write_in(out, "provenance.yaml", g_bytes_get_data(provenance, NULL),
	              g_bytes_get_size(provenance), &error))
		goto failed;

	add_asset(assets, out, base->tiles_path,
	          "PixelLab (create_image_pixflux), each tile from the base pack's; "
	          "jobs and prompts in provenance.yaml", HD_LICENSE);
	add_asset(assets, out, "map.tmj", "the base pack (tools/clawt-office-genworld.c)",
	          "CC0-1.0");
	if (level != NULL)
		add_asset(assets, out, "office.rlevel",
		          "the base pack's level with Meshy models and its building in the new tiles' colours, by "
		          "clawt_office_restyle_level() and _level_colors()", HD_LICENSE);
	members = json_object_get_members(models);
	for (l = members; l != NULL; l = l->next)
		add_asset(assets, out,
		          json_object_get_string_member(json_object_get_object_member(models,
		                                                                      l->data),
		                                        "asset"),
		          "Meshy (text-to-3d, meshy-6-lite); job and prompt in "
		          "provenance.yaml", HD_LICENSE);
	g_list_free(members);
	add_asset(assets, out, "provenance.yaml", "tools/clawt-office-hdpack.c", "CC0-1.0");

	manifest = hd_manifest(base, name, description, assets, &error);
	if (manifest == NULL ||
	    !write_in(out, "office.yaml", manifest, strlen(manifest), &error))
		goto failed;

	made = clawt_office_world_load(out, &error);
	if (made == NULL || !clawt_office_world_verify_assets(made, &error))
		goto failed;
	g_print("%s: %u tiles, %u models\n", name, g_hash_table_size(drawn),
	        json_object_get_size(models));
	return 0;

failed:
	g_printerr("assemble: %s\n", error != NULL ? error->message : "failed");
	return 1;
}


/* ── body ────────────────────────────────────────────────────────── */

/* A directory's frame_*.png, in order, as PNG bytes. */
static GPtrArray *
frames_in(
	const gchar *dir
){
	GPtrArray *frames = g_ptr_array_new_with_free_func((GDestroyNotify)g_bytes_unref);
	g_autoptr(GPtrArray) names = g_ptr_array_new_with_free_func(g_free);
	g_autoptr(GDir) d = g_dir_open(dir, 0, NULL);
	const gchar *name;
	guint i;

	while (d != NULL && (name = g_dir_read_name(d)) != NULL)
		if (g_str_has_prefix(name, "frame_") && g_str_has_suffix(name, ".png"))
			g_ptr_array_add(names, g_strdup(name));
	/* frame_000 .. frame_NNN: zero-padded, so the names sort as numbers */
	g_ptr_array_sort_values(names, (GCompareFunc)g_strcmp0);
	for (i = 0; i < names->len; i++) {
		g_autofree gchar *path = g_build_filename(dir, g_ptr_array_index(names, i), NULL);
		GBytes *png = file_bytes(path, NULL);

		if (png != NULL)
			g_ptr_array_add(frames, png);
	}
	return frames;
}

/*
 * Where the head is on a front view: the body is drawn with a big round
 * blank grey head, so from the top its grey skin widens to the equator
 * and then narrows (only grey counts: a hood drawn round the head is
 * outline, not head).  The head is the circle as wide as that row, one
 * radius below the top -- where a renderer puts the agent's own face.
 * The neck is no landmark: a suit collar or dungaree straps run straight
 * into the shoulders and two of the eight bodies have none.
 */
static gboolean
find_head(
	GBytes  *front_png,
	gdouble *hx,
	gdouble *hy,
	gdouble *hr
){
#ifdef CLAWT_HAVE_POPPLER
	g_autofree gchar *tmp = NULL;
	cairo_surface_t *s;
	const guchar *data;
	gint stride;
	gint w;
	gint h;
	gint x;
	gint y;
	gint top = -1;
	gint widest = 0;
	gint widest_left = 0;
	gint neck = -1;
	gint fd;

	/* cairo reads a PNG from a file; the front view goes through one */
	fd = g_file_open_tmp("clawt-body-XXXXXX.png", &tmp, NULL);
	if (fd < 0)
		return FALSE;
	close(fd);
	if (!g_file_set_contents(tmp, g_bytes_get_data(front_png, NULL),
	                         (gssize)g_bytes_get_size(front_png), NULL)) {
		g_unlink(tmp);
		return FALSE;
	}
	s = cairo_image_surface_create_from_png(tmp);
	g_unlink(tmp);
	if (cairo_surface_status(s) != CAIRO_STATUS_SUCCESS) {
		cairo_surface_destroy(s);
		return FALSE;
	}
	cairo_surface_flush(s);
	data = cairo_image_surface_get_data(s);
	stride = cairo_image_surface_get_stride(s);
	w = cairo_image_surface_get_width(s);
	h = cairo_image_surface_get_height(s);

	for (y = 0; y < h; y++) {
		gint left = -1;
		gint right = -1;

		for (x = 0; x < w; x++) {
			guint32 px = *(const guint32 *)(data + y * stride + x * 4);

			guint r = (px >> 16) & 0xFF;
			guint g = (px >> 8) & 0xFF;
			guint b = px & 0xFF;
			guint hi = MAX(r, MAX(g, b));
			guint lo = MIN(r, MIN(g, b));

			/* the head's blank skin: opaque, light and grey */
			if ((px >> 24) == 0xFF && hi >= 90 && hi - lo <= 40) {
				if (left < 0)
					left = x;
				right = x;
			}
		}
		if (left < 0) {
			if (top >= 0)
				break;
			continue;
		}
		if (top < 0)
			top = y;
		if (right - left + 1 > widest) {
			widest = right - left + 1;
			widest_left = left;
		} else if (right - left + 1 < widest - 1) {
			/* past the head's equator: it is narrowing towards the neck */
			neck = y;
			break;
		}
	}
	cairo_surface_destroy(s);
	if (top < 0 || widest == 0 || neck < 0)
		return FALSE;

	/* a round head: as tall as it is wide, its middle one radius down */
	*hx = widest_left + widest / 2.0;
	*hy = top + widest / 2.0;
	/* a little inside the outline, so the face sits on the head, not over it */
	*hr = widest / 2.0 * 0.9;
	return TRUE;
#else
	(void)front_png;
	(void)hx;
	(void)hy;
	(void)hr;
	return FALSE;
#endif
}

static gint
cmd_body(
	const gchar *frames_dir,
	const gchar *out,
	const gchar *palette
){
	static const gchar *const walks[] = { "south", "north", "west", "east", NULL };
	g_autoptr(GPtrArray) rows = g_ptr_array_new_with_free_func(
		(GDestroyNotify)g_ptr_array_unref);
	g_autoptr(GError) error = NULL;
	g_autoptr(JsonObject) animations = NULL;
	g_autoptr(GBytes) sheet = NULL;
	g_autoptr(GBytes) front = NULL;
	g_autoptr(GString) yaml = g_string_new(NULL);
	g_autofree gchar *front_path = g_build_filename(frames_dir, "south.png", NULL);
	g_autofree gchar *mesh_src = g_build_filename(frames_dir, "model.glb", NULL);
	g_autofree gchar *prov_src = g_build_filename(frames_dir, "provenance.yaml", NULL);
	g_autofree gchar *sheet_sum = NULL;
	g_autofree gchar *mesh_sum = NULL;
	g_autoptr(GBytes) mesh = NULL;
	g_autoptr(GBytes) provenance = NULL;
	GList *members;
	GList *l;
	guint frame_w = 0;
	guint frame_h = 0;
	gdouble hx = 0.0;
	gdouble hy = 0.0;
	gdouble hr = 0.0;
	guint i;

	/* idle (the front view), then walk_down, walk_up, walk_left, walk_right */
	front = file_bytes(front_path, &error);
	if (front == NULL) {
		g_printerr("body: %s\n", error->message);
		return 1;
	}
	{
		GPtrArray *idle = g_ptr_array_new_with_free_func((GDestroyNotify)g_bytes_unref);

		g_ptr_array_add(idle, g_bytes_ref(front));
		g_ptr_array_add(rows, idle);
	}
	for (i = 0; walks[i] != NULL; i++) {
		g_autofree gchar *dir = g_build_filename(frames_dir, "walk", walks[i], NULL);

		g_ptr_array_add(rows, frames_in(dir));
	}

	sheet = clawt_office_sheet_compose(rows, &frame_w, &frame_h, &error);
	if (sheet == NULL) {
		g_printerr("body: %s\n", error->message);
		return 1;
	}
	animations = clawt_office_sheet_walk_layout(rows, 10);
	if (!find_head(front, &hx, &hy, &hr)) {
		g_printerr("body: no head found on %s\n", front_path);
		return 1;
	}
	/* the front view is centred in a cell the size of the largest frame */
	{
		guint fw = 0;
		guint fh = 0;
		g_autofree gchar *tmp = NULL;
		gint fd = g_file_open_tmp("clawt-front-XXXXXX.png", &tmp, NULL);

		if (fd >= 0) {
			close(fd);
			if (g_file_set_contents(tmp, g_bytes_get_data(front, NULL),
			                        (gssize)g_bytes_get_size(front), NULL) &&
			    clawt_office_png_size(tmp, &fw, &fh)) {
				hx += (frame_w - fw) / 2.0;
				hy += (frame_h - fh) / 2.0;
			}
			g_unlink(tmp);
		}
	}

	if (!write_in(out, "sheet.png", g_bytes_get_data(sheet, NULL), g_bytes_get_size(sheet),
	              &error))
		goto failed;
	sheet_sum = g_compute_checksum_for_bytes(G_CHECKSUM_SHA256, sheet);
	mesh = file_bytes(mesh_src, NULL);
	if (mesh != NULL) {
		if (!write_in(out, "model.glb", g_bytes_get_data(mesh, NULL),
		              g_bytes_get_size(mesh), &error))
			goto failed;
		mesh_sum = g_compute_checksum_for_bytes(G_CHECKSUM_SHA256, mesh);
	}
	provenance = file_bytes(prov_src, NULL);
	if (provenance != NULL &&
	    !write_in(out, "provenance.yaml", g_bytes_get_data(provenance, NULL),
	              g_bytes_get_size(provenance), &error))
		goto failed;

	g_string_append_printf(yaml,
		"# A default body clawtilla ships: worn, with the agent's own face on\n"
		"# the head, by an agent with no character of its own.  Assembled by\n"
		"# tools/clawt-office-hdpack.c; provenance.yaml says what made it.\n"
		"license: CC-BY-4.0\n"
		"sheet: sheet.png\n"
		"frame: [%u, %u]\n"
		"palette: \"%s\"\n"
		"head: [%.1f, %.1f, %.1f]\n",
		frame_w, frame_h, palette, hx, hy, hr);
	if (mesh != NULL)
		g_string_append(yaml, "mesh: model.glb\n");
	g_string_append(yaml, "animations:\n");
	members = json_object_get_members(animations);
	for (l = members; l != NULL; l = l->next) {
		JsonObject *a = json_object_get_object_member(animations, l->data);

		g_string_append_printf(yaml, "  %s: { row: %" G_GINT64_FORMAT ", frames: %"
		                       G_GINT64_FORMAT ", fps: %g }\n",
		                       (const gchar *)l->data,
		                       json_object_get_int_member(a, "row"),
		                       json_object_get_int_member(a, "frames"),
		                       json_object_get_double_member_with_default(a, "fps", 0.0));
	}
	g_list_free(members);
	g_string_append_printf(yaml, "assets:\n  - { path: sheet.png, sha256: %s }\n", sheet_sum);
	if (mesh_sum != NULL)
		g_string_append_printf(yaml, "  - { path: model.glb, sha256: %s }\n", mesh_sum);
	if (!write_in(out, "character.yaml", yaml->str, yaml->len, &error))
		goto failed;

	/* it must load as a character, whole, or the daemon would skip it */
	{
		g_autoptr(ClawtOfficeCharacter) c = clawt_office_character_load(out, &error);

		if (c == NULL)
			goto failed;
		if (!clawt_office_character_is_whole(c) || !c->has_head || c->palette == NULL) {
			g_printerr("body: %s is not a whole body\n", out);
			return 1;
		}
	}
	g_print("%s: %ux%u frames, head at (%.1f, %.1f) r %.1f%s\n", out, frame_w, frame_h,
	        hx, hy, hr, mesh != NULL ? ", with a model" : "");
	return 0;

failed:
	g_printerr("body: %s\n", error != NULL ? error->message : "failed");
	return 1;
}

/* ── main ────────────────────────────────────────────────────────── */

static gboolean opt_license = FALSE;

static GOptionEntry entries[] = {
	{ "license", 0, 0, G_OPTION_ARG_NONE, &opt_license,
	  "Print the licence and exit", NULL },
	{ NULL }
};

gint
main(
	gint   argc,
	gchar *argv[]
){
	g_autoptr(GOptionContext) context = NULL;
	g_autoptr(GError) error = NULL;
	g_autoptr(Base) base = NULL;

	context = g_option_context_new("kinds|cut|assemble BASE ...");
	g_option_context_add_main_entries(context, entries, NULL);
	g_option_context_set_description(context,
		"Commands:\n"
		"  kinds BASE                          the tile kinds BASE uses, as JSON\n"
		"  cut BASE OUT SIZE                   each kind's base tile as OUT/<gid>.png\n"
		"  assemble BASE WORK OUT NAME DESC    the pack, from WORK/tiles/<gid>.png,\n"
		"                                      WORK/models/<slug>.glb and\n"
		"                                      WORK/provenance.yaml\n"
		"  body FRAMES OUT PALETTE             a default body from FRAMES/south.png,\n"
		"                                      FRAMES/walk/<dir>/frame_*.png and,\n"
		"                                      when there, FRAMES/model.glb\n"
		"\nExamples:\n"
		"  clawt-office-hdpack kinds data/office/worlds/modern-office\n"
		"  clawt-office-hdpack cut data/office/worlds/cozy-town /tmp/init 32\n"
		"  clawt-office-hdpack assemble data/office/worlds/modern-office work \\\n"
		"      data/office/worlds/modern-office-hd 'Modern Office HD' 'Neon glass'\n"
		"  clawt-office-hdpack body frames/red data/office/characters/default-1 '#e63946'\n");
	if (!g_option_context_parse(context, &argc, &argv, &error)) {
		g_printerr("%s\n", error->message);
		return 2;
	}
	if (opt_license) {
		g_print("clawt-office-hdpack is part of clawtilla, licensed under the GNU "
		        "Affero General Public License v3.0 or later.\n");
		return 0;
	}
	if (argc < 3) {
		g_printerr("%s", g_option_context_get_help(context, TRUE, NULL));
		return 2;
	}

	if (g_strcmp0(argv[1], "body") == 0 && argc == 5)
		return cmd_body(argv[2], argv[3], argv[4]);

	base = base_load(argv[2], &error);
	if (base == NULL) {
		g_printerr("%s: %s\n", argv[2], error->message);
		return 1;
	}

	if (g_strcmp0(argv[1], "kinds") == 0)
		return cmd_kinds(base);
	if (g_strcmp0(argv[1], "cut") == 0 && argc == 5)
		return cmd_cut(base, argv[3], (guint)g_ascii_strtoull(argv[4], NULL, 10));
	if (g_strcmp0(argv[1], "assemble") == 0 && argc == 7)
		return cmd_assemble(base, argv[3], argv[4], argv[5], argv[6]);

	g_printerr("%s", g_option_context_get_help(context, TRUE, NULL));
	return 2;
}
