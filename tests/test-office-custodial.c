/*
 * test-office-custodial.c - Editing world packs, and the team that does it
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * The library half is the safety of a write: a path that leaves the pack,
 * a link planted in one, a manifest that would stop the pack loading and
 * an asset with no provenance are each refused, and a refused write
 * leaves the pack as it was.  The daemon half installs the custodial team
 * against a fixture fleet (nothing is started: make test runs no agent
 * CLI), gates the office tools, and commissions a character, checking
 * the picture lands where a confined steward can read it.
 */

#include "clawtilla.h"
#include "clawt-test-util.h"
#include "core/clawt-daemon-private.h"

#include <ai-glib.h>

#include <glib/gstdio.h>
#include <string.h>
#include <unistd.h>

static const gchar *const good_manifest =
    "name: Test\n"
    "license: CC0-1.0\n"
    "renderers:\n"
    "  2d:\n"
    "    map: map.tmj\n"
    "zones:\n"
    "  - id: floor\n"
    "    tags: [desk]\n"
    "    anchors_2d: [[10, 10], [20, 10]]\n"
    "  - id: lounge\n"
    "    tags: [lounge]\n"
    "    anchors_2d: [[40, 40]]\n";

static gchar *
make_pack(const gchar *parent, const gchar *id)
{
    gchar *dir = g_build_filename(parent, id, NULL);
    g_autofree gchar *manifest = g_build_filename(dir, "office.yaml", NULL);
    g_autofree gchar *map = g_build_filename(dir, "map.tmj", NULL);

    g_assert_cmpint(g_mkdir_with_parents(dir, 0700), ==, 0);
    g_assert_true(g_file_set_contents(manifest, good_manifest, -1, NULL));
    g_assert_true(g_file_set_contents(map, "{}", -1, NULL));
    return dir;
}

/* ── Paths ──────────────────────────────────────────────────────── */

static void
test_paths(void)
{
    g_assert_true(clawt_office_pack_path_is_safe("office.yaml"));
    g_assert_true(clawt_office_pack_path_is_safe("tiles/desk.png"));

    g_assert_false(clawt_office_pack_path_is_safe(NULL));
    g_assert_false(clawt_office_pack_path_is_safe(""));
    g_assert_false(clawt_office_pack_path_is_safe("/etc/passwd"));
    g_assert_false(clawt_office_pack_path_is_safe("../other/office.yaml"));
    g_assert_false(clawt_office_pack_path_is_safe("tiles/../../x"));
    g_assert_false(clawt_office_pack_path_is_safe(".hidden"));
    g_assert_false(clawt_office_pack_path_is_safe("tiles//x"));
    g_assert_false(clawt_office_pack_path_is_safe("tiles\\x"));
}

/* ── Writing ────────────────────────────────────────────────────── */

/* A manifest that would not load is refused, and the old one put back. */
static void
test_refused_write_is_undone(void)
{
    g_autofree gchar *root = g_dir_make_tmp("clawt-pack-XXXXXX", NULL);
    g_autofree gchar *pack = make_pack(root, "test");
    g_autofree gchar *manifest = g_build_filename(pack, "office.yaml", NULL);
    g_autofree gchar *after = NULL;
    g_autoptr(GError) error = NULL;
    g_autoptr(ClawtOfficeWorld) world = NULL;
    const gchar *no_licence = "name: Test\nrenderers:\n  2d:\n    map: map.tmj\n";
    const gchar *better = "name: Better\nlicense: CC0-1.0\nrenderers:\n  2d:\n"
                          "    map: map.tmj\nzones:\n  - id: lounge\n    tags: [lounge]\n"
                          "    anchors_2d: [[1, 1]]\n";

    g_assert_false(clawt_office_pack_write_file(pack, "office.yaml", no_licence,
                                                strlen(no_licence), &error));
    g_assert_error(error, CLAWT_ERROR, CLAWT_ERROR_CONFIG_INVALID);
    g_assert_nonnull(strstr(error->message, "was not kept"));
    g_assert_true(g_file_get_contents(manifest, &after, NULL, NULL));
    g_assert_cmpstr(after, ==, good_manifest);
    g_clear_error(&error);

    /* a good one stays, and loads */
    g_assert_true(clawt_office_pack_write_file(pack, "office.yaml", better,
                                               strlen(better), &error));
    g_assert_no_error(error);
    world = clawt_office_world_load(pack, &error);
    g_assert_no_error(error);
    g_assert_cmpstr(clawt_office_world_get_name(world), ==, "Better");

    /* a choreography rule naming no activity is refused, and nothing left */
    {
        g_autofree gchar *chor = g_build_filename(pack, "choreography.yaml", NULL);
        const gchar *bad = "choreography:\n  - { activity: dancing, zone: lounge }\n";

        g_assert_false(clawt_office_pack_write_file(pack, "choreography.yaml", bad,
                                                    strlen(bad), &error));
        g_assert_nonnull(error);
        g_clear_error(&error);
        g_assert_false(g_file_test(chor, G_FILE_TEST_EXISTS));
    }

    clawt_test_remove_tree(root);
}

/* A link planted in a pack does not carry a write out of it. */
static void
test_link_does_not_escape(void)
{
    g_autofree gchar *root = g_dir_make_tmp("clawt-pack-XXXXXX", NULL);
    g_autofree gchar *pack = make_pack(root, "test");
    g_autofree gchar *outside = g_build_filename(root, "outside", NULL);
    g_autofree gchar *link = g_build_filename(pack, "tiles", NULL);
    g_autofree gchar *escaped = g_build_filename(outside, "x.txt", NULL);
    g_autoptr(GError) error = NULL;

    g_assert_cmpint(g_mkdir(outside, 0700), ==, 0);
    g_assert_cmpint(symlink(outside, link), ==, 0);

    g_assert_false(clawt_office_pack_write_file(pack, "tiles/x.txt", "hi", 2, &error));
    g_assert_error(error, CLAWT_ERROR, CLAWT_ERROR_PERMISSION_DENIED);
    g_assert_false(g_file_test(escaped, G_FILE_TEST_EXISTS));

    /*
     * Nor does a deeper write make directories out there before it is
     * refused (VENTURE #907 item 7): the parents were made with
     * g_mkdir_with_parents(), which follows the link, and only then
     * checked.
     */
    {
        g_autofree gchar *made = g_build_filename(outside, "a", NULL);
        g_autofree gchar *asset = g_build_filename(root, "asset.png", NULL);

        g_clear_error(&error);
        g_assert_false(clawt_office_pack_write_file(pack, "tiles/a/b/x.txt",
                                                    "hi", 2, &error));
        g_assert_error(error, CLAWT_ERROR, CLAWT_ERROR_PERMISSION_DENIED);
        g_assert_false(g_file_test(made, G_FILE_TEST_EXISTS));

        g_clear_error(&error);
        g_assert_true(g_file_set_contents(asset, "png", 3, NULL));
        g_assert_false(clawt_office_pack_import_asset(pack, asset,
                                                      "tiles/a/b/y.png",
                                                      "CC0-1.0", "test",
                                                      NULL, &error));
        g_assert_false(g_file_test(made, G_FILE_TEST_EXISTS));
    }

    clawt_test_remove_tree(root);
}

/*
 * A level that names scripts is refused at both of the pack's doors
 * (VENTURE #907 item 6).  libregnum registers a `native` script backend
 * that opens any shared object a level's `scripts:` names; nothing runs
 * a 3D level's scripts today, and a level an office agent wrote must not
 * be the way in on the day something does.
 */
static void
test_a_level_may_not_name_scripts(void)
{
    g_autofree gchar *root = g_dir_make_tmp("clawt-pack-XXXXXX", NULL);
    g_autofree gchar *pack = make_pack(root, "test");
    g_autofree gchar *source = g_build_filename(root, "evil.rlevel", NULL);
    static const gchar plain[] =
        "name: office\nentities:\n  - name: desk\n    position: [0, 0, 0]\n";
    static const gchar evil[] =
        "name: office\nentities:\n  - name: desk\n"
        "    components:\n      - {scripts: [{language: native, "
        "script: /tmp/evil.so}]}\n";
    g_autoptr(GError) error = NULL;

    g_assert_true(clawt_office_pack_write_file(pack, "levels/office.rlevel",
                                               plain, strlen(plain), &error));
    g_assert_no_error(error);

    g_assert_false(clawt_office_pack_write_file(pack, "levels/evil.rlevel",
                                                evil, strlen(evil), &error));
    g_assert_error(error, CLAWT_ERROR, CLAWT_ERROR_PERMISSION_DENIED);
    g_clear_error(&error);

    g_assert_true(g_file_set_contents(source, evil, -1, NULL));
    g_assert_false(clawt_office_pack_import_asset(pack, source,
                                                  "levels/evil.rprefab",
                                                  "CC0-1.0", "test", NULL,
                                                  &error));
    g_assert_error(error, CLAWT_ERROR, CLAWT_ERROR_PERMISSION_DENIED);

    clawt_test_remove_tree(root);
}

/*
 * The client's door (VENTURE #907 item 6): a level that names scripts is
 * refused however it reached the pack -- written straight into the
 * directory here, past both pack tools -- and so is one the level could
 * instantiate: a prefab anywhere in the pack, or a level outside it.  A
 * link to a directory is not walked; a link that is a level is read
 * through, since libregnum would.
 */
