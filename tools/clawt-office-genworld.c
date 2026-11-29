/*
 * clawt-office-genworld.c - Generates the office world packs clawtilla ships
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * Every asset in data/office/worlds/ is drawn by this program -- tiles
 * with cairo, the 3D level from libregnum primitives -- so the packs are
 * ours to license (CC0-1.0) and nothing is downloaded.  The output is
 * deterministic: run it twice and the files, and their sha256 in
 * office.yaml, are the same.  `make office-worlds` runs it; the output is
 * committed so a build never needs cairo.
 *
 * A pack is described as a list of rooms on a tile grid.  Each room has a
 * floor, a wall style, the zone it is (its tags) and furniture; the zone's
 * anchors are the seats the furniture makes, so a room's capacity is how
 * many seats it actually has.  From that one description come:
 *
 *   tiles.png      the tileset (32x32 tiles)
 *   map.tmj        a Tiled JSON map: floor and furniture layers, and an
 *                  object layer naming each zone
 *   office.rlevel  a libregnum level of primitives, one unit per tile
 *   office.yaml    the manifest: zones with 2D and 3D anchors, assets
 *                  with sha256
 *
 * Usage: clawt-office-genworld <output-dir>     (writes one pack per world)
 */

#include <glib.h>
#include <glib/gstdio.h>
#include <json-glib/json-glib.h>
#include <cairo.h>
#include <math.h>
#include <string.h>

#define TILE (32)

/* ── Tiles ──────────────────────────────────────────────────────── */

typedef enum {
    T_EMPTY = 0,
    T_CARPET, T_WOOD, T_TILE, T_WALL, T_DESK, T_CHAIR, T_SOFA, T_PLANT,
    T_TABLE, T_WHITEBOARD, T_SHELF, T_SERVER, T_BOOTH, T_DOOR, T_GLASS,
    T_GRASS, T_PATH, T_WATER, T_TREE, T_FLOWERS, T_BENCH, T_LAMP, T_RUG_RED,
    T_SCREEN, T_MONITOR, T_COFFEE, T_LAB, T_STONE, T_HEDGE, T_PODIUM,
    T_SAND, T_SHALLOWS, T_DECK, T_THATCH, T_PALM, T_HAMMOCK, T_TORCH, T_SURFBOARD,
    T_COUNT
} Tile;

/*
 * Each tile's name, by its index: written into the manifest as `tiles:`
 * so a program restyling a pack (clawtilla office world restyle) knows
 * a desk from a sofa without a copy of this table.  Beside the enum, in
 * its order, so the two are one edit.
 */
static const gchar *const tile_names[T_COUNT] = {
    "empty",
    "carpet", "wood", "tile", "wall", "desk", "chair", "sofa", "plant",
    "table", "whiteboard", "shelf", "server", "booth", "door", "glass",
    "grass", "path", "water", "tree", "flowers", "bench", "lamp", "red rug",
    "screen", "monitor", "coffee machine", "lab bench", "stone", "hedge", "podium",
    "sand", "shallow water", "boardwalk", "thatch wall", "palm tree", "hammock",
    "tiki torch", "surfboard"
};

static void
rgb(cairo_t *cr, guint hex)
{
    cairo_set_source_rgb(cr, ((hex >> 16) & 0xff) / 255.0, ((hex >> 8) & 0xff) / 255.0,
                         (hex & 0xff) / 255.0);
}

static void
rect(cairo_t *cr, gdouble x, gdouble y, gdouble w, gdouble h, guint hex)
{
    rgb(cr, hex);
    cairo_rectangle(cr, x, y, w, h);
    cairo_fill(cr);
}

static void
rounded(cairo_t *cr, gdouble x, gdouble y, gdouble w, gdouble h, gdouble r, guint hex)
{
    rgb(cr, hex);
    cairo_new_sub_path(cr);
    cairo_arc(cr, x + w - r, y + r, r, -G_PI / 2, 0);
    cairo_arc(cr, x + w - r, y + h - r, r, 0, G_PI / 2);
    cairo_arc(cr, x + r, y + h - r, r, G_PI / 2, G_PI);
    cairo_arc(cr, x + r, y + r, r, G_PI, 3 * G_PI / 2);
    cairo_close_path(cr);
    cairo_fill(cr);
}

static void
circle(cairo_t *cr, gdouble x, gdouble y, gdouble r, guint hex)
{
    rgb(cr, hex);
    cairo_arc(cr, x, y, r, 0, 2 * G_PI);
    cairo_fill(cr);
}

