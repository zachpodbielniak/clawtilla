/*
 * test-point-shortcut.c - Point and Chat's key through the portal
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * ClawtPointShortcut (src/point/clawt-point-shortcut.c) against a fake
 * GlobalShortcuts portal on a private bus (GTestDBus): the session and
 * the binding asked for in the portal's own spelling, the key the
 * desktop says it gave, ::activated for this session's `point` and for
 * nothing else, and the two answers a client turns into the
 * desktop-shortcut fallback -- no portal at all, and a declined
 * binding.  All of it on the test's own main context, never waited on.
 */

#include <clawtilla.h>

#include <string.h>

#include "clawt-test-util.h"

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


static const gchar portal_xml[] =
	"<node><interface name='org.freedesktop.portal.GlobalShortcuts'>"
	" <method name='CreateSession'><arg type='a{sv}' direction='in'/>"
	"  <arg type='o' direction='out'/></method>"
	" <method name='BindShortcuts'><arg type='o' direction='in'/>"
	"  <arg type='a(sa{sv})' direction='in'/><arg type='s' direction='in'/>"
	"  <arg type='a{sv}' direction='in'/><arg type='o' direction='out'/>"
	" </method>"
	"</interface></node>";

typedef struct {
	GTestDBus       *bus;
	GDBusConnection *service;
	GDBusNodeInfo   *info;
	guint            registration;
	guint32          bind_response;     /* 0 grants, 1 declines */
	gchar           *preferred;         /* what BindShortcuts asked for */
	gchar           *client;            /* the client's unique name */
	gchar           *session;
} FakePortal;

static void
reply_with_response(FakePortal *f, GDBusMethodInvocation *inv,
                    GVariant *options, guint32 response, GVariant *results)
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
	g_dbus_connection_emit_signal(f->service,
		g_dbus_method_invocation_get_sender(inv), path,
		"org.freedesktop.portal.Request", "Response",
		g_variant_new("(u@a{sv})", response, results), NULL);
}

static void
portal_method(GDBusConnection *conn, const gchar *sender, const gchar *path,
              const gchar *iface, const gchar *method, GVariant *params,
              GDBusMethodInvocation *inv, gpointer user_data)
{
	FakePortal *f = user_data;
	GVariantBuilder r;

	(void)conn; (void)path; (void)iface;
	g_free(f->client);
	f->client = g_strdup(sender);
	g_variant_builder_init(&r, G_VARIANT_TYPE_VARDICT);

	if (g_strcmp0(method, "CreateSession") == 0) {
		g_autoptr(GVariant) options = g_variant_get_child_value(params, 0);

		g_free(f->session);
		f->session = g_strdup("/org/freedesktop/portal/desktop/session/a/b");
		g_variant_builder_add(&r, "{sv}", "session_handle",
		                      g_variant_new_string(f->session));
		reply_with_response(f, inv, options, 0,
		                    g_variant_builder_end(&r));
	} else {
		g_autoptr(GVariant) list = g_variant_get_child_value(params, 1);
		g_autoptr(GVariant) options = g_variant_get_child_value(params, 3);
		g_autoptr(GVariant) props = NULL;
		const gchar *id = NULL;
		const gchar *session = NULL;
		GVariantBuilder shortcuts;
		GVariantBuilder given;

		g_variant_get_child(params, 0, "&o", &session);
		g_assert_cmpstr(session, ==, f->session);
		g_assert_cmpuint(g_variant_n_children(list), ==, 1);
		g_variant_get_child(list, 0, "(&s@a{sv})", &id, &props);
		g_assert_cmpstr(id, ==, CLAWT_POINT_SHORTCUT_ID);
		g_free(f->preferred);
		g_variant_lookup(props, "preferred_trigger", "s", &f->preferred);

		g_variant_builder_init(&given, G_VARIANT_TYPE_VARDICT);
		g_variant_builder_add(&given, "{sv}", "trigger_description",
		                      g_variant_new_string("Super+Ctrl+."));
		g_variant_builder_init(&shortcuts, G_VARIANT_TYPE("a(sa{sv})"));
		g_variant_builder_add(&shortcuts, "(sa{sv})", "point", &given);
		g_variant_builder_add(&r, "{sv}", "shortcuts",
		                      g_variant_builder_end(&shortcuts));
		reply_with_response(f, inv, options, f->bind_response,
		                    g_variant_builder_end(&r));
	}
}

static const GDBusInterfaceVTable portal_vtable = {
	portal_method, NULL, NULL, { NULL }
};