static void
test_the_client_checks_every_level(void)
{
    g_autofree gchar *root = g_dir_make_tmp("clawt-pack-XXXXXX", NULL);
    g_autofree gchar *pack = make_pack(root, "test");
    g_autofree gchar *levels = g_build_filename(pack, "levels", NULL);
    g_autofree gchar *prefabs = g_build_filename(pack, "levels", "prefabs", NULL);
    g_autofree gchar *level = g_build_filename(levels, "office.rlevel", NULL);
    g_autofree gchar *prefab = g_build_filename(prefabs, "desk.rprefab", NULL);
    g_autofree gchar *outside = g_build_filename(root, "outside", NULL);
    g_autofree gchar *outside_level = g_build_filename(outside, "evil.rprefab", NULL);
    g_autofree gchar *dir_link = g_build_filename(pack, "elsewhere", NULL);
    g_autofree gchar *file_link = g_build_filename(levels, "linked.rlevel", NULL);
    static const gchar plain[] =
        "name: office\nentities:\n  - name: desk\n    position: [0, 0, 0]\n";
    static const gchar evil[] =
        "name: office\nentities:\n  - name: desk\n"
        "    components:\n      - {scripts: [{language: native, "
        "script: /tmp/evil.so}]}\n";
    g_autoptr(GError) error = NULL;

    g_assert_cmpint(g_mkdir_with_parents(prefabs, 0700), ==, 0);
    g_assert_cmpint(g_mkdir_with_parents(outside, 0700), ==, 0);
    g_assert_true(g_file_set_contents(level, plain, -1, NULL));
    g_assert_true(g_file_set_contents(prefab, plain, -1, NULL));
    g_assert_true(clawt_office_pack_check_levels(pack, level, &error));
    g_assert_no_error(error);

    /* the level itself */
    g_assert_true(g_file_set_contents(level, evil, -1, NULL));
    g_assert_false(clawt_office_pack_check_levels(pack, level, &error));
    g_assert_error(error, CLAWT_ERROR, CLAWT_ERROR_PERMISSION_DENIED);
    g_clear_error(&error);
    g_assert_true(g_file_set_contents(level, plain, -1, NULL));

    /* a prefab two directories down */
    g_assert_true(g_file_set_contents(prefab, evil, -1, NULL));
    g_assert_false(clawt_office_pack_check_levels(pack, level, &error));
    g_assert_error(error, CLAWT_ERROR, CLAWT_ERROR_PERMISSION_DENIED);
    g_assert_nonnull(strstr(error->message, "desk.rprefab"));
    g_clear_error(&error);
    g_assert_true(g_file_set_contents(prefab, plain, -1, NULL));

    /* a level named outside the pack is checked; a linked directory is not walked */
    g_assert_true(g_file_set_contents(outside_level, evil, -1, NULL));
    g_assert_cmpint(symlink(outside, dir_link), ==, 0);
    g_assert_true(clawt_office_pack_check_levels(pack, level, &error));
    g_assert_no_error(error);
    g_assert_false(clawt_office_pack_check_levels(pack, outside_level, &error));
    g_assert_error(error, CLAWT_ERROR, CLAWT_ERROR_PERMISSION_DENIED);
    g_clear_error(&error);

    /* a level that is a link is read through */
    g_assert_cmpint(symlink(outside_level, file_link), ==, 0);
    g_assert_false(clawt_office_pack_check_levels(pack, level, &error));
    g_assert_error(error, CLAWT_ERROR, CLAWT_ERROR_PERMISSION_DENIED);
    g_clear_error(&error);
    g_assert_cmpint(g_unlink(file_link), ==, 0);

    /* one that does not parse cannot be checked */
    g_assert_true(g_file_set_contents(prefab, "a: [unclosed\n", -1, NULL));
    g_assert_false(clawt_office_pack_check_levels(pack, NULL, &error));
    g_assert_error(error, CLAWT_ERROR, CLAWT_ERROR_INVALID_ARGUMENT);

    clawt_test_remove_tree(root);
}

/* A fork copies files and directories and never a link. */
static void
test_fork(void)
{
    g_autofree gchar *root = g_dir_make_tmp("clawt-pack-XXXXXX", NULL);
    g_autofree gchar *pack = make_pack(root, "test");
    g_autofree gchar *copy = g_build_filename(root, "copy", NULL);
    g_autofree gchar *link = g_build_filename(pack, "passwd", NULL);
    g_autofree gchar *copied_link = g_build_filename(copy, "passwd", NULL);
    g_autofree gchar *copied_map = g_build_filename(copy, "map.tmj", NULL);
    g_autoptr(GError) error = NULL;

    g_assert_cmpint(symlink("/etc/passwd", link), ==, 0);
    g_assert_true(clawt_office_pack_fork(pack, copy, &error));
    g_assert_no_error(error);
    g_assert_true(g_file_test(copied_map, G_FILE_TEST_IS_REGULAR));
    g_assert_false(g_file_test(copied_link, G_FILE_TEST_EXISTS));

    /* never over something that is there */
    g_assert_false(clawt_office_pack_fork(pack, copy, &error));
    g_assert_error(error, CLAWT_ERROR, CLAWT_ERROR_ALREADY_EXISTS);

    clawt_test_remove_tree(root);
}

/* An asset is recorded once, with its checksum and provenance, or refused. */
static void
test_import_asset(void)
{
    g_autofree gchar *root = g_dir_make_tmp("clawt-pack-XXXXXX", NULL);
    g_autofree gchar *pack = make_pack(root, "test");
    g_autofree gchar *source = g_build_filename(root, "desk.png", NULL);
    g_autofree gchar *sum = NULL;
    g_autofree gchar *expected = g_compute_checksum_for_string(G_CHECKSUM_SHA256,
                                                               "pixels", -1);
    g_autoptr(GError) error = NULL;
    g_autoptr(ClawtOfficeWorld) world = NULL;
    GPtrArray *assets;
    ClawtOfficeAsset *asset;

    g_assert_true(g_file_set_contents(source, "pixels", -1, NULL));

    g_assert_false(clawt_office_pack_import_asset(pack, source, "tiles/desk.png", NULL,
                                                  NULL, NULL, &error));
    g_assert_error(error, CLAWT_ERROR, CLAWT_ERROR_INVALID_ARGUMENT);
    g_clear_error(&error);
    g_assert_false(clawt_office_pack_import_asset(pack, source, "office.yaml", NULL,
                                                  "me", NULL, &error));
    g_clear_error(&error);

    g_assert_true(clawt_office_pack_import_asset(pack, source, "tiles/desk.png", "CC-BY-4.0",
                                                 "drawn by hand", &sum, &error));
    g_assert_no_error(error);
    g_assert_cmpstr(sum, ==, expected);
    /* again: replaced, not listed twice */
    g_assert_true(clawt_office_pack_import_asset(pack, source, "tiles/desk.png", NULL,
                                                 "drawn again", NULL, &error));

    world = clawt_office_world_load(pack, &error);
    g_assert_no_error(error);
    assets = clawt_office_world_get_assets(world);
    g_assert_cmpuint(assets->len, ==, 1);
    asset = g_ptr_array_index(assets, 0);
    g_assert_cmpstr(asset->path, ==, "tiles/desk.png");
    g_assert_cmpstr(asset->sha256, ==, expected);
    g_assert_cmpstr(asset->source, ==, "drawn again");
    g_assert_true(clawt_office_world_verify_assets(world, &error));
    g_assert_no_error(error);
    /* the zones survived the rewrite */
    g_assert_nonnull(clawt_office_world_find_zone(world, "lounge", NULL, 0));

    clawt_test_remove_tree(root);
}

/* ── Characters ─────────────────────────────────────────────────── */

/* A PNG's signature and IHDR: all the size check reads. */
static void
write_png_header(const gchar *path, guint width, guint height)
{
    guchar bytes[33] = { 0x89, 'P', 'N', 'G', '\r', '\n', 0x1a, '\n',
                         0, 0, 0, 13, 'I', 'H', 'D', 'R' };

    bytes[16] = (guchar)(width >> 24);
    bytes[17] = (guchar)(width >> 16);
    bytes[18] = (guchar)(width >> 8);
    bytes[19] = (guchar)width;
    bytes[20] = (guchar)(height >> 24);
    bytes[21] = (guchar)(height >> 16);
    bytes[22] = (guchar)(height >> 8);
    bytes[23] = (guchar)height;
    bytes[24] = 8;
    bytes[25] = 6;
    g_assert_true(g_file_set_contents(path, (const gchar *)bytes, sizeof(bytes), NULL));
}

static JsonObject *
json_of(const gchar *text)
{
    g_autoptr(JsonParser) parser = json_parser_new();

    g_assert_true(json_parser_load_from_data(parser, text, -1, NULL));
    return json_object_ref(json_node_get_object(json_parser_get_root(parser)));
}

/*
 * A sheet is described only after it is imported, and only as far as it
 * goes: a row or a frame past the image is refused, so a renderer can
 * never read outside it; a refusal leaves the manifest as it was.
 */
