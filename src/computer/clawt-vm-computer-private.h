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
 * not have, so the step of it that matters to VENTURE #86 -- giving the
 * definition a fresh VNC password -- is reachable on its own, the whole
 * start and stop can be driven against a stand-in for libvirt (VENTURE
 * #129), and the daemon's viewer verbs can be shown a VM whose console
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
 * @password: (out) (transfer full) (nullable): the fresh password, or
 *   %NULL when @xml has no VNC console
 * @error: (out) (optional): return location for a #GError
 *
 * The first step of creating a stopped libvirt guest: makes a fresh
 * password and returns @xml with it in the VNC console.  Nothing is kept:
 * not on disk and not in what clawt_vm_computer_dup_vnc_password()
 * answers.  The password becomes the computer's only once the guest has
 * really been created with it (VENTURE #129) -- a start that fails, or a
 * guest that was already up, must not leave a secret behind that the
 * live VNC server does not know.
 *
 * @xml with no VNC console comes back unchanged and @password %NULL.
 *
 * Returns: (transfer full) (nullable): the XML to define, or %NULL with
 *   @error set
 */
gchar *clawt_vm_computer_prepare_vnc(ClawtVmComputer  *self,
                                     const gchar      *xml,
                                     gchar           **password,
                                     GError          **error);

/**
 * ClawtVmLibvirtFunc:
 * @self: the computer asking
 * @action: the vm_virtmanager handler, e.g. "get_info" or "start"
 * @params: (element-type utf8 utf8): the handler's named arguments
 * @user_data: what clawt_vm_computer_test_set_libvirt() was given
 * @error: (out) (optional): return location for a #GError
 *
 * Stands in for podomation's vm_virtmanager module in a test.
 *
 * Returns: (transfer full) (nullable) (element-type utf8 utf8): the
 *   handler's result, or %NULL with @error set for a call libvirt refused
 */
typedef GHashTable *(*ClawtVmLibvirtFunc)(ClawtVmComputer  *self,
                                          const gchar      *action,
                                          GHashTable       *params,
                                          gpointer          user_data,
                                          GError          **error);

/**
 * clawt_vm_computer_test_set_libvirt:
 * @self: a #ClawtVmComputer
 * @func: (nullable) (scope forever): what answers every libvirt call, or
 *   %NULL for the pod bridge again
 * @user_data: (closure func): passed to @func
 *
 * Test only.  Every call the libvirt backend makes -- list_domains,
 * get_info, get_xml, define_xml, start, resume, shutdown, destroy -- goes
 * to @func instead of to the pod bridge, so a start or a stop can be
 * shown against a guest in any state libvirt reports without a libvirtd.
 */
void clawt_vm_computer_test_set_libvirt(ClawtVmComputer    *self,
                                        ClawtVmLibvirtFunc  func,
                                        gpointer            user_data);

/**
 * clawt_vm_computer_test_set_session_timeout:
 * @self: a #ClawtVmComputer
 * @seconds: how long one command in the guest's session may take
 *
 * Test only, so that a guest which never answers is shown to be given up
 * on without a test that takes as long as the real deadline.
 */
void clawt_vm_computer_test_set_session_timeout(ClawtVmComputer *self,
                                                guint            seconds);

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
