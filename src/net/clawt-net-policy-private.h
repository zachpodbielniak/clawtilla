/*
 * clawt-net-policy-private.h - What a test may say about this machine's network
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 */

#pragma once

#include <glib.h>

G_BEGIN_DECLS

/*
 * clawt_net_policy_set_interfaces:
 * @interfaces: (nullable): "address/prefix" for each interface address, or
 *   NULL for the machine's real ones
 *
 * What clawt_net_address_classify_here() takes this machine's interfaces
 * to be.  For tests, which cannot have a public address of their own, and
 * called before anything else uses it: there is no lock.
 */
void
clawt_net_policy_set_interfaces(
	const gchar * const *interfaces
);

G_END_DECLS