/* One tile at (0,0); flat, friendly, readable at a glance. */
static void
draw_tile(cairo_t *cr, Tile t)
{
    gint i;

    switch (t) {
    case T_EMPTY:
        break;
    case T_CARPET:
        rect(cr, 0, 0, TILE, TILE, 0x56607a);
        for (i = 0; i < 4; i++)
            rect(cr, i * 8 + 2, (i % 2) * 16 + 4, 3, 3, 0x5e6984);
        break;
    case T_WOOD:
        rect(cr, 0, 0, TILE, TILE, 0xb88655);
        for (i = 0; i < 4; i++)
            rect(cr, 0, i * 8 + 7, TILE, 1, 0x9e6f44);
        rect(cr, 14, 0, 1, 8, 0x9e6f44);
        rect(cr, 6, 16, 1, 8, 0x9e6f44);
        break;
    case T_TILE:
        rect(cr, 0, 0, TILE, TILE, 0xd9dde3);
        rect(cr, 0, 15, TILE, 1, 0xc3c8cf);
        rect(cr, 15, 0, 1, TILE, 0xc3c8cf);
        break;
    case T_WALL:
        rect(cr, 0, 0, TILE, TILE, 0x3b4252);
        rect(cr, 0, 0, TILE, 6, 0x4c566a);
        break;
    case T_DESK:
        rect(cr, 0, 0, TILE, TILE, 0x56607a);
        rounded(cr, 2, 4, 28, 18, 3, 0xd8c3a5);
        rect(cr, 9, 7, 14, 9, 0x2e3440);
        rect(cr, 10, 8, 12, 7, 0x88c0d0);
        break;
    case T_CHAIR:
        rect(cr, 0, 0, TILE, TILE, 0x56607a);
        circle(cr, 16, 16, 8, 0x434c5e);
        circle(cr, 16, 16, 5, 0x5e81ac);
        break;
    case T_SOFA:
        rect(cr, 0, 0, TILE, TILE, 0xb88655);
        rounded(cr, 1, 6, 30, 20, 5, 0xbf616a);
        rounded(cr, 4, 10, 24, 12, 4, 0xd08770);
        break;
    case T_PLANT:
        circle(cr, 16, 22, 6, 0x8f6a4a);
        circle(cr, 12, 13, 7, 0x5f9e5f);
        circle(cr, 20, 12, 7, 0x6fb36f);
        circle(cr, 16, 8, 6, 0x7cc47c);
        break;
    case T_TABLE:
        rect(cr, 0, 0, TILE, TILE, 0xd9dde3);
        rounded(cr, 1, 1, 30, 30, 4, 0x8f6a4a);
        rounded(cr, 3, 3, 26, 26, 3, 0xa97c52);
        break;
    case T_WHITEBOARD:
        rect(cr, 0, 0, TILE, TILE, 0x3b4252);
        rect(cr, 2, 3, 28, 20, 0xeceff4);
        rect(cr, 5, 8, 12, 2, 0x5e81ac);
        rect(cr, 5, 13, 18, 2, 0xbf616a);
        rect(cr, 5, 18, 8, 2, 0xa3be8c);
        break;
    case T_SHELF:
        rect(cr, 0, 0, TILE, TILE, 0x6b4f36);
        for (i = 0; i < 3; i++) {
            rect(cr, 2, 3 + i * 10, 28, 8, 0x4a3727);
            rect(cr, 3, 4 + i * 10, 4, 6, 0xbf616a);
            rect(cr, 8, 4 + i * 10, 3, 6, 0xebcb8b);
            rect(cr, 12, 4 + i * 10, 5, 6, 0x5e81ac);
            rect(cr, 18, 4 + i * 10, 3, 6, 0xa3be8c);
            rect(cr, 22, 4 + i * 10, 5, 6, 0xb48ead);
        }
        break;
    case T_SERVER:
        rect(cr, 2, 0, 28, TILE, 0x2e3440);
        for (i = 0; i < 5; i++) {
            rect(cr, 4, 2 + i * 6, 24, 4, 0x3b4252);
            circle(cr, 24, 4 + i * 6, 1.2, (i % 2) ? 0xa3be8c : 0x88c0d0);
        }
        break;
    case T_BOOTH:
        rect(cr, 0, 0, TILE, TILE, 0x88c0d0);
        rect(cr, 3, 3, 26, 26, 0xe5f3f8);
        rounded(cr, 11, 10, 10, 12, 2, 0x2e3440);
        break;
    case T_DOOR:
        rect(cr, 0, 0, TILE, TILE, 0x8f6a4a);
        rect(cr, 3, 3, 26, 26, 0xa3be8c);
        rect(cr, 3, 14, 26, 2, 0x8f6a4a);
        break;
    case T_GLASS:
        rect(cr, 0, 0, TILE, TILE, 0x56607a);
        rect(cr, 0, 12, TILE, 8, 0xa7d3e3);
        rect(cr, 0, 12, TILE, 1, 0xe5f3f8);
        break;
    case T_GRASS:
        rect(cr, 0, 0, TILE, TILE, 0x7fb069);
        for (i = 0; i < 5; i++)
            rect(cr, (i * 7) % 28 + 2, (i * 11) % 26 + 3, 2, 3, 0x6c9a59);
        break;
    case T_PATH:
        rect(cr, 0, 0, TILE, TILE, 0xd8c39a);
        circle(cr, 8, 10, 2, 0xc8b28a);
        circle(cr, 22, 22, 2.5, 0xc8b28a);
        break;
    case T_WATER:
        rect(cr, 0, 0, TILE, TILE, 0x5e9fc4);
        rect(cr, 4, 10, 10, 2, 0x8ec4de);
        rect(cr, 16, 20, 12, 2, 0x8ec4de);
        break;
    case T_TREE:
        rect(cr, 0, 0, TILE, TILE, 0x7fb069);
        circle(cr, 16, 24, 3, 0x6b4f36);
        circle(cr, 16, 13, 11, 0x3f7d4a);
        circle(cr, 12, 10, 5, 0x4f9a5a);
        break;
    case T_FLOWERS:
        rect(cr, 0, 0, TILE, TILE, 0x7fb069);
        circle(cr, 8, 9, 3, 0xbf616a);
        circle(cr, 22, 12, 3, 0xebcb8b);
        circle(cr, 14, 22, 3, 0xb48ead);
        circle(cr, 25, 25, 2.5, 0xeceff4);
        break;
    case T_BENCH:
        rect(cr, 0, 0, TILE, TILE, 0xd8c39a);
        rounded(cr, 2, 10, 28, 10, 2, 0x8f6a4a);
        rect(cr, 2, 14, 28, 1, 0x6b4f36);
        break;
    case T_LAMP:
        rect(cr, 0, 0, TILE, TILE, 0xd8c39a);
        circle(cr, 16, 16, 7, 0xebcb8b);
        circle(cr, 16, 16, 3, 0xfff4cc);
        break;
    case T_RUG_RED:
        rect(cr, 0, 0, TILE, TILE, 0x9c3e46);
        rect(cr, 3, 3, 26, 26, 0xbf616a);
        rect(cr, 13, 8, 6, 11, 0xeceff4);
        rect(cr, 13, 21, 6, 4, 0xeceff4);
        break;
    case T_SCREEN:
        rect(cr, 0, 0, TILE, TILE, 0x3b4252);
        rect(cr, 2, 4, 28, 22, 0x2e3440);
        rect(cr, 5, 8, 18, 3, 0xa3be8c);
        rect(cr, 5, 14, 11, 3, 0xebcb8b);
        rect(cr, 5, 20, 6, 3, 0xbf616a);
        break;
    case T_MONITOR:
        rect(cr, 0, 0, TILE, TILE, 0x56607a);
        rounded(cr, 2, 4, 28, 18, 3, 0x4c566a);
        rect(cr, 5, 6, 10, 8, 0xa3be8c);
        rect(cr, 17, 6, 10, 8, 0x88c0d0);
        break;
    case T_COFFEE:
        rect(cr, 0, 0, TILE, TILE, 0xd9dde3);
        rounded(cr, 6, 3, 20, 26, 3, 0x2e3440);
        circle(cr, 16, 20, 4, 0x8f6a4a);
        rect(cr, 10, 7, 12, 4, 0xbf616a);
        break;
    case T_LAB:
        rect(cr, 0, 0, TILE, TILE, 0xd9dde3);
        rounded(cr, 1, 5, 30, 20, 2, 0xeceff4);
        circle(cr, 9, 14, 4, 0x88c0d0);
        circle(cr, 22, 14, 4, 0xa3be8c);
        break;
    case T_STONE:
        rect(cr, 0, 0, TILE, TILE, 0x9aa3ad);
        rect(cr, 0, 15, TILE, 2, 0x828b95);
        rect(cr, 15, 0, 2, 15, 0x828b95);
        rect(cr, 6, 17, 2, 15, 0x828b95);
        break;
    case T_HEDGE:
        rect(cr, 0, 0, TILE, TILE, 0x7fb069);
        rounded(cr, 1, 4, 30, 24, 8, 0x3f7d4a);
        break;
    case T_PODIUM:
        rect(cr, 0, 0, TILE, TILE, 0xbf616a);
        rounded(cr, 8, 6, 16, 20, 2, 0x6b4f36);
        break;

    /*
     * The island's tiles.  Furniture that stands on the beach (palm,
     * hammock, torch, surfboard) is drawn over sand, as the town's
     * furniture is drawn over grass, because the furniture layer
     * replaces the floor cell it is in when Tiled draws it.
     */
    case T_SAND:
        rect(cr, 0, 0, TILE, TILE, 0xf2d6a2);
        for (i = 0; i < 6; i++)
            rect(cr, (i * 11) % 29 + 1, (i * 7) % 27 + 2, 2, 2, 0xe3c48c);
        break;
    case T_SHALLOWS:
        rect(cr, 0, 0, TILE, TILE, 0x3cc6c4);
        rect(cr, 3, 8, 11, 2, 0x8fe8e0);
        rect(cr, 17, 21, 12, 2, 0x8fe8e0);
        circle(cr, 25, 9, 1.5, 0xd8fbf6);
        break;
    case T_DECK:
        rect(cr, 0, 0, TILE, TILE, 0xc08a52);
        for (i = 0; i < 4; i++)
            rect(cr, i * 8 + 7, 0, 1, TILE, 0x8f6236);
        circle(cr, 3, 4, 0.8, 0x6b4a2a);
        circle(cr, 19, 27, 0.8, 0x6b4a2a);
        break;
    case T_THATCH:
        rect(cr, 0, 0, TILE, TILE, 0xb5853f);
        for (i = 0; i < 4; i++)
            rect(cr, 0, i * 8 + 5, TILE, 2, 0x8c6127);
        for (i = 0; i < 8; i++)
            rect(cr, i * 4 + 1, 0, 1, 4, 0xd9b062);
        break;
    case T_PALM:
        rect(cr, 0, 0, TILE, TILE, 0xf2d6a2);
        rounded(cr, 14, 14, 4, 16, 2, 0x8c6127);
        circle(cr, 9, 10, 6, 0x2f9e5b);
        circle(cr, 23, 10, 6, 0x2f9e5b);
        circle(cr, 16, 6, 6, 0x3fbf6e);
        circle(cr, 16, 12, 3, 0x7a4f22);
        break;
    case T_HAMMOCK:
        rect(cr, 0, 0, TILE, TILE, 0xf2d6a2);
        rounded(cr, 2, 9, 28, 14, 7, 0xff6f61);
        rect(cr, 4, 13, 24, 2, 0xffd166);
        rect(cr, 4, 18, 24, 2, 0x06d6a0);
        break;
    case T_TORCH:
        rect(cr, 0, 0, TILE, TILE, 0xf2d6a2);
        rect(cr, 15, 12, 3, 18, 0x6b4a2a);
        circle(cr, 16.5, 9, 5, 0xff8c42);
        circle(cr, 16.5, 8, 2.5, 0xffe066);
        break;
    case T_SURFBOARD:
        rect(cr, 0, 0, TILE, TILE, 0xf2d6a2);
        rounded(cr, 11, 1, 10, 30, 5, 0x118ab2);
        rect(cr, 15, 3, 2, 26, 0xffd166);
        break;
    case T_COUNT:
        break;
    }
}

static gboolean
write_tileset(const gchar *path)
{
    gint cols = 8;
    gint rows = (T_COUNT + cols - 1) / cols;
    cairo_surface_t *surface = cairo_image_surface_create(CAIRO_FORMAT_ARGB32,
                                                          cols * TILE, rows * TILE);
    cairo_t *cr = cairo_create(surface);
    gint t;
    cairo_status_t status;

    cairo_set_antialias(cr, CAIRO_ANTIALIAS_GRAY);
    for (t = 1; t < T_COUNT; t++) {
        cairo_save(cr);
        cairo_translate(cr, ((t - 1) % cols) * TILE, ((t - 1) / cols) * TILE);
        cairo_rectangle(cr, 0, 0, TILE, TILE);
        cairo_clip(cr);
        draw_tile(cr, (Tile)t);
        cairo_restore(cr);
    }
    cairo_destroy(cr);
    status = cairo_surface_write_to_png(surface, path);
    cairo_surface_destroy(surface);
    return status == CAIRO_STATUS_SUCCESS;
}

