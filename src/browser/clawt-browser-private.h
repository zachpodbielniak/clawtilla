/*
 * clawt-browser-private.h - Standing other programs in for a browser
 *   session's own, for a test
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * Deliberately absent from <clawtilla.h> and from PUBLIC_HEADERS.  A
 * transport (clawt_browser_set_transport()) replaces everything below the
 * control calls, so nothing using one can see how the browser itself is
 * started -- and for a gated agent that is the whole of the protection.
 * With these, tests/test-browser-gate.c starts a real session, box and
 * relay and all, whose X server and browser are the test binary.
 */

#pragma once

#if !defined(CLAWT_INSIDE) && !defined(CLAWT_COMPILATION)
#error "Only <clawtilla.h> can be included directly."
#endif

#include <glib-object.h>

#include "browser/clawt-browser.h"

G_BEGIN_DECLS

/**
 * clawt_browser_test_set_programs: (skip)
 * @self: a #ClawtBrowser, not started
 * @xvfb: run in place of Xvfb
 * @gsurf: run in place of gsurf, in any build and at any version
 * @relay: run in place of clawtilla-relay
 * @x11_dir: where @xvfb puts its `X<display>` socket, in place of
 *   /tmp/.X11-unix
 */
void clawt_browser_test_set_programs(ClawtBrowser *self,
                                     const gchar  *xvfb,
                                     const gchar  *gsurf,
                                     const gchar  *relay,
                                     const gchar  *x11_dir);

G_END_DECLS