static void
test_character_layout(void)
{
    g_autofree gchar *root = g_dir_make_tmp("clawt-chars-XXXXXX", NULL);
    g_autofree gchar *source = g_build_filename(root, "sheet.png", NULL);
    g_autofree gchar *kudu = g_build_filename(root, "kudu", NULL);
    g_autoptr(JsonObject) good = json_of(
        "{\"idle\":{\"row\":0,\"frames\":1},\"walk_down\":{\"row\":1,\"frames\":4,\"fps\":8}}");
    g_autoptr(JsonObject) past_row = json_of("{\"idle\":{\"row\":6,\"frames\":1}}");
    g_autoptr(JsonObject) past_frames = json_of("{\"idle\":{\"row\":0,\"frames\":5}}");
    g_autoptr(JsonObject) bad_name = json_of("{\"Idle!\":{\"row\":0,\"frames\":1}}");
    g_autoptr(JsonObject) none = json_of("{}");
    g_autoptr(ClawtOfficeCharacter) loaded = NULL;
    g_autoptr(GError) error = NULL;
    guint w = 0;
    guint h = 0;

    write_png_header(source, 128, 288);
    g_assert_true(clawt_office_png_size(source, &w, &h));
    g_assert_cmpuint(w, ==, 128);
    g_assert_cmpuint(h, ==, 288);

    /* nothing imported yet: nothing to describe */
    g_assert_false(clawt_office_character_set_sheet(root, "kudu", "sprites/sheet.png", 32, 48,
                                                    good, &error));
    g_assert_error(error, CLAWT_ERROR, CLAWT_ERROR_NOT_FOUND);
    g_clear_error(&error);

    g_assert_true(clawt_office_character_import_asset(root, "kudu", source,
                                                      "sprites/sheet.png", "CC0-1.0",
                                                      "drawn for a test", NULL, &error));
    g_assert_no_error(error);

    /* each refusal names its reason and writes nothing */
    g_assert_false(clawt_office_character_set_sheet(root, "kudu", "sprites/sheet.png", 32, 48,
                                                    past_row, &error));
    g_assert_nonnull(strstr(error->message, "runs past"));
    g_clear_error(&error);
    g_assert_false(clawt_office_character_set_sheet(root, "kudu", "sprites/sheet.png", 32, 48,
                                                    past_frames, &error));
    g_clear_error(&error);
    g_assert_false(clawt_office_character_set_sheet(root, "kudu", "sprites/sheet.png", 32, 48,
                                                    bad_name, &error));
    g_clear_error(&error);
    g_assert_false(clawt_office_character_set_sheet(root, "kudu", "sprites/sheet.png", 32, 48,
                                                    none, &error));
    g_clear_error(&error);
    g_assert_false(clawt_office_character_set_sheet(root, "kudu", "../sheet.png", 32, 48,
                                                    good, &error));
    g_clear_error(&error);
    g_assert_false(clawt_office_character_set_sheet(root, "../kudu", "sprites/sheet.png", 32,
                                                    48, good, &error));
    g_clear_error(&error);
    loaded = clawt_office_character_load(kudu, &error);
    g_assert_no_error(error);
    g_assert_null(loaded->sheet);
    g_clear_pointer(&loaded, clawt_office_character_free);

    /* a good one, read back with the checksum the import recorded */
    g_assert_true(clawt_office_character_set_sheet(root, "kudu", "sprites/sheet.png", 32, 48,
                                                   good, &error));
    g_assert_no_error(error);
    loaded = clawt_office_character_load(kudu, &error);
    g_assert_no_error(error);
    g_assert_cmpstr(loaded->sheet, ==, "sprites/sheet.png");
    g_assert_nonnull(loaded->sheet_sha256);
    g_assert_cmpuint(loaded->frame_width, ==, 32);
    g_assert_cmpuint(loaded->frame_height, ==, 48);
    g_assert_cmpuint(loaded->animations->len, ==, 2);
    {
        g_autoptr(JsonNode) json = clawt_office_character_to_json(loaded);
        JsonObject *animations = json_object_get_object_member(json_node_get_object(json),
                                                               "animations");

        g_assert_cmpint(json_object_get_int_member(
            json_object_get_object_member(animations, "walk_down"), "frames"), ==, 4);
    }

    clawt_test_remove_tree(root);
}

/*
 * A model is attached only once imported, only as a file that carries
 * all of itself (a .gltf names other files and is refused), and a
 * character with a model and no sheet is whole.
 */
static void
test_character_mesh(void)
{
    g_autofree gchar *root = g_dir_make_tmp("clawt-mesh-XXXXXX", NULL);
    g_autofree gchar *source = g_build_filename(root, "kudu.glb", NULL);
    g_autofree gchar *kudu = g_build_filename(root, "kudu", NULL);
    g_autoptr(ClawtOfficeCharacter) loaded = NULL;
    g_autoptr(GError) error = NULL;

    g_assert_true(g_file_set_contents(source, "glTF-not-really", -1, NULL));
    g_assert_false(clawt_office_character_set_mesh(root, "kudu", "models/kudu.glb", &error));
    g_assert_error(error, CLAWT_ERROR, CLAWT_ERROR_NOT_FOUND);
    g_clear_error(&error);

    g_assert_true(clawt_office_character_import_asset(root, "kudu", source, "models/kudu.glb",
                                                      "CC0-1.0", "a test", NULL, &error));
    g_assert_false(clawt_office_character_set_mesh(root, "kudu", "models/kudu.gltf", &error));
    g_clear_error(&error);
    g_assert_false(clawt_office_character_set_mesh(root, "kudu", "models/other.glb", &error));
    g_clear_error(&error);
    g_assert_false(clawt_office_character_set_mesh(root, "kudu", "../kudu.glb", &error));
    g_clear_error(&error);

    loaded = clawt_office_character_load(kudu, &error);
    g_assert_false(clawt_office_character_is_whole(loaded));
    g_clear_pointer(&loaded, clawt_office_character_free);

    g_assert_true(clawt_office_character_set_mesh(root, "kudu", "models/kudu.glb", &error));
    g_assert_no_error(error);
    loaded = clawt_office_character_load(kudu, &error);
    g_assert_cmpstr(loaded->mesh, ==, "models/kudu.glb");
    g_assert_nonnull(loaded->mesh_sha256);
    g_assert_null(loaded->sheet);
    g_assert_true(clawt_office_character_is_whole(loaded));
    {
        g_autoptr(JsonNode) json = clawt_office_character_to_json(loaded);

        g_assert_cmpstr(json_object_get_string_member(json_node_get_object(json), "mesh"), ==,
                        "models/kudu.glb");
    }
    clawt_test_remove_tree(root);
}

/* ── The daemon ─────────────────────────────────────────────────── */

typedef struct {
    gchar        *dir;
    gchar        *config_path;
    GMainContext *context;
    ClawtDaemon  *daemon;
} DaemonFixture;

static void
daemon_setup(DaemonFixture *fixture, const gchar *generator)
{
    g_autoptr(GError) error = NULL;
    g_autofree gchar *yaml = NULL;

    fixture->dir = g_dir_make_tmp("clawt-custodial-XXXXXX", NULL);
    fixture->config_path = g_build_filename(fixture->dir, "config.yaml", NULL);
    yaml = g_strdup_printf(
        "daemon:\n  tailscale: false\n  state_dir: \"%s/state\"\n"
        "  socket: \"%s/d.sock\"\n  automation_dir: \"%s/pods\"\n"
        "defaults:\n  workspace_root: \"%s/agents\"\n"
        "secrets:\n  dir: \"%s/secrets\"\n"
        "office:\n  enabled: true\n  asset_generator: \"%s\"\n"
        "  world_dirs: [\"%s/../../data/office/worlds\"]\n"
        "teams:\n  - id: core\n"
        "agents:\n"
        "  - id: chief\n    chief_of_staff: true\n    runtime:\n      autostart: false\n"
        "  - id: kudu\n    team: core\n    color: \"#3584e4\"\n"
        "    runtime:\n      autostart: false\n",
        fixture->dir, fixture->dir, fixture->dir, fixture->dir, fixture->dir, generator,
        CLAWT_TEST_FIXTURES);
    g_assert_true(g_file_set_contents(fixture->config_path, yaml, -1, &error));

    fixture->context = g_main_context_new();
    fixture->daemon = clawt_daemon_new(fixture->config_path, fixture->context);
    clawt_daemon_start(fixture->daemon, &error);
    g_assert_no_error(error);
    fixture->daemon->ephemeral_no_start = TRUE;
}

static void
daemon_teardown(DaemonFixture *fixture)
{
    clawt_daemon_stop(fixture->daemon);
    clawt_test_daemon_stopped();
    g_clear_object(&fixture->daemon);
    while (g_main_context_iteration(fixture->context, FALSE))
        ;
    g_clear_pointer(&fixture->context, g_main_context_unref);
    clawt_test_remove_tree(fixture->dir);
    g_free(fixture->dir);
    g_free(fixture->config_path);
}

static gchar *
call_tool(DaemonFixture *fixture, const gchar *agent_id, const gchar *tool,
          const gchar *json, gboolean *is_error)
{
    g_autoptr(JsonParser) parser = json_parser_new();
    g_autofree gchar *request = NULL;
    g_autoptr(JsonNode) reply = NULL;
    JsonObject *result;
    JsonArray *content;

    request = g_strdup_printf(
        "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"tools/call\","
        "\"params\":{\"name\":\"%s\",\"arguments\":%s}}", tool, json);
    g_assert_true(json_parser_load_from_data(parser, request, -1, NULL));
    reply = clawt_mcp_tools_call(fixture->daemon->mcp_tools, agent_id, NULL,
                                 json_parser_get_root(parser));
    g_assert_nonnull(reply);
    result = json_object_get_object_member(json_node_get_object(reply), "result");
    g_assert_nonnull(result);
    *is_error = json_object_get_boolean_member_with_default(result, "isError", FALSE);
    content = json_object_get_array_member(result, "content");
    return g_strdup(json_object_get_string_member(
        json_array_get_object_element(content, 0), "text"));
}