/* ── Worlds as rooms ────────────────────────────────────────────── */

typedef enum {
    F_NONE, F_DESKS, F_SOFAS, F_MEETING, F_HALL, F_SHELVES, F_LAB, F_WHITEBOARD,
    F_SERVERS, F_BOOTH, F_BUGS, F_ENTRANCE, F_SCREEN, F_TERMINALS, F_COFFEE,
    F_OFFICE, F_BENCHES, F_VISITOR, F_HAMMOCKS, F_OPEN
} Furnish;

/*
 * What lies outside the buildings: nothing (an office floor), the
 * town's paths, ponds and trees, or an island in the sea.
 */
typedef enum {
    L_FLOOR, L_TOWN, L_ISLAND
} Landscape;

typedef struct {
    const gchar *id;
    const gchar *name;
    const gchar *tags;     /* comma separated */
    gint x, y, w, h;       /* in tiles, walls included */
    Tile floor;
    Tile wall;             /* T_EMPTY for none */
    Furnish furnish;
    guint color;           /* 3D floor colour */
} Room;

typedef struct {
    const gchar *id;
    const gchar *name;
    const gchar *description;
    gint width, height;
    Tile ground;
    guint ground_color;
    const Room *rooms;
    gsize n_rooms;
    Landscape landscape;
    const gint *streets_h;  /* rows a street runs along, -1 ends the list */
    const gint *streets_v;  /* columns */
} World;

/*
 * Every pack seats a fleet of two hundred: about 250 desks in open-plan
 * rows split into neighbourhoods (the director fills a team's first),
 * an all-hands that seats everybody, and meeting rooms, a kitchen, a
 * lounge and phone booths in proportion.  The first packs seated
 * twelve to eighteen at desks, and a fleet of thirty stood in rows
 * outside full rooms.  tests/test-office.c holds every shipped pack to
 * this.
 */
static const Room office_rooms[] = {
    { "chief", "Chief's office", "chief_office", 1, 1, 10, 8, T_WOOD, T_GLASS, F_OFFICE, 0xb88655 },
    { "leads-west", "Leads' offices (west)", "lead_office", 1, 10, 10, 13, T_WOOD, T_GLASS, F_DESKS, 0xb88655 },
    { "leads-east", "Leads' offices (east)", "lead_office", 1, 24, 10, 13, T_WOOD, T_GLASS, F_DESKS, 0xb88655 },
    { "floor-nw", "Open floor, north-west", "desk", 12, 1, 24, 16, T_CARPET, T_EMPTY, F_OPEN, 0x56607a },
    { "floor-ne", "Open floor, north-east", "desk", 37, 1, 24, 16, T_CARPET, T_EMPTY, F_OPEN, 0x56607a },
    { "floor-sw", "Open floor, south-west", "desk", 12, 18, 24, 16, T_CARPET, T_EMPTY, F_OPEN, 0x56607a },
    { "floor-se", "Open floor, south-east", "desk", 37, 18, 24, 16, T_CARPET, T_EMPTY, F_OPEN, 0x56607a },
    { "huddle-a", "Huddle room A", "meeting:4", 62, 1, 11, 7, T_WOOD, T_GLASS, F_MEETING, 0xb88655 },
    { "huddle-b", "Huddle room B", "meeting:4", 74, 1, 11, 7, T_WOOD, T_GLASS, F_MEETING, 0xb88655 },
    { "huddle-c", "Huddle room C", "meeting:4", 86, 1, 9, 7, T_WOOD, T_GLASS, F_MEETING, 0xb88655 },
    { "boardroom", "Boardroom", "meeting:10", 62, 9, 16, 9, T_WOOD, T_GLASS, F_MEETING, 0xb88655 },
    { "workshop", "Workshop room", "meeting:10", 79, 9, 16, 9, T_WOOD, T_GLASS, F_MEETING, 0xb88655 },
    { "lab", "Lab", "lab", 62, 19, 11, 9, T_TILE, T_WALL, F_LAB, 0xd9dde3 },
    { "servers", "Server room", "server_room", 74, 19, 10, 9, T_TILE, T_WALL, F_SERVERS, 0x9aa3ad },
    { "ops", "Ops desk", "terminal", 85, 19, 10, 9, T_CARPET, T_EMPTY, F_TERMINALS, 0x56607a },
    { "kitchen", "Kitchen", "breakroom", 62, 30, 33, 12, T_TILE, T_WALL, F_COFFEE, 0xd9dde3 },
    { "planning", "Planning wall", "whiteboard", 12, 35, 23, 7, T_CARPET, T_EMPTY, F_WHITEBOARD, 0x56607a },
    /*
     * The board stays at the bottom edge, where the old fixed camera
     * (aimed at the middle) could not see it -- tests/test-office-view.c
     * proves the framing fix on exactly that.
     */
    { "board", "Usage board", "usage_board", 66, 58, 12, 10, T_CARPET, T_EMPTY, F_SCREEN, 0x56607a },
    { "bugs", "Bug corner", "bug_corner", 36, 35, 8, 7, T_RUG_RED, T_EMPTY, F_BUGS, 0xbf616a },
    { "library", "Library", "library", 1, 38, 10, 12, T_WOOD, T_WALL, F_SHELVES, 0xa97c52 },
    { "booths", "Phone booths", "phone_booth", 1, 51, 10, 19, T_CARPET, T_EMPTY, F_BOOTH, 0x56607a },
    { "hall", "Town hall", "town_hall", 12, 44, 30, 22, T_CARPET, T_WALL, F_HALL, 0x4c566a },
    { "lounge", "Lounge", "lounge", 43, 44, 22, 14, T_WOOD, T_EMPTY, F_SOFAS, 0xb88655 },
    { "visitors", "Visitor desk", "visitor", 66, 44, 14, 10, T_TILE, T_EMPTY, F_VISITOR, 0xd9dde3 },
    { "lobby", "Lobby", "entrance", 81, 44, 14, 10, T_TILE, T_EMPTY, F_ENTRANCE, 0xd9dde3 },
};

static const Room town_rooms[] = {
    { "manor", "The chief's manor", "chief_office", 2, 2, 14, 10, T_WOOD, T_WALL, F_OFFICE, 0xb88655 },
    { "library", "Library", "library", 2, 13, 14, 7, T_WOOD, T_WALL, F_SHELVES, 0xa97c52 },
    { "guildhall", "Guild hall", "lead_office", 17, 2, 15, 17, T_WOOD, T_WALL, F_DESKS, 0xb88655 },
    { "workshop-west", "West workshop", "desk", 35, 1, 30, 19, T_WOOD, T_WALL, F_OPEN, 0xa97c52 },
    { "workshop-east", "East workshop", "desk", 68, 1, 30, 19, T_WOOD, T_WALL, F_OPEN, 0xa97c52 },
    { "smithy", "Smithy", "lab", 2, 23, 12, 8, T_STONE, T_WALL, F_LAB, 0x9aa3ad },
    { "observatory", "Observatory", "terminal", 2, 32, 12, 10, T_STONE, T_WALL, F_TERMINALS, 0x9aa3ad },
    { "noticeboard", "Notice board", "whiteboard", 16, 23, 8, 5, T_PATH, T_EMPTY, F_WHITEBOARD, 0xd8c39a },
    { "phonebox", "Phone boxes", "phone_booth", 26, 23, 7, 12, T_PATH, T_EMPTY, F_BOOTH, 0xd8c39a },
    { "teahouse", "Tea house", "meeting:4", 16, 30, 9, 7, T_WOOD, T_WALL, F_MEETING, 0xb88655 },
    { "snug", "The snug", "meeting:4", 16, 37, 9, 6, T_WOOD, T_WALL, F_MEETING, 0xb88655 },
    { "townhall", "Town hall", "town_hall", 36, 23, 30, 21, T_STONE, T_WALL, F_HALL, 0x9aa3ad },
    { "council", "Council chamber", "meeting:10", 69, 23, 15, 9, T_WOOD, T_WALL, F_MEETING, 0xb88655 },
    { "moot", "Moot hall", "meeting:10", 85, 23, 13, 9, T_WOOD, T_WALL, F_MEETING, 0xb88655 },
    { "cafe", "Café garden", "lounge", 69, 33, 29, 10, T_PATH, T_EMPTY, F_SOFAS, 0xd8c39a },
    { "bakery", "Bakery", "breakroom", 2, 47, 16, 12, T_WOOD, T_WALL, F_COFFEE, 0xb88655 },
    { "repair", "Repair shed", "bug_corner", 2, 61, 10, 8, T_STONE, T_WALL, F_BUGS, 0x9aa3ad },
    { "square", "Market square", "usage_board", 20, 47, 13, 9, T_STONE, T_EMPTY, F_SCREEN, 0x9aa3ad },
    { "inn", "The inn", "visitor", 36, 47, 16, 12, T_WOOD, T_WALL, F_VISITOR, 0xb88655 },
    { "green", "Village green", "lounge", 69, 47, 29, 14, T_PATH, T_EMPTY, F_SOFAS, 0xd8c39a },
    { "gate", "Town gate", "entrance", 54, 66, 8, 8, T_PATH, T_EMPTY, F_ENTRANCE, 0xd8c39a },
};

