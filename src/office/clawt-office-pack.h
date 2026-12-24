/*
 * clawt-office-pack.h - Changing a world pack on disk, safely
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 */

#if !defined(CLAWT_INSIDE) && !defined(CLAWT_COMPILATION)
#error "Only <clawtilla.h> can be included directly."
#endif

#ifndef CLAWT_OFFICE_PACK_H
#define CLAWT_OFFICE_PACK_H

#include <glib-object.h>
#include <json-glib/json-glib.h>

G_BEGIN_DECLS

/**
 * CLAWT_OFFICE_PACK_MAX_TEXT:
 *
 * The most clawt_office_pack_write_file() writes in one call: a manifest,
 * a choreography or a map is text, and anything larger is an asset, which
 * goes through clawt_office_pack_import_asset() instead.
 */
#define CLAWT_OFFICE_PACK_MAX_TEXT (4 * 1024 * 1024)

/**
 * CLAWT_OFFICE_PACK_MAX_ASSET:
 *
 * The largest file clawt_office_pack_import_asset() copies into a pack.
 */
#define CLAWT_OFFICE_PACK_MAX_ASSET (64 * 1024 * 1024)

/**
 * clawt_office_pack_path_is_safe:
 * @relative: (nullable): a path a caller wants inside a pack
 *
 * Whether @relative names something inside a pack: not empty, not
 * absolute, no `..` component, no backslash, and no hidden component.
 * The same rule the loader applies to a manifest's paths, so a file
 * written here is one a manifest may name.
 *
 * Returns: %TRUE when it is safe
 */
gboolean clawt_office_pack_path_is_safe(const gchar *relative);

/**
 * clawt_office_level_check:
 * @contents: a 3D level or prefab (`.rlevel`, `.rprefab`) as written
 * @length: its length in bytes, or -1 when NUL-terminated
 * @error: return location for a #GError
 *
 * Refuses a level that names scripts, anywhere in it.
 *
 * A level is pack content an office agent may write, and libregnum's
 * scripting registers a `native` backend that opens whatever shared
 * object a `scripts:` entry names.  The client does not run 3D script
 * setup today, so nothing is loaded yet -- but a libregnum that wires it
 * up would give a confined custodial agent code running as the operator,
 * outside its box (VENTURE #907).  Refused at the pack's door and again
 * by the client before it loads a level, rather than left to the day
 * that changes.  A level that does not parse is refused too: it cannot
 * be checked.
 *
 * Returns: %TRUE when the level names no scripts
 */
gboolean clawt_office_level_check(const gchar  *contents,
                                  gssize        length,
                                  GError      **error);

/**
 * clawt_office_pack_check_levels:
 * @pack: the world pack's directory
 * @level: (nullable): the level about to be loaded, as a path; it may be
 *   outside @pack
 * @error: return location for a #GError
 *
 * clawt_office_level_check() at the client's door: on @level, and on
 * every other level and prefab (`.rlevel`, `.rprefab`) in @pack, because
 * a level instantiates prefabs it names by path and those are pack files
 * too.  The daemon checks a level when an agent writes one through the
 * pack tools, but a pack directory is a directory, and a file put there
 * any other way was never checked (VENTURE #907).
 *
 * Directories are walked without following links and at most eight
 * deep; a level or prefab that is a link is read through it, so what is
 * checked is what libregnum would load.  A file larger than
 * %CLAWT_OFFICE_PACK_MAX_TEXT, or one that cannot be read, is refused:
 * it cannot be checked either.
 *
 * Returns: %TRUE when nothing the level could load names scripts
 */
gboolean clawt_office_pack_check_levels(const gchar  *pack,
                                        const gchar  *level,
                                        GError      **error);

