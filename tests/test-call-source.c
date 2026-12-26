/*
 * test-call-source.c - A camera and a screen, with no camera and no screen
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * The camera is GStreamer's test picture.  The desktop's picker is a
 * portal of the test's own on a private bus, which shows what is asked of
 * it and answers as somebody pressing Cancel would.
 */

#include "clawtilla.h"

#include <gst/gst.h>

#include "clawt-test-call.h"

typedef struct {
	ClawtCallSource *source;
	gboolean         done;
	gboolean         on;
	GError          *error;
	guint            pictures;
	GBytes          *last;
	gchar           *stopped;
} Fixture;

static void
on_picture(ClawtCallSource *source, GBytes *jpeg, gpointer user_data)
{
	Fixture *f = user_data;

	(void)source;
	f->pictures++;
	g_clear_pointer(&f->last, g_bytes_unref);
	f->last = g_bytes_ref(jpeg);
}

static void
on_stopped(ClawtCallSource *source, const gchar *reason, gpointer user_data)
{
	Fixture *f = user_data;

	(void)source;
	g_assert_null(f->stopped);
	f->stopped = g_strdup(reason);
}

static void
on_started(GObject *object, GAsyncResult *result, gpointer user_data)
{
	Fixture *f = user_data;

	f->on = clawt_call_source_start_finish(CLAWT_CALL_SOURCE(object), result,
	                                       &f->error);
	f->done = TRUE;
}

static void
begin(Fixture *f, ClawtCallPicture from, const gchar *input,
      GCancellable *cancellable)
{
	f->source = clawt_call_source_new(from, input);
	g_signal_connect(f->source, "picture", G_CALLBACK(on_picture), f);
	g_signal_connect(f->source, "stopped", G_CALLBACK(on_stopped), f);
	clawt_call_source_start_async(f->source, "wayland:abc", cancellable,
	                              on_started, f);
}

static void
end(Fixture *f)
{
	clawt_call_source_stop(f->source);
	g_assert_finalize_object(f->source);
	g_clear_error(&f->error);
	g_clear_pointer(&f->last, g_bytes_unref);
	g_free(f->stopped);
	clawt_test_call_settle(50);
}

/* Whether what these need is installed: plugins-good carries the JPEG. */
static gboolean
can_run(void)
{
	g_autoptr(GstElementFactory) jpeg = NULL;
	g_autoptr(GstElementFactory) test = NULL;

	gst_init(NULL, NULL);
	jpeg = gst_element_factory_find("jpegenc");
	test = gst_element_factory_find("videotestsrc");
	if (jpeg != NULL && test != NULL)
		return TRUE;
	g_test_skip("no jpegenc or videotestsrc");
	return FALSE;
}

/* The size a JPEG's frame header (SOF0) says it is. */
static void
jpeg_size(GBytes *jpeg, guint *width, guint *height)
{
	gsize length;
	const guint8 *data = g_bytes_get_data(jpeg, &length);
	gsize at = 2;

	g_assert_cmpuint(length, >, 4);
	g_assert_cmphex(data[0] << 8 | data[1], ==, 0xffd8);
	while (at + 9 < length && data[at] == 0xff && data[at + 1] != 0xc0)
		at += 2 + (data[at + 2] << 8 | data[at + 3]);
	g_assert_cmpuint(at + 9, <, length);
	*height = data[at + 5] << 8 | data[at + 6];
	*width = data[at + 7] << 8 | data[at + 8];
}

/* A JPEG, no side over its limit, its shape kept; and none after stopping. */
static void
test_camera(void)
{
	Fixture f = { 0 };
	guint width = 0;
	guint height = 0;
	guint before;

	if (!can_run())
		return;
	begin(&f, CLAWT_CALL_PICTURE_CAMERA, "videotestsrc is-live=true ! "
	      "video/x-raw,width=2560,height=1440,framerate=30/1", NULL);
	clawt_test_call_wait(f.done);
	g_assert_no_error(f.error);
	g_assert_true(f.on);
	clawt_test_call_wait(f.pictures >= 1);
	jpeg_size(f.last, &width, &height);
	g_assert_cmpuint(width, ==, 1280);
	g_assert_cmpuint(height, ==, 720);

	/* Thirty a second come in, and no more than about one goes out. */
	before = f.pictures;
	clawt_test_call_settle(1200);
	g_assert_cmpuint(f.pictures - before, <=, 2);

	clawt_call_source_stop(f.source);
	before = f.pictures;
	clawt_test_call_settle(1200);
	g_assert_cmpuint(f.pictures, ==, before);
	g_assert_null(f.stopped);
	end(&f);
}

/* It cannot be opened: said, and by name. */
static void
test_no_camera(void)
{
	Fixture f = { 0 };

	if (!can_run())
		return;
	begin(&f, CLAWT_CALL_PICTURE_CAMERA, "no-such-camera", NULL);
	clawt_test_call_wait(f.done);
	g_assert_false(f.on);
	g_assert_nonnull(strstr(f.error->message, "no-such-camera"));
	g_assert_null(f.stopped);
	end(&f);
}

