/*
 * clawt-vm-computer-private.h - The VM's VNC password step, for a test
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * Deliberately absent from <clawtilla.h> and from PUBLIC_HEADERS: nothing
 * here is API.  A VM's start goes to libvirt, which the test suite does
 * not have, so the one step of it that matters to VENTURE #86 -- giving
 * the definition a fresh VNC password and keeping it -- is reachable on
 * its own, and the daemon's viewer verbs can be shown a VM whose console
 * has an address and a password without a guest behind it.
 *
 * There is no configuration key, environment variable or IPC frame that
 * reaches this.
 */

#pragma once

#if !defined(CLAWT_INSIDE) && !defined(CLAWT_COMPILATION)
#error "Only <clawtilla.h> can be included directly."
#endif

#include <glib-object.h>

#include "computer/clawt-vm-computer.h"

G_BEGIN_DECLS

/**
 * clawt_vm_computer_prepare_vnc:
 * @self: a #ClawtVmComputer
 * @xml: the domain's persistent definition, as libvirt dumps it
 * @error: (out) (optional): return location for a #GError
 *
 * What every start of a libvirt guest does before it starts it: makes a
 * fresh password, keeps it (0600, beside the overlay) for a daemon
 * restarted beside the running guest, makes it the one
 * clawt_vm_computer_dup_vnc_password() answers, and returns @xml with
 * the password in its VNC console.  @xml with no VNC console comes back
 * unchanged, and the computer then has no password to hand out.
 *
 * Returns: (transfer full) (nullable): the XML to define, or %NULL with
 *   @error set
 */
gchar *clawt_vm_computer_prepare_vnc(ClawtVmComputer  *self,
                                     const gchar      *xml,
                                     GError          **error);

/**
 * clawt_vm_computer_test_set_viewer:
 * @self: a #ClawtVmComputer
 * @uri: (nullable): the console's address
 * @password: (nullable): its password
 *
 * Test only.  What the observer and a start would have left behind for
 * a running guest.
 */
void clawt_vm_computer_test_set_viewer(ClawtVmComputer *self,
                                       const gchar     *uri,
                                       const gchar     *password);

G_END_DECLS
