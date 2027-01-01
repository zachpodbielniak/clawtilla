/*
 * test-point-capture.c - Point and Chat: capture, every backend, the gate
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * Capture (src/point/clawt-point-capture.c and the backends), with
 * every outside party faked and nothing of the operator's desktop
 * touched:
 *
 *  - the crop rectangle and the picture helpers, pixel for pixel;
 *  - the driver against a fake backend: the caller's main loop keeps
 *    running while a capture takes its time (an unrelated 10 ms timer
 *    is counted, AGENTS.md "the test that proves it"), the deny list is
 *    asked before anything is read and a denied window is never
 *    captured, an unnamed window is refused except for a pick, and image
 *    sending off sends no picture whatever the backend did;
 *  - the gowl backend against a fake gowl on a unix socket: the exact
 *    window, the crop at the pointer in the window's own pixels (border
 *    and all), the field's selection, an older gowl, an unfocused window,
 *    a refused field, and `auto` choosing gowl when it answers;
 *  - the portal and pick backends against a private D-Bus (GTestDBus)
 *    carrying a fake accessibility tree and fake portals: the focused
 *    window, its selection, the element under the pointer, the
 *    ScreenCast portal failing into a note while the text is still read
 *    (the restore token kept), a denied application whose text is never
 *    asked for, and a region picked through the Screenshot portal.
 *
 * The real ScreenCast frame (PipeWire and the cursor metadata) needs a
 * compositor and runs under CLAWT_TEST_INTEGRATION (test-point-screen).
 */

#include <clawtilla.h>

#include <gio/gunixsocketaddress.h>
#include <glib/gstdio.h>
#include <string.h>

#include "clawt-test-gst.h"
#include "clawt-test-util.h"
#include "point/clawt-point-private.h"

/* Whether a dbus-daemon is installed for GTestDBus.  The path
 * g_find_program_in_path() returns is the caller's to free; testing it
 * against NULL straight away leaked it once per fixture under ASan. */
static gboolean
clawt_point_test_have_dbus_daemon(void)
{
	g_autofree gchar *path = NULL;

	path = g_find_program_in_path("dbus-daemon");
	return path != NULL;
}


/* ── Pictures for the fakes ─────────────────────────────────────── */

/* A picture whose every pixel says where it is: red is x, green is y
   (both modulo 256), so a crop can be checked by its first pixel. */
static GBytes *
coordinate_rgba(gint width, gint height)
{
	guint8 *p = g_malloc((gsize)width * (gsize)height * 4);
	gint x;
	gint y;

	for (y = 0; y < height; y++)
		for (x = 0; x < width; x++) {
			guint8 *px = p + ((gsize)y * (gsize)width + (gsize)x) * 4;

			px[0] = (guint8)(x % 256);
			px[1] = (guint8)(y % 256);
			px[2] = 0x80;
			px[3] = 0xff;
		}
	return g_bytes_new_take(p, (gsize)width * (gsize)height * 4);
}

static GBytes *
coordinate_png(gint width, gint height)
{
	g_autoptr(GBytes) rgba = coordinate_rgba(width, height);
	g_autoptr(GError) error = NULL;
	GBytes *png = clawt_point_image_encode_png(rgba, width, height, &error);

	g_assert_no_error(error);
	return png;
}

/* The first pixel of a PNG, and its size. */
static void
png_first_pixel(GBytes *png, gint *w, gint *h, guint8 *r, guint8 *g)
{
	g_autoptr(GError) error = NULL;
	g_autoptr(GBytes) rgba = clawt_point_image_decode_png(png, w, h, &error);
	const guint8 *p;

	g_assert_no_error(error);
	p = g_bytes_get_data(rgba, NULL);
	*r = p[0];
	*g = p[1];
}

/* ── The crop and the picture ───────────────────────────────────── */

static void
test_crop_rect(
	void
){
	static const struct {
		gint iw, ih, cx, cy, ww, wh;
		gint x, y, w, h;
	} cases[] = {
		{ 1000, 800, 500, 400, 200, 100,  400, 350, 200, 100 }, /* centre */
		{ 1000, 800,   5,   5, 200, 100,    0,   0, 200, 100 }, /* corner */
		{ 1000, 800, 995, 795, 200, 100,  800, 700, 200, 100 }, /* far */
		{ 1000, 800, -50, 900, 200, 100,    0, 700, 200, 100 }, /* outside */
		{  150,  90,  75,  45, 900, 420,    0,   0, 150,  90 }, /* small */
	};
	guint i;

	for (i = 0; i < G_N_ELEMENTS(cases); i++) {
		gint x, y, w, h;

		clawt_point_crop_rect(cases[i].iw, cases[i].ih, cases[i].cx,
		                      cases[i].cy, cases[i].ww, cases[i].wh,
		                      &x, &y, &w, &h);
		g_assert_cmpint(x, ==, cases[i].x);
		g_assert_cmpint(y, ==, cases[i].y);
		g_assert_cmpint(w, ==, cases[i].w);
		g_assert_cmpint(h, ==, cases[i].h);
		/* never past the picture */
		g_assert_cmpint(x + w, <=, cases[i].iw);
		g_assert_cmpint(y + h, <=, cases[i].ih);
	}
}

static void
test_picture_round_trip(
	void
){
	g_autoptr(GBytes) rgba = coordinate_rgba(300, 200);
	g_autoptr(GBytes) crop = clawt_point_image_crop(rgba, 300, 200,
	                                                40, 30, 120, 80);
	g_autoptr(GBytes) png = NULL;
	g_autoptr(GBytes) back = NULL;
	g_autoptr(GError) error = NULL;
	const guint8 *p;
	gint w = 0;
	gint h = 0;

	if (!CLAWT_TEST_HAS_PNGENC())
		return;

	g_assert_cmpuint(g_bytes_get_size(crop), ==, 120 * 80 * 4);
	png = clawt_point_image_encode_png(crop, 120, 80, &error);
	g_assert_no_error(error);
	g_assert_true(memcmp(g_bytes_get_data(png, NULL), "\x89PNG", 4) == 0);

	back = clawt_point_image_decode_png(png, &w, &h, &error);
	g_assert_no_error(error);
	g_assert_cmpint(w, ==, 120);
	g_assert_cmpint(h, ==, 80);
	g_assert_true(g_bytes_equal(back, crop));
	p = g_bytes_get_data(back, NULL);
	/* the crop's first pixel is the source's (40, 30), its last
	   (159, 109) */
	g_assert_cmpuint(p[0], ==, 40);
	g_assert_cmpuint(p[1], ==, 30);
	p += (119 + 79 * 120) * 4;
	g_assert_cmpuint(p[0], ==, 159);
	g_assert_cmpuint(p[1], ==, 109);

	/* the wrong size of pixels, and bytes that are no PNG */
	g_clear_pointer(&png, g_bytes_unref);
	png = clawt_point_image_encode_png(crop, 121, 80, &error);
	g_assert_null(png);
	g_assert_error(error, CLAWT_ERROR, CLAWT_ERROR_INVALID_ARGUMENT);
	g_clear_error(&error);
	{
		g_autoptr(GBytes) junk = g_bytes_new_static("not a png", 9);

		g_assert_null(clawt_point_image_decode_png(junk, &w, &h, &error));
		g_assert_nonnull(error);
	}
}

/* ── The driver, against a fake backend ─────────────────────────── */

typedef struct {
	const gchar *app_id;          /* NULL: identify finds nothing */
	gulong       sleep_ms;        /* identify's cost */
	gboolean     fail_identify;
	gint         identify_calls;
	gint         capture_calls;
	gint         state_freed;
	gboolean     want_image_seen;
	GThread     *identify_thread;
} Fake;

static void
fake_free_state(gpointer state)
{
	Fake *fake = state;

	g_atomic_int_inc(&fake->state_freed);
}

static gboolean
fake_identify(gpointer data, gpointer *state, ClawtPointContext *ctx,
              ClawtPointSettings *settings, GCancellable *c, GError **error)
{
	Fake *fake = data;

	(void)settings; (void)c;
	g_atomic_int_inc(&fake->identify_calls);
	fake->identify_thread = g_thread_self();
	if (fake->sleep_ms > 0)
		g_usleep(fake->sleep_ms * 1000);
	*state = fake;
	if (fake->fail_identify) {
		g_set_error_literal(error, CLAWT_ERROR, CLAWT_ERROR_NOT_FOUND,
		                    "nothing there");
		return FALSE;
	}
	clawt_point_context_set_app_id(ctx, fake->app_id);
	return TRUE;
}

static gboolean
fake_capture(gpointer data, gpointer state, ClawtPointContext *ctx,
             ClawtPointSettings *settings, gboolean want_image,
             GCancellable *c, GError **error)
{
	Fake *fake = data;
	g_autoptr(GBytes) png = g_bytes_new_static("\x89PNG", 4);

	(void)settings; (void)c; (void)error;
	g_assert_true(state == fake);
	g_atomic_int_inc(&fake->capture_calls);
	fake->want_image_seen = want_image;
	/* deliberately sets a picture whatever it was asked: the driver must
	   drop it when sending pictures is off */
	clawt_point_context_set_image(ctx, png);
	clawt_point_context_set_selected_text(ctx, "secret selection");
	return TRUE;
}

static const ClawtPointBackendVTable fake_vtable = {
	CLAWT_POINT_BACKEND_GOWL, fake_identify, fake_capture,
	fake_free_state, NULL,
};

