/*
 * clawt-office-body.h - Which shipped default body an agent wears
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 */

#ifndef CLAWT_OFFICE_BODY_H
#define CLAWT_OFFICE_BODY_H

#if !defined(CLAWT_INSIDE) && !defined(CLAWT_COMPILATION)
#error "Only <clawtilla.h> can be included directly."
#endif

#include <glib-object.h>
#include <json-glib/json-glib.h>

G_BEGIN_DECLS

/**
 * clawt_office_body_distance:
 * @a: a colour, `#rrggbb`
 * @b: another, `#rrggbb`
 *
 * How far apart two colours look: the "redmean" weighted distance, which
 * tracks what an eye sees better than plain RGB at no cost -- plain RGB
 * puts a navy closer to a black than to a royal blue.
 *
 * Returns: the distance (0 for the same colour), or -1 when either is not
 *   `#rrggbb`
 */
gdouble clawt_office_body_distance(const gchar *a,
                                   const gchar *b);

/**
 * clawt_office_body_pick:
 * @color: (nullable): the agent's colour, `#rrggbb`, as agent.list and
 *   the office layout give it
 * @bodies: (nullable): the default bodies, as
 *   `office.characters` lists them under `bodies` -- each an object with
 *   `agent` (the body's id) and `palette`
 *
 * The body an agent with no character of its own wears: the one whose
 * outfit colour is closest to the agent's (clawt_office_body_distance()),
 * the first listed on a tie.  A colour that is not `#rrggbb` takes the
 * first body, so nobody is left without one.  Both clients ask this --
 * the drawn office and the web canvas -- so an agent is dressed the same
 * in each; an agent's own character always wins and is never passed here.
 *
 * Returns: (transfer none) (nullable): the chosen body's `agent`, borrowed
 *   from @bodies, or %NULL when there is no body with a palette
 */
const gchar *clawt_office_body_pick(const gchar *color,
                                    JsonArray   *bodies);

G_END_DECLS

#endif /* CLAWT_OFFICE_BODY_H */
