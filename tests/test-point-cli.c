/*
 * test-point-cli.c - `clawtilla point` reaches the running client
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * The CLI binary itself, against fake clients on a private bus
 * (GTestDBus): it activates clawtilla-gtk's app.point through
 * org.gtk.Actions with the agent and the mode, prefers GTK over lrg,
 * reaches clawtilla-lrg's Point when GTK is not there, and carries no
 * token or socket on the way -- the running client holds the
 * connection.  Starting clawtilla-gtk when neither runs is the one path
 * not driven here: it would open a window.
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


static const gchar actions_xml[] =
	"<node>"
	" <interface name='org.gtk.Actions'>"
	"  <method name='Activate'><arg type='s' direction='in'/>"
	"   <arg type='av' direction='in'/><arg type='a{sv}' direction='in'/>"
	"  </method>"
	" </interface>"
	" <interface name='org.clawtilla.Lrg'>"
	"  <method name='Point'><arg type='s' direction='in'/>"
	"   <arg type='s' direction='in'/></method>"
	" </interface>"
	"</node>";

typedef struct {
	GTestDBus       *bus;
	GDBusConnection *service;
	GDBusNodeInfo   *info;
	gchar           *gtk_call;     /* "action agent mode" */
	gchar           *lrg_call;     /* "agent mode" */
} Fake;

static void
fake_method(GDBusConnection *conn, const gchar *sender, const gchar *path,
            const gchar *iface, const gchar *method, GVariant *params,
            GDBusMethodInvocation *inv, gpointer user_data)
{
	Fake *f = user_data;

	(void)conn; (void)sender; (void)path; (void)method;
	if (g_strcmp0(iface, "org.gtk.Actions") == 0) {
		const gchar *action = NULL;
		g_autoptr(GVariant) list = NULL;
		g_autoptr(GVariant) first = NULL;
		g_autoptr(GVariant) inner = NULL;
		const gchar *agent = NULL;
		const gchar *mode = NULL;

		g_variant_get(params, "(&s@ava{sv})", &action, &list, NULL);
		g_assert_cmpuint(g_variant_n_children(list), ==, 1);
		first = g_variant_get_child_value(list, 0);
		inner = g_variant_get_variant(first);
		g_variant_get(inner, "(&s&s)", &agent, &mode);
		g_free(f->gtk_call);
		f->gtk_call = g_strdup_printf("%s %s %s", action, agent, mode);
	} else {
		const gchar *agent = NULL;
		const gchar *mode = NULL;

		g_variant_get(params, "(&s&s)", &agent, &mode);
		g_free(f->lrg_call);
		f->lrg_call = g_strdup_printf("%s %s", agent, mode);
	}
	g_dbus_method_invocation_return_value(inv, NULL);
}

static const GDBusInterfaceVTable fake_vtable = {
	fake_method, NULL, NULL, { NULL }
};

static void
own(Fake *f, const gchar *name, const gchar *path, guint iface)
{
	g_autoptr(GError) error = NULL;
	g_autoptr(GVariant) r = NULL;

	g_dbus_connection_register_object(f->service, path,
	                                  f->info->interfaces[iface],
	                                  &fake_vtable, f, NULL, &error);
	g_assert_no_error(error);
	r = g_dbus_connection_call_sync(f->service, "org.freedesktop.DBus",
		"/org/freedesktop/DBus", "org.freedesktop.DBus", "RequestName",
		g_variant_new("(su)", name, 4u), G_VARIANT_TYPE("(u)"),
		G_DBUS_CALL_FLAGS_NONE, -1, NULL, &error);
	g_assert_no_error(error);
}

static gboolean
fake_up(Fake *f)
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
	f->info = g_dbus_node_info_new_for_xml(actions_xml, &error);
	g_assert_no_error(error);
	return TRUE;
}

static void
fake_down(Fake *f)
{
	g_dbus_connection_close_sync(f->service, NULL, NULL);
	g_clear_object(&f->service);
	g_dbus_node_info_unref(f->info);
	g_free(f->gtk_call);
	g_free(f->lrg_call);
	g_test_dbus_down(f->bus);
	g_object_unref(f->bus);
}

/* The CLI beside this test's build directory. */
static gchar *
cli_path(void)
{
	g_autofree gchar *self = g_file_read_link("/proc/self/exe", NULL);
	g_autofree gchar *dir = g_path_get_dirname(self);
	g_autofree gchar *up = g_path_get_dirname(dir);

	return g_build_filename(up, "clawtilla", NULL);
}

