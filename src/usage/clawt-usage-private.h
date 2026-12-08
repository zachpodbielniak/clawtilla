/*
 * clawt-usage-private.h - What the usage readers share, inside the library
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * Not scanned and not installed.  One spelling of a number for the
 * ledger's rows and the Spend page's cards, so the two cannot drift.
 */

#pragma once

#include <glib.h>

G_BEGIN_DECLS

/* 4210 -> "4,210": a column of token counts is read, not parsed */
G_GNUC_INTERNAL
gchar *clawt_usage_grouped_digits(gint64 value);

G_END_DECLS
