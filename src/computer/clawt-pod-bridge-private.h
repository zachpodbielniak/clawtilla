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

G_END_DECLS
