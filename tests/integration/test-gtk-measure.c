/*
 * test-gtk-measure.c - The chat column follows its width without writing
 * inside an allocation, and still in the same frame
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * An integration target (make test-gtk-measure), not part of the hermetic
 * suite: GTK needs a display.  Run it under Xvfb or a nested session with
 * a session bus; it needs no daemon.  The arithmetic of the measure is
 * tested without a display in tests/test-appearance.c -- this covers what
 * GTK adds (VENTURE #479).
 *
 * After a resize the transcript could go blank until a scroll or a
 * keystroke asked for another frame.  The follower wrote the clamps'
 * maximum-size from the scrolled window's page-size notify, which the
 * viewport emits from inside its own size_allocate after it has already
 * placed the clamp; whether the resize that write queues is acted on
 * before the paint depends on what else the pass is doing, and in the
 * full window it sometimes is not (GTK says "Trying to snapshot AdwClamp
 * ... without a current allocation").  Now the notify only owes a push,
 * made from the frame clock's ::layout once the allocation is over.
 *
 * So the tests pin three things:
 *
 *  - no clamp is written while the page-size notify is being emitted,
 *    which is the write the bug came from;
 *  - deferring it costs no frame: the first frame painted after a width
 *    change already shows the column, the wrapped paragraph and all,
 *    that the layout settles to;
 *  - a burst of width changes owes one push, not one per change, and a
 *    push owed when the window closes is never made.
 *
 * The width is changed by growing a sibling of the scrolled window
 * rather than by resizing the window: under Xvfb there is no window
 * manager to honour a resize, and either way the scrolled window learns
 * its width the same way -- in its own size_allocate, which is where the
 * adjustment's page-size is set and notified.
 */

#include "clawt-gtk.h"
#include "clawt-window-private.h"

#include <adwaita.h>
#include <clawtilla.h>
#include <string.h>

#define TEST_WAIT_USEC (3 * G_USEC_PER_SEC)

/*
 * A long paragraph, so that the column's width decides how many lines it
 * wraps to and a stale width shows up as a stale height as well.
 */
#define TEST_PROSE \
	"The column is a share of the window, so when the window changes " \
	"the column has to change with it, in the same frame, or the reader " \
	"is looking at words laid out for a window that no longer exists. " \
	"This sentence goes on for long enough to wrap several times at any " \
	"width the test gives it, which is the whole point of it."

/*
 * What a frame shows of the column: the clamp's limit, how wide the
 * transcript was allocated, and how big the wrapped paragraph is.
 */
typedef struct {
	gint maximum;
	gint transcript_width;
	gint label_width;
	gint label_height;
} Column;

typedef struct {
	ClawtWindow   *window;
	GtkWidget     *spacer;
	GtkWidget     *scroll;
	GtkWidget     *label;
	GdkFrameClock *clock;
	gulong         paint_id;

	/* frames painted, and what the last one showed */
	guint          frames;
	Column         painted;

	/* inside the page-size notify, and clamp writes made there */
	gboolean       in_page_notify;
	guint          writes_in_notify;
	guint          writes;

	/* the scrolled window's width with the spacer at 0, as allocated */
	gint           full_width;
} Fixture;

/*
 * The narrowest viewport any test asks for, and the screen that leaves
 * room for it.
 *
 * The measure is 100% of the viewport, floored at
 * CLAWT_APPEARANCE_MIN_MEASURE and never capped, so a viewport kept
 * above the floor moves the column by every pixel it moves.  The steps
 * are taken as shares of the width the window was actually given --
 * which is the screen's on a small Xvfb, where xvfb-run's default is
 * 640 wide and a window asks in vain for more -- so they land above the
 * floor on any screen at least TEST_MIN_FULL_WIDTH wide.
 */
#define TEST_MIN_VIEWPORT   (CLAWT_APPEARANCE_MIN_MEASURE + 40)
#define TEST_MIN_FULL_WIDTH (TEST_MIN_VIEWPORT + 40)

