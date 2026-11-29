/*
 * test-office-body.c - The default bodies and which one an agent wears
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * An agent with no character of its own is drawn in one of the default
 * bodies clawtilla ships, the one nearest its colour, with its face on the
 * head.  The pick is libclawt's so the drawn office and the web canvas
 * dress the same agent the same way; these tests hold the rule, the
 * character fields a body adds (palette, head) and the shipped bodies.
 */

#include "clawtilla.h"
#include "clawt-test-util.h"

#include <glib/gstdio.h>
#include <string.h>

/* A body list as office.characters lists it under `bodies`. */
static JsonArray *
bodies_of(const gchar *const *pairs)
{
	JsonArray *list = json_array_new();
	guint i;

	for (i = 0; pairs[i] != NULL && pairs[i + 1] != NULL; i += 2) {
		JsonObject *b = json_object_new();

		json_object_set_string_member(b, "agent", pairs[i]);
		json_object_set_string_member(b, "palette", pairs[i + 1]);
		json_array_add_object_element(list, b);
	}
	return list;
}

static void
test_distance(void)
{
	/* the same colour is nothing apart; a bad one is -1, not 0 */
	g_assert_cmpfloat(clawt_office_body_distance("#3a5bf0", "#3a5bf0"), ==, 0.0);
	g_assert_cmpfloat(clawt_office_body_distance("#3a5bf0", "3a5bf0"), <, 0.0);
	g_assert_cmpfloat(clawt_office_body_distance("#3a5bf0", "#3a5bfz"), <, 0.0);
	g_assert_cmpfloat(clawt_office_body_distance(NULL, "#000000"), <, 0.0);
	/* symmetric */
	g_assert_cmpfloat(clawt_office_body_distance("#e63946", "#00b4d8"), ==,
	                  clawt_office_body_distance("#00b4d8", "#e63946"));
	/* a navy is nearer a royal blue than a black, as an eye sees it */
	g_assert_cmpfloat(clawt_office_body_distance("#1f2a6e", "#3a5bf0"), <,
	                  clawt_office_body_distance("#1f2a6e", "#000000") * 1.5);
}

static void
test_pick(void)
{
	static const gchar *const pairs[] = {
		"default-1", "#e63946", "default-4", "#2dc653", "default-6", "#3a5bf0",
		"default-8", "#ff4fa3", NULL
	};
	g_autoptr(JsonArray) bodies = bodies_of(pairs);
	g_autoptr(JsonArray) empty = json_array_new();
	g_autoptr(JsonArray) unusable = json_array_new();
	JsonObject *no_palette = json_object_new();

	/* the nearest outfit */
	g_assert_cmpstr(clawt_office_body_pick("#d62828", bodies), ==, "default-1");
	g_assert_cmpstr(clawt_office_body_pick("#38b000", bodies), ==, "default-4");
	g_assert_cmpstr(clawt_office_body_pick("#4361ee", bodies), ==, "default-6");
	g_assert_cmpstr(clawt_office_body_pick("#ff70a6", bodies), ==, "default-8");
	/* every body is its own colour's pick */
	g_assert_cmpstr(clawt_office_body_pick("#2dc653", bodies), ==, "default-4");
	/* no usable colour still dresses them: the first body */
	g_assert_cmpstr(clawt_office_body_pick(NULL, bodies), ==, "default-1");
	g_assert_cmpstr(clawt_office_body_pick("blue", bodies), ==, "default-1");
	/* no bodies, or none with a palette: nothing, and the plain figure */
	g_assert_null(clawt_office_body_pick("#d62828", empty));
	g_assert_null(clawt_office_body_pick("#d62828", NULL));
	json_object_set_string_member(no_palette, "agent", "default-9");
	json_array_add_object_element(unusable, no_palette);
	g_assert_null(clawt_office_body_pick("#d62828", unusable));
}

/* A tie goes to the body listed first, so the answer never hangs on order of hashing. */
static void
test_pick_tie(void)
{
	static const gchar *const pairs[] = {
		"a", "#ff0000", "b", "#ff0000", NULL
	};
	g_autoptr(JsonArray) bodies = bodies_of(pairs);

	g_assert_cmpstr(clawt_office_body_pick("#ee0000", bodies), ==, "a");
}