static gboolean
fake_portal_up(FakePortal *f, gboolean with_portal)
{
	g_autoptr(GError) error = NULL;

	memset(f, 0, sizeof *f);
	if (!clawt_point_test_have_dbus_daemon())
		return FALSE;
	f->bus = g_test_dbus_new(G_TEST_DBUS_NONE);
	g_test_dbus_up(f->bus);
	f->service = g_dbus_connection_new_for_address_sync(
		g_test_dbus_get_bus_address(f->bus),
		G_DBUS_CONNECTION_FLAGS_AUTHENTICATION_CLIENT |
		G_DBUS_CONNECTION_FLAGS_MESSAGE_BUS_CONNECTION,
		NULL, NULL, &error);
	g_assert_no_error(error);
	if (!with_portal)
		return TRUE;
	f->info = g_dbus_node_info_new_for_xml(portal_xml, &error);
	g_assert_no_error(error);
	f->registration = g_dbus_connection_register_object(f->service,
		"/org/freedesktop/portal/desktop", f->info->interfaces[0],
		&portal_vtable, f, NULL, &error);
	g_assert_no_error(error);
	{
		g_autoptr(GVariant) r = g_dbus_connection_call_sync(f->service,
			"org.freedesktop.DBus", "/org/freedesktop/DBus",
			"org.freedesktop.DBus", "RequestName",
			g_variant_new("(su)", "org.freedesktop.portal.Desktop", 4u),
			G_VARIANT_TYPE("(u)"), G_DBUS_CALL_FLAGS_NONE, -1, NULL, &error);

		g_assert_no_error(error);
	}
	return TRUE;
}

static void
fake_portal_down(FakePortal *f)
{
	if (f->registration != 0)
		g_dbus_connection_unregister_object(f->service, f->registration);
	g_dbus_connection_close_sync(f->service, NULL, NULL);
	g_clear_object(&f->service);
	g_clear_pointer(&f->info, g_dbus_node_info_unref);
	g_free(f->preferred);
	g_free(f->client);
	g_free(f->session);
	g_test_dbus_down(f->bus);
	g_object_unref(f->bus);
}

typedef struct {
	gboolean  done;
	gboolean  ok;
	gchar    *trigger;
	GError   *error;
	guint     activations;
} Bound;

static void
on_bound(GObject *source, GAsyncResult *res, gpointer user_data)
{
	Bound *b = user_data;

	b->ok = clawt_point_shortcut_bind_finish(CLAWT_POINT_SHORTCUT(source),
	                                         res, &b->trigger, &b->error);
	b->done = TRUE;
}

static void
on_activated(ClawtPointShortcut *s, gpointer user_data)
{
	Bound *b = user_data;

	(void)s;
	b->activations++;
}

static GDBusConnection *
client_bus(FakePortal *f)
{
	g_autoptr(GError) error = NULL;
	GDBusConnection *c = g_dbus_connection_new_for_address_sync(
		g_test_dbus_get_bus_address(f->bus),
		G_DBUS_CONNECTION_FLAGS_AUTHENTICATION_CLIENT |
		G_DBUS_CONNECTION_FLAGS_MESSAGE_BUS_CONNECTION,
		NULL, NULL, &error);

	g_assert_no_error(error);
	return c;
}

static void
iterate_until(gboolean *flag)
{
	gint64 deadline = g_get_monotonic_time() + 10 * G_USEC_PER_SEC;

	while (!*flag) {
		g_assert_cmpint(g_get_monotonic_time(), <, deadline);
		g_main_context_iteration(NULL, TRUE);
	}
}

/* Bound, in the portal's spelling, and ::activated for this session's
   `point` only. */