static Column
read_column(Fixture *fixture)
{
	Column column;

	column.maximum = adw_clamp_get_maximum_size(
		ADW_CLAMP(fixture->window->transcript_clamp));
	column.transcript_width =
		gtk_widget_get_width(GTK_WIDGET(fixture->window->transcript));
	column.label_width = gtk_widget_get_width(fixture->label);
	column.label_height = gtk_widget_get_height(fixture->label);

	return column;
}

/*
 * One per GdkFrameClock::after-paint: counts the frame and records what
 * it showed, so "the first frame after the change" is read as painted
 * rather than whenever the test next looks.
 */
static void
on_after_paint(GdkFrameClock *clock, gpointer user_data)
{
	Fixture *fixture = user_data;

	(void)clock;
	fixture->frames++;
	fixture->painted = read_column(fixture);
}

/* Brackets the page-size notify: connected before the follower ... */
static void
on_page_notify_begin(GObject *object, GParamSpec *spec, gpointer user_data)
{
	Fixture *fixture = user_data;

	(void)object;
	(void)spec;
	fixture->in_page_notify = TRUE;
}

/* ... and this one after it. */
static void
on_page_notify_end(GObject *object, GParamSpec *spec, gpointer user_data)
{
	Fixture *fixture = user_data;

	(void)object;
	(void)spec;
	fixture->in_page_notify = FALSE;
}

/* Every write of the transcript clamp's maximum-size, and where it was. */
static void
on_clamp_written(GObject *object, GParamSpec *spec, gpointer user_data)
{
	Fixture *fixture = user_data;

	(void)object;
	(void)spec;
	fixture->writes++;
	if (fixture->in_page_notify)
		fixture->writes_in_notify++;
}

/*
 * Runs the default context until @count more frames have been painted.
 * Returns %FALSE if they did not come.
 */
static gboolean
wait_frames(Fixture *fixture, guint count)
{
	guint target = fixture->frames + count;
	gint64 deadline = g_get_monotonic_time() + TEST_WAIT_USEC;

	while (fixture->frames < target) {
		if (g_get_monotonic_time() > deadline)
			return FALSE;
		g_main_context_iteration(NULL, FALSE);
		g_usleep(1000);
	}

	return TRUE;
}

/* Lets the layout have every frame it wants, forcing a few more. */
static void
settle(Fixture *fixture)
{
	guint i;

	for (i = 0; i < 6; i++) {
		gtk_widget_queue_draw(GTK_WIDGET(fixture->window));
		g_assert_true(wait_frames(fixture, 1));
	}
}

/*
 * The chat page's arrangement, with nothing else: a scrolled window
 * holding a clamp holding the transcript, the clamp following the
 * scrolled window through clawt_gtk_follow_viewport_width() exactly as
 * clawt_gtk_build_chat_page() does, beside a spacer the test can grow.
 */
