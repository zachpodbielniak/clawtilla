/*
 * gtk-routine-builder.h - The conditional routine builder
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * The simple editor stays in gtk-routines.c. This is the other choice
 * on New routine, and the editor an existing conditional routine opens.
 */

#pragma once

#include "clawt-window-private.h"

G_BEGIN_DECLS

void clawt_gtk_choose_new_routine(ClawtWindow *self);
void clawt_gtk_open_conditional_routine(ClawtWindow *self,
					JsonObject  *existing);

G_END_DECLS
