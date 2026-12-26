/*
 * clawt-call-portrait.h - The agent's own picture on a call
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

#include <glib.h>
#include <json-glib/json-glib.h>

G_BEGIN_DECLS

/* Wide, because a call shows a camera in a wide tile and cuts off the rest. */
#define CLAWT_CALL_PORTRAIT_WIDTH  (640)
#define CLAWT_CALL_PORTRAIT_HEIGHT (360)

/**
 * ClawtCallPortrait: (skip)
 *
 * An agent's face as a camera picture: the one every client draws, with a
 * mouth, or the agent's own picture with a ring that opens as it speaks.
 *
 * Since: 0.109.0
 */
typedef struct _ClawtCallPortrait ClawtCallPortrait;

/**
 * clawt_call_portrait_new: (skip)
 * @face: `id`, `name`, `face` and `color` as the agent's settings have
 *   them, and for its own picture `avatar`, `workspace`, `follow` and
 *   `max_bytes`, as clawt_avatar_read() takes them
 *
 * Returns: (transfer full): a portrait; clawt_call_portrait_free() it
 *
 * Since: 0.109.0
 */
ClawtCallPortrait *clawt_call_portrait_new(JsonObject *face);

/**
 * clawt_call_portrait_free: (skip)
 * @self: (nullable) (transfer full): a portrait
 *
 * Since: 0.109.0
 */
void clawt_call_portrait_free(ClawtCallPortrait *self);

/**
 * clawt_call_portrait_paint: (skip)
 * @self: a portrait
 * @now_ms: when, for the blinking
 * @mouth: how open its mouth is, 0 .. 1
 * @rgb: (out caller-allocates) (array): %CLAWT_CALL_PORTRAIT_WIDTH ×
 *   %CLAWT_CALL_PORTRAIT_HEIGHT pixels of three bytes, row by row
 *
 * Since: 0.109.0
 */
void clawt_call_portrait_paint(ClawtCallPortrait *self,
                               gint64             now_ms,
                               gdouble            mouth,
                               guint8            *rgb);

/**
 * clawt_call_portrait_draw: (skip)
 * @self: a portrait
 * @now_ms: when, for the blinking
 * @mouth: how open its mouth is, 0 .. 1
 * @error: (out) (optional): return location for a #GError
 *
 * Paints it and encodes it.  The first time it reads the agent's own
 * picture, so this belongs on a worker; one worker at a time.
 *
 * Returns: (transfer full) (nullable): a JPEG
 *
 * Since: 0.109.0
 */
GBytes *clawt_call_portrait_draw(ClawtCallPortrait  *self,
                                 gint64              now_ms,
                                 gdouble             mouth,
                                 GError            **error);

/**
 * clawt_call_picture_shrink: (skip)
 * @image: a PNG, JPEG or WebP
 * @side: the longest side the result may have
 * @error: (out) (optional): return location for a #GError
 *
 * Makes a picture a call can carry.  It waits for the work to be done, so
 * it belongs on a worker.
 *
 * Returns: (transfer full) (nullable): a JPEG
 *
 * Since: 0.109.0
 */
GBytes *clawt_call_picture_shrink(GBytes *image, guint side, GError **error);

G_END_DECLS
