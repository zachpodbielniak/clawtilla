/*
 * clawt-fleet-pack.h - A fleet as a directory: exported, read, taken in
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * For moving a fleet to another machine, or starting a new one from a
 * fleet that works: one operator's migration and template tool, not a
 * marketplace (since 0.42.0).  A pack is a directory:
 *
 *   FLEET.yaml               the manifest: agents, teams, routines,
 *                            triggers and projects as they are configured,
 *                            and what was left out and must be filled in
 *   agents/<id>/<FILE>.org   each agent's persona files
 *   skills/<name>/SKILL.md   the library's own skills, with their tests/
 *
 * What never travels: a secret's value or reference, a value shaped like
 * one whatever its key is called, anything that names
 * a place on this machine (a workspace, a mount, a container's name), the
 * daemon's own section, and every credential file.  An action rule is never
 * left out; one with a secret written in it refuses the export.  Each one left out is listed in the
 * manifest's `to_fill`, so the new fleet says what it is missing rather
 * than failing on it later.
 *
 * Taking one in never widens what agents may do: an item that turns on a
 * dangerous setting (one the schema marks so -- host control, desktop
 * control, sudo, ...), or a routine whose condition starts a program, is
 * refused unless the import is told `allow_dangerous`; agents arrive held
 * (`runtime.autostart: false`), and so do routines and triggers
 * (`enabled: false`), which may name an agent the fleet already has;
 * skills arrive disabled and markdown-only, as any import does; a project
 * the fleet's own agents would read waits until it is asked for; settings
 * that name a place on the other machine are left out; and one that would
 * read a secret of this machine is refused whatever it is told.
 */

#pragma once

#include <json-glib/json-glib.h>

#include "clawt-types.h"
#include "config/clawt-config.h"
#include "skill/clawt-skill-library.h"

G_BEGIN_DECLS

/**
 * CLAWT_FLEET_PACK_MANIFEST:
 *
 * The manifest's file name inside a pack.
 */
#define CLAWT_FLEET_PACK_MANIFEST "FLEET.yaml"

/**
 * clawt_fleet_pack_export:
 * @config: the fleet
 * @skills: (nullable): its skill library, for the skills to include
 * @destination: a directory that does not exist yet, or is empty
 * @error: (out) (optional): return location for a #GError
 *
 * Writes the pack.  The answer counts what went in and lists `to_fill`.
 *
 * Returns: (transfer full) (nullable): `{agents, teams, routines,
 *   triggers, projects, skills, files, to_fill}`, or %NULL with @error
 */
JsonNode *clawt_fleet_pack_export(ClawtConfig        *config,
                                  ClawtSkillLibrary  *skills,
                                  const gchar        *destination,
                                  GError            **error);

/**
 * clawt_fleet_pack_preview:
 * @config: the fleet it would go into
 * @skills: (nullable): its skill library
 * @source: a pack directory
 * @error: (out) (optional): return location for a #GError
 *
 * What taking @source in would do, without doing it.  `about` is what the
 * item says it is for: whom a routine or a trigger wakes and when, a
 * project's agents and goal, an agent's or a team's description.
 * `reaches` is the fleet's own agents that would read a project, `refused`
 * the keys that would read a secret of this machine, and `left_out` those
 * that name a place on another.
 *
 * Returns: (transfer full) (nullable): `{items: [{kind, id, exists, about,
 *   dangerous: [keys], refused: [keys], left_out: [keys], reaches: [ids]}],
 *   to_fill: [...]}`, or %NULL with @error
 */
JsonNode *clawt_fleet_pack_preview(ClawtConfig        *config,
                                   ClawtSkillLibrary  *skills,
                                   const gchar        *source,
                                   GError            **error);

/**
 * clawt_fleet_pack_check_resolutions:
 * @source: a pack directory
 * @resolutions: (nullable): what clawt_fleet_pack_merge() would be given
 * @error: (out) (optional): return location for a #GError
 *
 * Whether every resolution names an item of the pack and says what can be
 * done with it.  clawt_fleet_pack_merge() asks this itself; a preview has
 * no other way to say that a `skip` would skip nothing.
 *
 * Returns: %TRUE when they do
 */
gboolean clawt_fleet_pack_check_resolutions(const gchar  *source,
                                            JsonObject   *resolutions,
                                            GError      **error);

/**
 * clawt_fleet_pack_skipped:
 * @config: the fleet as it is before the import
 * @skills: (nullable): its skill library
 * @source: a pack directory
 * @resolutions: (nullable): what clawt_fleet_pack_merge() is given
 *
 * The other half of what clawt_fleet_pack_merge() reports: what an import
 * leaves out, because it was told to, because the fleet has it, or because
 * agents the fleet has would read it and nobody asked for it.
 *
 * Returns: (transfer full) (element-type utf8): each as `"<kind>:<id>"`,
 *   and for the last of those, how to take it after it
 */
GPtrArray *clawt_fleet_pack_skipped(ClawtConfig        *config,
                                    ClawtSkillLibrary  *skills,
                                    const gchar        *source,
                                    JsonObject         *resolutions);

/**
 * clawt_fleet_pack_left_out:
 * @config: the fleet as it is before the import
 * @source: a pack directory
 * @resolutions: (nullable): what clawt_fleet_pack_merge() is given
 *
 * The settings of the items taken in that are not taken with them, for
 * naming a place on the machine the pack is from: a workspace, a mount, a
 * socket, a container's name.
 *
 * Returns: (transfer full) (element-type utf8): each as
 *   `"<kind> <id>: <key>"`
 */