static void
fixture_set_up(Fixture *fixture, gconstpointer data)
{
	GtkWidget *row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 0);
	GtkWidget *clamp = adw_clamp_new();
	GtkAdjustment *adjustment;
	gint64 deadline;

	(void)data;

	memset(fixture, 0, sizeof(*fixture));
	fixture->window = g_object_new(CLAWT_TYPE_WINDOW, NULL);
	fixture->window->appearance = clawt_appearance_new();
	clawt_appearance_set_measure(fixture->window->appearance,
	                             CLAWT_MEASURE_PERCENT, 100);

	fixture->spacer = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 0);
	gtk_box_append(GTK_BOX(row), fixture->spacer);

	fixture->scroll = gtk_scrolled_window_new();
	gtk_widget_set_hexpand(fixture->scroll, TRUE);
	gtk_widget_set_vexpand(fixture->scroll, TRUE);
	gtk_box_append(GTK_BOX(row), fixture->scroll);

	fixture->window->transcript =
		GTK_BOX(gtk_box_new(GTK_ORIENTATION_VERTICAL, 0));
	fixture->label = gtk_label_new(TEST_PROSE);
	gtk_label_set_wrap(GTK_LABEL(fixture->label), TRUE);
	gtk_label_set_xalign(GTK_LABEL(fixture->label), 0.0f);
	gtk_box_append(fixture->window->transcript, fixture->label);

	fixture->window->chat_scroll = fixture->scroll;
	fixture->window->transcript_clamp = clamp;

	/* the bracket's first half has to run before the follower */
	adjustment = gtk_scrolled_window_get_hadjustment(
		GTK_SCROLLED_WINDOW(fixture->scroll));
	g_signal_connect(adjustment, "notify::page-size",
	                 G_CALLBACK(on_page_notify_begin), fixture);
	clawt_gtk_follow_viewport_width(fixture->window, fixture->scroll);
	g_signal_connect_after(adjustment, "notify::page-size",
	                       G_CALLBACK(on_page_notify_end), fixture);

	adw_clamp_set_maximum_size(ADW_CLAMP(clamp),
	                           clawt_gtk_chat_measure(fixture->window));
	g_signal_connect(clamp, "notify::maximum-size",
	                 G_CALLBACK(on_clamp_written), fixture);
	adw_clamp_set_child(ADW_CLAMP(clamp),
	                    GTK_WIDGET(fixture->window->transcript));
	gtk_scrolled_window_set_child(GTK_SCROLLED_WINDOW(fixture->scroll),
	                              clamp);

	adw_application_window_set_content(
		ADW_APPLICATION_WINDOW(fixture->window), row);
	gtk_window_set_default_size(GTK_WINDOW(fixture->window), 1600, 600);
	gtk_window_present(GTK_WINDOW(fixture->window));

	/* mapped, so there is a frame clock to count */
	deadline = g_get_monotonic_time() + TEST_WAIT_USEC;
	while (!gtk_widget_get_mapped(GTK_WIDGET(fixture->window))
	       && g_get_monotonic_time() < deadline)
		g_main_context_iteration(NULL, TRUE);
	g_assert_true(gtk_widget_get_mapped(GTK_WIDGET(fixture->window)));

	fixture->clock = g_object_ref(
		gtk_widget_get_frame_clock(GTK_WIDGET(fixture->window)));
	fixture->paint_id = g_signal_connect(fixture->clock, "after-paint",
	                                     G_CALLBACK(on_after_paint),
	                                     fixture);
	settle(fixture);

	fixture->full_width = gtk_widget_get_width(fixture->scroll);
	g_test_message("viewport %d px wide with the spacer at 0",
	               fixture->full_width);
	if (fixture->full_width < TEST_MIN_FULL_WIDTH)
		g_error("the window was given %d px; these tests need a screen "
		        "at least %d px wide", fixture->full_width,
		        TEST_MIN_FULL_WIDTH);
}

/*
 * The spacer width that leaves the viewport @step @steps of the way from
 * its full width down to TEST_MIN_VIEWPORT: 0 is the full width, @steps
 * the narrowest.
 */
static gint
spacer_for(Fixture *fixture, gint step, gint steps)
{
	return (fixture->full_width - TEST_MIN_VIEWPORT) * step / steps;
}

static void
fixture_tear_down(Fixture *fixture, gconstpointer data)
{
	(void)data;

	/*
	 * A destroyed window's frame clock is disposed with its surface,
	 * which takes every handler off it -- this one included.
	 */
	if (fixture->paint_id != 0
	    && g_signal_handler_is_connected(fixture->clock, fixture->paint_id))
		g_signal_handler_disconnect(fixture->clock, fixture->paint_id);
	fixture->paint_id = 0;
	g_clear_object(&fixture->clock);

	if (fixture->window != NULL)
		gtk_window_destroy(GTK_WINDOW(fixture->window));
	fixture->window = NULL;
}