static void
test_bind_and_activate(
	void
){
	FakePortal f;
	g_autoptr(GDBusConnection) bus = NULL;
	g_autoptr(ClawtPointShortcut) s = clawt_point_shortcut_new();
	Bound b = { FALSE, FALSE, NULL, NULL, 0 };
	gint64 deadline;

	if (!fake_portal_up(&f, TRUE)) {
		g_test_skip("no dbus-daemon for a private bus");
		return;
	}
	bus = client_bus(&f);
	g_signal_connect(s, "activated", G_CALLBACK(on_activated), &b);
	g_assert_false(clawt_point_shortcut_is_bound(s));
	clawt_point_shortcut_bind_async(s, bus, "Ask an agent about what you "
	                                "point at", NULL, on_bound, &b);
	iterate_until(&b.done);
	g_assert_no_error(b.error);
	g_assert_true(b.ok);
	g_assert_true(clawt_point_shortcut_is_bound(s));
	g_assert_cmpstr(b.trigger, ==, "Super+Ctrl+.");
	g_assert_cmpstr(f.preferred, ==, "LOGO+CTRL+period");

	/* Another session's press, another shortcut: not ours */
	g_dbus_connection_emit_signal(f.service, f.client,
		"/org/freedesktop/portal/desktop",
		"org.freedesktop.portal.GlobalShortcuts", "Activated",
		g_variant_new("(ost@a{sv})", "/org/freedesktop/portal/desktop/"
		              "session/other/x", "point", (guint64)1,
		              g_variant_new_array(G_VARIANT_TYPE("{sv}"), NULL, 0)),
		NULL);
	g_dbus_connection_emit_signal(f.service, f.client,
		"/org/freedesktop/portal/desktop",
		"org.freedesktop.portal.GlobalShortcuts", "Activated",
		g_variant_new("(ost@a{sv})", f.session, "other", (guint64)2,
		              g_variant_new_array(G_VARIANT_TYPE("{sv}"), NULL, 0)),
		NULL);
	/* ...and ours */
	g_dbus_connection_emit_signal(f.service, f.client,
		"/org/freedesktop/portal/desktop",
		"org.freedesktop.portal.GlobalShortcuts", "Activated",
		g_variant_new("(ost@a{sv})", f.session, "point", (guint64)3,
		              g_variant_new_array(G_VARIANT_TYPE("{sv}"), NULL, 0)),
		NULL);
	deadline = g_get_monotonic_time() + 10 * G_USEC_PER_SEC;
	while (b.activations == 0) {
		g_assert_cmpint(g_get_monotonic_time(), <, deadline);
		g_main_context_iteration(NULL, TRUE);
	}
	/* the two strangers were delivered before ours and did nothing */
	g_assert_cmpuint(b.activations, ==, 1);

	g_free(b.trigger);
	g_clear_object(&s);
	while (g_main_context_iteration(NULL, FALSE))
		;
	g_dbus_connection_close_sync(bus, NULL, NULL);
	fake_portal_down(&f);
}

/* A desktop with no GlobalShortcuts portal: "not supported", the answer
   a client turns into the desktop-shortcut fallback. */
static void
test_no_portal(
	void
){
	FakePortal f;
	g_autoptr(GDBusConnection) bus = NULL;
	g_autoptr(ClawtPointShortcut) s = clawt_point_shortcut_new();
	Bound b = { FALSE, FALSE, NULL, NULL, 0 };

	if (!fake_portal_up(&f, FALSE)) {
		g_test_skip("no dbus-daemon for a private bus");
		return;
	}
	bus = client_bus(&f);
	clawt_point_shortcut_bind_async(s, bus, "x", NULL, on_bound, &b);
	iterate_until(&b.done);
	g_assert_false(b.ok);
	g_assert_error(b.error, CLAWT_ERROR, CLAWT_ERROR_NOT_SUPPORTED);
	g_assert_false(clawt_point_shortcut_is_bound(s));
	g_clear_error(&b.error);
	g_clear_object(&s);
	g_dbus_connection_close_sync(bus, NULL, NULL);
	fake_portal_down(&f);
}

/* The person declined: refused, not bound. */
static void
test_declined(
	void
){
	FakePortal f;
	g_autoptr(GDBusConnection) bus = NULL;
	g_autoptr(ClawtPointShortcut) s = clawt_point_shortcut_new();
	Bound b = { FALSE, FALSE, NULL, NULL, 0 };

	if (!fake_portal_up(&f, TRUE)) {
		g_test_skip("no dbus-daemon for a private bus");
		return;
	}
	f.bind_response = 1;
	bus = client_bus(&f);
	clawt_point_shortcut_bind_async(s, bus, "x", NULL, on_bound, &b);
	iterate_until(&b.done);
	g_assert_false(b.ok);
	g_assert_error(b.error, CLAWT_ERROR, CLAWT_ERROR_PERMISSION_DENIED);
	g_assert_false(clawt_point_shortcut_is_bound(s));
	g_clear_error(&b.error);
	g_free(b.trigger);
	g_clear_object(&s);
	while (g_main_context_iteration(NULL, FALSE))
		;
	g_dbus_connection_close_sync(bus, NULL, NULL);
	fake_portal_down(&f);
}

int
main(
	int   argc,
	char *argv[]
){
	g_test_init(&argc, &argv, NULL);
	g_test_add_func("/point-shortcut/bind-and-activate",
	                test_bind_and_activate);
	g_test_add_func("/point-shortcut/no-portal", test_no_portal);
	g_test_add_func("/point-shortcut/declined", test_declined);
	return g_test_run();
}
