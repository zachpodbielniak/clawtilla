/*
 * clawt-session-dir-private.h - Test seam for session directories
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * Not installed and not introspected: the tests use it to prove that
 * every disk and git operation of VENTURE #213 runs off the daemon's
 * main context.
 */

#pragma once

#include <glib.h>

G_BEGIN_DECLS

/*
 * ClawtSessionDirIoHook:
 * @what: which operation is about to touch the disk ("make", "inspect",
 *   "trash", "list")
 * @path: the path it is about to touch
 * @user_data: what clawt_session_dir_set_io_hook() was given
 *
 * Called on the thread that is about to do the I/O, before it does it.
 */
typedef void (*ClawtSessionDirIoHook)(const gchar *what,
                                      const gchar *path,
                                      gpointer     user_data);

/*
 * clawt_session_dir_set_io_hook:
 * @hook: (nullable): the hook, or %NULL to remove it
 * @user_data: for @hook
 *
 * Installs a process-wide hook called before every operation in
 * clawt-session-dir.c that touches the disk.  For tests only.
 */
void clawt_session_dir_set_io_hook(ClawtSessionDirIoHook hook,
                                   gpointer              user_data);

/*
 * clawt_session_dir_set_off_for_tests:
 * @off: %TRUE to turn session directories off in this process
 *
 * With @off, clawt_session_dir_root_for() answers %NULL for every agent,
 * as `scratch_dir: none` would.  clawt_test_init() sets it, so the test
 * suites whose subject is something else see deliveries go out at once
 * rather than after a worker's round trip; tests/test-session-dir.c
 * turns it back on.  For tests only.
 */
void clawt_session_dir_set_off_for_tests(gboolean off);

G_END_DECLS
