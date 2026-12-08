/*
 * clawt-rehearsal.h - A rehearsal's report, as every client reads it
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * VENTURE #148.  The daemon runs rehearsals (src/core/daemon-rehearsal.c)
 * and answers rehearsal.list and rehearsal.get with JSON whose member
 * names docs/ipc-protocol.org documents.  These are the readers of that
 * JSON every client shares -- the CLI's `rehearsal show`, and the GTK,
 * web and libregnum Rehearsals pages -- so the four say the same thing
 * about one report.
 */

#pragma once

#if !defined(CLAWT_INSIDE) && !defined(CLAWT_COMPILATION)
#error "Only <clawtilla.h> can be included directly."
#endif

#include <glib.h>
#include <json-glib/json-glib.h>

G_BEGIN_DECLS

/**
 * clawt_rehearsal_summary_line:
 * @summary: one entry of rehearsal.list's `rehearsals`, or a report
 *
 * One line: id, state, source, agent, spend against budget, and how many
 * calls were made (clawt_rehearsal_call_count(), so a report counts its
 * array), stubbed and contained.
 *
 * Returns: (transfer full): the line, without a newline
 *
 * Since: 0.82.0
 */
gchar *clawt_rehearsal_summary_line(JsonObject *summary);

/**
 * clawt_rehearsal_call_count:
 * @summary: one entry of rehearsal.list's `rehearsals`, or a report
 *
 * How many calls a rehearsal made, from either shape it arrives in.  In
 * a summary `calls` is that number; in rehearsal.get's report `calls` is
 * the array of the calls kept, and `calls_dropped` counts the ones past
 * the cap that were not -- so a report's count is the two added.  Read
 * as a number, a report's array was 0, and a finished rehearsal said
 * "0 calls" however many it had made.
 *
 * Returns: the number of calls, 0 when neither shape is there
 *
 * Since: 0.86.0
 */
gint64 clawt_rehearsal_call_count(JsonObject *summary);

/**
 * clawt_rehearsal_render_text:
 * @report: rehearsal.get's reply
 *
 * The whole report as text, in the order a person reads it: the summary
 * and how it ended; then what would have left the fleet (every stubbed
 * and contained call, with what it would have sent); every call; what
 * each copy concluded; what changed in each workspace; and the notes.
 *
 * Returns: (transfer full): the text
 *
 * Since: 0.82.0
 */
gchar *clawt_rehearsal_render_text(JsonObject *report);

/**
 * clawt_rehearsal_disposition_is_held:
 * @disposition: (nullable): a call's `disposition`
 *
 * Whether a call was answered without being made -- `stub` or
 * `contained` -- which is what a client highlights.
 *
 * Returns: %TRUE for a call that was not made
 *
 * Since: 0.82.0
 */
gboolean clawt_rehearsal_disposition_is_held(const gchar *disposition);

/**
 * clawt_rehearsal_state_is_running:
 * @state: (nullable): a rehearsal's `state`
 *
 * Returns: %TRUE for `preparing` and `running`: one a client may cancel,
 *   and may not remove
 *
 * Since: 0.82.0
 */
gboolean clawt_rehearsal_state_is_running(const gchar *state);

G_END_DECLS
