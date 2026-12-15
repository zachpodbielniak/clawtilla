/*
 * test-point-screen.c - Point and Chat: a real screen frame
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * The one piece of capture that no fake can stand in for: a frame of a
 * real PipeWire screen stream, read with libpipewire, with the cursor's
 * position from the stream's metadata.  The ScreenCast portal is a
 * front for exactly this -- under GNOME, xdg-desktop-portal-gnome asks
 * mutter's org.gnome.Mutter.ScreenCast for the stream -- so this asks
 * mutter directly, which needs no approval dialog, and hands the node to
 * clawt_point_pipewire_grab() as the portal backend would.
 *
 * Behind CLAWT_TEST_INTEGRATION=1, and it needs a session bus with
 * mutter's ScreenCast on it and a PipeWire with a session manager: the
 * operator's headless rig is `xvfb-run` (a headless mutter) with
 * `pipewire` and `wireplumber` started inside it (docs/point.org,
 * "Testing").  Skipped, saying why, wherever any of it is missing.
 */

#include <clawtilla.h>

#include <string.h>

#include "clawt-test-util.h"
#include "point/clawt-point-private.h"

#define MUTTER_SC "org.gnome.Mutter.ScreenCast"

typedef struct {
	guint32  node;
	gboolean added;
} Added;

static void
on_stream_added(GDBusConnection *c, const gchar *sender, const gchar *path,
                const gchar *iface, const gchar *signal, GVariant *params,
                gpointer user_data)
{
	Added *a = user_data;

	(void)c; (void)sender; (void)path; (void)iface; (void)signal;
	g_variant_get(params, "(u)", &a->node);
	a->added = TRUE;
}