/*
 * The island: thatched huts and open-air decks on a beach, the same
 * zones as the town and the office so every choreography rule finds
 * its place.  Every room lies inside the shoreline (lay_out() refuses
 * one that does not) except the pier, which is the entrance and runs
 * out over the water on purpose.
 */
static const Room island_rooms[] = {
    { "villa", "The chief's villa", "chief_office", 14, 10, 12, 9, T_DECK, T_THATCH, F_OFFICE, 0xc08a52 },
    { "cabanas", "Leads' cabanas", "lead_office", 27, 8, 15, 17, T_DECK, T_THATCH, F_DESKS, 0xc08a52 },
    { "north-deck", "North beach desks", "desk", 43, 7, 30, 17, T_DECK, T_EMPTY, F_OPEN, 0xc08a52 },
    { "east-deck", "East beach desks", "desk", 74, 9, 25, 17, T_DECK, T_EMPTY, F_OPEN, 0xc08a52 },
    { "tiki-bar", "Tiki bar", "meeting:4", 14, 19, 12, 7, T_DECK, T_THATCH, F_MEETING, 0xc08a52 },
    { "library", "Shell library", "library", 9, 28, 11, 9, T_DECK, T_THATCH, F_SHELVES, 0xc08a52 },
    { "lab", "Tide-pool lab", "lab", 9, 38, 11, 8, T_DECK, T_THATCH, F_LAB, 0xc08a52 },
    { "driftwood", "Driftwood board", "whiteboard", 21, 28, 10, 5, T_SAND, T_EMPTY, F_WHITEBOARD, 0xf2d6a2 },
    { "lookout", "Lookout tower", "terminal", 21, 34, 10, 8, T_DECK, T_THATCH, F_TERMINALS, 0xc08a52 },
    { "beach-bar", "Beach bar", "meeting:4", 21, 43, 10, 7, T_DECK, T_THATCH, F_MEETING, 0xc08a52 },
    { "fire-circle", "Fire circle", "town_hall", 33, 28, 32, 22, T_SAND, T_EMPTY, F_HALL, 0xf2d6a2 },
    { "longhouse", "Council longhouse", "meeting:10", 67, 28, 16, 10, T_DECK, T_THATCH, F_MEETING, 0xc08a52 },
    { "boathouse", "Boathouse", "meeting:10", 84, 28, 16, 10, T_DECK, T_THATCH, F_MEETING, 0xc08a52 },
    { "shack", "Smoothie shack", "breakroom", 67, 39, 16, 12, T_DECK, T_THATCH, F_COFFEE, 0xc08a52 },
    { "hammocks", "Hammock grove", "lounge", 84, 39, 16, 12, T_SAND, T_EMPTY, F_HAMMOCKS, 0xf2d6a2 },
    { "phone-huts", "Phone huts", "phone_booth", 14, 55, 16, 9, T_SAND, T_EMPTY, F_BOOTH, 0xf2d6a2 },
    { "shipwreck", "Shipwreck", "bug_corner", 31, 55, 8, 7, T_SAND, T_EMPTY, F_BUGS, 0xf2d6a2 },
    { "bottle-board", "Message board", "usage_board", 40, 55, 14, 9, T_SAND, T_EMPTY, F_SCREEN, 0xf2d6a2 },
    { "arrivals", "Arrivals deck", "visitor", 55, 55, 16, 9, T_DECK, T_EMPTY, F_VISITOR, 0xc08a52 },
    { "lagoon", "Lagoon hammocks", "lounge", 72, 55, 20, 12, T_SAND, T_EMPTY, F_HAMMOCKS, 0xf2d6a2 },
    { "pier", "The pier", "entrance", 50, 70, 5, 14, T_DECK, T_EMPTY, F_ENTRANCE, 0xc08a52 },
};

static const gint no_streets[] = { -1 };
static const gint town_streets_h[] = { 20, 44, -1 };
static const gint town_streets_v[] = { 33, 66, -1 };
static const gint island_paths_h[] = { 26, 52, -1 };

static const World worlds[] = {
    { "modern-office", "Modern Office",
      "A glassy open-plan office for a large fleet: four open floors of desk rows, "
      "leads' offices, huddle rooms and boardrooms, a library, a lab, a planning "
      "wall, an ops desk, a server room, a kitchen and lounge, phone booths, a bug "
      "corner, a visitor desk, a lobby and a town hall that seats everybody.",
      96, 72, T_CARPET, 0x4c566a, office_rooms, G_N_ELEMENTS(office_rooms), L_FLOOR,
      no_streets, no_streets },
    { "cozy-town", "Cozy Town",
      "A little town for a large fleet: two great workshops for the teams, a manor "
      "for the chief, a guild hall for the leads, a tea house, a snug, a council "
      "chamber and a moot hall, a café garden and a village green, a library, a "
      "smithy, an observatory, a bakery, an inn for visitors and a town hall that "
      "seats everybody.",
      100, 76, T_GRASS, 0x7fb069, town_rooms, G_N_ELEMENTS(town_rooms), L_TOWN,
      town_streets_h, town_streets_v },
    { "tropical-island", "Tropical Island",
      "A tropical island for a large fleet: beach desks on two great decks, cabanas "
      "for the leads, a villa for the chief, a tiki bar, a beach bar, a council "
      "longhouse and a boathouse, two hammock groves, a smoothie shack, a fire "
      "circle that seats everybody and a pier for arrivals.",
      110, 84, T_WATER, 0x1f7fb4, island_rooms, G_N_ELEMENTS(island_rooms), L_ISLAND,
      island_paths_h, no_streets },
};

/* ── Laying a world out ─────────────────────────────────────────── */

typedef struct {
    gint      w, h;
    guint16  *floor;
    guint16  *top;
    GArray   *anchors;  /* per room: GArray of gdouble x,y (tile units) */
} Grid;

static void
set(guint16 *layer, gint w, gint x, gint y, Tile t)
{
    layer[y * w + x] = (guint16)t;
}

static void
seat(GArray *anchors, gdouble x, gdouble y)
{
    gdouble pair[2];

    pair[0] = x + 0.5;
    pair[1] = y + 0.5;
    g_array_append_vals(anchors, pair, 2);
}

