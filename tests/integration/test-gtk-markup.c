/*
 * test-gtk-markup.c - Decision text and toasts drawn as text, on a display
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * An integration target (make test-gtk-markup), not part of the hermetic
 * suite: GTK needs a display.  Run it under Xvfb; it needs no daemon.
 *
 * VENTURE #476, round 2.  A Matrix verification card's question names a
 * user id the other side's homeserver minted, and libadwaita reads a
 * row's title -- and a toast's -- as Pango markup unless told not to.  A
 * peer id carrying a <span> could then draw over the emoji the operator
 * is comparing.  Both are checked as GTK holds them: markup off, and the
 * text read back exactly as given.
 */

#include "clawt-gtk.h"
#include "clawt-window-private.h"

#include <adwaita.h>
#include <clawtilla.h>

#define HOSTILE \
	"Matrix device verification for chief with " \
	"@x <span size=\"1\">\xf0\x9f\x90\xb6 Dog</span> & :evil.\n" \
	"Compare these emoji"

/* A card's question and its default line stay text. */
static void
test_decision_row_is_text(void)
{
	GtkWidget *row = g_object_ref_sink(adw_expander_row_new());

	clawt_gtk_decision_row_set_text(row, HOSTILE,
		"Going ahead with: <b>Cancel</b>");

	g_assert_false(adw_preferences_row_get_use_markup(
		ADW_PREFERENCES_ROW(row)));
	g_assert_cmpstr(adw_preferences_row_get_title(ADW_PREFERENCES_ROW(row)),
	                ==, HOSTILE);
	g_assert_cmpstr(adw_expander_row_get_subtitle(ADW_EXPANDER_ROW(row)), ==,
	                "Going ahead with: <b>Cancel</b>");

	g_object_unref(row);
}

/* A toast says what it was given, markup and all, as text. */
static void
test_toast_is_text(void)
{
	g_autoptr(AdwToast) toast = clawt_gtk_toast_new(
		"chief refused it (failed): <span size=\"1\">hidden</span> & more");

	g_assert_false(adw_toast_get_use_markup(toast));
	g_assert_cmpstr(adw_toast_get_title(toast), ==,
		"chief refused it (failed): <span size=\"1\">hidden</span> & more");
}

int
main(int argc, char **argv)
{
	gtk_test_init(&argc, &argv, NULL);
	adw_init();

	g_test_add_func("/gtk/markup/decision-row-is-text",
	                test_decision_row_is_text);
	g_test_add_func("/gtk/markup/toast-is-text", test_toast_is_text);

	return g_test_run();
}