static const ClawtPointBackendVTable fake_pick_vtable = {
	CLAWT_POINT_BACKEND_PICK, fake_identify, fake_capture,
	fake_free_state, NULL,
};

typedef struct {
	GMainContext      *context;
	gboolean           done;
	ClawtPointContext *result;
	GError            *error;
	guint              ticks;
	GThread           *callback_thread;
} Waiter;

static void
on_captured(GObject *source, GAsyncResult *res, gpointer user_data)
{
	Waiter *w = user_data;

	(void)source;
	w->result = clawt_point_capture_finish(res, &w->error);
	w->callback_thread = g_thread_self();
	w->done = TRUE;
}

static gboolean
on_tick(gpointer user_data)
{
	Waiter *w = user_data;

	w->ticks++;
	return G_SOURCE_CONTINUE;
}

/* Runs a capture on a context of the test's own, with an unrelated
   10 ms timer on it, iterating until the callback; a watchdog makes a
   capture that never returns a failure, not a hang. */
static void
run_capture(const ClawtPointBackendVTable *vtable, gpointer data,
            ClawtPointSettings *settings, Waiter *w)
{
	GSource *tick;
	gint64 deadline = g_get_monotonic_time() + 30 * G_USEC_PER_SEC;

	memset(w, 0, sizeof *w);
	w->context = g_main_context_new();
	g_main_context_push_thread_default(w->context);
	tick = g_timeout_source_new(10);
	g_source_set_callback(tick, on_tick, w, NULL);
	g_source_attach(tick, w->context);

	if (vtable != NULL)
		clawt_point_capture_with_async(vtable, data, settings, NULL,
		                               on_captured, w);
	else
		clawt_point_capture_async(settings, NULL, on_captured, w);
	while (!w->done) {
		g_assert_cmpint(g_get_monotonic_time(), <, deadline);
		g_main_context_iteration(w->context, TRUE);
	}
	g_source_destroy(tick);
	g_source_unref(tick);
	g_main_context_pop_thread_default(w->context);
	g_main_context_unref(w->context);
}

static void
waiter_clear(Waiter *w)
{
	g_clear_pointer(&w->result, clawt_point_context_unref);
	g_clear_error(&w->error);
}

/* clawt-test: serial /point-capture/driver/main-loop-keeps-running */
static void
test_driver_main_loop_keeps_running(
	void
){
	Fake fake = { "org.example.Notes", 400, FALSE, 0, 0, 0, FALSE, NULL };
	g_autoptr(ClawtPointSettings) s = clawt_point_settings_new();
	Waiter w;

	run_capture(&fake_vtable, &fake, s, &w);
	g_assert_no_error(w.error);
	g_assert_nonnull(w.result);
	/* identify slept 400 ms on its own thread, and the caller's loop ran
	   its 10 ms timer throughout: a blocked loop would show a handful
	   of ticks at most, not dozens */
	g_assert_true(fake.identify_thread != g_thread_self());
	g_assert_true(w.callback_thread == g_thread_self());
	g_assert_cmpuint(w.ticks, >=, 20);
	g_assert_cmpint(fake.identify_calls, ==, 1);
	g_assert_cmpint(fake.capture_calls, ==, 1);
	g_assert_cmpint(fake.state_freed, ==, 1);
	g_assert_cmpint(clawt_point_context_get_backend(w.result), ==,
	                CLAWT_POINT_BACKEND_GOWL);
	g_assert_nonnull(clawt_point_context_get_image(w.result));
	waiter_clear(&w);
}

/* A denied window: identified, refused, and never captured. */
static void
test_driver_denied_is_never_captured(
	void
){
	Fake fake = { "org.keepassxc.KeePassXC", 0, FALSE, 0, 0, 0, FALSE,
	              NULL };
	g_autoptr(ClawtPointSettings) s = clawt_point_settings_new();
	Waiter w;

	run_capture(&fake_vtable, &fake, s, &w);
	g_assert_null(w.result);
	g_assert_error(w.error, CLAWT_ERROR, CLAWT_ERROR_PERMISSION_DENIED);
	g_assert_nonnull(strstr(w.error->message, "deny list"));
	/* Naming neither the window nor the pattern (VENTURE #866): this
	   message reaches a remote-view agent and its provider. */
	g_assert_null(strstr(w.error->message, "eepass"));
	g_assert_null(strstr(w.error->message, "KeePassXC"));
	g_assert_cmpint(fake.identify_calls, ==, 1);
	g_assert_cmpint(fake.capture_calls, ==, 0);
	g_assert_cmpint(fake.state_freed, ==, 1);
	waiter_clear(&w);

	/* and an empty deny list lets it through */
	g_assert_true(clawt_point_settings_set_text(s, "deny_apps", "", NULL));
	run_capture(&fake_vtable, &fake, s, &w);
	g_assert_no_error(w.error);
	g_assert_cmpint(fake.capture_calls, ==, 1);
	waiter_clear(&w);
}

/* A window nobody could name cannot be gated, so it is refused -- but a
   pick is the person's own choice of region. */
static void
test_driver_unnamed_window(
	void
){
	Fake fake = { NULL, 0, FALSE, 0, 0, 0, FALSE, NULL };
	g_autoptr(ClawtPointSettings) s = clawt_point_settings_new();
	Waiter w;

	run_capture(&fake_vtable, &fake, s, &w);
	g_assert_error(w.error, CLAWT_ERROR, CLAWT_ERROR_PERMISSION_DENIED);
	g_assert_cmpint(fake.capture_calls, ==, 0);
	waiter_clear(&w);

	run_capture(&fake_pick_vtable, &fake, s, &w);
	g_assert_no_error(w.error);
	g_assert_cmpint(fake.capture_calls, ==, 1);
	waiter_clear(&w);

	/* a backend that fails to identify: its error, its state freed */
	fake.fail_identify = TRUE;
	fake.state_freed = 0;
	run_capture(&fake_vtable, &fake, s, &w);
	g_assert_error(w.error, CLAWT_ERROR, CLAWT_ERROR_NOT_FOUND);
	g_assert_cmpint(fake.state_freed, ==, 1);
	waiter_clear(&w);
}

/* Sending pictures off: no picture leaves the capture, whatever the
   backend did, and the backend is told. */
static void
test_driver_image_off(
	void
){
	Fake fake = { "org.example.Notes", 0, FALSE, 0, 0, 0, TRUE, NULL };
	g_autoptr(ClawtPointSettings) s = clawt_point_settings_new();
	Waiter w;

	g_assert_true(clawt_point_settings_set_text(s, "send_image", "false",
	                                            NULL));
	run_capture(&fake_vtable, &fake, s, &w);
	g_assert_no_error(w.error);
	g_assert_false(fake.want_image_seen);
	g_assert_null(clawt_point_context_get_image(w.result));
	g_assert_cmpstr(clawt_point_context_get_selected_text(w.result), ==,
	                "secret selection");
	waiter_clear(&w);
}

/* ── A fake gowl ────────────────────────────────────────────────── */

typedef enum {
	SEL_SELECTION,
	SEL_NONE,
	SEL_UNKNOWN_METHOD,
	SEL_REFUSED
} SelectionReply;

typedef struct {
	gchar             *dir;
	gchar             *path;
	GSocketListener   *listener;
	GCancellable      *cancel;
	GThread           *thread;
	GMutex             lock;
	GPtrArray         *calls;      /* method names, in order */
	const gchar       *app_id;
	gboolean           focused;
	SelectionReply     selection;
	gboolean           no_window;
	gint               lists_before_map;  /* empty windows.list answers */
	gint               lists;
	gboolean           old_gowl;          /* no window.set_above */
	gint               shadow;            /* a client-side shadow, px */
	GPtrArray         *window_calls;      /* "method id detail" */
} FakeGowl;