/* Furniture into the top layer, and the seats it makes into @anchors. */
static void
furnish(Grid *g, const Room *r, GArray *anchors)
{
    gint ix = r->x + 1, iy = r->y + 1;
    gint iw = r->w - 2, ih = r->h - 2;
    gint x, y;

    switch (r->furnish) {
    case F_NONE:
        break;
    case F_DESKS:
        for (y = iy + 1; y + 1 < iy + ih; y += 3)
            for (x = ix + 1; x < ix + iw - 1; x += 3) {
                set(g->top, g->w, x, y, T_DESK);
                set(g->top, g->w, x, y + 1, T_CHAIR);
                seat(anchors, x, y + 1);
            }
        break;
    case F_OFFICE:
        set(g->top, g->w, ix + iw / 2, iy + 1, T_DESK);
        set(g->top, g->w, ix + iw / 2, iy + 2, T_CHAIR);
        seat(anchors, ix + iw / 2, iy + 2);
        set(g->top, g->w, ix, iy, T_PLANT);
        set(g->top, g->w, ix + iw - 1, iy, T_SHELF);
        set(g->top, g->w, ix + 1, iy + ih - 2, T_SOFA);
        seat(anchors, ix + 1, iy + ih - 2);
        break;
    case F_MEETING:
        /* a long table with chairs either side */
        for (x = ix + 2; x < ix + iw - 2; x++) {
            set(g->top, g->w, x, iy + ih / 2, T_TABLE);
            set(g->top, g->w, x, iy + ih / 2 - 1, T_CHAIR);
            set(g->top, g->w, x, iy + ih / 2 + 1, T_CHAIR);
            seat(anchors, x, iy + ih / 2 - 1);
            seat(anchors, x, iy + ih / 2 + 1);
        }
        break;
    case F_HALL:
        /*
         * An all-hands: a podium and rows of benches facing it, a centre
         * aisle down the middle.  It was one long table, forty seats in
         * the largest pack, so a fleet of thirty already filled it and
         * a fleet of two hundred stood in rows outside.
         */
        set(g->top, g->w, ix + iw / 2, iy, T_PODIUM);
        for (y = iy + 2; y < iy + ih; y += 2)
            for (x = ix + 1; x < ix + iw - 1; x++) {
                if (x == ix + iw / 2 || x == ix + iw / 2 - 1)
                    continue;
                set(g->top, g->w, x, y, T_BENCH);
                seat(anchors, x, y);
            }
        break;
    case F_OPEN:
        /*
         * An open-plan floor for a large fleet: benches of desks, a
         * chair behind each, an aisle every third row and every eighth
         * column.  F_DESKS spaces desks three apart, which is a room for
         * a team; at that density two hundred desks would need a map
         * four times the size.
         */
        for (y = iy + 1; y + 1 < iy + ih; y += 3)
            for (x = ix + 1; x < ix + iw - 1; x++) {
                if ((x - ix) % 8 == 0)
                    continue;
                set(g->top, g->w, x, y, T_DESK);
                set(g->top, g->w, x, y + 1, T_CHAIR);
                seat(anchors, x, y + 1);
            }
        set(g->top, g->w, ix, iy, T_PLANT);
        set(g->top, g->w, ix + iw - 1, iy, T_PLANT);
        break;
    case F_SHELVES:
        for (x = ix; x < ix + iw; x++)
            set(g->top, g->w, x, iy, T_SHELF);
        for (y = iy + 2; y < iy + ih; y += 2)
            for (x = ix + 1; x < ix + iw - 1; x += 3) {
                set(g->top, g->w, x, y, T_TABLE);
                seat(anchors, x + 1, y);
            }
        break;
    case F_LAB:
        for (x = ix; x < ix + iw; x += 2) {
            set(g->top, g->w, x, iy, T_LAB);
            seat(anchors, x, iy + 1);
        }
        break;
    case F_WHITEBOARD:
        for (x = ix; x < ix + iw; x++)
            set(g->top, g->w, x, iy, T_WHITEBOARD);
        for (x = ix; x < ix + iw; x++)
            seat(anchors, x, iy + 1);
        break;
    case F_SERVERS:
        for (y = iy; y < iy + ih; y += 2)
            for (x = ix; x < ix + iw; x += 2)
                set(g->top, g->w, x, y, T_SERVER);
        seat(anchors, ix + 1, iy + ih - 1);
        break;
    case F_BOOTH:
        /* rows of booths, every other tile, with a row of floor between */
        for (y = iy; y < iy + ih; y += 2)
            for (x = ix; x < ix + iw; x += 2) {
                set(g->top, g->w, x, y, T_BOOTH);
                seat(anchors, x, y);
            }
        break;
    case F_BUGS:
        set(g->top, g->w, ix, iy, T_PLANT);
        for (x = ix; x < ix + iw; x++)
            seat(anchors, x, iy + ih - 1);
        break;
    case F_ENTRANCE:
        set(g->top, g->w, ix + iw / 2, iy + ih - 1, T_DOOR);
        for (x = ix; x < ix + iw; x++)
            seat(anchors, x, iy + ih / 2);
        break;
    case F_SCREEN:
        for (x = ix; x < ix + iw; x++)
            set(g->top, g->w, x, iy, T_SCREEN);
        seat(anchors, ix + iw / 2, iy + 2);
        break;
    case F_TERMINALS:
        for (x = ix; x < ix + iw; x += 2) {
            set(g->top, g->w, x, iy, T_MONITOR);
            set(g->top, g->w, x, iy + 1, T_CHAIR);
            seat(anchors, x, iy + 1);
        }
        break;
    case F_COFFEE:
        /* the machine in the corner, café tables in rows below it */
        set(g->top, g->w, ix, iy, T_COFFEE);
        for (y = iy + 2; y + 1 < iy + ih; y += 3)
            for (x = ix + 1; x < ix + iw; x += 2) {
                set(g->top, g->w, x, y, T_TABLE);
                seat(anchors, x, y + 1);
            }
        break;
    case F_SOFAS:
        for (y = iy; y < iy + ih; y += 3)
            for (x = ix; x < ix + iw - 1; x += 4) {
                set(g->top, g->w, x, y, T_SOFA);
                set(g->top, g->w, x + 1, y, T_SOFA);
                seat(anchors, x, y);
                seat(anchors, x + 1, y);
                set(g->top, g->w, x, y + 1, T_TABLE);
            }
        set(g->top, g->w, ix + iw - 1, iy, T_PLANT);
        break;
    case F_BENCHES:
        break;
    case F_HAMMOCKS:
        /* each hammock slung between two palms, a seat in the hammock */
        for (y = iy; y < iy + ih; y += 3)
            for (x = ix; x + 2 < ix + iw; x += 4) {
                set(g->top, g->w, x, y, T_PALM);
                set(g->top, g->w, x + 1, y, T_HAMMOCK);
                set(g->top, g->w, x + 2, y, T_PALM);
                seat(anchors, x + 1, y);
            }
        set(g->top, g->w, ix + iw - 1, iy + ih - 1, T_SURFBOARD);
        break;
    case F_VISITOR:
        for (y = iy; y + 1 < iy + ih; y += 3)
            for (x = ix; x < ix + iw; x += 3) {
                set(g->top, g->w, x, y, T_DESK);
                seat(anchors, x, y + 1);
            }
        break;
    }
}

static void grid_free(Grid *g);

/*
 * How far (x, y) is from the island's middle, as a fraction of the
 * shoreline: 1.0 is the water's edge.  A superellipse (power 4) rather
 * than an ellipse, so the corners hold huts, with a slow wobble in the
 * radius so the coast does not read as a rounded rectangle.  @scale
 * shrinks the same shape, which gives the jungle inside the beach.
 */
static gdouble
island_shore(const Grid *g, gint x, gint y, gdouble scale)
{
    gdouble dx = x + 0.5 - g->w / 2.0;
    gdouble dy = y + 0.5 - g->h / 2.0;
    gdouble theta = atan2(dy, dx);
    gdouble wobble = 1.0 + 0.035 * sin(5.0 * theta) + 0.025 * sin(3.0 * theta + 1.0);
    gdouble rx = (g->w / 2.0 - 1.0) * scale * wobble;
    gdouble ry = (g->h / 2.0 - 3.0) * scale * wobble;

    return pow(fabs(dx) / rx, 4.0) + pow(fabs(dy) / ry, 4.0);
}