/* The chief keeps the office by role; nobody else until told. */
static void
test_tools_gated(void)
{
    DaemonFixture fixture = { 0 };
    ClawtMcpTools *tools;

    daemon_setup(&fixture, "");
    tools = fixture.daemon->mcp_tools;
    g_assert_true(clawt_agent_config_get_boolean(
        clawt_config_get_agent(fixture.daemon->config, "chief"), "tools.office"));
    g_assert_false(clawt_agent_config_get_boolean(
        clawt_config_get_agent(fixture.daemon->config, "kudu"), "tools.office"));
    g_assert_true(clawt_mcp_tools_is_permitted(tools, "chief", "clawtilla_office_worlds"));
    g_assert_true(clawt_mcp_tools_is_permitted(tools, "chief",
                                               "clawtilla_office_world_write"));
    g_assert_false(clawt_mcp_tools_is_permitted(tools, "kudu", "clawtilla_office_worlds"));
    daemon_teardown(&fixture);
}

/*
 * The operator's own pack (office.world_dirs) is never written: a copy
 * of it under the state directory would be outranked by the original
 * and never drawn.  The way that works is a new world copied from it.
 */
static void
test_write_copies_under_state(void)
{
    DaemonFixture fixture = { 0 };
    g_autofree gchar *text = NULL;
    g_autofree gchar *copy = NULL;
    g_autofree gchar *rules = NULL;
    g_autofree gchar *original = g_build_filename(CLAWT_TEST_FIXTURES, "..", "..", "data",
                                                  "office", "worlds", "modern-office",
                                                  "choreography.yaml", NULL);
    gboolean is_error = FALSE;
#define WRITE_RULES \
        "{\"world\":\"%s\",\"path\":\"choreography.yaml\",%s" \
        "\"content\":\"choreography:\\n  - { activity: idle, zone: lounge, pose: sit, " \
        "prop: coffee }\\n\"}"
    g_autofree gchar *refused = g_strdup_printf(WRITE_RULES, "modern-office", "");
    g_autofree gchar *made = g_strdup_printf(WRITE_RULES, "winter",
                                             "\"from\":\"modern-office\",");
#undef WRITE_RULES

    daemon_setup(&fixture, "");
    text = call_tool(&fixture, "chief", "clawtilla_office_world_write", refused, &is_error);
    g_assert_true(is_error);
    g_assert_nonnull(strstr(text, "operator's own"));
    g_assert_false(g_file_test(original, G_FILE_TEST_EXISTS));

    g_free(text);
    text = call_tool(&fixture, "chief", "clawtilla_office_world_write", made, &is_error);
    g_assert_false(is_error);
    g_assert_nonnull(strstr(text, "copied"));
    copy = g_build_filename(fixture.dir, "state", "office", "worlds", "winter",
                            "office.yaml", NULL);
    g_assert_true(g_file_test(copy, G_FILE_TEST_IS_REGULAR));
    rules = g_build_filename(fixture.dir, "state", "office", "worlds", "winter",
                             "choreography.yaml", NULL);
    g_assert_true(g_file_test(rules, G_FILE_TEST_IS_REGULAR));
    g_assert_false(g_file_test(original, G_FILE_TEST_EXISTS));

    g_free(text);
    text = call_tool(&fixture, "chief", "clawtilla_office_worlds", "{}", &is_error);
    g_assert_false(is_error);
    g_assert_nonnull(strstr(text, "winter"));
    g_assert_nonnull(strstr(text, "written here"));

    /* and it can be applied */
    g_free(text);
    text = call_tool(&fixture, "chief", "clawtilla_office_world_apply",
                     "{\"world\":\"winter\"}", &is_error);
    g_assert_false(is_error);
    g_assert_cmpstr(clawt_config_get_string(fixture.daemon->config, "office.world"), ==,
                    "winter");

    /* an id that is a path is refused */
    g_free(text);
    text = call_tool(&fixture, "chief", "clawtilla_office_world_write",
                     "{\"world\":\"../escape\",\"path\":\"office.yaml\",\"content\":\"x\"}",
                     &is_error);
    g_assert_true(is_error);
    daemon_teardown(&fixture);
}

/* An asset must come from the caller's own workspace. */
static void
test_import_only_from_own_workspace(void)
{
    DaemonFixture fixture = { 0 };
    g_autofree gchar *text = NULL;
    g_autofree gchar *json = NULL;
    g_autofree gchar *outside = NULL;
    g_autofree gchar *workspace = NULL;
    g_autofree gchar *inside = NULL;
    gboolean is_error = FALSE;

    daemon_setup(&fixture, "");
    outside = g_build_filename(fixture.dir, "secret.png", NULL);
    g_assert_true(g_file_set_contents(outside, "x", -1, NULL));
    json = g_strdup_printf("{\"world\":\"mine\",\"source\":\"%s\",\"path\":\"a.png\","
                           "\"provenance\":\"test\"}", outside);
    text = call_tool(&fixture, "chief", "clawtilla_office_asset_import", json, &is_error);
    g_assert_true(is_error);
    g_assert_nonnull(strstr(text, "not in your workspace"));

    workspace = clawt_agent_config_get_workspace(
        clawt_config_get_agent(fixture.daemon->config, "chief"));
    g_assert_cmpint(g_mkdir_with_parents(workspace, 0700), ==, 0);
    inside = g_build_filename(workspace, "tile.png", NULL);
    g_assert_true(g_file_set_contents(inside, "y", -1, NULL));
    g_free(json);
    json = g_strdup_printf("{\"character\":\"kudu\",\"source\":\"%s\",\"path\":"
                           "\"sprites/walk.png\",\"provenance\":\"test\"}", inside);
    g_free(text);
    text = call_tool(&fixture, "chief", "clawtilla_office_asset_import", json, &is_error);
    if (is_error)
        g_printerr("import refused: %s\n", text);
    g_assert_false(is_error);
    {
        g_autofree gchar *landed = g_build_filename(fixture.dir, "state", "office",
                                                    "characters", "kudu", "sprites",
                                                    "walk.png", NULL);

        g_assert_true(g_file_test(landed, G_FILE_TEST_IS_REGULAR));
    }

    /*
     * A link anywhere below the workspace is refused, even one that
     * points back inside it: the path is opened a component at a time
     * with O_NOFOLLOW, so a directory swapped for a link to secrets.dir
     * between a check and the open cannot be followed (VENTURE #773).
     * It was realpath() then lstat() of the final name, which took this.
     */
    {
        g_autofree gchar *real_dir = g_build_filename(workspace, "art", NULL);
        g_autofree gchar *linked = g_build_filename(workspace, "via", NULL);
        g_autofree gchar *real_file = g_build_filename(real_dir, "tile.png", NULL);
        g_autofree gchar *through = g_build_filename(linked, "tile.png", NULL);

        g_assert_cmpint(g_mkdir_with_parents(real_dir, 0700), ==, 0);
        g_assert_true(g_file_set_contents(real_file, "z", -1, NULL));
        g_assert_cmpint(symlink(real_dir, linked), ==, 0);
        g_free(json);
        json = g_strdup_printf("{\"character\":\"kudu\",\"source\":\"%s\",\"path\":"
                               "\"sprites/link.png\",\"provenance\":\"test\"}", through);
        g_free(text);
        text = call_tool(&fixture, "chief", "clawtilla_office_asset_import", json,
                         &is_error);
        g_assert_true(is_error);
        g_assert_nonnull(strstr(text, "not a file of your workspace"));

        /* the same file by its own path is taken */
        g_free(json);
        json = g_strdup_printf("{\"character\":\"kudu\",\"source\":\"%s\",\"path\":"
                               "\"sprites/link.png\",\"provenance\":\"test\"}", real_file);
        g_free(text);
        text = call_tool(&fixture, "chief", "clawtilla_office_asset_import", json,
                         &is_error);
        g_assert_false(is_error);
    }
    daemon_teardown(&fixture);
}

/*
 * The import's file work runs off the daemon's loop (VENTURE #906 item
 * 6): the call defers, is answered on the daemon's context, and lands
 * the asset.  It read up to a pack's largest asset and wrote a durable
 * staged copy on the loop, against the rule #772 had just applied to
 * media, restyles and generation.
 */
typedef struct {
    gboolean  arrived;
    JsonNode *response;
} ImportProbe;

static void
on_import_answered(GObject *source, GAsyncResult *result, gpointer data)
{
    ImportProbe *probe = data;

    probe->response = clawt_mcp_tools_call_finish(CLAWT_MCP_TOOLS(source),
                                                  result);
    probe->arrived = TRUE;
}

