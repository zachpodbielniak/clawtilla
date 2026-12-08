/*
 * web-spend.c - The Spend page (a placeholder until the charts land)
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * Mirrors clients/gtk/gtk-spend.c.  CLAWT_PAGE_SPEND is in the library
 * so the page has its place under Work, after Fleet, and the view
 * switch -- no `default:` -- names it.  The page draws the model
 * clawt_usage_chart_model() builds from usage.ledger (docs/spending.org,
 * "The Spend page"); until it does, it says where the figures are now.
 */

#include "web-pages.h"

HtmxElement *
clawt_web_spend_body(ClawtWebApp *app, const gchar *agent_id)
{
    g_autoptr(HtmxElement) view = HTMX_ELEMENT(htmx_main_new());
    g_autoptr(HtmxDiv) pad = htmx_div_new();

    htmx_element_add_class(view, "view");
    htmx_element_add_class(HTMX_ELEMENT(pad), "view-pad");

    clawt_web_add(pad, clawt_web_section_title("Spend"));
    clawt_web_add(pad, clawt_web_empty(
        "Charts of what the fleet spent are not drawn here yet",
        "Settings \xe2\x86\x92 Spending has the ledger, and Fleet ranks the "
        "agents."));

    htmx_node_add_child(HTMX_NODE(view), HTMX_NODE(pad));
    return g_steal_pointer(&view);
}
