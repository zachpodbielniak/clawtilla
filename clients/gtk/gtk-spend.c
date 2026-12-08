/*
 * gtk-spend.c - The Spend page (a placeholder until the charts land)
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * CLAWT_PAGE_SPEND is in the library so the page has its place under
 * Work, after Fleet, and every client's page switch -- which has no
 * `default:` on purpose -- names it.  The page itself draws the model
 * clawt_usage_chart_model() builds from usage.ledger (docs/spending.org,
 * "The Spend page"); until it does, it says where the figures are now
 * rather than opening onto an empty box.
 */

#include "clawt-window-private.h"

GtkWidget *
clawt_gtk_build_spend_page(ClawtWindow *self)
{
    GtkWidget *page = adw_status_page_new();

    adw_status_page_set_title(ADW_STATUS_PAGE(page), "Spend");
    adw_status_page_set_description(ADW_STATUS_PAGE(page),
        "Charts of what the fleet spent are not drawn here yet. "
        "Settings \xe2\x86\x92 Spending has the ledger, and Fleet ranks "
        "the agents.");

    return page;
}