/**
 * clawt_office_pack_fork:
 * @source: a pack's directory
 * @destination: where the copy goes; must not exist
 * @error: return location for a #GError
 *
 * Copies a pack -- regular files and directories only, never a symbolic
 * link, which could point anywhere -- so a shipped pack can be changed
 * by changing a copy under `<state_dir>/office/worlds/`, which the world
 * search finds first.
 *
 * Returns: %TRUE when the copy is whole
 */
gboolean clawt_office_pack_fork(const gchar  *source,
                                const gchar  *destination,
                                GError      **error);

/**
 * clawt_office_pack_write_file:
 * @pack: the pack's directory
 * @relative: the file, inside the pack
 * @contents: (array length=length): the new contents
 * @length: their length
 * @error: return location for a #GError
 *
 * Writes one file of a pack.  `office.yaml` and `choreography.yaml` are
 * checked before they stay: the pack is loaded (and the choreography
 * parsed) with the new text, and on a refusal the old file is put back
 * and the refusal returned, so a pack that loaded before a write still
 * loads after a refused one.
 *
 * Returns: %TRUE when the file was written and, for a manifest or a
 *   choreography, accepted
 */
gboolean clawt_office_pack_write_file(const gchar  *pack,
                                      const gchar  *relative,
                                      const gchar  *contents,
                                      gsize         length,
                                      GError      **error);

/**
 * clawt_office_pack_import_asset:
 * @pack: the pack's directory
 * @source_path: the file to copy in
 * @relative: where it goes inside the pack
 * @license: (nullable): the asset's licence, when it is not the pack's
 * @provenance: where it came from: a URL, an author, or a generator, its
 *   model and its terms
 * @out_sha256: (out) (optional) (transfer full): the file's sha256, hex
 * @error: return location for a #GError
 *
 * Copies @source_path into the pack and records it in the manifest's
 * `assets` list with its sha256, licence and provenance, replacing an
 * entry for the same path.  An asset without provenance is refused: a
 * pack is portable between fleets, and "where did this picture come
 * from" has to stay answerable after it moves.
 *
 * Returns: %TRUE when the file is in the pack and recorded
 */
gboolean clawt_office_pack_import_asset(const gchar  *pack,
                                        const gchar  *source_path,
                                        const gchar  *relative,
                                        const gchar  *license,
                                        const gchar  *provenance,
                                        gchar       **out_sha256,
                                        GError      **error);

/**
 * clawt_office_character_import_asset:
 * @characters: the characters directory, `<state_dir>/office/characters`
 * @agent_id: whose character this file is part of
 * @source_path: the file to copy in
 * @relative: where it goes inside the character, e.g. `sprites/walk.png`
 * @license: (nullable): its licence
 * @provenance: where it came from: the generator, its model and terms
 * @out_sha256: (out) (optional) (transfer full): the file's sha256, hex
 * @error: return location for a #GError
 *
 * clawt_office_pack_import_asset() for an agent's character: the same
 * rules, recorded in the character's own `character.yaml`, which is made
 * with the first file.
 *
 * Returns: %TRUE when the file is in the character and recorded
 */
gboolean clawt_office_character_import_asset(const gchar  *characters,
                                             const gchar  *agent_id,
                                             const gchar  *source_path,
                                             const gchar  *relative,
                                             const gchar  *license,
                                             const gchar  *provenance,
                                             gchar       **out_sha256,
                                             GError      **error);

/**
 * ClawtOfficeAnimation:
 * @name: what it is for: `idle`, `walk_down`, `walk_up`, `walk_left`,
 *   `walk_right`, `sit`, `type`, `read`, `phone`, `present`, or a pack's own
 * @row: its row in the sheet, from 0
 * @frames: how many frames, left to right
 * @fps: frames a second; 0 holds the first frame
 *
 * One row of a character's sprite sheet.
 */
typedef struct {
    gchar   *name;
    guint    row;
    guint    frames;
    gdouble  fps;
} ClawtOfficeAnimation;