static void
on_exited(GObject *source, GAsyncResult *res, gpointer user_data)
{
	(void)source; (void)res;
	*(gboolean *)user_data = TRUE;
}

/* Runs `clawtilla point ARGS` on the private bus while this thread
   dispatches the fake's calls.  Returns the exit status. */
static gint
run_point(Fake *f, const gchar *const *args)
{
	g_autofree gchar *cli = cli_path();
	g_autoptr(GPtrArray) argv = g_ptr_array_new();
	g_autoptr(GSubprocessLauncher) launcher = NULL;
	g_autoptr(GSubprocess) proc = NULL;
	g_autoptr(GError) error = NULL;
	gint64 deadline = g_get_monotonic_time() + 20 * G_USEC_PER_SEC;
	gboolean exited = FALSE;
	guint i;

	g_ptr_array_add(argv, cli);
	g_ptr_array_add(argv, (gpointer)"point");
	for (i = 0; args != NULL && args[i] != NULL; i++)
		g_ptr_array_add(argv, (gpointer)args[i]);
	g_ptr_array_add(argv, NULL);

	launcher = g_subprocess_launcher_new(G_SUBPROCESS_FLAGS_STDOUT_SILENCE);
	g_subprocess_launcher_setenv(launcher, "DBUS_SESSION_BUS_ADDRESS",
	                             g_test_dbus_get_bus_address(f->bus), TRUE);
	proc = g_subprocess_launcher_spawnv(launcher,
	                                    (const gchar * const *)argv->pdata,
	                                    &error);
	g_assert_no_error(error);
	/* the fake answers from this thread's default context, which the
	   wait runs on too */
	g_subprocess_wait_async(proc, NULL, on_exited, &exited);
	while (!exited) {
		g_assert_cmpint(g_get_monotonic_time(), <, deadline);
		g_main_context_iteration(NULL, TRUE);
	}
	return g_subprocess_get_exit_status(proc);
}

static void
test_reaches_gtk(
	void
){
	Fake f;
	static const gchar *const work[] = { "--agent", "scout", "--work",
	                                     NULL };

	if (!fake_up(&f)) {
		g_test_skip("no dbus-daemon for a private bus");
		return;
	}
	own(&f, "org.clawtilla.Gtk", "/org/clawtilla/Gtk", 0);
	/* lrg runs too: GTK is asked first */
	own(&f, "org.clawtilla.Lrg", "/org/clawtilla/Lrg", 1);

	g_assert_cmpint(run_point(&f, NULL), ==, 0);
	g_assert_cmpstr(f.gtk_call, ==, "point  ask");
	g_assert_cmpint(run_point(&f, work), ==, 0);
	g_assert_cmpstr(f.gtk_call, ==, "point scout work");
	g_assert_null(f.lrg_call);
	fake_down(&f);
}

static void
test_reaches_lrg(
	void
){
	Fake f;
	static const gchar *const agent[] = { "--agent=kudu", NULL };

	if (!fake_up(&f)) {
		g_test_skip("no dbus-daemon for a private bus");
		return;
	}
	own(&f, "org.clawtilla.Lrg", "/org/clawtilla/Lrg", 1);
	g_assert_cmpint(run_point(&f, agent), ==, 0);
	g_assert_cmpstr(f.lrg_call, ==, "kudu ask");
	fake_down(&f);
}

static void
test_refuses_junk(
	void
){
	Fake f;
	static const gchar *const junk[] = { "--socket", "/tmp/x", NULL };

	if (!fake_up(&f)) {
		g_test_skip("no dbus-daemon for a private bus");
		return;
	}
	/* there is no --socket here: the client holds the connection */
	g_assert_cmpint(run_point(&f, junk), !=, 0);
	g_assert_null(f.gtk_call);
	fake_down(&f);
}

int
main(
	int   argc,
	char *argv[]
){
	g_test_init(&argc, &argv, NULL);
	g_test_add_func("/point-cli/reaches-gtk", test_reaches_gtk);
	g_test_add_func("/point-cli/reaches-lrg", test_reaches_lrg);
	g_test_add_func("/point-cli/refuses-junk", test_refuses_junk);
	return g_test_run();
}
