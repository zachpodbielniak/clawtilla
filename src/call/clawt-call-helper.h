/*
 * clawt-call-helper.h - Finding and starting clawtilla-call
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 */

#pragma once

#if !defined(CLAWT_INSIDE) && !defined(CLAWT_COMPILATION)
#error "Only <clawtilla.h> can be included directly."
#endif

#include <gio/gio.h>

G_BEGIN_DECLS

/**
 * clawt_call_helper_find:
 *
 * clawtilla-call: beside the running program, one directory up, then on
 * PATH.
 *
 * Returns: (transfer full) (nullable): its path
 *
 * Since: 0.107.0
 */
gchar *clawt_call_helper_find(void);

/**
 * clawt_call_helper_start:
 * @program: clawtilla-call's path
 * @notes: (out) (transfer full): the connection for notes
 * @media: (out) (transfer full): the connection for media
 * @error: (out) (optional): return location for a #GError
 *
 * Starts a helper for one call.  It dies with this process, and is given
 * the environment an agent's processes are, never this one's.
 *
 * Returns: (transfer full) (nullable): the helper
 *
 * Since: 0.107.0
 */
GSubprocess *clawt_call_helper_start(const gchar        *program,
                                     GSocketConnection **notes,
                                     GSocketConnection **media,
                                     GError            **error);

/**
 * clawt_call_helper_start_check:
 * @program: clawtilla-call's path
 * @error: (out) (optional): return location for a #GError
 *
 * Starts a helper that tries the speech services it is told of on its
 * standard input, as one JSON object with `hear` and `speak`, and answers
 * on its standard output as clawt_call_check_finish() does.
 *
 * Returns: (transfer full) (nullable): the helper
 *
 * Since: 0.107.0
 */
GSubprocess *clawt_call_helper_start_check(const gchar  *program,
                                           GError      **error);

G_END_DECLS
