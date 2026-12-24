/*
 * clawt-pod-bridge-private.h - Pod bridge internals the tests reach
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 */

#pragma once

#include <glib.h>

G_BEGIN_DECLS

/* The a{sv} a module handler is given; floating.  NULL values are left out. */
GVariant *clawt_pod_bridge_params_to_variant(GHashTable *params);

/*
 * Where podomation's modules are looked for: @module_dir alone when one
 * is configured (daemon.pod_module_dir), else the places a build and an
 * install put them.  One answer for the bridge and for the pods.
 */
GStrv clawt_pod_module_search_path(const gchar *module_dir);

G_END_DECLS