/* Pulled out in the middle of a call: said once. */
static void
test_pulled_out(void)
{
	Fixture f = { 0 };

	if (!can_run())
		return;
	begin(&f, CLAWT_CALL_PICTURE_CAMERA, "videotestsrc num-buffers=3", NULL);
	clawt_test_call_wait(f.done);
	g_assert_true(f.on);
	clawt_test_call_wait(f.stopped != NULL);
	end(&f);
}

/* Off again before it was on: it does not come on. */
static void
test_changed_mind(void)
{
	Fixture f = { 0 };

	if (!can_run())
		return;
	begin(&f, CLAWT_CALL_PICTURE_CAMERA, "videotestsrc is-live=true", NULL);
	clawt_call_source_stop(f.source);
	clawt_test_call_wait(f.done);
	g_assert_error(f.error, G_IO_ERROR, G_IO_ERROR_CANCELLED);
	clawt_test_call_settle(100);
	g_assert_cmpuint(f.pictures, ==, 0);
	end(&f);
}

/* A session bus with nobody else on it; %NULL without a dbus-daemon. */
static GTestDBus *bus;

/* ── The desktop's picker ────────────────────────────────────────── */

static const gchar PORTAL_XML[] =
	"<node><interface name='org.freedesktop.portal.ScreenCast'>"
	"<method name='CreateSession'><arg type='a{sv}' direction='in'/>"
	"<arg type='o' direction='out'/></method>"
	"<method name='SelectSources'><arg type='o' direction='in'/>"
	"<arg type='a{sv}' direction='in'/><arg type='o' direction='out'/>"
	"</method>"
	"<method name='Start'><arg type='o' direction='in'/>"
	"<arg type='s' direction='in'/><arg type='a{sv}' direction='in'/>"
	"<arg type='o' direction='out'/></method>"
	"</interface></node>";

typedef struct {
	GMutex           lock;
	GVariant        *select;      /* what SelectSources was asked */
	gchar           *parent;
	gboolean         closed;
	gboolean         answer;      /* Start: Cancel, or nothing at all */
	gboolean         asked;
	GDBusConnection *connection;
	GMainLoop       *loop;
	GMainContext    *context;
	gboolean         up;
} Portal;

static void
portal_call(GDBusConnection *connection, const gchar *sender,
            const gchar *path, const gchar *interface, const gchar *method,
            GVariant *parameters, GDBusMethodInvocation *invocation,
            gpointer user_data)
{
	Portal *portal = user_data;
	guint last = g_variant_n_children(parameters) - 1;
	g_autoptr(GVariant) options = g_variant_get_child_value(parameters, last);
	g_autofree gchar *name = g_strdelimit(g_strdup(sender + 1), ".", '_');
	g_autofree gchar *request = NULL;
	const gchar *token = "";
	GVariantBuilder results;
	guint32 response = 0;
	gboolean answer = TRUE;

	(void)path;
	(void)interface;
	g_variant_lookup(options, "handle_token", "&s", &token);
	request = g_strdup_printf("/org/freedesktop/portal/desktop/request/%s/%s",
	                          name, token);
	g_variant_builder_init(&results, G_VARIANT_TYPE_VARDICT);
	g_mutex_lock(&portal->lock);
	if (g_str_equal(method, "CreateSession")) {
		g_variant_builder_add(&results, "{sv}", "session_handle",
		                      g_variant_new_string("/test/session"));
	} else if (g_str_equal(method, "SelectSources")) {
		portal->select = g_variant_ref(options);
	} else {
		g_variant_get_child(parameters, 1, "s", &portal->parent);
		portal->asked = TRUE;
		answer = portal->answer;
		response = 1;
	}
	g_mutex_unlock(&portal->lock);
	g_dbus_method_invocation_return_value(invocation,
	                                      g_variant_new("(o)", request));
	if (answer)
		g_dbus_connection_emit_signal(connection, sender, request,
			"org.freedesktop.portal.Request", "Response",
			g_variant_new("(ua{sv})", response, &results), NULL);
	else
		g_variant_builder_clear(&results);
}

static GDBusMessage *
portal_sees(GDBusConnection *connection, GDBusMessage *message,
            gboolean incoming, gpointer user_data)
{
	Portal *portal = user_data;

	(void)connection;
	/* Session.Close and Request.Close: both take the picker down. */
	if (incoming && g_strcmp0(g_dbus_message_get_member(message),
	                          "Close") == 0) {
		g_mutex_lock(&portal->lock);
		portal->closed = TRUE;
		g_mutex_unlock(&portal->lock);
	}
	return message;
}

