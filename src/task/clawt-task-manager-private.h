/*
 * clawt-task-manager-private.h - The restore a starting daemon reads
 * off its main thread
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * Not installed and not scanned.
 */

#pragma once

#include "clawtilla.h"

/*
 * clawt_task_manager_restore:
 * @self: a #ClawtTaskManager
 * @tasks: (element-type ClawtTask): what clawt_task_store_load_live()
 *   returned, read wherever the caller read it
 *
 * The second half of clawt_task_manager_load(): adopts a copy of each of
 * @tasks the manager does not already hold, silently.  A starting daemon
 * reads tasks.db on a worker (VENTURE #726) and hands the rows over here
 * on its main thread, so the read waits on no loop and the manager is
 * still only touched where it lives.
 *
 * Returns: how many tasks were restored
 */
guint clawt_task_manager_restore(ClawtTaskManager *self,
                                 GPtrArray        *tasks);
