/*
 * clawt-cron.h - When a routine is next due
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * The presets are sugar over cron rather than a second scheduler beside
 * it: "daily at 09:00" *is* `0 9 * * *`, and keeping them as separate
 * kinds of thing would mean two implementations of "when next", one of
 * which is exercised far less and is therefore the one that is wrong.
 *
 * Everything here is a pure function of a specification and a time, so
 * "what does this fire at" can be asserted on without waiting for it.
 * A scheduler tested by watching a clock is a scheduler tested once.
 */

#pragma once

#if !defined(CLAWT_INSIDE) && !defined(CLAWT_COMPILATION)
#error "Only <clawtilla.h> can be included directly."
#endif

#include <glib-object.h>

#include "clawt-types.h"

G_BEGIN_DECLS

/**
 * ClawtCron:
 *
 * A parsed five-field cron expression.
 */
typedef struct _ClawtCron ClawtCron;

#define CLAWT_TYPE_CRON (clawt_cron_get_type())

GType clawt_cron_get_type(void) G_GNUC_CONST;

/**
 * clawt_cron_parse:
 * @expression: five fields: minute hour day-of-month month day-of-week
 * @error: (out) (optional): return location for a #GError
 *
 * Understands `*`, a number, `a-b`, `a-b/step`, `*&#47;step`, and
 * comma-separated lists of any of those.  Month and weekday also take
 * three-letter names.  Sunday is both 0 and 7, as everywhere else.
 *
 * Seconds are deliberately not a field.  A six-field expression is a
 * different dialect, and accepting both means a five-field one is
 * ambiguous -- `0 9 * * *` would be either nine in the morning or every
 * ninth minute depending on which we guessed.
 *
 * Returns: (transfer full) (nullable): the schedule, or %NULL
 */
ClawtCron *clawt_cron_parse(const gchar *expression, GError **error);

ClawtCron *clawt_cron_copy(ClawtCron *self);
void       clawt_cron_free(ClawtCron *self);

/**
 * clawt_cron_next:
 * @self: a #ClawtCron
 * @after: the time to search from, exclusive
 *
 * The first minute strictly after @after that this fires on.
 *
 * Local time, because a person who wrote 09:00 means nine o'clock where
 * they are.  That has the usual consequences twice a year: an hour that
 * does not exist is skipped, and one that happens twice fires twice.
 * Both are what every other cron does, and the alternative -- silently
 * running everything in UTC -- is a schedule that is an hour wrong for
 * half the year.
 *
 * Returns: (transfer full) (nullable): the next time, or %NULL if it
 *   cannot fire within four years (a date such as 30 February)
 */
GDateTime *clawt_cron_next(ClawtCron *self, GDateTime *after);

/**
 * clawt_cron_between:
 * @self: a #ClawtCron
 * @from: the start of the window, inclusive
 * @to: the end of the window, exclusive
 * @max: the most runs to return; the search stops one past it
 * @out_truncated: (out) (optional): set to %TRUE when there were more
 *   than @max runs in the window
 *
 * Every run in [@from, @to), in order (since 0.78.0).
 *
 * Built from clawt_cron_next() and nothing else, so a calendar and the
 * scheduler cannot disagree about when something fires -- including
 * twice a year, when an hour that does not exist is skipped and one that
 * happens twice yields two runs.
 *
 * Returns: (transfer full) (element-type GDateTime): the runs, in local
 *   time
 */
GPtrArray *clawt_cron_between(ClawtCron *self, GDateTime *from,
                              GDateTime *to, guint max,
                              gboolean *out_truncated);

/**
 * clawt_cron_shortest_gap:
 * @self: a #ClawtCron
 * @after: where to start looking, exclusive
 * @runs: how many runs to look across (at least 2 to find a gap)
 *
 * The shortest time between two consecutive runs among the next @runs.
 *
 * Over runs rather than from the expression's fields, because the fields
 * do not say it: `0,1,2 9 * * *` is once a day by its hour and every
 * minute by its minutes, and `*&#47;7` wraps at the hour into a 4-minute
 * gap.  This is what a limit on how often something may wake is actually
 * about.
 *
 * Returns: the gap in seconds, or %G_MAXINT64 when fewer than two runs
 *   happen at all (a schedule for 30 February)
 */
gint64 clawt_cron_shortest_gap(ClawtCron *self, GDateTime *after, guint runs);

/**
 * clawt_cron_matches:
 * @self: a #ClawtCron
 * @when: a time
 *
 * Whether this fires on @when's minute.
 *
 * Returns: %TRUE if it does
 */
gboolean clawt_cron_matches(ClawtCron *self, GDateTime *when);

/**
 * clawt_cron_describe:
 * @self: a #ClawtCron
 *
 * The expression as it was written.
 *
 * Returns: (transfer none): the expression
 */
const gchar *clawt_cron_describe(ClawtCron *self);

/**
 * clawt_cron_leading_time:
 * @at: (nullable): a time of day as somebody wrote it
 *
 * The `H:MM` @at begins with, whatever follows it.  Only for a file that
 * was saved before clawt_cron_from_preset() refused text after the time:
 * its routine keeps running when it always has, and is warned about.
 *
 * Returns: (transfer full) (nullable): the time, or %NULL when @at does
 *   not begin with one
 */
gchar *clawt_cron_leading_time(const gchar *at);

/**
 * clawt_cron_from_preset:
 * @preset: manual, hourly, daily, weekdays, weekly or custom
 * @at: (nullable): a time of day such as `09:00`, 24-hour and nothing
 *   after it; blank is the default of `routines.at`
 * @weekday: (nullable): for `weekly`, a day such as `monday` or `mon`
 * @custom: (nullable): for `custom`, the expression itself
 * @error: (out) (optional): return location for a #GError
 *
 * Turns a preset into the expression it means.
 *
 * `manual` returns %NULL with no error set: a routine that only runs
 * when asked has no next time, which is a perfectly good answer and not
 * a failure to compute one.
 *
 * Returns: (transfer full) (nullable): the expression
 */
gchar *clawt_cron_from_preset(const gchar  *preset,
                              const gchar  *at,
                              const gchar  *weekday,
                              const gchar  *custom,
                              GError      **error);

G_DEFINE_AUTOPTR_CLEANUP_FUNC(ClawtCron, clawt_cron_free)

G_END_DECLS