static void
test_import_runs_off_the_loop(void)
{
    DaemonFixture fixture = { 0 };
    g_autoptr(JsonParser) parser = json_parser_new();
    g_autofree gchar *workspace = NULL;
    g_autofree gchar *inside = NULL;
    g_autofree gchar *request = NULL;
    g_autofree gchar *landed = NULL;
    ImportProbe probe = { FALSE, NULL };
    JsonObject *result;
    gint64 deadline;

    daemon_setup(&fixture, "");
    workspace = clawt_agent_config_get_workspace(
        clawt_config_get_agent(fixture.daemon->config, "chief"));
    g_assert_cmpint(g_mkdir_with_parents(workspace, 0700), ==, 0);
    inside = g_build_filename(workspace, "run.png", NULL);
    g_assert_true(g_file_set_contents(inside, "w", -1, NULL));

    request = g_strdup_printf(
        "{\"jsonrpc\":\"2.0\",\"id\":4,\"method\":\"tools/call\","
        "\"params\":{\"name\":\"clawtilla_office_asset_import\","
        "\"arguments\":{\"character\":\"kudu\",\"source\":\"%s\","
        "\"path\":\"sprites/run.png\",\"provenance\":\"test\"}}}", inside);
    g_assert_true(json_parser_load_from_data(parser, request, -1, NULL));
    g_assert_true(clawt_mcp_tools_call_defers(fixture.daemon->mcp_tools, "chief",
                                              json_parser_get_root(parser)));

    g_main_context_push_thread_default(fixture.context);
    clawt_mcp_tools_call_async(fixture.daemon->mcp_tools, "chief", NULL,
                               json_parser_get_root(parser),
                               on_import_answered, &probe);
    deadline = g_get_monotonic_time() + 30 * G_USEC_PER_SEC;
    while (!probe.arrived && g_get_monotonic_time() < deadline)
        g_main_context_iteration(fixture.context, FALSE);
    g_main_context_pop_thread_default(fixture.context);

    g_assert_true(probe.arrived);
    g_assert_nonnull(probe.response);
    result = json_object_get_object_member(json_node_get_object(probe.response),
                                           "result");
    g_assert_false(json_object_get_boolean_member_with_default(result, "isError",
                                                               FALSE));
    landed = g_build_filename(fixture.dir, "state", "office", "characters", "kudu",
                              "sprites", "run.png", NULL);
    g_assert_true(g_file_test(landed, G_FILE_TEST_IS_REGULAR));

    json_node_unref(probe.response);
    daemon_teardown(&fixture);
}

/*
 * The install makes a tagged team of three, refuses a second, and gives
 * the steward an approval rule on the generator.
 */
static void
test_install(void)
{
    DaemonFixture fixture = { 0 };
    g_autoptr(GPtrArray) created = g_ptr_array_new_with_free_func(g_free);
    g_autoptr(GError) error = NULL;
    g_autofree gchar *team = NULL;
    ClawtAgentConfig *steward;
    ClawtAgentConfig *lead;

    daemon_setup(&fixture, "hf");
    g_assert_true(clawt_daemon_office_custodians_install(fixture.daemon, "groundskeepers",
                                                         FALSE, created, &error));
    g_assert_no_error(error);
    g_assert_cmpuint(created->len, ==, 3);

    team = clawt_daemon_office_custodial_team(fixture.daemon);
    g_assert_cmpstr(team, ==, "groundskeepers");
    lead = clawt_config_get_agent(fixture.daemon->config, "groundskeepers-lead");
    g_assert_nonnull(lead);
    g_assert_cmpstr(clawt_agent_config_get_string(lead, "team_role"), ==, "lead");
    g_assert_true(clawt_agent_config_get_boolean(lead, "tools.office"));
    steward = clawt_config_get_agent(fixture.daemon->config, "groundskeepers-assets");
    g_assert_nonnull(steward);
    {
        g_auto(GStrv) rules = clawt_agent_config_get_string_list(steward, "policy.rules");

        g_assert_nonnull(rules);
        g_assert_true(g_strv_contains((const gchar *const *)rules,
                                      "mcp__clawtilla-hf__*=ask"));
    }

    /* a second is refused, naming the first, and makes nothing */
    g_assert_false(clawt_daemon_office_custodians_install(fixture.daemon, "others", FALSE,
                                                          NULL, &error));
    g_assert_error(error, CLAWT_ERROR, CLAWT_ERROR_ALREADY_EXISTS);
    g_assert_nonnull(strstr(error->message, "groundskeepers"));
    g_assert_null(clawt_config_get_team(fixture.daemon->config, "others"));
    daemon_teardown(&fixture);
}

/*
 * A character is commissioned from the custodial lead, with the agent's
 * face staged in every custodian's workspace -- the steward is the one
 * that makes it, and a confined steward cannot read the lead's.
 */
static void
test_commission_character(void)
{
    DaemonFixture fixture = { 0 };
    g_autoptr(GError) error = NULL;
    g_autofree gchar *task_id = NULL;
    ClawtTask *task;
    guint i;
    static const gchar *const members[] = {
        "facilities-lead", "facilities-assets", "facilities-designer", NULL
    };

    daemon_setup(&fixture, "hf");

    /* nobody keeps it but the chief, by role */
    task_id = clawt_daemon_office_commission_character(fixture.daemon, "kudu", &error);
    g_assert_no_error(error);
    task = clawt_task_manager_get(fixture.daemon->tasks, task_id);
    g_assert_cmpstr(clawt_task_get_assignee(task), ==, "chief");
    g_clear_pointer(&task_id, g_free);

    g_assert_true(clawt_daemon_office_custodians_install(fixture.daemon, NULL, FALSE,
                                                         NULL, &error));
    task_id = clawt_daemon_office_commission_character(fixture.daemon, "kudu", &error);
    g_assert_no_error(error);
    task = clawt_task_manager_get(fixture.daemon->tasks, task_id);
    g_assert_cmpstr(clawt_task_get_assignee(task), ==, "facilities-lead");
    g_assert_nonnull(strstr(clawt_task_get_prompt(task), "office-characters/kudu/face.svg"));
    g_assert_nonnull(strstr(clawt_task_get_prompt(task), "'hf'"));

    for (i = 0; members[i] != NULL; i++) {
        g_autofree gchar *workspace = clawt_agent_config_get_workspace(
            clawt_config_get_agent(fixture.daemon->config, members[i]));
        g_autofree gchar *face = g_build_filename(workspace, "office-characters", "kudu",
                                                  "face.svg", NULL);
        g_autofree gchar *svg = NULL;

        g_assert_true(g_file_get_contents(face, &svg, NULL, NULL));
        g_assert_true(g_str_has_prefix(svg, "<svg"));
        /* the agent's own colour */
        g_assert_nonnull(strstr(svg, "#3584e4"));
    }
    daemon_teardown(&fixture);
}

/* No generator, no character -- refused, with what to set. */
static void
test_no_generator_no_character(void)
{
    DaemonFixture fixture = { 0 };
    g_autoptr(GError) error = NULL;
    g_autofree gchar *task_id = NULL;

    daemon_setup(&fixture, "");
    task_id = clawt_daemon_office_commission_character(fixture.daemon, "kudu", &error);
    g_assert_null(task_id);
    g_assert_error(error, CLAWT_ERROR, CLAWT_ERROR_CONFIG_INVALID);
    g_assert_nonnull(strstr(error->message, "office.asset_generator"));
    daemon_teardown(&fixture);
}

/* office.characters lists a whole character only; office.character_file stays inside. */
static void
test_daemon_characters(void)
{
    DaemonFixture fixture = { 0 };
    g_autofree gchar *chars = NULL;
    g_autofree gchar *source = NULL;
    g_autofree gchar *secret = NULL;
    g_autofree gchar *link = NULL;
    g_autoptr(JsonObject) layout = json_of("{\"idle\":{\"row\":0,\"frames\":1}}");
    g_autoptr(GError) error = NULL;
    g_autoptr(JsonNode) list = NULL;
    JsonArray *characters;

    daemon_setup(&fixture, "");
    chars = clawt_daemon_office_characters_dir(fixture.daemon);
    source = g_build_filename(fixture.dir, "sheet.png", NULL);
    write_png_header(source, 64, 96);

    /* imported, not described: not listed yet */
    g_assert_true(clawt_office_character_import_asset(chars, "kudu", source, "sheet.png",
                                                      NULL, "test", NULL, &error));
    {
        g_autoptr(JsonNode) frame = clawt_ipc_request_new("office.characters", "c1");

        list = clawt_daemon_handle_request(fixture.daemon, frame);
        characters = json_object_get_array_member(clawt_ipc_frame_get_payload(list),
                                                   "characters");
        g_assert_cmpuint(json_array_get_length(characters), ==, 0);
        g_clear_pointer(&list, json_node_unref);
    }

    g_assert_true(clawt_office_character_set_sheet(chars, "kudu", "sheet.png", 32, 48, layout,
                                                   &error));
    {
        g_autoptr(JsonNode) frame = clawt_ipc_request_new("office.characters", "c2");

        list = clawt_daemon_handle_request(fixture.daemon, frame);
        characters = json_object_get_array_member(clawt_ipc_frame_get_payload(list),
                                                   "characters");
        g_assert_cmpuint(json_array_get_length(characters), ==, 1);
        g_assert_cmpstr(json_object_get_string_member(
            json_array_get_object_element(characters, 0), "agent"), ==, "kudu");
        /* the default bodies are listed beside them (none found from a test binary) */
        g_assert_true(json_object_has_member(clawt_ipc_frame_get_payload(list), "bodies"));
    }

    /* `body: true` names a shipped body, never an agent's character */
    {
        g_autoptr(JsonNode) frame = clawt_ipc_request_new("office.character_file", "c5");
        g_autoptr(JsonNode) payload = clawt_ipc_payload_new("agent", "kudu",
                                                            "path", "sheet.png", NULL);
        g_autoptr(JsonNode) reply = NULL;

        json_object_set_boolean_member(json_node_get_object(payload), "body", TRUE);
        clawt_ipc_frame_set_payload(frame, g_steal_pointer(&payload));
        reply = clawt_daemon_handle_request(fixture.daemon, frame);
        g_assert_true(clawt_ipc_frame_is_error(reply));
    }
    g_assert_null(clawt_daemon_office_body_dir("../characters"));
    g_assert_null(clawt_daemon_office_body_dir("default-1/../x"));

    /* a link in a character does not reach outside it */
    secret = g_build_filename(fixture.dir, "secret.txt", NULL);
    g_assert_true(g_file_set_contents(secret, "not the character's", -1, NULL));
    link = g_build_filename(chars, "kudu", "leak.txt", NULL);
    g_assert_cmpint(symlink(secret, link), ==, 0);
    {
        g_autoptr(JsonNode) frame = clawt_ipc_request_new("office.character_file", "c3");
        g_autoptr(JsonNode) reply = NULL;

        clawt_ipc_frame_set_payload(frame, clawt_ipc_payload_new("agent", "kudu",
                                                                 "path", "leak.txt", NULL));
        reply = clawt_daemon_handle_request(fixture.daemon, frame);
        g_assert_true(clawt_ipc_frame_is_error(reply));
    }
    {
        g_autoptr(JsonNode) frame = clawt_ipc_request_new("office.character_file", "c4");
        g_autoptr(JsonNode) reply = NULL;

        clawt_ipc_frame_set_payload(frame, clawt_ipc_payload_new("agent", "kudu",
                                                                 "path", "sheet.png", NULL));
        reply = clawt_daemon_handle_request(fixture.daemon, frame);
        g_assert_false(clawt_ipc_frame_is_error(reply));
    }
    g_clear_pointer(&list, json_node_unref);
    daemon_teardown(&fixture);
}

