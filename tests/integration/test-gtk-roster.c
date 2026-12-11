/*
 * test-gtk-roster.c - The GTK sidebar's waiting dots, on a real display
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * An integration target (make test-gtk-roster), not part of the hermetic
 * suite: GTK needs a display.  Run it under Xvfb or a nested session; it
 * needs no daemon.  The ticker and the words are tested without a display
 * in tests/test-roster.c -- this covers what GTK adds: the dots label
 * cycling through its five frames on the window's one timeout, staying
 * four characters wide, letting go of the ticker when the label goes, and
 * the timeout being removed once no row waits (#198 #306).
 */

#include "clawt-gtk.h"
#include "clawt-window-private.h"

#include <adwaita.h>
#include <clawtilla.h>

/* Runs the default context until @label shows @want, or gives up. */
static gboolean
wait_for_text(GtkWidget *label, const gchar *want)
{
	gint64 deadline = g_get_monotonic_time() + 3 * G_USEC_PER_SEC;

	while (g_get_monotonic_time() < deadline) {
		if (g_strcmp0(gtk_label_get_text(GTK_LABEL(label)), want) == 0)
			return TRUE;
		g_main_context_iteration(NULL, TRUE);
	}

	return FALSE;
}

/*
 * The label follows the ticker through '' . .. ... .... and round, at a
 * fixed width; a second label on the same ticker moves in step (one
 * timeout for every row); and the ticker is gone from the context once
 * nobody wants it.
 */
static void
test_dots_cycle_and_stop(void)
{
	g_autoptr(ClawtRosterTicker) ticker = clawt_roster_ticker_new(NULL, 10);
	GtkWidget *row = g_object_ref_sink(
		clawt_gtk_roster_dots_new(ticker, "clawt-waiting",
		                          "waiting 12m: wait: gate int6"));
	GtkWidget *head = g_object_ref_sink(
		clawt_gtk_roster_dots_new(ticker, "clawt-team-waiting", NULL));
	static const gchar *const frames[] = { ".", "..", "...", "....", "" };
	guint i;

	g_assert_cmpstr(gtk_label_get_text(GTK_LABEL(row)), ==, "");
	g_assert_cmpint(gtk_label_get_width_chars(GTK_LABEL(row)), ==,
	                CLAWT_ROSTER_DOTS_WIDTH);
	g_assert_true(gtk_widget_has_css_class(row, "clawt-waiting"));
	g_assert_true(gtk_widget_has_css_class(row, "clawt-waiting-dots"));
	g_assert_true(gtk_widget_has_css_class(head, "clawt-team-waiting"));
	g_assert_cmpstr(gtk_widget_get_tooltip_text(row), ==,
	                "waiting 12m: wait: gate int6");

	clawt_roster_ticker_set_wanted(ticker, TRUE);

	for (i = 0; i < G_N_ELEMENTS(frames); i++) {
		g_assert_true(wait_for_text(row, frames[i]));
		g_assert_cmpstr(gtk_label_get_text(GTK_LABEL(head)), ==,
		                gtk_label_get_text(GTK_LABEL(row)));
	}

	/* nobody waiting: the timeout is removed and the dots hold still */
	clawt_roster_ticker_set_wanted(ticker, FALSE);
	g_assert_false(clawt_roster_ticker_is_running(ticker));
	g_assert_null(g_main_context_find_source_by_funcs_user_data(
		g_main_context_default(), &g_timeout_funcs, ticker));

	/* a label that goes lets go: no handler left to call into it */
	g_object_unref(head);
	g_assert_cmpuint(g_signal_handlers_disconnect_matched(
		ticker, G_SIGNAL_MATCH_DATA, 0, 0, NULL, NULL, head), ==, 0);
	g_object_unref(row);
}

int
main(int argc, char **argv)
{
	gtk_test_init(&argc, &argv, NULL);
	adw_init();

	g_test_add_func("/gtk/roster/dots-cycle-and-stop",
	                test_dots_cycle_and_stop);

	return g_test_run();
}