static gchar *
fake_gowl_answer(FakeGowl *f, const gchar *method, JsonObject *params,
                 gint64 id)
{
	g_autoptr(JsonBuilder) b = json_builder_new();
	g_autoptr(JsonNode) root = NULL;

	json_builder_begin_object(b);
	json_builder_set_member_name(b, "jsonrpc");
	json_builder_add_string_value(b, "2.0");
	json_builder_set_member_name(b, "id");
	json_builder_add_int_value(b, id);

	if (g_strcmp0(method, "gowl.version") == 0) {
		json_builder_set_member_name(b, "result");
		json_builder_add_string_value(b, "0.7.1");
	} else if (g_strcmp0(method, "pointer.get") == 0) {
		json_builder_set_member_name(b, "result");
		json_builder_begin_object(b);
		json_builder_set_member_name(b, "x");
		json_builder_add_double_value(b, 110.0);
		json_builder_set_member_name(b, "y");
		json_builder_add_double_value(b, 80.0);
		json_builder_set_member_name(b, "window");
		if (f->no_window)
			json_builder_add_null_value(b);
		else
			json_builder_add_int_value(b, 7);
		json_builder_end_object(b);
	} else if (g_strcmp0(method, "window.get") == 0) {
		json_builder_set_member_name(b, "result");
		json_builder_begin_object(b);
		json_builder_set_member_name(b, "id");
		json_builder_add_int_value(b, 7);
		json_builder_set_member_name(b, "app_id");
		json_builder_add_string_value(b, f->app_id);
		json_builder_set_member_name(b, "title");
		json_builder_add_string_value(b, "notes.txt — Editor");
		json_builder_set_member_name(b, "monitor");
		json_builder_add_string_value(b, "HEADLESS-1");
		json_builder_set_member_name(b, "x");
		json_builder_add_int_value(b, 10);
		json_builder_set_member_name(b, "y");
		json_builder_add_int_value(b, 20);
		json_builder_set_member_name(b, "width");
		json_builder_add_int_value(b, 400);
		json_builder_set_member_name(b, "height");
		json_builder_add_int_value(b, 300);
		json_builder_set_member_name(b, "border");
		json_builder_add_int_value(b, 2);
		json_builder_set_member_name(b, "focused");
		json_builder_add_boolean_value(b, f->focused);
		json_builder_end_object(b);
	} else if (g_strcmp0(method, "window.screenshot") == 0) {
		/* the window's surface: its outer 400x300 less a 2 px border,
		   with a shadow round it when the window draws one -- which
		   gowl 0.8.1 reports as where the frame is (content) */
		g_autoptr(GBytes) png = coordinate_png(396 + 2 * f->shadow,
		                                       296 + 2 * f->shadow);
		const gchar *path = json_object_get_string_member(params, "path");

		g_assert_true(g_path_is_absolute(path));
		g_assert_true(g_file_set_contents(path,
		                                  g_bytes_get_data(png, NULL),
		                                  (gssize)g_bytes_get_size(png),
		                                  NULL));
		json_builder_set_member_name(b, "result");
		json_builder_begin_object(b);
		json_builder_set_member_name(b, "path");
		json_builder_add_string_value(b, path);
		if (f->shadow > 0) {
			json_builder_set_member_name(b, "content");
			json_builder_begin_object(b);
			json_builder_set_member_name(b, "x");
			json_builder_add_int_value(b, f->shadow);
			json_builder_set_member_name(b, "y");
			json_builder_add_int_value(b, f->shadow);
			json_builder_set_member_name(b, "width");
			json_builder_add_int_value(b, 396);
			json_builder_set_member_name(b, "height");
			json_builder_add_int_value(b, 296);
			json_builder_end_object(b);
		}
		json_builder_end_object(b);
	} else if (g_strcmp0(method, "windows.list") == 0) {
		/* The bubble maps after a few asks; a window of ours whose
		   title merely contains the bubble's comes first. */
		g_assert_true(json_object_get_boolean_member(params, "mine"));
		json_builder_set_member_name(b, "result");
		json_builder_begin_array(b);
		if (++f->lists > f->lists_before_map) {
			json_builder_begin_object(b);
			json_builder_set_member_name(b, "id");
			json_builder_add_int_value(b, 11);
			json_builder_set_member_name(b, "title");
			json_builder_add_string_value(b, "Point and Chat settings");
			json_builder_end_object(b);
			json_builder_begin_object(b);
			json_builder_set_member_name(b, "id");
			json_builder_add_int_value(b, 12);
			json_builder_set_member_name(b, "title");
			json_builder_add_string_value(b, "Point and Chat");
			json_builder_end_object(b);
		}
		json_builder_end_array(b);
	} else if (g_strcmp0(method, "window.center") == 0 ||
	           g_strcmp0(method, "window.set_sticky") == 0 ||
	           (g_strcmp0(method, "window.set_above") == 0 &&
	            !f->old_gowl)) {
		gchar *detail = json_object_has_member(params, "width")
			? g_strdup_printf("%s %" G_GINT64_FORMAT " %"
			                  G_GINT64_FORMAT "x%" G_GINT64_FORMAT,
			                  method,
			                  json_object_get_int_member(params, "id"),
			                  json_object_get_int_member(params, "width"),
			                  json_object_get_int_member(params, "height"))
			: g_strdup_printf("%s %" G_GINT64_FORMAT " %s", method,
			                  json_object_get_int_member(params, "id"),
			                  json_object_get_boolean_member(params, "value")
			                      ? "true" : "false");

		g_mutex_lock(&f->lock);
		g_ptr_array_add(f->window_calls, detail);
		g_mutex_unlock(&f->lock);
		json_builder_set_member_name(b, "result");
		json_builder_begin_object(b);
		json_builder_set_member_name(b, "id");
		json_builder_add_int_value(b, json_object_get_int_member(params,
		                                                         "id"));
		json_builder_end_object(b);
	} else if (g_strcmp0(method, "window.selection") == 0 &&
	           f->selection == SEL_SELECTION) {
		json_builder_set_member_name(b, "result");
		json_builder_begin_object(b);
		json_builder_set_member_name(b, "window");
		json_builder_add_int_value(b, 7);
		json_builder_set_member_name(b, "status");
		json_builder_add_string_value(b, "selection");
		json_builder_set_member_name(b, "text");
		json_builder_add_string_value(b, "world");
		json_builder_set_member_name(b, "complete");
		json_builder_add_boolean_value(b, TRUE);
		json_builder_end_object(b);
	} else if (g_strcmp0(method, "window.selection") == 0 &&
	           f->selection == SEL_NONE) {
		json_builder_set_member_name(b, "result");
		json_builder_begin_object(b);
		json_builder_set_member_name(b, "status");
		json_builder_add_string_value(b, "no_selection");
		json_builder_set_member_name(b, "text");
		json_builder_add_null_value(b);
		json_builder_end_object(b);
	} else {
		gint code = (g_strcmp0(method, "window.selection") == 0 &&
		             f->selection == SEL_REFUSED) ? -32002 : -32601;

		json_builder_set_member_name(b, "error");
		json_builder_begin_object(b);
		json_builder_set_member_name(b, "code");
		json_builder_add_int_value(b, code);
		json_builder_set_member_name(b, "message");
		json_builder_add_string_value(b, code == -32002
		    ? "the focused field holds a password" : "unknown method");
		json_builder_end_object(b);
	}
	json_builder_end_object(b);
	root = json_builder_get_root(b);
	return json_to_string(root, FALSE);
}

static gpointer
fake_gowl_thread(gpointer data)
{
	FakeGowl *f = data;

	for (;;) {
		g_autoptr(GSocketConnection) conn = g_socket_listener_accept(
			f->listener, NULL, f->cancel, NULL);
		g_autoptr(GDataInputStream) in = NULL;
		GOutputStream *out;
		gchar *line;

		if (conn == NULL)
			return NULL;
		in = g_data_input_stream_new(
			g_io_stream_get_input_stream(G_IO_STREAM(conn)));
		out = g_io_stream_get_output_stream(G_IO_STREAM(conn));
		while ((line = g_data_input_stream_read_line_utf8(
		            in, NULL, f->cancel, NULL)) != NULL) {
			g_autoptr(JsonNode) req = json_from_string(line, NULL);
			JsonObject *o = json_node_get_object(req);
			const gchar *method = json_object_get_string_member(o,
			                                                     "method");
			JsonObject *params = json_object_has_member(o, "params")
				? json_object_get_object_member(o, "params") : NULL;
			g_autofree gchar *reply = NULL;
			g_autofree gchar *with_nl = NULL;

			g_mutex_lock(&f->lock);
			g_ptr_array_add(f->calls, g_strdup(method));
			g_mutex_unlock(&f->lock);
			reply = fake_gowl_answer(f, method, params,
			                         json_object_get_int_member(o, "id"));
			with_nl = g_strconcat(reply, "\n", NULL);
			g_output_stream_write_all(out, with_nl, strlen(with_nl),
			                          NULL, NULL, NULL);
			g_free(line);
		}
	}
}

static void
fake_gowl_up(FakeGowl *f, const gchar *app_id)
{
	g_autoptr(GSocketAddress) address = NULL;
	g_autoptr(GError) error = NULL;

	memset(f, 0, sizeof *f);
	/* A short directory: sun_path holds 107 bytes */
	f->dir = g_dir_make_tmp("cpg-XXXXXX", &error);
	g_assert_no_error(error);
	f->path = g_build_filename(f->dir, "gowl.sock", NULL);
	g_assert_cmpuint(strlen(f->path), <, 100);
	f->listener = g_socket_listener_new();
	address = g_unix_socket_address_new(f->path);
	g_assert_true(g_socket_listener_add_address(f->listener, address,
	                                            G_SOCKET_TYPE_STREAM,
	                                            G_SOCKET_PROTOCOL_DEFAULT,
	                                            NULL, NULL, &error));
	g_assert_no_error(error);
	f->cancel = g_cancellable_new();
	g_mutex_init(&f->lock);
	f->calls = g_ptr_array_new_with_free_func(g_free);
	f->window_calls = g_ptr_array_new_with_free_func(g_free);
	f->app_id = app_id;
	f->focused = TRUE;
	f->selection = SEL_SELECTION;
	f->thread = g_thread_new("fake-gowl", fake_gowl_thread, f);
}

static void
fake_gowl_down(FakeGowl *f)
{
	/* Cancel and join before the listener goes: a thread parked in
	   accept() outlives it otherwise (AGENTS.md). */
	g_cancellable_cancel(f->cancel);
	g_thread_join(f->thread);
	g_socket_listener_close(f->listener);
	g_clear_object(&f->listener);
	g_clear_object(&f->cancel);
	g_ptr_array_unref(f->calls);
	g_ptr_array_unref(f->window_calls);
	g_mutex_clear(&f->lock);
	clawt_test_remove_tree(f->dir);
	g_free(f->dir);
	g_free(f->path);
}