static Grid *
lay_out(const World *world)
{
    Grid *g = g_new0(Grid, 1);
    gsize i;
    gint x, y;

    g->w = world->width;
    g->h = world->height;
    g->floor = g_new0(guint16, g->w * g->h);
    g->top = g_new0(guint16, g->w * g->h);
    g->anchors = g_array_new(FALSE, TRUE, sizeof(GArray *));

    for (i = 0; i < (gsize)g->w * g->h; i++)
        g->floor[i] = (guint16)world->ground;

    /* the town's paths and greenery, drawn before the buildings */
    if (world->landscape == L_TOWN) {
        const gint *h;
        const gint *v;

        /* streets two tiles wide, a lamp where two cross */
        for (h = world->streets_h; *h >= 0; h++)
            for (x = 0; x < g->w; x++)
                for (y = *h; y < *h + 2; y++)
                    set(g->floor, g->w, x, y, T_PATH);
        for (v = world->streets_v; *v >= 0; v++)
            for (y = 0; y < g->h; y++)
                for (x = *v; x < *v + 2; x++)
                    set(g->floor, g->w, x, y, T_PATH);
        for (h = world->streets_h; *h >= 0; h++)
            for (v = world->streets_v; *v >= 0; v++)
                set(g->top, g->w, *v - 1, *h - 1, T_LAMP);
        for (x = 0; x < g->w; x += 5)
            set(g->top, g->w, x, 0, T_TREE);
        /* a pond in the corner of the green below the café */
        for (y = g->h - 12; y < g->h - 4; y++)
            for (x = g->w - 22; x < g->w - 12; x++)
                set(g->floor, g->w, x, y, (x + y) % 7 == 0 ? T_FLOWERS : T_WATER);
    }

    /*
     * The island: beach, a jungle of grass inside it, shallows round
     * it and the sea beyond, then palms on the beach, flowers in the
     * jungle and two sand paths lit by torches between the rows of huts.
     */
    if (world->landscape == L_ISLAND) {
        for (y = 0; y < g->h; y++)
            for (x = 0; x < g->w; x++) {
                gdouble shore = island_shore(g, x, y, 1.0);
                gdouble jungle = island_shore(g, x, y, 0.72);
                guint hash = ((guint)x * 73856093u) ^ ((guint)y * 19349663u);

                if (jungle <= 1.0) {
                    set(g->floor, g->w, x, y, hash % 11 == 0 ? T_FLOWERS : T_GRASS);
                    if (hash % 13 == 0)
                        set(g->top, g->w, x, y, T_PALM);
                } else if (shore <= 1.0) {
                    set(g->floor, g->w, x, y, T_SAND);
                    if (shore > 0.6 && hash % 9 == 0)
                        set(g->top, g->w, x, y, T_PALM);
                } else if (shore <= 1.6) {
                    set(g->floor, g->w, x, y, T_SHALLOWS);
                }
            }
        {
            const gint *h;

            for (h = world->streets_h; *h >= 0; h++)
                for (x = 4; x < g->w - 4; x++)
                    if (island_shore(g, x, *h, 1.0) <= 1.0) {
                        set(g->floor, g->w, x, *h, T_SAND);
                        set(g->top, g->w, x, *h, x % 8 == 0 ? T_TORCH : T_EMPTY);
                    }
        }
    }

    /*
     * Rooms stay on the map and out of each other.  With two hundred
     * seats a table is long enough to get wrong, and an overlap draws
     * as one room's furniture inside another's walls with no message.
     */
    for (i = 0; i < world->n_rooms; i++) {
        const Room *a = &world->rooms[i];
        gsize j;

        if (a->x < 0 || a->y < 0 || a->x + a->w > g->w || a->y + a->h > g->h) {
            g_printerr("clawt-office-genworld: %s: room %s runs off the %dx%d map\n",
                       world->id, a->id, g->w, g->h);
            grid_free(g);
            return NULL;
        }
        for (j = i + 1; j < world->n_rooms; j++) {
            const Room *b = &world->rooms[j];

            if (a->x < b->x + b->w && b->x < a->x + a->w &&
                a->y < b->y + b->h && b->y < a->y + a->h) {
                g_printerr("clawt-office-genworld: %s: rooms %s and %s overlap\n",
                           world->id, a->id, b->id);
                grid_free(g);
                return NULL;
            }
        }
    }

    for (i = 0; i < world->n_rooms; i++) {
        const Room *r = &world->rooms[i];
        GArray *anchors = g_array_new(FALSE, FALSE, sizeof(gdouble));

        for (y = r->y; y < r->y + r->h; y++)
            for (x = r->x; x < r->x + r->w; x++) {
                gboolean edge = x == r->x || y == r->y || x == r->x + r->w - 1 ||
                                y == r->y + r->h - 1;

                /*
                 * A room on the island must stand on the island: a hut
                 * half in the sea is a mistake in the table above, not a
                 * design, so the program stops rather than drawing it.
                 * The pier (the entrance) runs out over the water.
                 */
                if (world->landscape == L_ISLAND && island_shore(g, x, y, 1.0) > 1.0 &&
                    strstr(r->tags, "entrance") == NULL) {
                    g_printerr("clawt-office-genworld: %s: room %s reaches the sea at %d,%d\n",
                               world->id, r->id, x, y);
                    g_array_unref(anchors);
                    grid_free(g);
                    return NULL;
                }
                set(g->floor, g->w, x, y, r->floor);
                /* nothing of the landscape is left standing inside a room */
                set(g->top, g->w, x, y, T_EMPTY);
                if (edge && r->wall != T_EMPTY)
                    set(g->top, g->w, x, y, r->wall);
            }
        /* a doorway in the bottom wall, two tiles wide */
        if (r->wall != T_EMPTY) {
            set(g->top, g->w, r->x + r->w / 2, r->y + r->h - 1, T_EMPTY);
            set(g->top, g->w, r->x + r->w / 2 - 1, r->y + r->h - 1, T_EMPTY);
        }
        furnish(g, r, anchors);
        g_array_append_val(g->anchors, anchors);
    }
    return g;
}

static void
grid_free(Grid *g)
{
    guint i;

    for (i = 0; i < g->anchors->len; i++)
        g_array_unref(g_array_index(g->anchors, GArray *, i));
    g_array_unref(g->anchors);
    g_free(g->floor);
    g_free(g->top);
    g_free(g);
}

/* ── Writers ────────────────────────────────────────────────────── */

static void
add_layer(JsonBuilder *b, const gchar *name, gint id, guint16 *data, gint w, gint h)
{
    gint i;

    json_builder_begin_object(b);
    json_builder_set_member_name(b, "id");
    json_builder_add_int_value(b, id);
    json_builder_set_member_name(b, "name");
    json_builder_add_string_value(b, name);
    json_builder_set_member_name(b, "type");
    json_builder_add_string_value(b, "tilelayer");
    json_builder_set_member_name(b, "x");
    json_builder_add_int_value(b, 0);
    json_builder_set_member_name(b, "y");
    json_builder_add_int_value(b, 0);
    json_builder_set_member_name(b, "width");
    json_builder_add_int_value(b, w);
    json_builder_set_member_name(b, "height");
    json_builder_add_int_value(b, h);
    json_builder_set_member_name(b, "opacity");
    json_builder_add_int_value(b, 1);
    json_builder_set_member_name(b, "visible");
    json_builder_add_boolean_value(b, TRUE);
    json_builder_set_member_name(b, "data");
    json_builder_begin_array(b);
    for (i = 0; i < w * h; i++)
        json_builder_add_int_value(b, data[i]);   /* firstgid 1: tile t is gid t */
    json_builder_end_array(b);
    json_builder_end_object(b);
}

static gboolean
write_tmj(const World *world, Grid *g, const gchar *path, GError **error)
{
    g_autoptr(JsonBuilder) b = json_builder_new();
    g_autoptr(JsonGenerator) gen = json_generator_new();
    g_autoptr(JsonNode) root = NULL;
    gsize i;

    json_builder_begin_object(b);
    json_builder_set_member_name(b, "type");
    json_builder_add_string_value(b, "map");
    json_builder_set_member_name(b, "version");
    json_builder_add_string_value(b, "1.10");
    json_builder_set_member_name(b, "orientation");
    json_builder_add_string_value(b, "orthogonal");
    json_builder_set_member_name(b, "renderorder");
    json_builder_add_string_value(b, "right-down");
    json_builder_set_member_name(b, "infinite");
    json_builder_add_boolean_value(b, FALSE);
    json_builder_set_member_name(b, "width");
    json_builder_add_int_value(b, g->w);
    json_builder_set_member_name(b, "height");
    json_builder_add_int_value(b, g->h);
    json_builder_set_member_name(b, "tilewidth");
    json_builder_add_int_value(b, TILE);
    json_builder_set_member_name(b, "tileheight");
    json_builder_add_int_value(b, TILE);
    json_builder_set_member_name(b, "nextlayerid");
    json_builder_add_int_value(b, 4);
    json_builder_set_member_name(b, "nextobjectid");
    json_builder_add_int_value(b, (gint)world->n_rooms + 1);

    json_builder_set_member_name(b, "tilesets");
    json_builder_begin_array(b);
    json_builder_begin_object(b);
    json_builder_set_member_name(b, "firstgid");
    json_builder_add_int_value(b, 1);
    json_builder_set_member_name(b, "name");
    json_builder_add_string_value(b, "tiles");
    json_builder_set_member_name(b, "image");
    json_builder_add_string_value(b, "tiles.png");
    json_builder_set_member_name(b, "imagewidth");
    json_builder_add_int_value(b, 8 * TILE);
    json_builder_set_member_name(b, "imageheight");
    json_builder_add_int_value(b, ((T_COUNT + 7) / 8) * TILE);
    json_builder_set_member_name(b, "tilewidth");
    json_builder_add_int_value(b, TILE);
    json_builder_set_member_name(b, "tileheight");
    json_builder_add_int_value(b, TILE);
    json_builder_set_member_name(b, "tilecount");
    json_builder_add_int_value(b, T_COUNT - 1);
    json_builder_set_member_name(b, "columns");
    json_builder_add_int_value(b, 8);
    json_builder_set_member_name(b, "margin");
    json_builder_add_int_value(b, 0);
    json_builder_set_member_name(b, "spacing");
    json_builder_add_int_value(b, 0);
    json_builder_end_object(b);
    json_builder_end_array(b);

    json_builder_set_member_name(b, "layers");
    json_builder_begin_array(b);
    add_layer(b, "floor", 1, g->floor, g->w, g->h);
    add_layer(b, "furniture", 2, g->top, g->w, g->h);

    /* the zones, as an object layer a Tiled user can see and edit */
    json_builder_begin_object(b);
    json_builder_set_member_name(b, "id");
    json_builder_add_int_value(b, 3);
    json_builder_set_member_name(b, "name");
    json_builder_add_string_value(b, "zones");
    json_builder_set_member_name(b, "type");
    json_builder_add_string_value(b, "objectgroup");
    json_builder_set_member_name(b, "visible");
    json_builder_add_boolean_value(b, TRUE);
    json_builder_set_member_name(b, "opacity");
    json_builder_add_int_value(b, 1);
    json_builder_set_member_name(b, "x");
    json_builder_add_int_value(b, 0);
    json_builder_set_member_name(b, "y");
    json_builder_add_int_value(b, 0);
    json_builder_set_member_name(b, "objects");
    json_builder_begin_array(b);
    for (i = 0; i < world->n_rooms; i++) {
        const Room *r = &world->rooms[i];

        json_builder_begin_object(b);
        json_builder_set_member_name(b, "id");
        json_builder_add_int_value(b, (gint)i + 1);
        json_builder_set_member_name(b, "name");
        json_builder_add_string_value(b, r->id);
        json_builder_set_member_name(b, "type");
        json_builder_add_string_value(b, r->tags);
        json_builder_set_member_name(b, "x");
        json_builder_add_int_value(b, r->x * TILE);
        json_builder_set_member_name(b, "y");
        json_builder_add_int_value(b, r->y * TILE);
        json_builder_set_member_name(b, "width");
        json_builder_add_int_value(b, r->w * TILE);
        json_builder_set_member_name(b, "height");
        json_builder_add_int_value(b, r->h * TILE);
        json_builder_set_member_name(b, "rotation");
        json_builder_add_int_value(b, 0);
        json_builder_set_member_name(b, "visible");
        json_builder_add_boolean_value(b, TRUE);
        json_builder_end_object(b);
    }
    json_builder_end_array(b);
    json_builder_end_object(b);
    json_builder_end_array(b);
    json_builder_end_object(b);

    root = json_builder_get_root(b);
    json_generator_set_root(gen, root);
    return json_generator_to_file(gen, path, error);
}