GPtrArray *clawt_fleet_pack_left_out(ClawtConfig *config,
                                     const gchar *source,
                                     JsonObject  *resolutions);

/**
 * clawt_fleet_pack_merge:
 * @config: the fleet it goes into
 * @source: a pack directory
 * @resolutions: (nullable): `"<kind>:<id>"` to `skip`, `add`, `replace`
 *   or `rename:<new id>`; an item that exists is skipped unless told
 *   otherwise, one that does not is added, except a project the fleet's
 *   own agents would read, which waits for an `add`; one that names
 *   nothing in the pack is an error
 * @allow_dangerous: whether items that turn on a dangerous setting, or
 *   have a program run here, may come in at all.  One with a
 *   `{command:}`, `{file:}` or `{env:}` reference may not, whatever this
 *   says
 * @out_taken: (out) (transfer full) (optional) (element-type utf8): each
 *   item taken in, as `"<kind>:<id>"` with its id as it will be
 * @error: (out) (optional): return location for a #GError
 *
 * The configuration text @config would have with the pack's items merged
 * in -- validated by loading it, but not written anywhere: saving it and
 * reloading is the caller's, so it goes through the same path as any
 * other change.  Agents taken in have `runtime.autostart: false`, routines
 * and triggers `enabled: false`, and what in the pack names an item that is
 * renamed names it as it will be.
 *
 * Returns: (transfer full) (nullable): the new text, or %NULL with @error
 */
gchar *clawt_fleet_pack_merge(ClawtConfig  *config,
                              const gchar  *source,
                              JsonObject   *resolutions,
                              gboolean      allow_dangerous,
                              GPtrArray   **out_taken,
                              GError      **error);

/**
 * clawt_fleet_pack_install_files:
 * @config: the fleet, already holding the merged items
 * @skills: (nullable): its skill library
 * @source: the pack directory
 * @taken: (element-type utf8): what clawt_fleet_pack_merge() took in
 * @resolutions: (nullable): the same resolutions the merge was given: a
 *   renamed agent's files are found under its old name, and a skill that
 *   exists is replaced only when told `replace`
 * @error: (out) (optional): return location for a #GError
 *
 * Puts the pack's persona files into the taken agents' workspaces --
 * never over a file already there -- and imports its skills through the
 * library (disabled, markdown only), with their tests.
 *
 * Returns: %TRUE unless something could not be written
 */
gboolean clawt_fleet_pack_install_files(ClawtConfig        *config,
                                        ClawtSkillLibrary  *skills,
                                        const gchar        *source,
                                        GPtrArray          *taken,
                                        JsonObject         *resolutions,
                                        GError            **error);

/**
 * clawt_fleet_pack_install_begin:
 * @config: the fleet, already holding the merged items
 * @skills: (nullable): its skill library
 * @source: the pack directory
 * @config_text: (nullable): what clawt_fleet_pack_merge() returned, for
 *   clawt_fleet_pack_recover() to tell a finished import by
 * @taken: (element-type utf8): what clawt_fleet_pack_merge() took in; each
 *   skill that comes in is added, as `"skill:<name>"`
 * @resolutions: (nullable): the same resolutions the merge was given
 * @out_staging: (out) (transfer full) (nullable): a directory that holds
 *   what clawt_fleet_pack_install_finish() needs, or %NULL when the pack
 *   has no skills
 * @error: (out) (optional): return location for a #GError
 *
 * clawt_fleet_pack_install_files(), with what it replaced kept until the
 * configuration is saved.  Nothing of the pack's skills is left on failure.
 *
 * Returns: %TRUE unless something could not be written
 */
gboolean clawt_fleet_pack_install_begin(ClawtConfig        *config,
                                        ClawtSkillLibrary  *skills,
                                        const gchar        *source,
                                        const gchar        *config_text,
                                        GPtrArray          *taken,
                                        JsonObject         *resolutions,
                                        gchar             **out_staging,
                                        GError            **error);

/**
 * clawt_fleet_pack_install_finish:
 * @skills: (nullable): the skill library
 * @staging: (nullable): from clawt_fleet_pack_install_begin()
 * @saved: whether the configuration was saved
 *
 * Lets go of what an import replaced, or puts it back and takes the pack's
 * skills out again when the configuration was not saved after all.
 */
void clawt_fleet_pack_install_finish(ClawtSkillLibrary *skills,
                                     const gchar       *staging,
                                     gboolean           saved);

/**
 * clawt_fleet_pack_recover:
 * @skills_dir: the library's own directory
 * @config_path: (nullable): the configuration file
 *
 * For a daemon that starts: finishes what an import left when the daemon
 * before it died in the middle.  One whose configuration is the file's is
 * finished; any other is undone.  Call it before the library is scanned.
 */
void clawt_fleet_pack_recover(const gchar *skills_dir,
                              const gchar *config_path);

/**
 * clawt_fleet_pack_preview_line:
 * @item: one of `items` from a preview
 *
 * What a client writes for it: what it is, whether the fleet has it, whom
 * it wakes and when, and how many of its settings need allow_dangerous,
 * with each of them.
 *
 * Returns: (transfer full): the line, with no line break
 */
gchar *clawt_fleet_pack_preview_line(JsonObject *item);

/**
 * clawt_fleet_pack_import_text:
 * @reply: the payload of `fleet.import`'s reply
 *
 * What a client says once an import is done: what came in, what was left
 * out, and what is still held.
 *
 * Returns: (transfer full): one paragraph
 */
gchar *clawt_fleet_pack_import_text(JsonObject *reply);

G_END_DECLS
