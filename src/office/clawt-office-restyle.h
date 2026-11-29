/*
 * clawt-office-restyle.h - A world pack redrawn in another style: the pure half
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 */

#ifndef CLAWT_OFFICE_RESTYLE_H
#define CLAWT_OFFICE_RESTYLE_H

#if !defined(CLAWT_INSIDE) && !defined(CLAWT_COMPILATION)
#error "Only <clawtilla.h> can be included directly."
#endif

#include <glib-object.h>
#include <json-glib/json-glib.h>

G_BEGIN_DECLS

/**
 * clawt_office_restyle_kinds:
 * @manifest_yaml: the base pack's `office.yaml`, which names its tiles
 *   (`tiles:`, by gid from 1)
 * @tmj_json: the base pack's 2D map
 * @rlevel_yaml: (nullable): the base pack's 3D level
 * @error: (out) (optional): where a refusal is written
 *
 * The tile kinds a pack actually uses, each once: `{gid, name, floor,
 * structure, model}`.  `floor` says it is on the map's floor layer (drawn
 * edge to edge, no transparency); `structure` that it is a wall, glass or a
 * door, which fills its cell as a floor does; `model` that the 3D level draws it as one node
 * a model can stand in for, and that it is furniture rather than the
 * building (walls, glass and doors are redrawn as tiles only).  A pack whose manifest names no tiles is
 * refused: without names there is nothing to ask a service to draw.
 *
 * Returns: (transfer full) (nullable): the kinds
 */
JsonArray *clawt_office_restyle_kinds(const gchar  *manifest_yaml,
                                      const gchar  *tmj_json,
                                      const gchar  *rlevel_yaml,
                                      GError      **error);

/**
 * clawt_office_restyle_cut:
 * @base_png: the base pack's tile sheet
 * @tile: one tile's size in pixels
 * @columns: tiles a row, as the map's tileset says
 * @gid: the tile to cut, counted from 1 as Tiled does
 * @size: the side of the image returned
 * @error: (out) (optional): where a failure is written
 *
 * One tile of the base sheet as a PNG, scaled to @size without smoothing:
 * what a restyle hands PixelLab as the picture to start from, so a carpet
 * is redrawn as a carpet and not invented again from its name.
 *
 * Returns: (transfer full) (nullable): the PNG, or %NULL with @error set
 *   (no cairo, or no such tile)
 */
GBytes *clawt_office_restyle_cut(GBytes  *base_png,
                                 guint    tile,
                                 guint    columns,
                                 guint    gid,
                                 guint    size,
                                 GError **error);

/**
 * clawt_office_restyle_prompt:
 * @kind: one element of clawt_office_restyle_kinds()
 * @style: the style asked for
 * @three_d: a prompt for a model rather than a tile
 *
 * Returns: (transfer full): what the service is asked to draw
 */
gchar *clawt_office_restyle_prompt(JsonObject  *kind,
                                   const gchar *style,
                                   gboolean     three_d);

/**
 * clawt_office_restyle_tiles:
 * @base_png: the base pack's tile sheet
 * @tile: one tile's size in pixels
 * @columns: tiles a row, as the map's tileset says
 * @drawn: (element-type guint GBytes): gid -> a new PNG for that tile
 * @error: (out) (optional): where a failure is written
 *
 * The base sheet with each drawn tile painted over its own slot -- the
 * same index, so the map that names it needs no change.  A drawing of
 * another size is scaled to the slot.  Needs cairo (POPPLER=1).
 *
 * Returns: (transfer full) (nullable): the new sheet as a PNG
 */
GBytes *clawt_office_restyle_tiles(GBytes      *base_png,
                                   guint        tile,
                                   guint        columns,
                                   GHashTable  *drawn,
                                   GError     **error);

/**
 * CLAWT_OFFICE_RESTYLE_MAX_SPAN:
 *
 * The widest a piece of furniture may stand, in tiles (metres): a cell
 * and a half, so a sofa or a tree can lean into the next cell but a
 * generator's 20 m palm cannot roof the room.
 */
#define CLAWT_OFFICE_RESTYLE_MAX_SPAN (1.6)

/**
 * clawt_office_restyle_model_size:
 * @glb: a model, binary glTF
 * @width: (out): its extent along x
 * @height: (out): its extent along y
 * @depth: (out): its extent along z
 * @error: (out) (optional): where a failure is written
 *
 * A model's size, from the POSITION bounds glTF requires every
 * primitive to carry: no vertex is read.
 *
 * Returns: %TRUE with the sizes set, or %FALSE with @error set
 */