/**
 * ClawtOfficeCharacter:
 * @agent: whose character it is
 * @sheet: (nullable): the sprite sheet, relative to the character's
 *   directory, or %NULL while it has none
 * @sheet_sha256: (nullable): its checksum, from the manifest's `assets`
 * @frame_width: one frame's width in pixels
 * @frame_height: one frame's height in pixels
 * @animations: (element-type ClawtOfficeAnimation): its rows
 * @mesh: (nullable): a 3D model of the character (glb, obj, vox, iqm or
 *   m3d), relative to the character's directory, for the 3D view
 * @mesh_sha256: (nullable): its checksum, from the manifest's `assets`
 * @background: (nullable): the sheet's background colour, which a
 *   renderer makes transparent: `corners` (whatever colour all four
 *   corners of a frame share) or `#rrggbb`; %NULL when the sheet is
 *   already transparent
 * @palette: (nullable): a shipped default body's outfit colour as
 *   `#rrggbb`, which clawt_office_body_pick() matches against an agent's
 *   colour; %NULL for an agent's own character
 * @has_head: whether @head_x, @head_y and @head_radius say where the head is
 * @head_x: the middle of the head, in a frame's pixels from its left
 * @head_y: the middle of the head, in a frame's pixels from its top
 * @head_radius: the head's radius in a frame's pixels: where a renderer
 *   draws the agent's own face on a default body
 *
 * An agent's character as the custodial team made it
 * (`<state_dir>/office/characters/<agent>/character.yaml`), or one of the
 * default bodies clawtilla ships (`data/office/characters/<body>/`), which
 * an agent with no character of its own wears with its face on the head.
 */
typedef struct {
    gchar     *agent;
    gchar     *sheet;
    gchar     *sheet_sha256;
    guint      frame_width;
    guint      frame_height;
    GPtrArray *animations;
    gchar     *mesh;
    gchar     *mesh_sha256;
    gchar     *background;
    gchar     *palette;
    gboolean   has_head;
    gdouble    head_x;
    gdouble    head_y;
    gdouble    head_radius;
} ClawtOfficeCharacter;

GType clawt_office_character_get_type(void) G_GNUC_CONST;
#define CLAWT_TYPE_OFFICE_CHARACTER (clawt_office_character_get_type())

/**
 * clawt_office_character_copy:
 * @character: a character
 *
 * Returns: (transfer full): a deep copy
 */
ClawtOfficeCharacter *clawt_office_character_copy(const ClawtOfficeCharacter *character);

/**
 * clawt_office_character_free:
 * @character: (nullable): a character
 */
void clawt_office_character_free(ClawtOfficeCharacter *character);

G_DEFINE_AUTOPTR_CLEANUP_FUNC(ClawtOfficeCharacter, clawt_office_character_free)

/**
 * clawt_office_character_load:
 * @dir: a character's directory
 * @error: return location for a #GError
 *
 * Reads `character.yaml`.  A character with no `sheet` yet loads, with
 * @sheet %NULL: its assets are still being made.
 *
 * Returns: (transfer full) (nullable): the character
 */
ClawtOfficeCharacter *clawt_office_character_load(const gchar *dir, GError **error);

/**
 * clawt_office_character_to_json:
 * @character: a character
 *
 * Returns: (transfer full): `{agent, sheet, sheet_sha256, frame: [w, h],
 *   animations: {name: {row, frames, fps}}}`, with `mesh`, `mesh_sha256`,
 *   `background`, `palette` and `head` ([x, y, radius]) when it has them
 */
JsonNode *clawt_office_character_to_json(const ClawtOfficeCharacter *character);

/**
 * clawt_office_character_set_sheet:
 * @characters: the characters directory, `<state_dir>/office/characters`
 * @agent_id: whose character
 * @sheet: the sprite sheet, relative to the character's directory; it must
 *   have been imported (clawt_office_character_import_asset()) and be a PNG
 * @frame_width: one frame's width, 8 to 4096 pixels
 * @frame_height: one frame's height, 8 to 4096 pixels
 * @animations: `{name: {row, frames, fps}}`, at least one
 * @error: return location for a #GError
 *
 * Says how the sheet is laid out, checked against the image: every
 * animation's row and frames must fit inside it, so a renderer never
 * reads past the sheet.  The manifest's assets are kept.
 *
 * Returns: %TRUE when the manifest was written
 */