/* ── Made by the daemon itself ──────────────────────────────────── */

/*
 * A generator that answers at once and counts what it was asked to do:
 * make test reaches no network, and the question here is what the
 * daemon spends money on, which is the count.
 */
typedef struct {
    GObject parent_instance;
    guint   estimates;
    guint   submits;
    gint64  price;          /* what the estimate says, micro-USD; 0 is free */
    gboolean refuse;        /* the submit is refused, as a service out of credits is */
} MockGenerator;

typedef struct {
    GObjectClass parent_class;
} MockGeneratorClass;

static void mock_generator_iface_init(AiMediaGeneratorInterface *iface);

G_DEFINE_TYPE_WITH_CODE(MockGenerator, mock_generator, G_TYPE_OBJECT,
                        G_IMPLEMENT_INTERFACE(AI_TYPE_MEDIA_GENERATOR,
                                              mock_generator_iface_init))

static MockGenerator *the_mock;

static void
mock_generator_init(MockGenerator *self)
{
    (void)self;
}

static void
mock_generator_class_init(MockGeneratorClass *klass)
{
    (void)klass;
}

static void
mock_estimate_async(AiMediaGenerator *self, AiMediaRequest *request, GCancellable *cancellable,
                    GAsyncReadyCallback callback, gpointer user_data)
{
    g_autoptr(GTask) task = g_task_new(self, cancellable, callback, user_data);

    (void)request;
    ((MockGenerator *)self)->estimates++;
    g_task_return_int(task, ((MockGenerator *)self)->price);
}

static gboolean
mock_estimate_finish(AiMediaGenerator *self, GAsyncResult *result, gint64 *micro_usd,
                     GError **error)
{
    (void)self;
    *micro_usd = g_task_propagate_int(G_TASK(result), error);
    return TRUE;
}

static void
mock_submit_async(AiMediaGenerator *self, AiMediaRequest *request, GCancellable *cancellable,
                  GAsyncReadyCallback callback, gpointer user_data)
{
    g_autoptr(GTask) task = g_task_new(self, cancellable, callback, user_data);

    (void)request;
    ((MockGenerator *)self)->submits++;
    if (((MockGenerator *)self)->refuse) {
        g_task_return_new_error(task, AI_ERROR, AI_ERROR_INVALID_REQUEST,
                                "Higgsfield submit failed (HTTP 403): not_enough_credits");
        return;
    }
    g_task_return_pointer(task, g_strdup("job-1"), g_free);
}

static gchar *
mock_submit_finish(AiMediaGenerator *self, GAsyncResult *result, GError **error)
{
    (void)self;
    return g_task_propagate_pointer(G_TASK(result), error);
}

static void
mock_poll_async(AiMediaGenerator *self, const gchar *job_id, GCancellable *cancellable,
                GAsyncReadyCallback callback, gpointer user_data)
{
    g_autoptr(GTask) task = g_task_new(self, cancellable, callback, user_data);
    AiMediaJob *job = ai_media_job_new(job_id, AI_MEDIA_JOB_STATE_DONE);

    ai_media_job_add_result_url(job, "https://results.invalid/portrait.png");
    g_task_return_pointer(task, job, g_object_unref);
}

static AiMediaJob *
mock_poll_finish(AiMediaGenerator *self, GAsyncResult *result, GError **error)
{
    (void)self;
    return g_task_propagate_pointer(G_TASK(result), error);
}

static void
mock_download_async(AiMediaGenerator *self, const gchar *url, GCancellable *cancellable,
                    GAsyncReadyCallback callback, gpointer user_data)
{
    g_autoptr(GTask) task = g_task_new(self, cancellable, callback, user_data);
    guchar png[33] = { 0x89, 'P', 'N', 'G', '\r', '\n', 0x1a, '\n',
                       0, 0, 0, 13, 'I', 'H', 'D', 'R',
                       0, 0, 0, 64, 0, 0, 0, 96, 8, 6 };

    (void)url;
    g_task_return_pointer(task, g_bytes_new(png, sizeof(png)), (GDestroyNotify)g_bytes_unref);
}

static GBytes *
mock_download_finish(AiMediaGenerator *self, GAsyncResult *result, GError **error)
{
    (void)self;
    return g_task_propagate_pointer(G_TASK(result), error);
}

static void
mock_generator_iface_init(AiMediaGeneratorInterface *iface)
{
    iface->estimate_async = mock_estimate_async;
    iface->estimate_finish = mock_estimate_finish;
    iface->submit_async = mock_submit_async;
    iface->submit_finish = mock_submit_finish;
    iface->poll_async = mock_poll_async;
    iface->poll_finish = mock_poll_finish;
    iface->download_async = mock_download_async;
    iface->download_finish = mock_download_finish;
}

static struct _AiMediaGenerator *
mock_factory(ClawtDaemon *self)
{
    (void)self;
    return g_object_ref(AI_MEDIA_GENERATOR(the_mock));
}

/* The open generation decision, once the estimate has landed. */
static ClawtDecision *
wait_for_generation_decision(DaemonFixture *fixture)
{
    gint64 deadline = g_get_monotonic_time() + 5 * G_USEC_PER_SEC;

    while (g_get_monotonic_time() < deadline) {
        g_autoptr(GPtrArray) open = clawt_decision_store_list(fixture->daemon->decisions, TRUE);
        guint i;

        for (i = 0; i < open->len; i++) {
            ClawtDecision *d = g_ptr_array_index(open, i);

            if (g_str_has_prefix(clawt_decision_get_id(d), "office-generate-"))
                return clawt_decision_copy(d);
        }
        g_main_context_iteration(fixture->context, FALSE);
    }
    return NULL;
}

static void
answer(DaemonFixture *fixture, ClawtDecision *decision, const gchar *what)
{
    g_autoptr(JsonNode) frame = clawt_ipc_request_new("decision.answer", "a1");
    g_autoptr(JsonNode) reply = NULL;

    clawt_ipc_frame_set_payload(frame, clawt_ipc_payload_new(
        "decision", clawt_decision_get_id(decision), "answer", what, NULL));
    reply = clawt_daemon_handle_request(fixture->daemon, frame);
    g_assert_false(clawt_ipc_frame_is_error(reply));
}

/*
 * The estimate is asked before anything is spent and put to a person; a
 * decline spends nothing, an approve makes the character -- imported
 * with its provenance and laid out as one frame -- and spends once.
 */
static void
test_direct_generation(void)
{
    DaemonFixture fixture = { 0 };
    g_autoptr(GError) error = NULL;
    g_autoptr(ClawtDecision) first = NULL;
    g_autoptr(ClawtDecision) second = NULL;
    g_autofree gchar *chars = NULL;
    g_autofree gchar *kudu = NULL;
    g_autoptr(ClawtOfficeCharacter) made = NULL;
    gint64 deadline;

    daemon_setup(&fixture, "");
    the_mock = g_object_new(mock_generator_get_type(), NULL);
    the_mock->price = 40000;
    fixture.daemon->office_generator_factory = mock_factory;
    fixture.daemon->office_generate_poll_ms = 5;
    chars = clawt_daemon_office_characters_dir(fixture.daemon);
    kudu = g_build_filename(chars, "kudu", NULL);

    /* asked, not spent: a decision with the cost in it */
    g_assert_true(clawt_daemon_office_generate_ask(fixture.daemon, "kudu", NULL, &error));
    g_assert_no_error(error);
    first = wait_for_generation_decision(&fixture);
    g_assert_nonnull(first);
    g_assert_nonnull(strstr(clawt_decision_get_question(first), "$0.04"));
    g_assert_cmpuint(the_mock->estimates, ==, 1);
    g_assert_cmpuint(the_mock->submits, ==, 0);

    /* declined: nothing spent, nothing made */
    answer(&fixture, first, "decline");
    while (g_main_context_iteration(fixture.context, FALSE))
        ;
    g_assert_cmpuint(the_mock->submits, ==, 0);
    g_assert_false(g_file_test(kudu, G_FILE_TEST_EXISTS));

    /* approved: spent once, and the character is whole */
    g_assert_true(clawt_daemon_office_generate_ask(fixture.daemon, "kudu", NULL, &error));
    second = wait_for_generation_decision(&fixture);
    g_assert_nonnull(second);
    answer(&fixture, second, "approve");
    deadline = g_get_monotonic_time() + 5 * G_USEC_PER_SEC;
    while (g_get_monotonic_time() < deadline) {
        g_clear_pointer(&made, clawt_office_character_free);
        made = clawt_office_character_load(kudu, NULL);
        /* the import is on a worker (VENTURE #772): the sheet, then the background */
        if (made != NULL && made->sheet != NULL && made->background != NULL)
            break;
        g_main_context_iteration(fixture.context, FALSE);
    }
    g_assert_nonnull(made);
    g_assert_cmpstr(made->sheet, ==, "generated/portrait.png");
    g_assert_cmpuint(made->frame_width, ==, 64);
    g_assert_cmpuint(made->frame_height, ==, 96);
    /* a generator paints a backdrop, and the character says so */
    g_assert_cmpstr(made->background, ==, "corners");
    g_assert_cmpuint(the_mock->submits, ==, 1);

    /* and the person who approved it is told, in their conversation with kudu */
    {
        ClawtRoom *room = clawt_room_manager_get_direct(fixture.daemon->rooms, "user", "kudu");
        g_autoptr(GPtrArray) history = NULL;
        gboolean told = FALSE;
        guint i;

        g_assert_nonnull(room);
        /* told once the worker's import is back on the loop */
        deadline = g_get_monotonic_time() + 5 * G_USEC_PER_SEC;
        while (!told && g_get_monotonic_time() < deadline) {
            g_clear_pointer(&history, g_ptr_array_unref);
            history = clawt_room_get_history(room, 0);
            for (i = 0; history != NULL && i < history->len; i++)
                told = told || strstr(clawt_message_get_body(g_ptr_array_index(history, i)),
                                      "character is made") != NULL;
            if (!told)
                g_main_context_iteration(fixture.context, FALSE);
        }
        g_assert_true(told);
    }

    g_clear_object(&the_mock);
    daemon_teardown(&fixture);
}