static void
test_frame_and_cursor(
	void
){
	g_autoptr(GDBusConnection) bus = NULL;
	g_autoptr(GVariant) reply = NULL;
	g_autoptr(GError) error = NULL;
	g_autoptr(GBytes) rgba = NULL;
	g_autoptr(GBytes) png = NULL;
	const gchar *session = NULL;
	const gchar *stream = NULL;
	g_autofree gchar *session_path = NULL;
	g_autofree gchar *stream_path = NULL;
	GVariantBuilder props;
	Added added = { 0, FALSE };
	gint64 deadline;
	guint sub;
	gint w = 0;
	gint h = 0;
	gboolean has_cursor = FALSE;
	gboolean grabbed;
	gint cx = -1;
	gint cy = -1;

	if (g_getenv("CLAWT_TEST_INTEGRATION") == NULL) {
		g_test_skip("needs CLAWT_TEST_INTEGRATION=1 and a compositor");
		return;
	}
	if (!clawt_point_pipewire_available()) {
		g_test_skip("this build has no libpipewire (PIPEWIRE=0)");
		return;
	}
	bus = g_bus_get_sync(G_BUS_TYPE_SESSION, NULL, NULL);
	if (bus == NULL) {
		g_test_skip("no session bus");
		return;
	}
	reply = g_dbus_connection_call_sync(bus, MUTTER_SC,
		"/org/gnome/Mutter/ScreenCast", MUTTER_SC, "CreateSession",
		g_variant_new("(a{sv})", NULL), G_VARIANT_TYPE("(o)"),
		G_DBUS_CALL_FLAGS_NO_AUTO_START, 5000, NULL, &error);
	if (reply == NULL) {
		g_test_skip("no mutter ScreenCast on this session bus (run under "
		            "xvfb-run with pipewire and wireplumber)");
		return;
	}
	g_variant_get(reply, "(&o)", &session);
	session_path = g_strdup(session);
	g_clear_pointer(&reply, g_variant_unref);

	/* The cursor as metadata: mutter's cursor-mode 2, what the portal's
	   METADATA mode asks it for. */
	g_variant_builder_init(&props, G_VARIANT_TYPE_VARDICT);
	g_variant_builder_add(&props, "{sv}", "cursor-mode",
	                      g_variant_new_uint32(2));
	reply = g_dbus_connection_call_sync(bus, MUTTER_SC, session_path,
		MUTTER_SC ".Session", "RecordMonitor",
		g_variant_new("(sa{sv})", "", &props), G_VARIANT_TYPE("(o)"),
		G_DBUS_CALL_FLAGS_NONE, 5000, NULL, &error);
	g_assert_no_error(error);
	g_variant_get(reply, "(&o)", &stream);
	stream_path = g_strdup(stream);
	g_clear_pointer(&reply, g_variant_unref);

	sub = g_dbus_connection_signal_subscribe(bus, MUTTER_SC,
		MUTTER_SC ".Stream", "PipeWireStreamAdded", stream_path, NULL,
		G_DBUS_SIGNAL_FLAGS_NONE, on_stream_added, &added, NULL);
	reply = g_dbus_connection_call_sync(bus, MUTTER_SC, session_path,
		MUTTER_SC ".Session", "Start", NULL, NULL, G_DBUS_CALL_FLAGS_NONE,
		5000, NULL, &error);
	g_assert_no_error(error);
	deadline = g_get_monotonic_time() + 10 * G_USEC_PER_SEC;
	while (!added.added) {
		g_assert_cmpint(g_get_monotonic_time(), <, deadline);
		g_main_context_iteration(NULL, TRUE);
	}
	g_dbus_connection_signal_unsubscribe(bus, sub);

	/* The error first: a bare FALSE says nothing about which of the
	   negotiation, the buffer or the timeout failed. */
	grabbed = clawt_point_pipewire_grab(-1, added.node, 0, &rgba, &w, &h,
	                                    &has_cursor, &cx, &cy, &error);
	g_assert_no_error(error);
	g_assert_true(grabbed);
	g_assert_cmpint(w, >, 0);
	g_assert_cmpint(h, >, 0);
	g_assert_cmpuint(g_bytes_get_size(rgba), ==, (gsize)w * (gsize)h * 4);
	g_test_message("frame %dx%d, cursor %s (%d, %d)", w, h,
	               has_cursor ? "at" : "not reported", cx, cy);
	if (has_cursor) {
		g_assert_cmpint(cx, >=, 0);
		g_assert_cmpint(cy, >=, 0);
	}

	/* ...and it encodes, which is what goes to the agent */
	png = clawt_point_image_encode_png(rgba, w, h, &error);
	g_assert_no_error(error);
	g_assert_nonnull(png);
	if (g_getenv("CLAWT_TEST_POINT_FRAME") != NULL)
		g_file_set_contents(g_getenv("CLAWT_TEST_POINT_FRAME"),
		                    g_bytes_get_data(png, NULL),
		                    (gssize)g_bytes_get_size(png), NULL);

	/* With a settle window -- the portal asks for one after its dialog --
	   the grab keeps taking frames for that long and still returns one. */
	{
		g_autoptr(GBytes) later = NULL;
		gint lw = 0;
		gint lh = 0;
		gint64 started = g_get_monotonic_time();

		grabbed = clawt_point_pipewire_grab(-1, added.node, 600, &later,
		                                    &lw, &lh, &has_cursor, &cx, &cy,
		                                    &error);
		g_assert_no_error(error);
		g_assert_true(grabbed);
		g_assert_cmpint(lw, ==, w);
		g_assert_cmpint(lh, ==, h);
		g_assert_cmpint(g_get_monotonic_time() - started, >=, 590 * 1000);
	}

	g_clear_pointer(&reply, g_variant_unref);
	reply = g_dbus_connection_call_sync(bus, MUTTER_SC, session_path,
		MUTTER_SC ".Session", "Stop", NULL, NULL, G_DBUS_CALL_FLAGS_NONE,
		5000, NULL, NULL);
}

int
main(
	int   argc,
	char *argv[]
){
	g_test_init(&argc, &argv, NULL);
	g_test_add_func("/point-screen/frame-and-cursor", test_frame_and_cursor);
	return g_test_run();
}
