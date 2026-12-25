/*
 * clawt-room-private.h - Transcript lines that could not be written yet
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * For the room manager and a rename: not in <clawtilla.h>.
 */

#pragma once

#include <glib.h>

#include "chat/clawt-room.h"

G_BEGIN_DECLS

/* Has the store writer try them once more: a flush after it waits for
 * that one try, however long the shortage lasts. */
void clawt_room_unwritten_try(void);

/* On the store writer: those of the transcript at @path are not wanted. */
void clawt_room_unwritten_forget(const gchar *path);

/* Tries them once more, and answers whether every line said in the
 * transcript at @path is in it.  A line still waiting makes the file again
 * when there is room, so nobody may move or remove it before that.  Behind
 * what the store writer has queued: on it, or after a flush. */
gboolean clawt_room_unwritten_settle(const gchar *path);

/* (transfer none): what was said in @self, oldest first, not copied. */
GPtrArray *clawt_room_peek_messages(ClawtRoom *self);

/* Whether any line of any transcript waits for room. */
gboolean clawt_room_unwritten_any(void);

G_END_DECLS