/*
 * Only a self-hosted server skips the card.  A paid service's zero --
 * a rounding of a tiny price, or free credits -- is still the person's
 * to spend, and used to start a generation with nobody asked.  And a
 * real sub-cent price is shown with its digits: Higgsfield's Soul
 * portrait is $0.004, which the card printed as "about $0.00".
 */
static void
test_paid_zero_still_asks(void)
{
    DaemonFixture fixture = { 0 };
    g_autoptr(GError) error = NULL;
    g_autoptr(ClawtDecision) zero = NULL;
    g_autoptr(ClawtDecision) tiny = NULL;

    daemon_setup(&fixture, "");
    the_mock = g_object_new(mock_generator_get_type(), NULL);
    the_mock->price = 0;
    fixture.daemon->office_generator_factory = mock_factory;
    fixture.daemon->office_generate_poll_ms = 5;

    g_assert_true(clawt_daemon_office_generate_ask(fixture.daemon, "kudu", NULL, &error));
    zero = wait_for_generation_decision(&fixture);
    g_assert_nonnull(zero);
    g_assert_cmpuint(the_mock->submits, ==, 0);
    answer(&fixture, zero, "decline");

    the_mock->price = 4000;
    g_assert_true(clawt_daemon_office_generate_ask(fixture.daemon, "kudu", NULL, &error));
    tiny = wait_for_generation_decision(&fixture);
    g_assert_nonnull(tiny);
    g_assert_nonnull(strstr(clawt_decision_get_question(tiny), "$0.0040"));
    g_assert_null(strstr(clawt_decision_get_question(tiny), "$0.00 "));
    g_assert_cmpuint(the_mock->submits, ==, 0);

    /*
     * Approved, and the service refuses (Higgsfield's REST balance is not
     * the app's credits): the person who approved it hears why, in their
     * conversation with kudu -- it used to go to the daemon's log alone.
     */
    the_mock->refuse = TRUE;
    answer(&fixture, tiny, "approve");
    {
        ClawtRoom *room = clawt_room_manager_get_direct(fixture.daemon->rooms, "user", "kudu");
        gint64 deadline = g_get_monotonic_time() + 5 * G_USEC_PER_SEC;
        gboolean told = FALSE;

        g_assert_nonnull(room);
        while (!told && g_get_monotonic_time() < deadline) {
            g_autoptr(GPtrArray) history = clawt_room_get_history(room, 0);
            guint i;

            for (i = 0; i < history->len; i++)
                told = told || strstr(clawt_message_get_body(g_ptr_array_index(history, i)),
                                      "not_enough_credits") != NULL;
            g_main_context_iteration(fixture.context, FALSE);
        }
        g_assert_true(told);
        g_assert_cmpuint(the_mock->submits, ==, 1);
    }

    g_clear_object(&the_mock);
    daemon_teardown(&fixture);
}

/*
 * A ComfyUI workflow that loads the agent's picture ({{image}}) needs
 * one.  An agent without a picture is refused where the person asking
 * can read why -- it used to reach the estimate with no image, fail
 * there, and turn into a money card about Higgsfield for a server that
 * charges nothing.  And the picture is the one every client draws: the
 * profile picture a client stores in the workspace, not only a PNG named
 * by agents.avatar.  Nothing here reaches the network: the refusal comes
 * before the estimate.
 */
static void
test_comfyui_needs_a_picture(void)
{
    DaemonFixture fixture = { 0 };
    g_autoptr(GError) error = NULL;
    g_autofree gchar *workflow = NULL;
    g_autofree gchar *picture = NULL;
    g_autofree gchar *workspace = NULL;
    ClawtAgentConfig *kudu;
    /* the smallest PNG the avatar code will sniff as one */
    static const guchar png[] = {
        0x89, 'P', 'N', 'G', '\r', '\n', 0x1a, '\n', 0, 0, 0, 13, 'I', 'H', 'D', 'R',
        0, 0, 0, 1, 0, 0, 0, 1, 8, 2, 0, 0, 0
    };
    const gchar *graph = "{\"1\":{\"class_type\":\"LoadImage\",\"inputs\":{\"image\":\"{{image}}\"}},"
                         "\"2\":{\"class_type\":\"SaveImage\",\"inputs\":{\"images\":[\"1\",0],"
                         "\"filename_prefix\":\"t\"}}}";

    daemon_setup(&fixture, "");
    workflow = g_build_filename(fixture.dir, "workflow.json", NULL);
    g_assert_true(g_file_set_contents(workflow, graph, -1, NULL));
    g_assert_true(clawt_config_set_string(fixture.daemon->config, "office.asset_api",
                                          "comfyui"));
    g_assert_true(clawt_config_set_string(fixture.daemon->config, "office.comfyui_url",
                                          "http://127.0.0.1:1"));
    g_assert_true(clawt_config_set_string(fixture.daemon->config, "office.comfyui_workflow",
                                          workflow));

    /* no picture: refused, naming the remedy, and no card */
    g_assert_false(clawt_daemon_office_generate_ask(fixture.daemon, "kudu", NULL, &error));
    g_assert_error(error, CLAWT_ERROR, CLAWT_ERROR_INVALID_ARGUMENT);
    g_assert_nonnull(strstr(error->message, "agent avatar set kudu"));
    g_clear_error(&error);
    {
        g_autoptr(GPtrArray) open = clawt_decision_store_list(fixture.daemon->decisions, TRUE);

        g_assert_cmpuint(open->len, ==, 0);
    }

    /* a picture stored the way a client stores one is the agent's picture */
    kudu = clawt_config_get_agent(fixture.daemon->config, "kudu");
    g_assert_null(clawt_daemon_office_agent_picture(kudu));
    workspace = clawt_agent_config_get_workspace(kudu);
    g_assert_true(g_mkdir_with_parents(workspace, 0700) == 0);
    g_assert_true(clawt_avatar_write(workspace, png, sizeof png, NULL, &error));
    g_assert_no_error(error);
    picture = clawt_daemon_office_agent_picture(kudu);
    g_assert_nonnull(picture);
    g_assert_true(g_str_has_suffix(picture, "profile-picture.png"));

    daemon_teardown(&fixture);
}

/*
 * A generated portrait's backdrop is made transparent where it touches
 * the frame's edge, and nowhere else: white eyes inside a cream
 * backdrop are within the tolerance of it, and must survive.  A frame
 * whose corners disagree has no plain backdrop and is left alone; a
 * fixed colour keys only that colour.  This is the rule both renderers
 * apply (office-scene.c and office.js).
 */
