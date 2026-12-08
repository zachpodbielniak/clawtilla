/*
 * lrg-spend.c - The Spend page (a placeholder until the charts land)
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * Mirrors clients/gtk/gtk-spend.c.  CLAWT_PAGE_SPEND is in the library
 * so the page has its place under Work, after Fleet, and
 * clawt_lrg_page_for() -- no `default:` -- names it.  The page draws the
 * model clawt_usage_chart_model() builds from usage.ledger
 * (docs/spending.org, "The Spend page"); until it does, it says where
 * the figures are now.
 */

#include "clawt-lrg.h"

static LrgWidget *
build(ClawtLrgApp *app)
{
    LrgWidget *page = clawt_lrg_page_new("Spend",
                                         "What the fleet spent, charted");

    clawt_lrg_take(clawt_lrg_page_body(page),
                   clawt_lrg_paragraph("Charts of what the fleet spent are "
                                       "not drawn here yet. Settings \xe2\x86\x92 "
                                       "Spending has the ledger, and Fleet "
                                       "ranks the agents.", "muted"));

    return page;
}

static const ClawtLrgPage page_impl = {
    CLAWT_PAGE_SPEND, build, NULL, NULL
};

const ClawtLrgPage *
clawt_lrg_spend_page(void)
{
    return &page_impl;
}
