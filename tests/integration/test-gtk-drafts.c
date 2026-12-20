/*
 * test-gtk-drafts.c - What somebody typed survives a list being rebuilt
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * An integration target (make test-gtk-drafts), not part of the hermetic
 * suite: GTK needs a display.  Run it under Xvfb; it needs no daemon.
 *
 * VENTURE #797.  The Activity page is rebuilt on every turn.step and
 * every ten seconds, and the Decisions page on every decision.* event, so
 * a steer half typed, an answer, a review note and any card left open
 * went with the rows.  Both pages now read what was in the list before
 * they clear it and put it back into the rows they make; this is that
 * round trip, on real widgets with the keyboard in one of them.
 */

#include "clawt-gtk.h"
#include "clawt-window-private.h"

#include <adwaita.h>
#include <clawtilla.h>

#define TEST_WAIT_USEC (5 * G_USEC_PER_SEC)

/* A decision card as the page builds it: a keyed card and a keyed entry. */
static GtkWidget *
card(const gchar *id, GtkWidget **out_entry)
{
	GtkWidget *row = adw_expander_row_new();
	GtkWidget *entry = adw_entry_row_new();
	g_autofree gchar *row_key = g_strconcat("decision:", id, NULL);
	g_autofree gchar *entry_key = g_strconcat("answer:", id, NULL);

	adw_preferences_row_set_title(ADW_PREFERENCES_ROW(row), id);
	adw_preferences_row_set_title(ADW_PREFERENCES_ROW(entry), "Answer");
	clawt_gtk_draft_key(row, row_key);
	clawt_gtk_draft_key(entry, entry_key);
	adw_expander_row_add_row(ADW_EXPANDER_ROW(row), entry);

	if (out_entry != NULL)
		*out_entry = entry;

	return row;
}

static void
iterate_until_mapped(GtkWidget *widget)
{
	gint64 until = g_get_monotonic_time() + TEST_WAIT_USEC;

	while (!gtk_widget_get_mapped(widget) &&
	       g_get_monotonic_time() < until)
		g_main_context_iteration(NULL, FALSE);
}

static void
test_a_rebuild_keeps_what_was_typed(void)
{
	GtkWidget *window = gtk_window_new();
	GtkListBox *list = GTK_LIST_BOX(gtk_list_box_new());
	GtkWidget *entry = NULL;
	GtkWidget *other = NULL;
	GtkWidget *fresh = NULL;
	GtkWidget *row;
	g_autoptr(ClawtGtkDrafts) drafts = NULL;

	gtk_window_set_default_size(GTK_WINDOW(window), 640, 480);
	gtk_window_set_child(GTK_WINDOW(window), GTK_WIDGET(list));

	row = card("a", &entry);
	gtk_list_box_append(list, row);
	gtk_list_box_append(list, card("b", &other));
	gtk_window_present(GTK_WINDOW(window));
	iterate_until_mapped(window);

	adw_expander_row_set_expanded(ADW_EXPANDER_ROW(row), TRUE);
	iterate_until_mapped(entry);
	gtk_editable_set_text(GTK_EDITABLE(entry), "neither, do X");
	g_assert_true(gtk_widget_grab_focus(entry));
	while (g_main_context_iteration(NULL, FALSE))
		;
	gtk_editable_set_position(GTK_EDITABLE(entry), 7);

	/* The page's own order: read out, clear, rebuild, put back. */
	drafts = clawt_gtk_drafts_capture(GTK_WIDGET(list));
	clawt_gtk_clear_list(list);

	gtk_list_box_append(list, card("b", &other));
	row = card("a", &fresh);
	gtk_list_box_append(list, row);
	clawt_gtk_drafts_restore(drafts, GTK_WIDGET(list));

	g_assert_cmpstr(gtk_editable_get_text(GTK_EDITABLE(fresh)), ==,
	                "neither, do X");
	g_assert_cmpstr(gtk_editable_get_text(GTK_EDITABLE(other)), ==, "");
	g_assert_true(adw_expander_row_get_expanded(ADW_EXPANDER_ROW(row)));

	iterate_until_mapped(fresh);
	while (g_main_context_iteration(NULL, FALSE))
		;
	g_assert_true(gtk_widget_is_ancestor(
		gtk_root_get_focus(GTK_ROOT(window)), fresh) ||
		gtk_root_get_focus(GTK_ROOT(window)) == fresh);
	g_assert_cmpint(gtk_editable_get_position(GTK_EDITABLE(fresh)), ==, 7);

	gtk_window_destroy(GTK_WINDOW(window));
}

int
main(int argc, char **argv)
{
	gtk_test_init(&argc, &argv, NULL);
	adw_init();

	g_test_add_func("/gtk/drafts/rebuild-keeps-what-was-typed",
	                test_a_rebuild_keeps_what_was_typed);

	return g_test_run();
}