static void
test_key_background(void)
{
    /* two 8x8 frames side by side */
    enum { W = 16, H = 8 };
    guint8 px[W * H * 4];
    guint x;
    guint y;
    guint cleared;
    const guint8 cream[4] = { 0xf4, 0xef, 0xe6, 0xff };
    const guint8 blue[4] = { 0x3b, 0x82, 0xc4, 0xff };
    const guint8 white[4] = { 0xff, 0xff, 0xff, 0xff };
#define AT(xx, yy) (px + ((yy) * W + (xx)) * 4)

    /* frame 0: cream, a blue body (x 2..5, y 2..7) with a white eye at (3,3) */
    for (y = 0; y < H; y++)
        for (x = 0; x < W; x++)
            memcpy(AT(x, y), cream, 4);
    for (y = 2; y < H; y++)
        for (x = 2; x < 6; x++)
            memcpy(AT(x, y), blue, 4);
    memcpy(AT(3, 3), white, 4);
    /* frame 1: one blue corner, so no shared backdrop */
    memcpy(AT(15, 7), blue, 4);

    g_assert_true(clawt_office_character_background_is_valid("corners"));
    g_assert_true(clawt_office_character_background_is_valid("#A0b1C2"));
    g_assert_true(clawt_office_character_background_is_valid(NULL));
    g_assert_false(clawt_office_character_background_is_valid("#a0b1c"));
    g_assert_false(clawt_office_character_background_is_valid("white"));

    cleared = clawt_office_character_key_background(px, W, H, W * 4, 8, 8, "corners");
    /* frame 0's 64 pixels less the 24 of the body; frame 1 untouched */
    g_assert_cmpuint(cleared, ==, 64 - 24);
    g_assert_cmpuint(AT(0, 0)[3], ==, 0);
    g_assert_cmpuint(AT(7, 7)[3], ==, 0);
    g_assert_cmpuint(AT(2, 2)[3], ==, 0xff);
    g_assert_cmpmem(AT(3, 3), 4, white, 4);
    g_assert_cmpuint(AT(8, 0)[3], ==, 0xff);

    /* a fixed colour reaches frame 1's cream from its edge, not the blue corner */
    cleared = clawt_office_character_key_background(px, W, H, W * 4, 8, 8, "#f4efe6");
    g_assert_cmpuint(cleared, ==, 63);
    g_assert_cmpuint(AT(15, 7)[3], ==, 0xff);

    /* nothing asked, nothing done */
    g_assert_cmpuint(clawt_office_character_key_background(px, W, H, W * 4, 8, 8, NULL), ==, 0);

    /*
     * The visible part, one rectangle over both frames: frame 0's body
     * (x 2..5, y 2..7) and frame 1's one remaining corner (7, 7).
     */
    {
        guint bx = 0;
        guint by = 0;
        guint bw = 0;
        guint bh = 0;

        g_assert_true(clawt_office_character_opaque_bounds(px, W, H, W * 4, 8, 8,
                                                           &bx, &by, &bw, &bh));
        g_assert_cmpuint(bx, ==, 2);
        g_assert_cmpuint(by, ==, 2);
        g_assert_cmpuint(bw, ==, 6);
        g_assert_cmpuint(bh, ==, 6);
        memset(px, 0, sizeof px);
        g_assert_false(clawt_office_character_opaque_bounds(px, W, H, W * 4, 8, 8,
                                                            &bx, &by, &bw, &bh));
    }
#undef AT
}

/*
 * The MCP road (office.asset_api: higgsfield-mcp) pays with a connector's
 * sign-in.  With no Higgsfield connector it is refused where the person
 * asking reads it, naming the command that adds one -- and nothing is
 * asked about money that nothing could spend.
 */
static void
test_mcp_road_needs_a_connector(void)
{
    DaemonFixture fixture = { 0 };
    g_autoptr(GError) error = NULL;

    daemon_setup(&fixture, "");
    g_assert_true(clawt_config_set_string(fixture.daemon->config, "office.asset_api",
                                          "higgsfield-mcp"));
    g_assert_false(clawt_daemon_office_generate_ask(fixture.daemon, "kudu", NULL, &error));
    g_assert_error(error, CLAWT_ERROR, CLAWT_ERROR_CONFIG_INVALID);
    g_assert_nonnull(strstr(error->message, "connector add hf --provider higgsfield"));
    {
        g_autoptr(GPtrArray) open = clawt_decision_store_list(fixture.daemon->decisions, TRUE);

        g_assert_cmpuint(open->len, ==, 0);
    }
    daemon_teardown(&fixture);
}

/* The key is stored as a file, 0600, and never given back. */
static void
test_api_key(void)
{
    DaemonFixture fixture = { 0 };
    g_autoptr(GError) error = NULL;
    g_autofree gchar *path = NULL;
    GStatBuf st;

    daemon_setup(&fixture, "");
    g_assert_null(clawt_daemon_office_store_api_key(fixture.daemon, "higgsfield", "no-colon",
                                                    &error));
    g_clear_error(&error);
    g_assert_null(clawt_daemon_office_store_api_key(fixture.daemon, "elsewhere", "a:b",
                                                    &error));
    g_clear_error(&error);
    /* a ComfyUI proxy token is one line */
    g_assert_null(clawt_daemon_office_store_api_key(fixture.daemon, "comfyui", "a\nb",
                                                    &error));
    g_clear_error(&error);
    path = clawt_daemon_office_store_api_key(fixture.daemon, "higgsfield", "id:sup3rsecret",
                                             &error);
    g_assert_no_error(error);
    g_assert_nonnull(path);
    g_assert_null(strstr(path, "sup3rsecret"));
    g_assert_cmpint(g_stat(path, &st), ==, 0);
    g_assert_cmpint(st.st_mode & 0777, ==, 0600);
    {
        g_autoptr(JsonNode) frame = clawt_ipc_request_new("office.api_key", "k1");
        g_autoptr(JsonNode) reply = NULL;
        g_autofree gchar *text = NULL;

        clawt_ipc_frame_set_payload(frame, clawt_ipc_payload_new(
            "service", "higgsfield", "key", "id:sup3rsecret", NULL));
        reply = clawt_daemon_handle_request(fixture.daemon, frame);
        text = json_to_string(reply, FALSE);
        g_assert_null(strstr(text, "sup3rsecret"));
    }
    daemon_teardown(&fixture);
}

/*
 * Two imports into one character at once both stay recorded.  Each is
 * a read, a change and a rewrite of character.yaml, and the office's two
 * roads run theirs on two pool threads (VENTURE #416): before the lock
 * the one that wrote second dropped the other's asset, and the character
 * came out with no mesh, or was refused "not an imported file of its
 * character" (VENTURE #426).  Every file imported here, by either
 * thread, must be one the manifest names.
 */
#define RACE_IMPORTS (40)

typedef struct {
    const gchar *root;
    const gchar *source;
    const gchar *prefix;
} RaceImport;

static gpointer
race_imports(gpointer data)
{
    RaceImport *race = data;
    guint i;

    for (i = 0; i < RACE_IMPORTS; i++) {
        g_autofree gchar *relative = g_strdup_printf("%s/%u.glb", race->prefix, i);

        g_assert_true(clawt_office_character_import_asset(race->root, "kudu", race->source,
                                                          relative, NULL, "a race", NULL,
                                                          NULL));
    }
    return NULL;
}

static void
test_imports_at_once_are_all_kept(void)
{
    g_autofree gchar *root = g_dir_make_tmp("clawt-race-XXXXXX", NULL);
    g_autofree gchar *source = g_build_filename(root, "model.glb", NULL);
    RaceImport one = { NULL, NULL, "one" };
    RaceImport two = { NULL, NULL, "two" };
    GThread *first;
    GThread *second;
    guint i;
    guint lost = 0;

    g_assert_true(g_file_set_contents(source, "glTF-not-really", -1, NULL));
    one.root = two.root = root;
    one.source = two.source = source;

    first = g_thread_new("race-one", race_imports, &one);
    second = g_thread_new("race-two", race_imports, &two);
    g_thread_join(first);
    g_thread_join(second);

    for (i = 0; i < RACE_IMPORTS * 2; i++) {
        g_autofree gchar *relative = g_strdup_printf("%s/%u.glb", i % 2 ? "two" : "one",
                                                     i / 2);
        g_autoptr(GError) error = NULL;

        if (!clawt_office_character_set_mesh(root, "kudu", relative, &error)) {
            g_test_message("lost: %s (%s)", relative, error->message);
            lost++;
        }
    }
    g_assert_cmpuint(lost, ==, 0);

    clawt_test_remove_tree(root);
}

gint
main(gint argc, gchar *argv[])
{
    clawt_test_init(&argc, &argv);

    g_test_add_func("/office-custodial/paths", test_paths);
    g_test_add_func("/office-custodial/refused-write-is-undone", test_refused_write_is_undone);
    g_test_add_func("/office-custodial/link-does-not-escape", test_link_does_not_escape);
    g_test_add_func("/office-custodial/level-may-not-name-scripts",
                    test_a_level_may_not_name_scripts);
    g_test_add_func("/office-custodial/the-client-checks-every-level",
                    test_the_client_checks_every_level);
    g_test_add_func("/office-custodial/fork", test_fork);
    g_test_add_func("/office-custodial/import-asset", test_import_asset);
    g_test_add_func("/office-custodial/imports-at-once-are-all-kept",
                    test_imports_at_once_are_all_kept);
    g_test_add_func("/office-custodial/character-layout", test_character_layout);
    g_test_add_func("/office-custodial/character-mesh", test_character_mesh);
    g_test_add_func("/office-custodial/tools-gated", test_tools_gated);
    g_test_add_func("/office-custodial/write-copies-under-state", test_write_copies_under_state);
    g_test_add_func("/office-custodial/import-only-from-own-workspace",
                    test_import_only_from_own_workspace);
    g_test_add_func("/office-custodial/import-runs-off-the-loop",
                    test_import_runs_off_the_loop);
    g_test_add_func("/office-custodial/install", test_install);
    g_test_add_func("/office-custodial/commission-character", test_commission_character);
    g_test_add_func("/office-custodial/no-generator-no-character",
                    test_no_generator_no_character);
    g_test_add_func("/office-custodial/daemon-characters", test_daemon_characters);
    g_test_add_func("/office-custodial/direct-generation", test_direct_generation);
    g_test_add_func("/office-custodial/api-key", test_api_key);
    g_test_add_func("/office-custodial/mcp-road-needs-a-connector",
                    test_mcp_road_needs_a_connector);
    g_test_add_func("/office-custodial/key-background", test_key_background);
    g_test_add_func("/office-custodial/comfyui-needs-a-picture",
                    test_comfyui_needs_a_picture);
    g_test_add_func("/office-custodial/paid-zero-still-asks", test_paid_zero_still_asks);

    return g_test_run();
}