gboolean clawt_office_restyle_model_size(GBytes   *glb,
                                         gdouble  *width,
                                         gdouble  *height,
                                         gdouble  *depth,
                                         GError  **error);

/**
 * clawt_office_restyle_fit_scale:
 * @width: the model's extent along x
 * @depth: its extent along z
 * @base_span: the wider side of the primitive the base pack drew there
 *
 * How much to scale a model so it stands in its cell: down to
 * %CLAWT_OFFICE_RESTYLE_MAX_SPAN when it is wider, up to most of
 * @base_span when it is under half of it, otherwise left at its own size.
 *
 * Returns: the scale, 1.0 for a model already in the band
 */
gdouble clawt_office_restyle_fit_scale(gdouble width,
                                       gdouble depth,
                                       gdouble base_span);

/**
 * clawt_office_restyle_level:
 * @rlevel_yaml: the base pack's 3D level
 * @tmj_json: the base pack's 2D map, which says what each node is
 * @models: gid (as a decimal string) -> a model's path in the new pack,
 *   or `{asset, size: [w, h, d]}` with its size
 *   (clawt_office_restyle_model_size()) to fit it to each node
 * @error: (out) (optional): where a failure is written
 *
 * The level with every node `T<x>-<y>` whose map cell is a kind with a
 * model drawn as that model instead: `kind: mesh-asset`, the path, the
 * node's place on the floor, and unit scale -- or, given the model's
 * size, the scale clawt_office_restyle_fit_scale() gives it against the
 * primitive the base drew there.  Every other node is left as it was.
 *
 * Returns: (transfer full) (nullable): the new level's YAML
 */
gchar *clawt_office_restyle_level(const gchar  *rlevel_yaml,
                                  const gchar  *tmj_json,
                                  JsonObject   *models,
                                  GError      **error);

/**
 * clawt_office_restyle_tile_color:
 * @png: one drawn tile
 * @rgb: (out): its colour as 0xRRGGBB
 * @error: (out) (optional): where a failure is written
 *
 * The opaque colour a tile uses most: what the 3D level paints the floor,
 * wall or window that tile stands for, so the two views of a restyled
 * pack are one place.  The most used rather than the average, because a
 * tile drawn to a palette averages to a colour the palette never had.
 * Needs cairo (POPPLER=1).
 *
 * Returns: %TRUE with @rgb set, or %FALSE with @error set (not a PNG, no
 *   opaque pixel, or no cairo)
 */
gboolean clawt_office_restyle_tile_color(GBytes   *png,
                                         guint32  *rgb,
                                         GError  **error);

/**
 * clawt_office_restyle_level_colors:
 * @rlevel_yaml: a pack's 3D level
 * @tmj_json: its 2D map, which says what each node stands on
 * @colors: (element-type guint guint32): gid -> 0xRRGGBB, from
 *   clawt_office_restyle_tile_color()
 * @error: (out) (optional): where a failure is written
 *
 * The level with its primitives painted in the new tiles' colours:
 * `Ground` takes the colour of the map's corner cell, each `Floor-<room>`
 * the floor tile under its middle, and each primitive `T<x>-<y>` node
 * (walls, glass, doors -- the building a restyle keeps as primitives) the
 * tile its cell is drawn with.  A gid with no colour, a mesh-asset node
 * and every other node are left as they were; alpha is kept, so glass
 * stays see-through.
 *
 * Returns: (transfer full) (nullable): the new level's YAML
 */
gchar *clawt_office_restyle_level_colors(const gchar  *rlevel_yaml,
                                         const gchar  *tmj_json,
                                         GHashTable   *colors,
                                         GError      **error);

/**
 * clawt_office_restyle_manifest:
 * @manifest_yaml: the base pack's `office.yaml`
 * @name: the new pack's name
 * @style: the style it was drawn in, for its description
 * @assets: `{path, sha256, source}` for every file of the new pack
 * @error: (out) (optional): where a failure is written
 *
 * The new pack's manifest: the base's zones, anchors, renderers and
 * tiles; its own name, description and assets; and a licence that says
 * where the new art came from, because a pack without one is refused.
 *
 * Returns: (transfer full) (nullable): the YAML
 */
gchar *clawt_office_restyle_manifest(const gchar  *manifest_yaml,
                                     const gchar  *name,
                                     const gchar  *style,
                                     JsonArray    *assets,
                                     GError      **error);

G_END_DECLS

#endif /* CLAWT_OFFICE_RESTYLE_H */
