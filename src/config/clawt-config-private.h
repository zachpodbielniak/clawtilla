/*
 * clawt-config-private.h - What the config's own writers share
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 */

#pragma once

#include <yaml-glib.h>

G_BEGIN_DECLS

/*
 * Adds @item to the list under @section of the mapping @root, the config's
 * own or one in it, making the list when it is not there.
 *
 * A bare `teams:` -- nothing under it, or all of it commented out -- is an
 * empty list and becomes one, its comments kept.  FALSE with @error when
 * something that is not a list is written there: adding to it would mean
 * throwing away what somebody wrote, or losing what is being added.
 *
 * Every writer of a list section goes through here.  Nine had a copy of
 * their own that dropped the comments, and the fleet pack's a copy that
 * dropped the item and reported it as taken in (VENTURE #1020).
 */
gboolean clawt_config_list_add(YamlNode *root, const gchar *section, YamlNode *item,
                               GError **error);

/*
 * A count that moves with every change to any configuration.  Something
 * worked out from a configuration is still true while it stands still.
 */
guint clawt_config_edits(void);

/*
 * Every value in the config at @root that names the agent @from, made to
 * name @to: what the schema flags CLAWT_SCHEMA_FLAG_AGENT_REF, a routine's
 * condition tree and the federation rules.  Not the agent's own `id`.
 * `agent rename` and a fleet pack that renames an agent on its way in are
 * the same change to everything that names one.  Returns how many.
 */
guint clawt_config_rename_references(YamlNode *root, const gchar *from,
                                     const gchar *to);

/*
 * Whether anything in @config names the agent @id, or with @team the team
 * @id, one that is not there included: an integration's list, a mount's, a
 * room, a routine's condition, a federation rule.  An item that comes in
 * under that name gets what was meant for it.
 */
gboolean clawt_config_names(ClawtConfig *config, const gchar *id,
                            gboolean team);

/*
 * Whether @routine is one the daemon could run as it says, judged as a
 * whole: `when` with `conditional`, durations, dates, limits, the tree.
 * The error names the routine and the key.
 */
gboolean clawt_routine_check(ClawtRoutine *routine, GError **error);

/*
 * Whether the runner ever looks at @routine's schedule: a conditional one
 * with no readable `when` or `every` is never due.  Narrower than
 * clawt_routine_check(), which also names what the runner reads past.
 */
gboolean clawt_routine_check_wakes(ClawtRoutine *routine, GError **error);

/*
 * Whether its schedule, `at`, `weekday` and `cron` are ones
 * clawt_cron_from_preset() takes exactly as they are written.
 */
gboolean clawt_routine_check_schedule(ClawtRoutine *routine, GError **error);

/* A copy of @self that is in no config, for judging an edit before it is made. */
ClawtRoutine *clawt_routine_draft(ClawtRoutine *self);

G_END_DECLS