/*
 * Moves the spacer to @spacer pixels, lets ONE frame be painted, and
 * asserts that frame already showed the column the layout settles to --
 * and that the clamp was written, but never from inside the notify.
 */
static void
assert_one_frame(Fixture *fixture, gint spacer)
{
	Column first;
	Column settled;
	gint before;
	guint writes = fixture->writes;

	before = read_column(fixture).maximum;

	gtk_widget_set_size_request(fixture->spacer, spacer, -1);
	g_assert_true(wait_frames(fixture, 1));
	first = fixture->painted;

	settle(fixture);
	settled = read_column(fixture);

	g_test_message("spacer %d: limit %d -> %d (settled %d), transcript "
	               "%d (settled %d), label %dx%d (settled %dx%d), "
	               "writes %u, inside the notify %u",
	               spacer, before, first.maximum, settled.maximum,
	               first.transcript_width, settled.transcript_width,
	               first.label_width, first.label_height,
	               settled.label_width, settled.label_height,
	               fixture->writes - writes, fixture->writes_in_notify);

	/* the change has to have been big enough to move the column at all */
	g_assert_cmpint(settled.maximum, !=, before);
	g_assert_cmpuint(fixture->writes, >, writes);

	/* the write the bug came from */
	g_assert_cmpuint(fixture->writes_in_notify, ==, 0);

	/* and no frame lost for not making it */
	g_assert_cmpint(settled.maximum, ==,
	                clawt_gtk_chat_measure(fixture->window));
	g_assert_cmpint(first.maximum, ==, settled.maximum);
	g_assert_cmpint(first.transcript_width, ==, settled.transcript_width);
	g_assert_cmpint(first.label_width, ==, settled.label_width);
	g_assert_cmpint(first.label_height, ==, settled.label_height);
}

/* Narrowing: the column shrinks and the paragraph grows taller in the
 * frame the narrower window is first drawn in. */
static void
test_narrow_reflows_in_one_frame(Fixture *fixture, gconstpointer data)
{
	(void)data;

	assert_one_frame(fixture, spacer_for(fixture, 1, 2));
}

/* Narrowing and widening back: the maximize/unmaximize round trip. */
static void
test_widen_reflows_in_one_frame(Fixture *fixture, gconstpointer data)
{
	(void)data;

	assert_one_frame(fixture, spacer_for(fixture, 1, 2));
	assert_one_frame(fixture, 0);
}

/* A drag: many widths, one frame each, every frame its own column. */
static void
test_drag_keeps_up(Fixture *fixture, gconstpointer data)
{
	gint step;

	(void)data;

	for (step = 1; step <= 8; step++)
		assert_one_frame(fixture, spacer_for(fixture, step, 8));
}

/*
 * A burst of width notifies with no frame between them -- what a fast
 * drag delivers -- owes exactly one push, and it is made: after the next
 * frame nothing is owed and the column is the one the width asks for.
 */
static void
test_burst_owes_one_push(Fixture *fixture, gconstpointer data)
{
	GObject *adjustment = G_OBJECT(gtk_scrolled_window_get_hadjustment(
		GTK_SCROLLED_WINDOW(fixture->scroll)));
	gulong owed;
	guint writes = fixture->writes;
	guint i;

	(void)data;

	g_assert_cmpuint(fixture->window->measure_layout_id, ==, 0);

	gtk_widget_set_size_request(fixture->spacer,
	                            spacer_for(fixture, 1, 2), -1);
	g_object_notify(adjustment, "page-size");
	owed = fixture->window->measure_layout_id;
	g_assert_cmpuint(owed, !=, 0);
	g_assert_true(fixture->window->measure_clock == fixture->clock);

	/* forty-nine more, and still the one push, and nothing written yet */
	for (i = 0; i < 49; i++)
		g_object_notify(adjustment, "page-size");
	g_assert_cmpuint(fixture->window->measure_layout_id, ==, owed);
	g_assert_cmpuint(fixture->writes, ==, writes);

	settle(fixture);
	g_assert_cmpuint(fixture->window->measure_layout_id, ==, 0);
	g_assert_null(fixture->window->measure_clock);
	g_assert_false(g_signal_handler_is_connected(fixture->clock, owed));
	g_assert_cmpint(read_column(fixture).maximum, ==,
	                clawt_gtk_chat_measure(fixture->window));
}