static gboolean
fake_gowl_called(FakeGowl *f, const gchar *method)
{
	gboolean found;

	g_mutex_lock(&f->lock);
	found = g_ptr_array_find_with_equal_func(f->calls, method, g_str_equal,
	                                         NULL);
	g_mutex_unlock(&f->lock);
	return found;
}

static ClawtPointSettings *
small_crop_settings(void)
{
	ClawtPointSettings *s = clawt_point_settings_new();

	g_assert_true(clawt_point_settings_set_text(s, "crop_width", "100",
	                                            NULL));
	g_assert_true(clawt_point_settings_set_text(s, "crop_height", "64",
	                                            NULL));
	return s;
}

/* The whole gowl path: the exact window, the crop at the pointer in the
   window's own pixels, the selection. */
static void
test_gowl_capture(
	void
){
	FakeGowl f;
	g_autoptr(ClawtPointSettings) s = small_crop_settings();
	Waiter w;
	gint x = 0;
	gint y = 0;
	gint cw = 0;
	gint ch = 0;
	guint8 r = 0;
	guint8 g = 0;

	if (!CLAWT_TEST_HAS_PNGENC())
		return;

	fake_gowl_up(&f, "org.example.Editor");
	run_capture(clawt_point_gowl_backend(), g_strdup(f.path), s, &w);
	g_assert_no_error(w.error);
	g_assert_cmpstr(clawt_point_context_get_app_id(w.result), ==,
	                "org.example.Editor");
	g_assert_cmpstr(clawt_point_context_get_window_title(w.result), ==,
	                "notes.txt — Editor");
	g_assert_false(clawt_point_context_get_focused_only(w.result));
	g_assert_true(clawt_point_context_get_pointer(w.result, &x, &y));
	g_assert_cmpint(x, ==, 110);
	g_assert_cmpint(y, ==, 80);
	g_assert_cmpstr(clawt_point_context_get_monitor(w.result), ==,
	                "HEADLESS-1");
	g_assert_cmpint(clawt_point_context_get_target(w.result), ==,
	                CLAWT_POINT_TARGET_SELECTION);
	g_assert_cmpstr(clawt_point_context_get_selected_text(w.result), ==,
	                "world");

	/*
	 * The pointer (110, 80) is (98, 58) in the surface: the window
	 * starts at (10, 20) plus a 2 px border.  A 100x64 crop centred
	 * there starts at (48, 26) -- which the picture's own pixels say.
	 */
	png_first_pixel(clawt_point_context_get_image(w.result), &cw, &ch, &r,
	                &g);
	g_assert_cmpint(cw, ==, 100);
	g_assert_cmpint(ch, ==, 64);
	g_assert_cmpuint(r, ==, 48);
	g_assert_cmpuint(g, ==, 26);
	g_assert_true(fake_gowl_called(&f, "window.screenshot"));

	/* and the ring is on the pointer: (98, 58) less the crop's corner */
	{
		ClawtPointMarkup *marks = clawt_point_context_get_markup(w.result);
		gdouble rx;
		gdouble ry;

		g_assert_nonnull(marks);
		g_assert_cmpint(clawt_point_markup_find(marks,
		                                        CLAWT_POINT_MARK_POINTER),
		                ==, 0);
		clawt_point_markup_get_point(marks, 0, 0, &rx, &ry);
		g_assert_cmpfloat(rx, ==, 50.0);
		g_assert_cmpfloat(ry, ==, 32.0);
	}
	waiter_clear(&w);
	fake_gowl_down(&f);
}

/*
 * A window that draws its own shadow: the picture is the shadow as well
 * as the window, twenty pixels a side, and gowl says where the frame is.
 * Mapped as if the picture began at the frame, the crop and the ring
 * landed twenty pixels up and to the left of the pointer (and scaled by
 * the shadow) -- found pointing at a GTK window on a headless gowl.  The
 * same crop and the same ring as with no shadow, offset into it.
 */
static void
test_gowl_capture_skips_the_shadow(
	void
){
	FakeGowl f;
	g_autoptr(ClawtPointSettings) s = small_crop_settings();
	Waiter w;
	gint cw = 0;
	gint ch = 0;
	guint8 r = 0;
	guint8 g = 0;
	ClawtPointMarkup *marks;
	gdouble rx;
	gdouble ry;

	if (!CLAWT_TEST_HAS_PNGENC())
		return;

	fake_gowl_up(&f, "org.example.Editor");
	f.shadow = 20;
	run_capture(clawt_point_gowl_backend(), g_strdup(f.path), s, &w);
	g_assert_no_error(w.error);
	png_first_pixel(clawt_point_context_get_image(w.result), &cw, &ch, &r,
	                &g);
	g_assert_cmpint(cw, ==, 100);
	g_assert_cmpint(ch, ==, 64);
	g_assert_cmpuint(r, ==, 48 + 20);
	g_assert_cmpuint(g, ==, 26 + 20);
	marks = clawt_point_context_get_markup(w.result);
	g_assert_nonnull(marks);
	clawt_point_markup_get_point(marks, 0, 0, &rx, &ry);
	g_assert_cmpfloat(rx, ==, 50.0);
	g_assert_cmpfloat(ry, ==, 32.0);
	waiter_clear(&w);
	fake_gowl_down(&f);
}

/* A denied window under gowl: named, refused, and neither its picture
   nor its field was asked for. */
static void
test_gowl_denied(
	void
){
	FakeGowl f;
	g_autoptr(ClawtPointSettings) s = clawt_point_settings_new();
	Waiter w;

	fake_gowl_up(&f, "com.bitwarden.desktop");
	run_capture(clawt_point_gowl_backend(), g_strdup(f.path), s, &w);
	g_assert_error(w.error, CLAWT_ERROR, CLAWT_ERROR_PERMISSION_DENIED);
	g_assert_true(fake_gowl_called(&f, "window.get"));
	g_assert_false(fake_gowl_called(&f, "window.screenshot"));
	g_assert_false(fake_gowl_called(&f, "window.selection"));
	waiter_clear(&w);
	fake_gowl_down(&f);
}

/* The selection's other answers become a target or a note, never an
   error: the picture still goes. */
static void
test_gowl_selection_answers(
	void
){
	static const struct {
		SelectionReply reply;
		gboolean       focused;
		ClawtPointTarget target;
		const gchar   *note;       /* NULL: no note */
	} cases[] = {
		{ SEL_NONE,           TRUE,  CLAWT_POINT_TARGET_FIELD,  NULL },
		{ SEL_UNKNOWN_METHOD, TRUE,  CLAWT_POINT_TARGET_WINDOW, "0.7.1" },
		{ SEL_REFUSED,        TRUE,  CLAWT_POINT_TARGET_WINDOW, "password" },
		{ SEL_SELECTION,      FALSE, CLAWT_POINT_TARGET_WINDOW,
		  "does not have the keyboard" },
	};
	guint i;

	if (!CLAWT_TEST_HAS_PNGENC())
		return;

	for (i = 0; i < G_N_ELEMENTS(cases); i++) {
		FakeGowl f;
		g_autoptr(ClawtPointSettings) s = small_crop_settings();
		Waiter w;
		GPtrArray *notes;

		fake_gowl_up(&f, "org.example.Editor");
		f.selection = cases[i].reply;
		f.focused = cases[i].focused;
		run_capture(clawt_point_gowl_backend(), g_strdup(f.path), s, &w);
		g_assert_no_error(w.error);
		g_assert_cmpint(clawt_point_context_get_target(w.result), ==,
		                cases[i].target);
		g_assert_null(clawt_point_context_get_selected_text(w.result));
		g_assert_nonnull(clawt_point_context_get_image(w.result));
		notes = clawt_point_context_get_notes(w.result);
		if (cases[i].note == NULL) {
			g_assert_cmpuint(notes->len, ==, 0);
		} else {
			g_assert_cmpuint(notes->len, ==, 1);
			g_assert_nonnull(strstr(g_ptr_array_index(notes, 0),
			                        cases[i].note));
		}
		/* an unfocused window's field is not asked for at all */
		if (!cases[i].focused)
			g_assert_false(fake_gowl_called(&f, "window.selection"));
		waiter_clear(&w);
		fake_gowl_down(&f);
	}
}

/* Nothing under the pointer is an error naming that. */
static void
test_gowl_no_window(
	void
){
	FakeGowl f;
	g_autoptr(ClawtPointSettings) s = clawt_point_settings_new();
	Waiter w;

	fake_gowl_up(&f, "org.example.Editor");
	f.no_window = TRUE;
	run_capture(clawt_point_gowl_backend(), g_strdup(f.path), s, &w);
	g_assert_error(w.error, CLAWT_ERROR, CLAWT_ERROR_NOT_FOUND);
	g_assert_false(fake_gowl_called(&f, "window.get"));
	waiter_clear(&w);
	fake_gowl_down(&f);
}

/* `auto` is gowl when gowl answers, the portals otherwise; a named
   backend is that backend. */
