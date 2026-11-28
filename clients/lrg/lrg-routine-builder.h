/*
 * lrg-routine-builder.h - The conditional routine builder in lrg
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 */

#pragma once

#include "clawt-lrg.h"

G_BEGIN_DECLS

void clawt_lrg_open_conditional(ClawtLrgApp *app, JsonObject *existing);
void clawt_lrg_routines_refresh(ClawtLrgApp *app);

G_END_DECLS
