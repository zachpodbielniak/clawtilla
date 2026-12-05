/*
 * clawt-session-brief.h - What a fresh session is told first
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

#include "chat/clawt-room-manager.h"
#include "task/clawt-task-manager.h"

G_BEGIN_DECLS

/* At most this many open tasks, newest first; the rest are counted. */
#define CLAWT_SESSION_BRIEF_MAX_TASKS 20

/* At most this many rooms, the most recently spoken to first. */
#define CLAWT_SESSION_BRIEF_MAX_ROOMS 12

/**
 * clawt_session_brief_compose:
 * @tasks: (nullable): the fleet's tasks
 * @rooms: (nullable): the fleet's rooms
 * @agent_id: the agent starting a fresh session
 *
 * The note a fresh session opens with, in place of the history it no
 * longer has: every open task @agent_id was assigned or delegated, with
 * its latest progress note, and the last thing said to it in each room
 * it is in -- by a person or a peer if anybody has spoken there, else
 * clawtilla's last notice.  Nothing the agent said itself.
 *
 * This is all a fresh session knows, so nothing open is left out
 * silently: the newest %CLAWT_SESSION_BRIEF_MAX_TASKS tasks and the
 * %CLAWT_SESSION_BRIEF_MAX_ROOMS most recent rooms are listed, and the
 * rest are counted ("... and N older").  Each line's length is capped,
 * and every quoted part goes through clawt_preamble_escape_all().
 *
 * Returns: (transfer full): the brief
 */
gchar *clawt_session_brief_compose(ClawtTaskManager *tasks,
                                   ClawtRoomManager *rooms,
                                   const gchar      *agent_id);

G_END_DECLS