/*
 * The window goes with a push still owed: nothing may be called on it
 * afterwards, and the clock it waited on keeps no handler of it.  The
 * default context is run on, and a callback into a finalized window is a
 * crash (or an ASan report) here.
 */
static void
test_destroy_with_push_owed(Fixture *fixture, gconstpointer data)
{
	GtkWidget *window = GTK_WIDGET(fixture->window);
	gulong owed;
	gint64 deadline;

	(void)data;

	g_object_add_weak_pointer(G_OBJECT(window), (gpointer *)&window);

	gtk_widget_set_size_request(fixture->spacer,
	                            spacer_for(fixture, 1, 2), -1);
	g_object_notify(G_OBJECT(gtk_scrolled_window_get_hadjustment(
		GTK_SCROLLED_WINDOW(fixture->scroll))), "page-size");
	owed = fixture->window->measure_layout_id;
	g_assert_cmpuint(owed, !=, 0);

	gtk_window_destroy(GTK_WINDOW(fixture->window));
	fixture->window = NULL;

	deadline = g_get_monotonic_time() + G_USEC_PER_SEC / 2;
	while (g_get_monotonic_time() < deadline) {
		g_main_context_iteration(NULL, FALSE);
		g_usleep(1000);
	}

	g_assert_null(window);
	g_assert_false(g_signal_handler_is_connected(fixture->clock, owed));
}

/*
 * The setting changing while the window stands still: Preferences >
 * Appearance pushes the measure, and the next frame shows it.
 */
static void
test_setting_applies_live(Fixture *fixture, gconstpointer data)
{
	Column first;
	Column settled;
	gint before;

	(void)data;

	before = read_column(fixture).maximum;
	clawt_appearance_set_measure(fixture->window->appearance,
	                             CLAWT_MEASURE_PERCENT, 35);
	clawt_gtk_push_chat_measure(fixture->window);
	g_assert_true(wait_frames(fixture, 1));
	first = fixture->painted;

	settle(fixture);
	settled = read_column(fixture);

	g_assert_cmpint(settled.maximum, <, before);
	g_assert_cmpint(first.maximum, ==, settled.maximum);
	g_assert_cmpint(first.transcript_width, ==, settled.transcript_width);
	g_assert_cmpint(first.label_height, ==, settled.label_height);
}

int
main(int argc, char **argv)
{
	gtk_test_init(&argc, &argv, NULL);
	adw_init();
	g_object_set(gtk_settings_get_default(),
	             "gtk-enable-animations", FALSE, NULL);

	g_test_add("/gtk/measure/narrow-reflows-in-one-frame", Fixture, NULL,
	           fixture_set_up, test_narrow_reflows_in_one_frame,
	           fixture_tear_down);
	g_test_add("/gtk/measure/widen-reflows-in-one-frame", Fixture, NULL,
	           fixture_set_up, test_widen_reflows_in_one_frame,
	           fixture_tear_down);
	g_test_add("/gtk/measure/drag-keeps-up", Fixture, NULL,
	           fixture_set_up, test_drag_keeps_up, fixture_tear_down);
	g_test_add("/gtk/measure/burst-owes-one-push", Fixture, NULL,
	           fixture_set_up, test_burst_owes_one_push,
	           fixture_tear_down);
	g_test_add("/gtk/measure/destroy-with-push-owed", Fixture, NULL,
	           fixture_set_up, test_destroy_with_push_owed,
	           fixture_tear_down);
	g_test_add("/gtk/measure/setting-applies-live", Fixture, NULL,
	           fixture_set_up, test_setting_applies_live,
	           fixture_tear_down);

	return g_test_run();
}