/* A body's `palette` and `head` load, travel in the JSON, and are checked. */
static void
test_character_fields(void)
{
	g_autofree gchar *dir = g_dir_make_tmp("clawt-body-XXXXXX", NULL);
	g_autofree gchar *yaml = g_build_filename(dir, "character.yaml", NULL);
	g_autoptr(ClawtOfficeCharacter) c = NULL;
	g_autoptr(ClawtOfficeCharacter) copy = NULL;
	g_autoptr(JsonNode) json = NULL;
	g_autoptr(GError) error = NULL;
	JsonObject *o;
	JsonArray *head;

	g_assert_nonnull(dir);
	g_assert_true(g_file_set_contents(yaml,
		"sheet: sheet.png\nframe: [64, 64]\npalette: \"#e63946\"\n"
		"head: [31.0, 14.0, 9.9]\n"
		"animations:\n  idle: { row: 0, frames: 1, fps: 0 }\n", -1, NULL));
	c = clawt_office_character_load(dir, &error);
	g_assert_no_error(error);
	g_assert_cmpstr(c->palette, ==, "#e63946");
	g_assert_true(c->has_head);
	g_assert_cmpfloat_with_epsilon(c->head_x, 31.0, 1e-9);
	g_assert_cmpfloat_with_epsilon(c->head_y, 14.0, 1e-9);
	g_assert_cmpfloat_with_epsilon(c->head_radius, 9.9, 1e-9);

	copy = clawt_office_character_copy(c);
	g_assert_cmpstr(copy->palette, ==, "#e63946");
	g_assert_true(copy->has_head);

	json = clawt_office_character_to_json(c);
	o = json_node_get_object(json);
	g_assert_cmpstr(json_object_get_string_member(o, "palette"), ==, "#e63946");
	head = json_object_get_array_member(o, "head");
	g_assert_cmpuint(json_array_get_length(head), ==, 3);
	g_assert_cmpfloat_with_epsilon(json_array_get_double_element(head, 2), 9.9, 1e-9);

	/* `corners` is a background, never a palette */
	g_clear_pointer(&c, clawt_office_character_free);
	g_assert_true(g_file_set_contents(yaml,
		"sheet: sheet.png\nframe: [64, 64]\npalette: corners\n"
		"animations:\n  idle: { row: 0, frames: 1, fps: 0 }\n", -1, NULL));
	c = clawt_office_character_load(dir, &error);
	g_assert_null(c);
	g_assert_error(error, CLAWT_ERROR, CLAWT_ERROR_CONFIG_INVALID);
	g_clear_error(&error);

	/* an agent's own character has neither, and says nothing of them */
	g_assert_true(g_file_set_contents(yaml,
		"sheet: sheet.png\nframe: [64, 64]\n"
		"animations:\n  idle: { row: 0, frames: 1, fps: 0 }\n", -1, NULL));
	c = clawt_office_character_load(dir, &error);
	g_assert_no_error(error);
	g_assert_null(c->palette);
	g_assert_false(c->has_head);
	g_clear_pointer(&json, json_node_unref);
	json = clawt_office_character_to_json(c);
	g_assert_false(json_object_has_member(json_node_get_object(json), "palette"));
	g_assert_false(json_object_has_member(json_node_get_object(json), "head"));

	clawt_test_remove_tree(dir);
}

/*
 * The bodies clawtilla ships: each whole, with a palette, a head inside
 * its frame, a model and a checksum for each file; the palettes apart
 * enough that each is its own pick.
 */
static void
test_shipped(void)
{
	g_autofree gchar *root = g_build_filename(CLAWT_TEST_FIXTURES, "..", "..", "data",
	                                          "office", "characters", NULL);
	g_autoptr(GDir) dir = g_dir_open(root, 0, NULL);
	g_autoptr(JsonArray) bodies = json_array_new();
	const gchar *name;
	guint n = 0;
	guint i;

	g_assert_nonnull(dir);
	while ((name = g_dir_read_name(dir)) != NULL) {
		g_autofree gchar *one = g_build_filename(root, name, NULL);
		g_autoptr(GError) error = NULL;
		g_autoptr(ClawtOfficeCharacter) c = clawt_office_character_load(one, &error);
		g_autofree gchar *sheet = NULL;
		g_autofree gchar *data = NULL;
		g_autofree gchar *sum = NULL;
		gsize length = 0;
		guint w = 0;
		guint h = 0;
		JsonObject *b;

		g_assert_no_error(error);
		g_assert_true(clawt_office_character_is_whole(c));
		g_assert_nonnull(c->palette);
		g_assert_nonnull(c->mesh);
		g_assert_nonnull(c->sheet_sha256);
		g_assert_nonnull(c->mesh_sha256);
		g_assert_true(c->has_head);
		g_assert_cmpfloat(c->head_radius, >, 4.0);
		g_assert_cmpfloat(c->head_x, >, 0.0);
		g_assert_cmpfloat(c->head_x, <, (gdouble)c->frame_width);
		g_assert_cmpfloat(c->head_y, <, (gdouble)c->frame_height / 2.0);

		/* the sheet is the one its manifest vouches for, and holds every row */
		sheet = g_build_filename(one, c->sheet, NULL);
		g_assert_true(g_file_get_contents(sheet, &data, &length, NULL));
		sum = g_compute_checksum_for_data(G_CHECKSUM_SHA256, (const guchar *)data, length);
		g_assert_cmpstr(sum, ==, c->sheet_sha256);
		g_assert_true(clawt_office_png_size(sheet, &w, &h));
		g_assert_cmpuint(h, >=, c->frame_height * 5);

		b = json_object_new();
		json_object_set_string_member(b, "agent", name);
		json_object_set_string_member(b, "palette", c->palette);
		json_array_add_object_element(bodies, b);
		n++;
	}
	g_assert_cmpuint(n, ==, 8);

	/* each outfit is the pick for its own colour: no two too alike */
	for (i = 0; i < json_array_get_length(bodies); i++) {
		JsonObject *b = json_array_get_object_element(bodies, i);

		g_assert_cmpstr(clawt_office_body_pick(json_object_get_string_member(b, "palette"),
		                                       bodies), ==,
		                json_object_get_string_member(b, "agent"));
	}
}

int
main(int argc, char *argv[])
{
	g_test_init(&argc, &argv, NULL);

	g_test_add_func("/office-body/distance", test_distance);
	g_test_add_func("/office-body/pick", test_pick);
	g_test_add_func("/office-body/pick-tie", test_pick_tie);
	g_test_add_func("/office-body/character-fields", test_character_fields);
	g_test_add_func("/office-body/shipped", test_shipped);

	return g_test_run();
}