static gpointer
portal_run(gpointer data)
{
	static const GDBusInterfaceVTable table = { portal_call, NULL, NULL,
	                                            { NULL } };
	Portal *portal = data;
	g_autoptr(GDBusNodeInfo) info = g_dbus_node_info_new_for_xml(PORTAL_XML,
		NULL);
	g_autoptr(GVariant) named = NULL;
	guint filter;

	g_main_context_push_thread_default(portal->context);
	portal->connection = g_dbus_connection_new_for_address_sync(
		g_getenv("DBUS_SESSION_BUS_ADDRESS"),
		G_DBUS_CONNECTION_FLAGS_AUTHENTICATION_CLIENT |
		G_DBUS_CONNECTION_FLAGS_MESSAGE_BUS_CONNECTION, NULL, NULL, NULL);
	g_assert_nonnull(portal->connection);
	filter = g_dbus_connection_add_filter(portal->connection, portal_sees,
	                                      portal, NULL);
	g_dbus_connection_register_object(portal->connection,
		"/org/freedesktop/portal/desktop", info->interfaces[0], &table,
		portal, NULL, NULL);
	named = g_dbus_connection_call_sync(portal->connection,
		"org.freedesktop.DBus", "/org/freedesktop/DBus",
		"org.freedesktop.DBus", "RequestName",
		g_variant_new("(su)", "org.freedesktop.portal.Desktop", 0), NULL, 0,
		-1, NULL, NULL);
	g_assert_nonnull(named);
	g_mutex_lock(&portal->lock);
	portal->up = TRUE;
	g_mutex_unlock(&portal->lock);
	g_main_loop_run(portal->loop);
	g_dbus_connection_remove_filter(portal->connection, filter);
	g_dbus_connection_close_sync(portal->connection, NULL, NULL);
	g_clear_object(&portal->connection);
	while (g_main_context_iteration(portal->context, FALSE))
		;
	g_main_context_pop_thread_default(portal->context);
	return NULL;
}

/* It happens on the portal's thread, which wakes nobody here. */
static void
portal_wait_for(Portal *portal, gboolean *flag, const gchar *what)
{
	gboolean value = FALSE;
	guint tries;

	for (tries = 0; !value && tries < 2000; tries++) {
		clawt_test_call_settle(10);
		g_mutex_lock(&portal->lock);
		value = *flag;
		g_mutex_unlock(&portal->lock);
	}
	if (!value)
		g_error("the portal was never %s", what);
}
#define portal_wait(portal, flag) portal_wait_for((portal), (flag), #flag)

/*
 * The desktop is asked, for this window, and to remember nothing.  Cancel
 * is no failure, and a call hung up under the picker takes it down.
 */
static void
test_picker(gconstpointer data)
{
	gboolean answer = GPOINTER_TO_INT(data);
	Fixture f = { 0 };
	Portal portal = { 0 };
	GThread *thread;
	g_autoptr(GCancellable) cancel = g_cancellable_new();
	g_autoptr(GVariant) restore = NULL;
	guint32 persist = 99;
	guint32 types = 0;

	if (bus == NULL) {
		g_test_skip("no dbus-daemon");
		return;
	}
	g_mutex_init(&portal.lock);
	portal.answer = answer;
	portal.context = g_main_context_new();
	portal.loop = g_main_loop_new(portal.context, FALSE);
	thread = g_thread_new("portal", portal_run, &portal);
	portal_wait(&portal, &portal.up);

	begin(&f, CLAWT_CALL_PICTURE_SCREEN, NULL, cancel);
	portal_wait(&portal, &portal.asked);
	if (!answer)
		g_cancellable_cancel(cancel);
	clawt_test_call_wait(f.done);
	g_assert_false(f.on);
	g_assert_error(f.error, G_IO_ERROR, G_IO_ERROR_CANCELLED);
	portal_wait(&portal, &portal.closed);

	g_assert_cmpstr(portal.parent, ==, "wayland:abc");
	g_assert_true(g_variant_lookup(portal.select, "persist_mode", "u",
	                               &persist));
	g_assert_cmpuint(persist, ==, 0);
	g_assert_true(g_variant_lookup(portal.select, "types", "u", &types));
	g_assert_cmpuint(types, ==, 3);
	restore = g_variant_lookup_value(portal.select, "restore_token", NULL);
	g_assert_null(restore);

	end(&f);
	g_main_loop_quit(portal.loop);
	g_thread_join(thread);
	g_main_loop_unref(portal.loop);
	g_main_context_unref(portal.context);
	g_variant_unref(portal.select);
	g_free(portal.parent);
	g_mutex_clear(&portal.lock);
}

gint
main(gint argc, gchar **argv)
{
	g_autofree gchar *daemon = g_find_program_in_path("dbus-daemon");
	gint status;

	g_test_init(&argc, &argv, NULL);
	/* It forks, so before there are threads. */
	if (daemon != NULL) {
		bus = g_test_dbus_new(G_TEST_DBUS_NONE);
		g_test_dbus_up(bus);
	}

	g_test_add_data_func("/call-source/picker/cancel", GINT_TO_POINTER(TRUE),
	                     test_picker);
	g_test_add_data_func("/call-source/picker/hung-up",
	                     GINT_TO_POINTER(FALSE), test_picker);
	g_test_add_func("/call-source/camera", test_camera);
	g_test_add_func("/call-source/no-camera", test_no_camera);
	g_test_add_func("/call-source/pulled-out", test_pulled_out);
	g_test_add_func("/call-source/changed-mind", test_changed_mind);
	status = g_test_run();
	if (bus != NULL) {
		g_test_dbus_stop(bus);
		g_clear_object(&bus);
	}
	return status;
}