static void
color3(GString *out, guint hex)
{
    g_string_append_printf(out, "[%.3f, %.3f, %.3f, 1.0]",
                           ((hex >> 16) & 0xff) / 255.0, ((hex >> 8) & 0xff) / 255.0,
                           (hex & 0xff) / 255.0);
}

static guint node_serial;

static void
node(GString *out, const gchar *name, gdouble x, gdouble y, gdouble z,
     gdouble sx, gdouble sy, gdouble sz, const gchar *primitive, guint hex)
{
    node_serial++;
    g_string_append_printf(out,
        "  - name: %s\n"
        "    guid: 0ff1ce00-0000-4000-8000-%012x\n"
        "    transform:\n"
        "      location: [%.2f, %.2f, %.2f]\n"
        "      scale: [%.2f, %.2f, %.2f]\n"
        "    visual:\n"
        "      kind: primitive\n"
        "      primitive: %s\n"
        "      material:\n"
        "        color: ",
        name, node_serial, x, y, z, sx, sy, sz, primitive);
    color3(out, hex);
    g_string_append(out, "\n        roughness: 0.8\n");
}

/* One primitive per piece of furniture: the 3D level mirrors the 2D map. */
static gboolean
write_rlevel(const World *world, Grid *g, const gchar *path, GError **error)
{
    GString *out = g_string_new(NULL);
    gint x, y;
    gsize i;
    gboolean ok;

    node_serial = 0;
    g_string_append_printf(out,
        "# %s.rlevel - generated by tools/clawt-office-genworld.c; CC0-1.0\n"
        "type: level\nname: %s\ndefault_view: 3d\nnodes:\n", world->id, world->id);
    node_serial++;
    g_string_append_printf(out,
        "  - name: Sun\n    guid: 0ff1ce00-0000-4000-8000-%012x\n"
        "    transform:\n      location: [%.1f, 30.0, %.1f]\n      rotation: [-0.9, 0.6, 0.0]\n"
        "    visual:\n      kind: light\n      material:\n        color: [1.0, 0.96, 0.88, 1.0]\n"
        "      params:\n        light_type: directional\n        intensity: 1.4\n",
        node_serial, g->w / 2.0, g->h / 2.0);
    node(out, "Ground", g->w / 2.0, 0.0, g->h / 2.0, g->w, 1.0, g->h, "plane",
         world->ground_color);

    for (i = 0; i < world->n_rooms; i++) {
        const Room *r = &world->rooms[i];
        g_autofree gchar *name = g_strdup_printf("Floor-%s", r->id);

        /* on the island a room stands on the beach planes, above them */
        node(out, name, r->x + r->w / 2.0, world->landscape == L_ISLAND ? 0.06 : 0.01,
             r->y + r->h / 2.0, r->w, 1.0, r->h, "plane", r->color);
    }

    /*
     * The island's beach, jungle and shallows over the sea: one plane
     * per run of a floor along a row, not one per cell -- a cell each
     * would be two thousand nodes for one flat picture.  Named Shore-,
     * not T<x>-<y>, because they are ground and a restyle must not
     * take them for furniture.  Each layer 2 cm above the one below:
     * a few millimetres z-fought into stripes at the default camera.
     */
    if (world->landscape == L_ISLAND)
        for (y = 0; y < g->h; y++)
            for (x = 0; x < g->w;) {
                Tile f = (Tile)g->floor[y * g->w + x];
                gint run = 1;
                guint hex;
                g_autofree gchar *name = NULL;

                while (x + run < g->w && (Tile)g->floor[y * g->w + x + run] == f)
                    run++;
                switch (f) {
                case T_SAND:     hex = 0xf2d6a2; break;
                case T_GRASS:
                case T_FLOWERS:  hex = 0x5fae5a; break;
                case T_SHALLOWS: hex = 0x3cc6c4; break;
                default:         hex = 0; break;
                }
                if (hex != 0) {
                    name = g_strdup_printf("Shore-%d-%d", x, y);
                    node(out, name, x + run / 2.0, f == T_SHALLOWS ? 0.02 : 0.04, y + 0.5,
                         run, 1.0, 1.0, "plane", hex);
                }
                x += run;
            }

    for (y = 0; y < g->h; y++)
        for (x = 0; x < g->w; x++) {
            Tile t = (Tile)g->top[y * g->w + x];
            g_autofree gchar *name = g_strdup_printf("T%d-%d", x, y);
            gdouble cx = x + 0.5, cz = y + 0.5;

            switch (t) {
            case T_WALL:
                node(out, name, cx, 0.6, cz, 1.0, 1.2, 1.0, "cube", 0x4c566a);
                break;
            case T_GLASS:
                node(out, name, cx, 0.6, cz, 1.0, 1.2, 1.0, "cube", 0xa7d3e3);
                break;
            case T_DESK:
            case T_TABLE:
            case T_LAB:
                node(out, name, cx, 0.38, cz, 0.95, 0.06, 0.8, "cube",
                     t == T_LAB ? 0xeceff4 : 0xd8c3a5);
                break;
            case T_CHAIR:
                node(out, name, cx, 0.22, cz, 0.45, 0.44, 0.45, "cylinder", 0x5e81ac);
                break;
            case T_SOFA:
                node(out, name, cx, 0.25, cz, 0.95, 0.5, 0.7, "cube", 0xbf616a);
                break;
            case T_PLANT:
            case T_TREE:
                node(out, name, cx, 0.6, cz, 0.6, 1.2, 0.6, "sphere",
                     t == T_TREE ? 0x3f7d4a : 0x6fb36f);
                break;
            case T_SHELF:
                node(out, name, cx, 0.9, cz, 1.0, 1.8, 0.4, "cube", 0x6b4f36);
                break;
            case T_WHITEBOARD:
            case T_SCREEN:
                node(out, name, cx, 1.0, cz, 1.0, 1.0, 0.08, "cube",
                     t == T_SCREEN ? 0x2e3440 : 0xeceff4);
                break;
            case T_SERVER:
                node(out, name, cx, 0.9, cz, 0.8, 1.8, 0.8, "cube", 0x2e3440);
                break;
            case T_BOOTH:
                /*
                 * An open shell -- back and two sides, open to the room
                 * and to the sky -- not a solid block: the seat is inside
                 * it, and a block hid whoever was on the phone from every
                 * camera.  Below head height (the figures stand about
                 * 2.5) and roofless for the same reason: a 2.8 shell with
                 * a roof was a row of blue pillars from the default
                 * camera, with the two callers invisible inside.  The
                 * parts are named `T<x>-<y>-<part>` so a restyle paints
                 * them in the cell's booth tile colour.
                 */
                {
                    g_autofree gchar *back = g_strconcat(name, "-back", NULL);
                    g_autofree gchar *left = g_strconcat(name, "-left", NULL);
                    g_autofree gchar *right = g_strconcat(name, "-right", NULL);

                    node(out, back, cx, 0.8, cz - 0.42, 0.9, 1.6, 0.06, "cube", 0x88c0d0);
                    node(out, left, cx - 0.42, 0.8, cz, 0.06, 1.6, 0.9, "cube", 0x88c0d0);
                    node(out, right, cx + 0.42, 0.8, cz, 0.06, 1.6, 0.9, "cube", 0x88c0d0);
                }
                break;
            case T_MONITOR:
                node(out, name, cx, 0.6, cz, 0.7, 0.4, 0.08, "cube", 0x4c566a);
                break;
            case T_COFFEE:
                node(out, name, cx, 0.5, cz, 0.6, 1.0, 0.6, "cube", 0x2e3440);
                break;
            case T_BENCH:
                node(out, name, cx, 0.2, cz, 0.95, 0.15, 0.4, "cube", 0x8f6a4a);
                break;
            case T_LAMP:
                node(out, name, cx, 1.2, cz, 0.2, 2.4, 0.2, "cylinder", 0xebcb8b);
                break;
            case T_PODIUM:
                node(out, name, cx, 0.5, cz, 0.6, 1.0, 0.5, "cube", 0x6b4f36);
                break;
            case T_DOOR:
                node(out, name, cx, 0.02, cz, 1.0, 1.0, 1.0, "plane", 0xa3be8c);
                break;
            case T_THATCH:
                node(out, name, cx, 0.6, cz, 1.0, 1.2, 1.0, "cube", 0xb5853f);
                break;
            case T_PALM:
                /*
                 * One node, so a restyle can make it one model; a trunk
                 * beside the crown would be a kind of several nodes and
                 * keep its primitives under the model.
                 */
                node(out, name, cx, 1.4, cz, 0.9, 2.8, 0.9, "cone", 0x2f9e5b);
                break;
            case T_HAMMOCK:
                node(out, name, cx, 0.45, cz, 0.95, 0.12, 0.55, "cube", 0xff6f61);
                break;
            case T_TORCH:
                node(out, name, cx, 0.9, cz, 0.12, 1.8, 0.12, "cylinder", 0xff8c42);
                break;
            case T_SURFBOARD:
                node(out, name, cx, 0.9, cz, 0.45, 1.8, 0.08, "cube", 0x118ab2);
                break;
            case T_EMPTY:
            case T_CARPET:
            case T_WOOD:
            case T_TILE:
            case T_GRASS:
            case T_PATH:
            case T_WATER:
            case T_FLOWERS:
            case T_RUG_RED:
            case T_STONE:
            case T_HEDGE:
            case T_SAND:
            case T_SHALLOWS:
            case T_DECK:
            case T_COUNT:
                break;
            }
        }

    ok = g_file_set_contents(path, out->str, -1, error);
    g_string_free(out, TRUE);
    return ok;
}