static void
test_choose_backend(
	void
){
	FakeGowl f;
	g_autoptr(ClawtPointSettings) s = clawt_point_settings_new();
	g_autofree gchar *saved = g_strdup(g_getenv("GOWL_SOCKET"));
	g_autofree gchar *missing = NULL;

	fake_gowl_up(&f, "org.example.Editor");
	g_setenv("GOWL_SOCKET", f.path, TRUE);
	g_assert_cmpint(clawt_point_choose_backend(s), ==,
	                CLAWT_POINT_BACKEND_GOWL);
	g_assert_true(fake_gowl_called(&f, "gowl.version"));

	missing = g_build_filename(f.dir, "nobody.sock", NULL);
	g_setenv("GOWL_SOCKET", missing, TRUE);
	g_assert_cmpint(clawt_point_choose_backend(s), ==,
	                CLAWT_POINT_BACKEND_PORTAL);
	g_assert_true(clawt_point_settings_set_text(s, "backend", "pick", NULL));
	g_assert_cmpint(clawt_point_choose_backend(s), ==,
	                CLAWT_POINT_BACKEND_PICK);

	if (saved != NULL)
		g_setenv("GOWL_SOCKET", saved, TRUE);
	else
		g_unsetenv("GOWL_SOCKET");
	fake_gowl_down(&f);
}

/* ── A private bus: the accessibility tree and the portals ─────── */

static const gchar fake_xml[] =
	"<node>"
	" <interface name='org.a11y.Bus'>"
	"  <method name='GetAddress'><arg type='s' direction='out'/></method>"
	" </interface>"
	" <interface name='org.a11y.atspi.Accessible'>"
	"  <property name='Name' type='s' access='read'/>"
	"  <method name='GetChildren'><arg type='a(so)' direction='out'/></method>"
	"  <method name='GetState'><arg type='au' direction='out'/></method>"
	"  <method name='GetRoleName'><arg type='s' direction='out'/></method>"
	"  <method name='GetInterfaces'><arg type='as' direction='out'/></method>"
	" </interface>"
	" <interface name='org.a11y.atspi.Text'>"
	"  <method name='GetNSelections'><arg type='i' direction='out'/></method>"
	"  <method name='GetSelection'><arg type='i' direction='in'/>"
	"   <arg type='i' direction='out'/><arg type='i' direction='out'/></method>"
	"  <method name='GetText'><arg type='i' direction='in'/>"
	"   <arg type='i' direction='in'/><arg type='s' direction='out'/></method>"
	" </interface>"
	" <interface name='org.a11y.atspi.Component'>"
	"  <method name='GetAccessibleAtPoint'><arg type='i' direction='in'/>"
	"   <arg type='i' direction='in'/><arg type='u' direction='in'/>"
	"   <arg type='(so)' direction='out'/></method>"
	" </interface>"
	" <interface name='org.freedesktop.portal.Screenshot'>"
	"  <method name='Screenshot'><arg type='s' direction='in'/>"
	"   <arg type='a{sv}' direction='in'/><arg type='o' direction='out'/>"
	"  </method>"
	" </interface>"
	" <interface name='org.freedesktop.portal.ScreenCast'>"
	"  <property name='AvailableCursorModes' type='u' access='read'/>"
	"  <method name='CreateSession'><arg type='a{sv}' direction='in'/>"
	"   <arg type='o' direction='out'/></method>"
	"  <method name='SelectSources'><arg type='o' direction='in'/>"
	"   <arg type='a{sv}' direction='in'/><arg type='o' direction='out'/>"
	"  </method>"
	"  <method name='Start'><arg type='o' direction='in'/>"
	"   <arg type='s' direction='in'/><arg type='a{sv}' direction='in'/>"
	"   <arg type='o' direction='out'/></method>"
	"  <method name='OpenPipeWireRemote'><arg type='o' direction='in'/>"
	"   <arg type='a{sv}' direction='in'/><arg type='h' direction='out'/>"
	"  </method>"
	" </interface>"
	" <interface name='org.freedesktop.portal.Request'>"
	"  <method name='Close'/>"
	" </interface>"
	"</node>";

/* One node of the fake tree. */
typedef struct {
	const gchar *path;
	const gchar *name;
	const gchar *role;
	guint32      state;          /* first word of the state set */
	const gchar *children[3];
	gboolean     text;
	gboolean     component;
} FakeNode;

#define ST_ACTIVE  (1u << 1)
#define ST_FOCUSED (1u << 12)

typedef struct {
	GTestDBus        *bus;
	GThread          *thread;
	GMainContext     *context;
	GMainLoop        *loop;
	GDBusConnection  *conn;
	gchar            *unique;
	GDBusNodeInfo    *info;
	FakeNode          nodes[8];
	guint             n_nodes;
	GMutex            lock;
	GPtrArray        *calls;
	gchar            *pick_uri;
	gboolean          ready;
	GCond             cond;
	gboolean          silent;     /* Screenshot hands out a request and
	                                 never answers it, as a dialog nobody
	                                 has clicked does */
} FakeDesktop;

static FakeNode *
fake_node(FakeDesktop *d, const gchar *path)
{
	guint i;

	for (i = 0; i < d->n_nodes; i++)
		if (g_strcmp0(d->nodes[i].path, path) == 0)
			return &d->nodes[i];
	return NULL;
}

static void
fake_record(FakeDesktop *d, const gchar *what)
{
	g_mutex_lock(&d->lock);
	g_ptr_array_add(d->calls, g_strdup(what));
	g_mutex_unlock(&d->lock);
}

static gboolean
fake_was_called(FakeDesktop *d, const gchar *what)
{
	gboolean found;

	g_mutex_lock(&d->lock);
	found = g_ptr_array_find_with_equal_func(d->calls, what, g_str_equal,
	                                         NULL);
	g_mutex_unlock(&d->lock);
	return found;
}

/* A portal method: answer with a request handle and then the Response
   signal on it, as xdg-desktop-portal does. */
static void
fake_portal_reply(FakeDesktop *d, GDBusMethodInvocation *inv,
                  GVariant *options, GVariant *results)
{
	const gchar *token = "none";
	g_autofree gchar *sender = g_strdup(
		g_dbus_method_invocation_get_sender(inv) + 1);
	g_autofree gchar *path = NULL;
	gchar *p;

	g_variant_lookup(options, "handle_token", "&s", &token);
	for (p = sender; *p != '\0'; p++)
		if (*p == '.')
			*p = '_';
	path = g_strdup_printf("/org/freedesktop/portal/desktop/request/%s/%s",
	                       sender, token);
	g_dbus_method_invocation_return_value(inv, g_variant_new("(o)", path));
	g_dbus_connection_emit_signal(d->conn,
		g_dbus_method_invocation_get_sender(inv), path,
		"org.freedesktop.portal.Request", "Response",
		g_variant_new("(u@a{sv})", 0u, results), NULL);
}

/* the request objects a silent Screenshot registers use it too */
static const GDBusInterfaceVTable fake_vtable_dbus;

