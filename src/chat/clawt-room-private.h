/*
 * clawt-room-private.h - Transcript lines that could not be written yet
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * For the room manager alone: not in <clawtilla.h>.
 */

#pragma once

#include <glib.h>

G_BEGIN_DECLS

/* Has the store writer try them once more: a flush after it waits for
 * that one try, however long the shortage lasts. */
void clawt_room_unwritten_try(void);

/* On the store writer: those of the transcript at @path are not wanted. */
void clawt_room_unwritten_forget(const gchar *path);

G_END_DECLS