static gchar *
sha256_of(const gchar *path)
{
    g_autofree gchar *data = NULL;
    gsize length = 0;

    if (!g_file_get_contents(path, &data, &length, NULL))
        return g_strdup("missing");
    return g_compute_checksum_for_data(G_CHECKSUM_SHA256, (const guchar *)data, length);
}

static gboolean
write_manifest(const World *world, Grid *g, const gchar *dir, GError **error)
{
    GString *out = g_string_new(NULL);
    const gchar *files[] = { "tiles.png", "map.tmj", "office.rlevel" };
    gsize i;
    gboolean ok;

    g_string_append_printf(out,
        "# %s - generated by tools/clawt-office-genworld.c (`make office-worlds`).\n"
        "# Every asset here was drawn by that program, so the whole pack is CC0.\n"
        "name: %s\ndescription: \"%s\"\nlicense: CC0-1.0\n"
        "renderers:\n  2d:\n    map: map.tmj\n  3d:\n    level: office.rlevel\n"
        "zones:\n", world->id, world->name, world->description);

    for (i = 0; i < world->n_rooms; i++) {
        const Room *r = &world->rooms[i];
        GArray *anchors = g_array_index(g->anchors, GArray *, i);
        g_auto(GStrv) tags = g_strsplit(r->tags, ",", -1);
        guint a;
        gsize t;

        g_string_append_printf(out, "  - id: %s\n    name: \"%s\"\n    tags: [", r->id, r->name);
        for (t = 0; tags[t] != NULL; t++)
            g_string_append_printf(out, "%s\"%s\"", t > 0 ? ", " : "", tags[t]);
        g_string_append_printf(out, "]\n    capacity: %u\n    rect_2d: [%d, %d, %d, %d]\n",
                               anchors->len / 2, r->x * TILE, r->y * TILE,
                               r->w * TILE, r->h * TILE);
        g_string_append(out, "    anchors_2d:\n");
        for (a = 0; a + 1 < anchors->len; a += 2)
            g_string_append_printf(out, "      - [%.0f, %.0f]\n",
                                   g_array_index(anchors, gdouble, a) * TILE,
                                   g_array_index(anchors, gdouble, a + 1) * TILE);
        g_string_append(out, "    anchors_3d:\n");
        for (a = 0; a + 1 < anchors->len; a += 2)
            g_string_append_printf(out, "      - [%.2f, 0.0, %.2f]\n",
                                   g_array_index(anchors, gdouble, a),
                                   g_array_index(anchors, gdouble, a + 1));
        if (anchors->len == 0)
            g_string_append_printf(out, "      - [%.2f, 0.0, %.2f]\n",
                                   r->x + r->w / 2.0, r->y + r->h / 2.0);
    }

    /* tile names by gid (firstgid 1), for a restyle to know what is what */
    g_string_append(out, "tiles:\n");
    {
        gint t;

        for (t = 1; t < T_COUNT; t++)
            g_string_append_printf(out, "  - \"%s\"\n", tile_names[t]);
    }

    g_string_append(out, "assets:\n");
    for (i = 0; i < G_N_ELEMENTS(files); i++) {
        g_autofree gchar *path = g_build_filename(dir, files[i], NULL);
        g_autofree gchar *sum = sha256_of(path);

        g_string_append_printf(out,
            "  - { path: %s, sha256: %s, source: \"tools/clawt-office-genworld.c\" }\n",
            files[i], sum);
    }

    {
        g_autofree gchar *path = g_build_filename(dir, "office.yaml", NULL);

        ok = g_file_set_contents(path, out->str, -1, error);
    }
    g_string_free(out, TRUE);
    return ok;
}

gint
main(gint argc, gchar *argv[])
{
    gsize w;

    if (argc != 2 || g_strcmp0(argv[1], "-h") == 0 || g_strcmp0(argv[1], "--help") == 0) {
        g_print("Usage: clawt-office-genworld <output-dir>\n\n"
                "Writes the office world packs clawtilla ships (modern-office,\n"
                "cozy-town, tropical-island), one directory each, every asset\n"
                "drawn here: CC0.\n\n"
                "Example:\n  clawt-office-genworld data/office/worlds\n");
        return argc == 2 ? 0 : 1;
    }
    if (g_strcmp0(argv[1], "--license") == 0) {
        g_print("clawt-office-genworld is AGPL-3.0-or-later; its output is CC0-1.0.\n");
        return 0;
    }

    for (w = 0; w < G_N_ELEMENTS(worlds); w++) {
        const World *world = &worlds[w];
        g_autofree gchar *dir = g_build_filename(argv[1], world->id, NULL);
        g_autofree gchar *tiles = g_build_filename(dir, "tiles.png", NULL);
        g_autofree gchar *map = g_build_filename(dir, "map.tmj", NULL);
        g_autofree gchar *level = g_build_filename(dir, "office.rlevel", NULL);
        g_autoptr(GError) error = NULL;
        Grid *g;

        g_mkdir_with_parents(dir, 0755);
        g = lay_out(world);
        if (g == NULL)
            return 1;
        if (!write_tileset(tiles) || !write_tmj(world, g, map, &error) ||
            !write_rlevel(world, g, level, &error) ||
            !write_manifest(world, g, dir, &error)) {
            g_printerr("clawt-office-genworld: %s: %s\n", world->id,
                       error != NULL ? error->message : "could not write the tileset");
            grid_free(g);
            return 1;
        }
        grid_free(g);
        g_print("wrote %s\n", dir);
    }
    return 0;
}
