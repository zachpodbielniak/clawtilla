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

G_END_DECLS