static void
fake_method(GDBusConnection *conn, const gchar *sender, const gchar *path,
            const gchar *iface, const gchar *method, GVariant *params,
            GDBusMethodInvocation *inv, gpointer user_data)
{
	FakeDesktop *d = user_data;
	FakeNode *n = fake_node(d, path);
	g_autofree gchar *what = g_strdup_printf("%s.%s", iface, method);

	(void)conn;
	fake_record(d, what);

	if (g_strcmp0(iface, "org.a11y.Bus") == 0) {
		g_dbus_method_invocation_return_value(inv, g_variant_new("(s)",
			g_test_dbus_get_bus_address(d->bus)));
	} else if (g_strcmp0(method, "GetChildren") == 0) {
		GVariantBuilder b;
		guint i;

		g_variant_builder_init(&b, G_VARIANT_TYPE("a(so)"));
		for (i = 0; n != NULL && i < 3 && n->children[i] != NULL; i++)
			g_variant_builder_add(&b, "(so)", d->unique, n->children[i]);
		g_dbus_method_invocation_return_value(inv,
			g_variant_new("(a(so))", &b));
	} else if (g_strcmp0(method, "GetState") == 0) {
		GVariantBuilder b;

		g_variant_builder_init(&b, G_VARIANT_TYPE("au"));
		g_variant_builder_add(&b, "u", n != NULL ? n->state : 0u);
		g_variant_builder_add(&b, "u", 0u);
		g_dbus_method_invocation_return_value(inv, g_variant_new("(au)", &b));
	} else if (g_strcmp0(method, "GetRoleName") == 0) {
		g_dbus_method_invocation_return_value(inv, g_variant_new("(s)",
			n != NULL && n->role != NULL ? n->role : "panel"));
	} else if (g_strcmp0(method, "GetInterfaces") == 0) {
		GVariantBuilder b;

		g_variant_builder_init(&b, G_VARIANT_TYPE("as"));
		g_variant_builder_add(&b, "s", "org.a11y.atspi.Accessible");
		if (n != NULL && n->text)
			g_variant_builder_add(&b, "s", "org.a11y.atspi.Text");
		if (n != NULL && n->component)
			g_variant_builder_add(&b, "s", "org.a11y.atspi.Component");
		g_dbus_method_invocation_return_value(inv, g_variant_new("(as)", &b));
	} else if (g_strcmp0(method, "GetNSelections") == 0) {
		g_dbus_method_invocation_return_value(inv, g_variant_new("(i)", 1));
	} else if (g_strcmp0(method, "GetSelection") == 0) {
		g_dbus_method_invocation_return_value(inv,
			g_variant_new("(ii)", 6, 11));
	} else if (g_strcmp0(method, "GetText") == 0) {
		gint start = 0;
		gint end = 0;
		g_autofree gchar *slice = NULL;

		g_variant_get(params, "(ii)", &start, &end);
		slice = g_strndup("hello brave world" + start, end - start);
		g_dbus_method_invocation_return_value(inv, g_variant_new("(s)",
		                                                         slice));
	} else if (g_strcmp0(method, "GetAccessibleAtPoint") == 0) {
		g_dbus_method_invocation_return_value(inv,
			g_variant_new("((so))", d->unique, "/app/1/win/panel/button"));
	} else if (g_strcmp0(method, "Screenshot") == 0 && d->silent) {
		g_autoptr(GVariant) options = g_variant_get_child_value(params, 1);
		const gchar *token = "none";
		g_autofree gchar *who = g_strdup(sender + 1);
		g_autofree gchar *request = NULL;
		gchar *p;

		g_variant_lookup(options, "handle_token", "&s", &token);
		for (p = who; *p != '\0'; p++)
			if (*p == '.')
				*p = '_';
		request = g_strdup_printf(
			"/org/freedesktop/portal/desktop/request/%s/%s", who, token);
		g_dbus_connection_register_object(d->conn, request,
			d->info->interfaces[6], &fake_vtable_dbus, d, NULL, NULL);
		g_dbus_method_invocation_return_value(inv,
			g_variant_new("(o)", request));
	} else if (g_strcmp0(method, "Close") == 0) {
		g_dbus_method_invocation_return_value(inv, NULL);
	} else if (g_strcmp0(method, "Screenshot") == 0) {
		g_autoptr(GVariant) options = g_variant_get_child_value(params, 1);
		GVariantBuilder r;

		g_variant_builder_init(&r, G_VARIANT_TYPE_VARDICT);
		g_variant_builder_add(&r, "{sv}", "uri",
		                      g_variant_new_string(d->pick_uri));
		fake_portal_reply(d, inv, options, g_variant_builder_end(&r));
	} else if (g_strcmp0(method, "CreateSession") == 0) {
		g_autoptr(GVariant) options = g_variant_get_child_value(params, 0);
		GVariantBuilder r;

		g_variant_builder_init(&r, G_VARIANT_TYPE_VARDICT);
		g_variant_builder_add(&r, "{sv}", "session_handle",
			g_variant_new_string("/org/freedesktop/portal/desktop/session/x/y"));
		fake_portal_reply(d, inv, options, g_variant_builder_end(&r));
	} else if (g_strcmp0(method, "SelectSources") == 0) {
		g_autoptr(GVariant) options = g_variant_get_child_value(params, 1);
		guint32 cursor = 0;
		GVariantBuilder r;

		/* the cursor as metadata, since the portal offers it */
		g_assert_true(g_variant_lookup(options, "cursor_mode", "u", &cursor));
		g_assert_cmpuint(cursor, ==, 4);
		g_variant_builder_init(&r, G_VARIANT_TYPE_VARDICT);
		fake_portal_reply(d, inv, options, g_variant_builder_end(&r));
	} else if (g_strcmp0(method, "Start") == 0) {
		g_autoptr(GVariant) options = g_variant_get_child_value(params, 2);
		GVariantBuilder r;
		GVariantBuilder streams;
		GVariantBuilder props;

		g_variant_builder_init(&props, G_VARIANT_TYPE_VARDICT);
		g_variant_builder_add(&props, "{sv}", "position",
		                      g_variant_new("(ii)", 0, 0));
		g_variant_builder_init(&streams, G_VARIANT_TYPE("a(ua{sv})"));
		g_variant_builder_add(&streams, "(ua{sv})", 42u, &props);
		g_variant_builder_init(&r, G_VARIANT_TYPE_VARDICT);
		g_variant_builder_add(&r, "{sv}", "streams",
		                      g_variant_builder_end(&streams));
		g_variant_builder_add(&r, "{sv}", "restore_token",
		                      g_variant_new_string("restore-me"));
		fake_portal_reply(d, inv, options, g_variant_builder_end(&r));
	} else if (g_strcmp0(method, "OpenPipeWireRemote") == 0) {
		/* no PipeWire here: the picture fails into a note */
		g_dbus_method_invocation_return_dbus_error(inv,
			"org.freedesktop.portal.Error.NotAllowed",
			"no screen in this test");
	} else {
		g_dbus_method_invocation_return_dbus_error(inv,
			"org.freedesktop.DBus.Error.UnknownMethod", what);
	}
}

static GVariant *
fake_get_property(GDBusConnection *conn, const gchar *sender,
                  const gchar *path, const gchar *iface,
                  const gchar *property, GError **error, gpointer user_data)
{
	FakeDesktop *d = user_data;
	FakeNode *n = fake_node(d, path);

	(void)conn; (void)sender; (void)iface; (void)error;
	if (g_strcmp0(property, "AvailableCursorModes") == 0)
		return g_variant_new_uint32(1 | 2 | 4);
	return g_variant_new_string(n != NULL && n->name != NULL ? n->name : "");
}

static const GDBusInterfaceVTable fake_vtable_dbus = {
	fake_method, fake_get_property, NULL, { NULL }
};

static gpointer
fake_desktop_thread(gpointer data)
{
	FakeDesktop *d = data;
	g_autoptr(GError) error = NULL;
	guint i;
	guint j;

	g_main_context_push_thread_default(d->context);
	d->conn = g_dbus_connection_new_for_address_sync(
		g_test_dbus_get_bus_address(d->bus),
		G_DBUS_CONNECTION_FLAGS_AUTHENTICATION_CLIENT |
		G_DBUS_CONNECTION_FLAGS_MESSAGE_BUS_CONNECTION,
		NULL, NULL, &error);
	g_assert_no_error(error);
	d->unique = g_strdup(g_dbus_connection_get_unique_name(d->conn));

	/* Every node gets the a11y interfaces; the two well-known objects
	   their own. */
	for (i = 0; i < d->n_nodes; i++)
		for (j = 1; j <= 3; j++)
			g_dbus_connection_register_object(d->conn, d->nodes[i].path,
				d->info->interfaces[j], &fake_vtable_dbus, d, NULL, NULL);
	g_dbus_connection_register_object(d->conn, "/org/a11y/bus",
		d->info->interfaces[0], &fake_vtable_dbus, d, NULL, NULL);
	g_dbus_connection_register_object(d->conn,
		"/org/freedesktop/portal/desktop", d->info->interfaces[4],
		&fake_vtable_dbus, d, NULL, NULL);
	g_dbus_connection_register_object(d->conn,
		"/org/freedesktop/portal/desktop", d->info->interfaces[5],
		&fake_vtable_dbus, d, NULL, NULL);

	{
		static const gchar *const names[] = {
			"org.a11y.Bus", "org.a11y.atspi.Registry",
			"org.freedesktop.portal.Desktop"
		};

		for (i = 0; i < G_N_ELEMENTS(names); i++) {
			g_autoptr(GVariant) r = g_dbus_connection_call_sync(d->conn,
				"org.freedesktop.DBus", "/org/freedesktop/DBus",
				"org.freedesktop.DBus", "RequestName",
				g_variant_new("(su)", names[i], 4u), G_VARIANT_TYPE("(u)"),
				G_DBUS_CALL_FLAGS_NONE, -1, NULL, &error);

			g_assert_no_error(error);
		}
	}

	g_mutex_lock(&d->lock);
	d->ready = TRUE;
	g_cond_signal(&d->cond);
	g_mutex_unlock(&d->lock);

	g_main_loop_run(d->loop);
	g_dbus_connection_close_sync(d->conn, NULL, NULL);
	g_clear_object(&d->conn);
	while (g_main_context_iteration(d->context, FALSE))
		;
	g_main_context_pop_thread_default(d->context);
	return NULL;
}

static gboolean
fake_desktop_up(FakeDesktop *d, const gchar *app_name)
{
	FakeNode tree[] = {
		{ "/org/a11y/atspi/accessible/root", "main", NULL, 0,
		  { "/app/0", "/app/1", NULL }, FALSE, FALSE },
		{ "/app/0", "Fake Files", "application", 0,
		  { "/app/0/win", NULL, NULL }, FALSE, FALSE },
		{ "/app/0/win", "Downloads", "frame", 0,
		  { NULL, NULL, NULL }, FALSE, FALSE },
		{ "/app/1", app_name, "application", 0,
		  { "/app/1/win", NULL, NULL }, FALSE, FALSE },
		{ "/app/1/win", "notes.txt", "frame", ST_ACTIVE,
		  { "/app/1/win/panel", NULL, NULL }, FALSE, TRUE },
		{ "/app/1/win/panel", "", "panel", 0,
		  { "/app/1/win/panel/entry", "/app/1/win/panel/button", NULL },
		  FALSE, FALSE },
		{ "/app/1/win/panel/entry", "", "text", ST_FOCUSED,
		  { NULL, NULL, NULL }, TRUE, FALSE },
		{ "/app/1/win/panel/button", "Save", "push button", 0,
		  { NULL, NULL, NULL }, FALSE, FALSE },
	};
	g_autoptr(GError) error = NULL;

	memset(d, 0, sizeof *d);
	if (!clawt_point_test_have_dbus_daemon())
		return FALSE;
	d->bus = g_test_dbus_new(G_TEST_DBUS_NONE);
	g_test_dbus_up(d->bus);
	memcpy(d->nodes, tree, sizeof tree);
	d->n_nodes = G_N_ELEMENTS(tree);
	d->info = g_dbus_node_info_new_for_xml(fake_xml, &error);
	g_assert_no_error(error);
	g_mutex_init(&d->lock);
	g_cond_init(&d->cond);
	d->calls = g_ptr_array_new_with_free_func(g_free);
	d->context = g_main_context_new();
	d->loop = g_main_loop_new(d->context, FALSE);
	d->thread = g_thread_new("fake-desktop", fake_desktop_thread, d);
	g_mutex_lock(&d->lock);
	while (!d->ready)
		g_cond_wait(&d->cond, &d->lock);
	g_mutex_unlock(&d->lock);
	return TRUE;
}