gboolean clawt_office_character_set_sheet(const gchar  *characters,
                                          const gchar  *agent_id,
                                          const gchar  *sheet,
                                          guint         frame_width,
                                          guint         frame_height,
                                          JsonObject   *animations,
                                          GError      **error);

/**
 * clawt_office_character_set_mesh:
 * @characters: the characters directory, `<state_dir>/office/characters`
 * @agent_id: whose character
 * @mesh: the model, relative to the character's directory; it must have
 *   been imported (clawt_office_character_import_asset()) and be a
 *   self-contained glb, obj, vox, iqm or m3d -- a .gltf names other files
 *   and is refused
 * @error: return location for a #GError
 *
 * Gives the character a 3D model, which the 3D view draws instead of the
 * sheet's billboard.  A character may have a mesh and no sheet.
 *
 * Returns: %TRUE when the manifest was written
 */
gboolean clawt_office_character_set_mesh(const gchar  *characters,
                                         const gchar  *agent_id,
                                         const gchar  *mesh,
                                         GError      **error);

/**
 * clawt_office_character_background_is_valid:
 * @background: (nullable): a background as clawt_office_character_set_background() takes it
 *
 * Returns: %TRUE for %NULL, `corners` and `#rrggbb`
 */
gboolean clawt_office_character_background_is_valid(const gchar *background);

/**
 * clawt_office_character_set_background:
 * @characters: the characters directory, `<state_dir>/office/characters`
 * @agent_id: whose character
 * @background: (nullable): `corners`, `#rrggbb`, or %NULL for a sheet that
 *   is already transparent
 * @error: return location for a #GError
 *
 * Says what colour the sheet's background is, so a renderer can key it
 * out: a generator draws a portrait on a plain backdrop, and drawn as it
 * stands that backdrop is a box around the person.  Renderers remove
 * pixels within a small tolerance of the colour; `corners` takes the
 * colour every corner of a frame agrees on, and does nothing to a frame
 * whose corners differ.
 *
 * Returns: %TRUE when the manifest was written
 */
gboolean clawt_office_character_set_background(const gchar  *characters,
                                               const gchar  *agent_id,
                                               const gchar  *background,
                                               GError      **error);

/**
 * CLAWT_OFFICE_BACKGROUND_TOLERANCE:
 *
 * How far (the largest channel difference) a pixel may be from the
 * backdrop colour and still be backdrop.  A generator's backdrop is
 * never one exact colour.
 */
#define CLAWT_OFFICE_BACKGROUND_TOLERANCE (32)

/**
 * clawt_office_character_key_background:
 * @rgba: (array): the sheet's pixels, 8-bit RGBA, changed in place
 * @width: the sheet's width in pixels
 * @height: the sheet's height in pixels
 * @stride: bytes per row
 * @frame_width: one frame's width (0: the whole sheet is one frame)
 * @frame_height: one frame's height (0: the whole sheet is one frame)
 * @background: (nullable): `corners`, `#rrggbb`, or %NULL to do nothing
 *
 * Makes a sheet's backdrop transparent, frame by frame: the pixels near
 * the backdrop colour that are *connected to the frame's edge*.  A
 * colour match alone would also punch out the whites of a pair of eyes,
 * which sit as close to a cream backdrop as the backdrop's own noise.
 * With `corners`, a frame whose four corners do not share one opaque
 * colour is left alone -- it has no plain backdrop to remove.  Both
 * renderers apply this one rule (the web client's office.js mirrors it).
 *
 * Returns: how many pixels were made transparent
 */
