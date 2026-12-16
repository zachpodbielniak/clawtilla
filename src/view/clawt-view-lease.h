/*
 * clawt-view-lease.h - remote view: one room's offer, as both sides see it
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * A lease is what turning remote view on in one conversation makes: the
 * room, the agent that room belongs to, the endpoints the client offered
 * and whether the agent may drive, until a time.  The daemon keeps the
 * live ones (#ClawtViewDesk); a client reads them back from `view.list`
 * and the `view.offered`/`view.withdrawn` events into the same type, so
 * both clients draw the same thing from clawt_view_lease_tone() and
 * clawt_view_lease_label() rather than each deciding for itself.
 */

#ifndef CLAWT_VIEW_LEASE_H
#define CLAWT_VIEW_LEASE_H

#if !defined(CLAWT_INSIDE) && !defined(CLAWT_COMPILATION)
#error "Only <clawtilla.h> can be included directly."
#endif

#include <glib-object.h>
#include <json-glib/json-glib.h>
#include "../clawt-enums.h"

G_BEGIN_DECLS

/**
 * ClawtViewLease:
 *
 * An opaque, reference-counted, immutable record of one room's remote
 * view offer.
 *
 * Since: 0.93.0
 */
typedef struct _ClawtViewLease ClawtViewLease;

#define CLAWT_TYPE_VIEW_LEASE (clawt_view_lease_get_type())
GType clawt_view_lease_get_type(void) G_GNUC_CONST;

/**
 * clawt_view_lease_new:
 * @id: the lease's id
 * @room: the room it covers
 * @agent: the agent that room's tools are offered to
 * @endpoints: (transfer none): an array of `{name, tools:[...]}` objects
 * @drive: whether the agent may drive as well as observe
 * @expires_at: when it ends, in microseconds of real time
 *
 * Returns: (transfer full): a new lease
 */
ClawtViewLease *clawt_view_lease_new(const gchar *id,
                                     const gchar *room,
                                     const gchar *agent,
                                     JsonArray   *endpoints,
                                     gboolean     drive,
                                     gint64       expires_at);

/**
 * clawt_view_lease_new_from_json:
 * @object: a lease as clawt_view_lease_to_json() wrote it
 * @error: return location for a #GError
 *
 * Reads a lease back, strictly: a member of the wrong type is an error,
 * not a default, because a client that read `drive` as false when it
 * said true would draw "Observing" over a lease that can type.
 *
 * Returns: (transfer full) (nullable): the lease, or %NULL
 */
ClawtViewLease *clawt_view_lease_new_from_json(JsonObject  *object,
                                               GError     **error);

/**
 * clawt_view_lease_ref:
 * @self: a lease
 *
 * Returns: (transfer full): @self
 */
ClawtViewLease *clawt_view_lease_ref(ClawtViewLease *self);

/**
 * clawt_view_lease_unref:
 * @self: (transfer full): a lease
 */
void clawt_view_lease_unref(ClawtViewLease *self);

/**
 * clawt_view_lease_get_id:
 * @self: a lease
 *
 * Returns: (transfer none): the lease's id
 */
const gchar *clawt_view_lease_get_id(ClawtViewLease *self);

/**
 * clawt_view_lease_get_room:
 * @self: a lease
 *
 * Returns: (transfer none): the room it covers
 */
const gchar *clawt_view_lease_get_room(ClawtViewLease *self);

/**
 * clawt_view_lease_get_agent:
 * @self: a lease
 *
 * Returns: (transfer none): the agent it is offered to
 */
const gchar *clawt_view_lease_get_agent(ClawtViewLease *self);

/**
 * clawt_view_lease_get_drive:
 * @self: a lease
 *
 * Returns: %TRUE when the agent may drive
 */
gboolean clawt_view_lease_get_drive(ClawtViewLease *self);

/**
 * clawt_view_lease_get_expires_at:
 * @self: a lease
 *
 * Returns: when it ends, in microseconds of real time
 */
gint64 clawt_view_lease_get_expires_at(ClawtViewLease *self);

/**
 * clawt_view_lease_get_endpoints:
 * @self: a lease
 *
 * Returns: (transfer none): the offered endpoints, each
 *   `{name, tools:[{name, description, inputSchema}]}`
 */
JsonArray *clawt_view_lease_get_endpoints(ClawtViewLease *self);

/**
 * clawt_view_lease_has_endpoint:
 * @self: a lease
 * @name: an endpoint name
 *
 * Returns: %TRUE when @name was offered
 */
gboolean clawt_view_lease_has_endpoint(ClawtViewLease *self,
                                       const gchar    *name);

/**
 * clawt_view_lease_to_json:
 * @self: a lease
 * @with_tools: whether to include each endpoint's tool list (the events
 *   leave it out; `view.list` and `view_list_tools` put it in)
 *
 * Returns: (transfer full): the lease as an object
 */
JsonNode *clawt_view_lease_to_json(ClawtViewLease *self,
                                   gboolean        with_tools);

/**
 * clawt_view_lease_tone:
 * @self: (nullable): a lease, or %NULL for a room with none
 *
 * The one answer to "what colour is this room's composer": off, observe
 * or drive.  Both clients and the office draw from this.
 *
 * Returns: the tone
 */
ClawtViewTone clawt_view_lease_tone(ClawtViewLease *self);

/**
 * clawt_view_lease_label:
 * @self: (nullable): a lease
 *
 * What the banner says, in words as well as colour, so the difference
 * between watching and controlling never rests on colour alone:
 * "Remote view: AGENT is observing your screen until HH:MM" or
 * "... can control your screen ...".  %NULL for no lease.
 *
 * Returns: (transfer full) (nullable): the label
 */
gchar *clawt_view_lease_label(ClawtViewLease *self);

/**
 * clawt_view_tone_css_class:
 * @tone: a tone
 *
 * The style class both GTK and the web stylesheet would name the tone
 * by: `clawt-view-off`, `clawt-view-observe`, `clawt-view-drive`.
 *
 * Returns: (transfer none): the class name
 */
const gchar *clawt_view_tone_css_class(ClawtViewTone tone);

/**
 * clawt_view_tone_color:
 * @tone: a tone
 *
 * The colour a client paints a tone in, as `#rrggbb`, the same in every
 * palette and every client; white text on it reads at 4.5:1 or better.
 *
 * Returns: (transfer none) (nullable): the colour, or %NULL for off
 */
const gchar *clawt_view_tone_color(ClawtViewTone tone);

G_DEFINE_AUTOPTR_CLEANUP_FUNC(ClawtViewLease, clawt_view_lease_unref)

G_END_DECLS

#endif /* CLAWT_VIEW_LEASE_H */