static void
fake_desktop_down(FakeDesktop *d)
{
	g_main_loop_quit(d->loop);
	g_thread_join(d->thread);
	g_main_loop_unref(d->loop);
	g_main_context_unref(d->context);
	g_dbus_node_info_unref(d->info);
	g_ptr_array_unref(d->calls);
	g_mutex_clear(&d->lock);
	g_cond_clear(&d->cond);
	g_free(d->unique);
	g_free(d->pick_uri);
	g_test_dbus_down(d->bus);
	g_object_unref(d->bus);
}

/* Cancels the request from another thread, as remote view's timeout does. */
static gpointer
cancel_later(
	gpointer data
){
	g_usleep(300 * 1000);
	g_cancellable_cancel(G_CANCELLABLE(data));
	return NULL;
}

/*
 * A portal request ends when it is cancelled, and takes its dialog with
 * it (VENTURE #907 item 8).  The wait iterated a context nothing on it
 * would wake, so a cancel from another thread held the worker -- and the
 * Share dialog on the operator's screen -- until the two-minute timeout,
 * which it then reported as no answer; Request.Close was never sent.
 */
static void
test_portal_request_honours_a_cancel(
	void
){
	FakeDesktop d;
	g_autoptr(GMainContext) context = g_main_context_new();
	g_autoptr(GDBusConnection) bus = NULL;
	g_autoptr(GCancellable) cancel = g_cancellable_new();
	g_autoptr(GVariant) results = NULL;
	g_autoptr(GError) error = NULL;
	GVariantBuilder options;
	GThread *thread;
	gint64 started;
	gint64 deadline;

	if (!fake_desktop_up(&d, "Fake Notes")) {
		g_test_skip("no dbus-daemon for a private bus");
		return;
	}
	d.silent = TRUE;

	g_main_context_push_thread_default(context);
	bus = g_dbus_connection_new_for_address_sync(
		g_test_dbus_get_bus_address(d.bus),
		G_DBUS_CONNECTION_FLAGS_AUTHENTICATION_CLIENT |
		G_DBUS_CONNECTION_FLAGS_MESSAGE_BUS_CONNECTION,
		NULL, NULL, &error);
	g_assert_no_error(error);

	g_variant_builder_init(&options, G_VARIANT_TYPE_VARDICT);
	g_variant_builder_add(&options, "{sv}", "handle_token",
	                      g_variant_new_string("held"));

	thread = g_thread_new("cancel", cancel_later, cancel);
	started = g_get_monotonic_time();
	results = clawt_point_portal_request(bus,
		"org.freedesktop.portal.Screenshot", "Screenshot",
		g_variant_new("(sa{sv})", "", &options), "held", 20000, cancel,
		&error);
	g_thread_join(thread);

	g_assert_null(results);
	g_assert_error(error, G_IO_ERROR, G_IO_ERROR_CANCELLED);
	g_assert_cmpint(g_get_monotonic_time() - started, <, 10 * G_USEC_PER_SEC);

	/* and the portal was told to take its dialog down */
	deadline = g_get_monotonic_time() + 10 * G_USEC_PER_SEC;
	while (!fake_was_called(&d, "org.freedesktop.portal.Request.Close") &&
	       g_get_monotonic_time() < deadline)
		g_main_context_iteration(context, FALSE), g_usleep(10 * 1000);
	g_assert_true(fake_was_called(&d,
	              "org.freedesktop.portal.Request.Close"));

	g_dbus_connection_close_sync(bus, NULL, NULL);
	g_clear_object(&bus);
	while (g_main_context_iteration(context, FALSE))
		;
	g_main_context_pop_thread_default(context);
	fake_desktop_down(&d);
}

/* The portal backend: the focused window off the accessibility tree,
   its selection, the ScreenCast portal walked to the end and failing
   into a note -- the text still read -- and the restore token kept. */
static void
test_portal_capture(
	void
){
	FakeDesktop d;
	g_autoptr(ClawtPointSettings) s = clawt_point_settings_new();
	g_autofree gchar *token_path = NULL;
	g_autofree gchar *token = NULL;
	Waiter w;
	GPtrArray *notes;

	if (!fake_desktop_up(&d, "Fake Notes")) {
		g_test_skip("no dbus-daemon for a private bus");
		return;
	}
	run_capture(clawt_point_portal_backend(), NULL, s, &w);
	g_assert_no_error(w.error);
	g_assert_cmpstr(clawt_point_context_get_app_id(w.result), ==,
	                "Fake Notes");
	g_assert_cmpstr(clawt_point_context_get_window_title(w.result), ==,
	                "notes.txt");
	g_assert_true(clawt_point_context_get_focused_only(w.result));
	g_assert_cmpint(clawt_point_context_get_target(w.result), ==,
	                CLAWT_POINT_TARGET_SELECTION);
	g_assert_cmpstr(clawt_point_context_get_selected_text(w.result), ==,
	                "brave");
	/* the ScreenCast portal was walked, and its failure is a note */
	g_assert_true(fake_was_called(&d,
	              "org.freedesktop.portal.ScreenCast.Start"));
	g_assert_null(clawt_point_context_get_image(w.result));
	notes = clawt_point_context_get_notes(w.result);
	g_assert_cmpuint(notes->len, >=, 1);
	g_assert_nonnull(strstr(g_ptr_array_index(notes, 0),
	                        "no picture was taken"));
	/* the restore token is kept, 0600, for next time */
	token_path = clawt_point_portal_token_path();
	g_assert_true(g_file_get_contents(token_path, &token, NULL, NULL));
	g_assert_cmpstr(token, ==, "restore-me");
	waiter_clear(&w);
	fake_desktop_down(&d);
}

/* A denied application on the portal path: named from the tree, refused,
   and its text never asked for and the screen never cast. */
static void
test_portal_denied(
	void
){
	FakeDesktop d;
	g_autoptr(ClawtPointSettings) s = clawt_point_settings_new();
	Waiter w;

	if (!fake_desktop_up(&d, "KeePassXC")) {
		g_test_skip("no dbus-daemon for a private bus");
		return;
	}
	run_capture(clawt_point_portal_backend(), NULL, s, &w);
	g_assert_error(w.error, CLAWT_ERROR, CLAWT_ERROR_PERMISSION_DENIED);
	g_assert_false(fake_was_called(&d, "org.a11y.atspi.Text.GetText"));
	g_assert_false(fake_was_called(&d,
	               "org.freedesktop.portal.ScreenCast.CreateSession"));
	waiter_clear(&w);
	fake_desktop_down(&d);
}

/* With pictures off nothing is cast at all, and the element under the
   pointer is not asked for without a pointer. */
static void
test_portal_image_off(
	void
){
	FakeDesktop d;
	g_autoptr(ClawtPointSettings) s = clawt_point_settings_new();
	Waiter w;

	if (!fake_desktop_up(&d, "Fake Notes")) {
		g_test_skip("no dbus-daemon for a private bus");
		return;
	}
	g_assert_true(clawt_point_settings_set_text(s, "send_image", "false",
	                                            NULL));
	run_capture(clawt_point_portal_backend(), NULL, s, &w);
	g_assert_no_error(w.error);
	g_assert_false(fake_was_called(&d,
	               "org.freedesktop.portal.ScreenCast.CreateSession"));
	g_assert_false(fake_was_called(&d,
	               "org.a11y.atspi.Component.GetAccessibleAtPoint"));
	g_assert_cmpstr(clawt_point_context_get_selected_text(w.result), ==,
	                "brave");
	waiter_clear(&w);
	fake_desktop_down(&d);
}

/* The element under the pointer, when there is no selection: read
   straight from the tree, as the capture would with a pointer. */
static void
test_atspi_element_at_pointer(
	void
){
	FakeDesktop d;
	g_autoptr(GDBusConnection) session = NULL;
	g_autoptr(GDBusConnection) a11y = NULL;
	g_autoptr(GError) error = NULL;
	ClawtPointAtspiFocus focus;

	if (!fake_desktop_up(&d, "Fake Notes")) {
		g_test_skip("no dbus-daemon for a private bus");
		return;
	}
	session = g_dbus_connection_new_for_address_sync(
		g_test_dbus_get_bus_address(d.bus),
		G_DBUS_CONNECTION_FLAGS_AUTHENTICATION_CLIENT |
		G_DBUS_CONNECTION_FLAGS_MESSAGE_BUS_CONNECTION,
		NULL, NULL, &error);
	g_assert_no_error(error);
	a11y = clawt_point_atspi_open(session, NULL, &error);
	g_assert_no_error(error);
	g_assert_true(clawt_point_atspi_focus(a11y, NULL, TRUE, TRUE, 300, 200,
	                                      &focus, NULL, &error));
	g_assert_no_error(error);
	g_assert_cmpstr(focus.app_name, ==, "Fake Notes");
	g_assert_cmpstr(focus.window_title, ==, "notes.txt");
	g_assert_true(focus.focused_is_text);
	g_assert_cmpstr(focus.selected_text, ==, "brave");
	g_assert_cmpstr(focus.element_text, ==, "Save");
	g_assert_cmpstr(focus.element_role, ==, "push button");
	g_assert_null(focus.note);
	clawt_point_atspi_focus_clear(&focus);
	g_dbus_connection_close_sync(a11y, NULL, NULL);
	g_dbus_connection_close_sync(session, NULL, NULL);
	fake_desktop_down(&d);
}