guint clawt_office_character_key_background(guint8      *rgba,
                                            guint        width,
                                            guint        height,
                                            gsize        stride,
                                            guint        frame_width,
                                            guint        frame_height,
                                            const gchar *background);

/**
 * clawt_office_character_opaque_bounds:
 * @rgba: (array): the sheet's pixels, 8-bit RGBA
 * @width: the sheet's width in pixels
 * @height: the sheet's height in pixels
 * @stride: bytes per row
 * @frame_width: one frame's width (0: the whole sheet is one frame)
 * @frame_height: one frame's height (0: the whole sheet is one frame)
 * @out_x: (out): the bounds' left edge, inside a frame
 * @out_y: (out): the bounds' top edge, inside a frame
 * @out_width: (out): the bounds' width
 * @out_height: (out): the bounds' height
 *
 * The smallest rectangle, in a frame's own coordinates, that holds every
 * visible pixel of every frame -- one rectangle for the whole sheet, so
 * an animation does not wobble as its frames' extents differ.  A
 * generator frames a full-body portrait with a wide margin, which once
 * keyed is transparent, and a renderer that scales the whole frame to a
 * person's height then draws the person at half of it.  Renderers draw
 * a keyed sheet from these bounds; a sheet made transparent by its
 * author keeps the author's framing.
 *
 * Returns: %FALSE when no pixel is visible
 */
gboolean clawt_office_character_opaque_bounds(const guint8 *rgba,
                                              guint         width,
                                              guint         height,
                                              gsize         stride,
                                              guint         frame_width,
                                              guint         frame_height,
                                              guint        *out_x,
                                              guint        *out_y,
                                              guint        *out_width,
                                              guint        *out_height);

/**
 * clawt_office_character_is_whole:
 * @character: a character
 *
 * Whether a renderer can draw it: a laid-out sheet, or a mesh.
 *
 * Returns: %TRUE when it is drawable
 */
gboolean clawt_office_character_is_whole(const ClawtOfficeCharacter *character);

/**
 * clawt_office_png_size:
 * @path: a file
 * @width: (out): its width
 * @height: (out): its height
 *
 * Reads a PNG's size from its header, without decoding it.
 *
 * Returns: %TRUE when @path is a PNG
 */
gboolean clawt_office_png_size(const gchar *path, guint *width, guint *height);

/**
 * clawt_office_file_sha256:
 * @path: a file
 * @error: return location for a #GError
 *
 * Returns: (transfer full) (nullable): its sha256, hex
 */
gchar *clawt_office_file_sha256(const gchar *path, GError **error);

/**
 * CLAWT_OFFICE_FILE_PIECE_BYTES:
 *
 * The most of a file one `office.file` or `office.character_file` reply
 * carries when it is asked for in pieces: a frame holds 8 MiB and base64
 * makes three bytes four, so a whole model does not fit in one.
 */
#define CLAWT_OFFICE_FILE_PIECE_BYTES (4 * 1024 * 1024)

/**
 * clawt_office_file_join: (skip)
 * @into: what has arrived so far, which is also the next `offset` to ask for
 * @version: (inout): which writing of the file the pieces are of; %NULL at
 *   the first
 * @reply: the payload of an `office.file` or `office.character_file` reply
 * @done: (out): whether that was the last piece
 * @error: return location for a #GError
 *
 * Adds one reply to @into.  Refused when it is not the piece asked for,
 * when the file was changed between two of them, and past
 * %CLAWT_OFFICE_PACK_MAX_ASSET.  A reply from a daemon that does not know
 * pieces is the whole file, and is taken as it.
 *
 * Returns: %TRUE when the reply was added
 *
 * Since: 0.102.0
 */
gboolean clawt_office_file_join(GByteArray  *into,
                                gchar      **version,
                                JsonObject  *reply,
                                gboolean    *done,
                                GError     **error);

G_END_DECLS

#endif /* CLAWT_OFFICE_PACK_H */
