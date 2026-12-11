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

/*
 * A test seam: called with each state directory as
 * clawt_usage_database_paths() is about to list it, on whichever thread
 * does the listing.  A test uses it to see that thread, or to make the
 * listing slow.  %NULL removes it.  Not for production use.
 */
typedef void (*ClawtUsageScanHook)(const gchar *state_dir,
                                   gpointer     user_data);

void clawt_usage_set_scan_hook(ClawtUsageScanHook hook, gpointer user_data);

G_END_DECLS