/* No active window on the tree is an error, not an empty context. */
static void
test_atspi_no_active_window(
	void
){
	FakeDesktop d;
	g_autoptr(GDBusConnection) session = NULL;
	g_autoptr(GDBusConnection) a11y = NULL;
	g_autoptr(GError) error = NULL;
	ClawtPointAtspiFocus focus;

	if (!fake_desktop_up(&d, "Fake Notes")) {
		g_test_skip("no dbus-daemon for a private bus");
		return;
	}
	fake_node(&d, "/app/1/win")->state = 0;
	session = g_dbus_connection_new_for_address_sync(
		g_test_dbus_get_bus_address(d.bus),
		G_DBUS_CONNECTION_FLAGS_AUTHENTICATION_CLIENT |
		G_DBUS_CONNECTION_FLAGS_MESSAGE_BUS_CONNECTION,
		NULL, NULL, &error);
	g_assert_no_error(error);
	a11y = clawt_point_atspi_open(session, NULL, &error);
	g_assert_no_error(error);
	g_assert_false(clawt_point_atspi_focus(a11y, NULL, FALSE, FALSE, 0, 0,
	                                       &focus, NULL, &error));
	g_assert_error(error, CLAWT_ERROR, CLAWT_ERROR_NOT_FOUND);
	g_dbus_connection_close_sync(a11y, NULL, NULL);
	g_dbus_connection_close_sync(session, NULL, NULL);
	fake_desktop_down(&d);
}

/* The fallback: a region picked through the Screenshot portal, its
   picture as the portal gave it. */
static void
test_pick_capture(
	void
){
	FakeDesktop d;
	g_autoptr(ClawtPointSettings) s = clawt_point_settings_new();
	g_autoptr(GBytes) png = NULL;
	g_autofree gchar *dir = NULL;
	g_autofree gchar *path = NULL;
	Waiter w;

	if (!CLAWT_TEST_HAS_PNGENC())
		return;
	png = coordinate_png(64, 48);

	if (!fake_desktop_up(&d, "Fake Notes")) {
		g_test_skip("no dbus-daemon for a private bus");
		return;
	}
	dir = g_dir_make_tmp("cpp-XXXXXX", NULL);
	path = g_build_filename(dir, "pick.png", NULL);
	g_assert_true(g_file_set_contents(path, g_bytes_get_data(png, NULL),
	                                  (gssize)g_bytes_get_size(png), NULL));
	d.pick_uri = g_filename_to_uri(path, NULL, NULL);

	run_capture(clawt_point_pick_backend(), NULL, s, &w);
	g_assert_no_error(w.error);
	g_assert_cmpint(clawt_point_context_get_target(w.result), ==,
	                CLAWT_POINT_TARGET_REGION);
	g_assert_cmpint(clawt_point_context_get_backend(w.result), ==,
	                CLAWT_POINT_BACKEND_PICK);
	g_assert_true(g_bytes_equal(clawt_point_context_get_image(w.result),
	                            png));
	g_assert_true(fake_was_called(&d,
	              "org.freedesktop.portal.Screenshot.Screenshot"));
	waiter_clear(&w);
	fake_desktop_down(&d);
	clawt_test_remove_tree(dir);
}


/* ── Keeping the bubble on top ────────────────────────────────────── */

static void
on_kept(GObject *source, GAsyncResult *res, gpointer user_data)
{
	GAsyncResult **out = user_data;

	(void)source;
	*out = g_object_ref(res);
}

/* Runs the keep-on-top call against @socket_path and waits for it,
   with a watchdog: a test that can hang is worse than one that fails. */
static gboolean
keep_on_top(const gchar *socket_path, GError **error)
{
	GAsyncResult *res = NULL;
	gint64 until = g_get_monotonic_time() + 15 * G_USEC_PER_SEC;
	gboolean ok;

	clawt_point_gowl_keep_on_top_async(socket_path, "Point and Chat",
	                                   520, 600, NULL, on_kept, &res);
	while (res == NULL) {
		g_assert_cmpint(g_get_monotonic_time(), <, until);
		g_main_context_iteration(NULL, TRUE);
	}
	ok = clawt_point_gowl_keep_on_top_finish(res, error);
	g_object_unref(res);
	return ok;
}

/* Under gowl the bubble finds its own window -- by its exact title,
   once it maps -- and is floated at its size, kept above the other
   floating windows and pinned to every tag, in that order. */
static void
test_keep_on_top(void)
{
	FakeGowl f;
	g_autoptr(GError) error = NULL;

	fake_gowl_up(&f, "org.example.Editor");
	f.lists_before_map = 3;
	g_assert_true(keep_on_top(f.path, &error));
	g_assert_no_error(error);
	g_assert_cmpint(f.lists, ==, 4);
	g_assert_cmpuint(f.window_calls->len, ==, 3);
	g_assert_cmpstr(g_ptr_array_index(f.window_calls, 0), ==,
	                "window.center 12 520x600");
	g_assert_cmpstr(g_ptr_array_index(f.window_calls, 1), ==,
	                "window.set_above 12 true");
	g_assert_cmpstr(g_ptr_array_index(f.window_calls, 2), ==,
	                "window.set_sticky 12 true");
	fake_gowl_down(&f);
}

/* A gowl before 0.8.0 has no keep-above: the bubble still floats and is
   pinned, and that is a success, not an error. */
static void
test_keep_on_top_old_gowl(void)
{
	FakeGowl f;
	g_autoptr(GError) error = NULL;

	fake_gowl_up(&f, "org.example.Editor");
	f.old_gowl = TRUE;
	g_assert_true(keep_on_top(f.path, &error));
	g_assert_no_error(error);
	g_assert_true(fake_gowl_called(&f, "window.set_above"));
	g_assert_cmpuint(f.window_calls->len, ==, 2);
	g_assert_cmpstr(g_ptr_array_index(f.window_calls, 1), ==,
	                "window.set_sticky 12 true");
	fake_gowl_down(&f);
}

/* No gowl -- every other desktop -- is a quiet NOT_CONNECTED. */
static void
test_keep_on_top_no_gowl(void)
{
	g_autoptr(GError) error = NULL;
	g_autofree gchar *dir = g_dir_make_tmp("cpn-XXXXXX", NULL);
	g_autofree gchar *path = g_build_filename(dir, "gowl.sock", NULL);

	g_assert_false(keep_on_top(path, &error));
	g_assert_error(error, CLAWT_ERROR, CLAWT_ERROR_NOT_CONNECTED);
	clawt_test_remove_tree(dir);
}

int
main(
	int   argc,
	char *argv[]
){
	g_test_init(&argc, &argv, G_TEST_OPTION_ISOLATE_DIRS, NULL);

	g_test_add_func("/point-capture/crop-rect", test_crop_rect);
	g_test_add_func("/point-capture/picture-round-trip",
	                test_picture_round_trip);
	g_test_add_func("/point-capture/driver/main-loop-keeps-running",
	                test_driver_main_loop_keeps_running);
	g_test_add_func("/point-capture/driver/denied-is-never-captured",
	                test_driver_denied_is_never_captured);
	g_test_add_func("/point-capture/driver/unnamed-window",
	                test_driver_unnamed_window);
	g_test_add_func("/point-capture/driver/image-off",
	                test_driver_image_off);
	g_test_add_func("/point-capture/gowl/capture", test_gowl_capture);
	g_test_add_func("/point-capture/gowl/capture-skips-the-shadow",
	                test_gowl_capture_skips_the_shadow);
	g_test_add_func("/point-capture/gowl/denied", test_gowl_denied);
	g_test_add_func("/point-capture/gowl/selection-answers",
	                test_gowl_selection_answers);
	g_test_add_func("/point-capture/gowl/no-window", test_gowl_no_window);
	g_test_add_func("/point-capture/gowl/keep-on-top", test_keep_on_top);
	g_test_add_func("/point-capture/gowl/keep-on-top-old-gowl",
	                test_keep_on_top_old_gowl);
	g_test_add_func("/point-capture/gowl/keep-on-top-no-gowl",
	                test_keep_on_top_no_gowl);
	g_test_add_func("/point-capture/choose-backend", test_choose_backend);
	g_test_add_func("/point-capture/portal/capture", test_portal_capture);
	g_test_add_func("/point-capture/portal/request-honours-a-cancel",
	                test_portal_request_honours_a_cancel);
	g_test_add_func("/point-capture/portal/denied", test_portal_denied);
	g_test_add_func("/point-capture/portal/image-off",
	                test_portal_image_off);
	g_test_add_func("/point-capture/atspi/element-at-pointer",
	                test_atspi_element_at_pointer);
	g_test_add_func("/point-capture/atspi/no-active-window",
	                test_atspi_no_active_window);
	g_test_add_func("/point-capture/pick/capture", test_pick_capture);
	return g_test_run();
}
