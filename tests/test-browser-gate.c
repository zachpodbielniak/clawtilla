/*
 * test-browser-gate.c - A gated agent's browser has no network but its gate
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * tests/test-browser.c stands a function in for everything below the
 * control socket, so it cannot see how the browser is started, and for an
 * agent on `runtime.network: gated` that is the whole of the protection
 * (VENTURE #1014).  Here the session starts for real, with this binary
 * standing in for Xvfb and gsurf: run under either name it is that
 * program (see main()).  The hermetic cases also stand in for bwrap and
 * the relay, and read what they were asked to do.
 *
 * With CLAWT_TEST_INTEGRATION=1 the box and the relay are real, first
 * round the stand-in, then round a real gsurf on a real Xvfb.
 */

#include "clawtilla.h"
#include "browser/clawt-browser-private.h"
#include "core/clawt-daemon-private.h"
#include "clawt-test-util.h"

#include <errno.h>
#include <gio/gunixsocketaddress.h>
#include <glib/gstdio.h>
#include <libsoup/soup.h>
#include <signal.h>
#include <string.h>
#include <unistd.h>

#define FAKE_DISPLAY (977)

/* ── This binary as Xvfb and as gsurf ─────────────────────────────── */

static GSocket *
bind_socket(const gchar *path)
{
	g_autoptr(GSocketAddress) address = g_unix_socket_address_new(path);
	GSocket *socket = g_socket_new(G_SOCKET_FAMILY_UNIX, G_SOCKET_TYPE_STREAM,
	                               G_SOCKET_PROTOCOL_DEFAULT, NULL);

	if (socket == NULL || !g_socket_bind(socket, address, TRUE, NULL) ||
	    !g_socket_listen(socket, NULL))
		_exit(3);
	return socket;
}

/* Xvfb: a socket where the X server's would be, and its number. */
static void
fake_xvfb(void)
{
	g_autofree gchar *path = g_strdup_printf("%s/X%d",
		g_getenv("CLAWT_FAKE_X11"), FAKE_DISPLAY);

	if (g_getenv("CLAWT_FAKE_X11_NO_SOCKET") == NULL) {
		g_unlink(path);
		bind_socket(path);
	}
	printf("%d\n", FAKE_DISPLAY);
	fflush(stdout);
	for (;;)
		pause();
}

/* What one request through the proxy, or straight at a port, came to. */
static gchar *
ask(const gchar *host, guint16 port, const gchar *request)
{
	g_autoptr(GSocketClient) client = g_socket_client_new();
	g_autoptr(GSocketConnection) connection = NULL;
	GInputStream *in;
	gchar answer[64] = { 0 };
	gchar rest[1024];
	gssize n;

	g_socket_client_set_enable_proxy(client, FALSE);
	g_socket_client_set_timeout(client, 20);
	connection = g_socket_client_connect_to_host(client, host, port, NULL, NULL);
	if (connection == NULL)
		return g_strdup("no-route");
	g_output_stream_write_all(g_io_stream_get_output_stream(
		G_IO_STREAM(connection)), request, strlen(request), NULL, NULL, NULL);
	/* The first line of it, and then the end, which has to come. */
	in = g_io_stream_get_input_stream(G_IO_STREAM(connection));
	if (g_input_stream_read(in, answer, sizeof(answer) - 1, NULL, NULL) <= 0)
		return g_strdup("no-answer");
	do
		n = g_input_stream_read(in, rest, sizeof(rest), NULL, NULL);
	while (n > 0);
	if (n < 0)
		return g_strdup("no-end");
	return g_strndup(answer, strcspn(answer, "\r\n"));
}

/*
 * gsurf: writes what it can see and reach to ./saw, then answers on its
 * control socket as gsurf does, asking the kernel who is calling.
 */
static int
fake_gsurf(int argc, char **argv)
{
	g_autofree gchar *config = NULL;
	g_autofree gchar *net = g_file_read_link("/proc/self/ns/net", NULL);
	g_autofree gchar *name = NULL;
	g_autofree gchar *dir = NULL;
	g_autofree gchar *path = NULL;
	g_autoptr(GString) saw = g_string_new(NULL);
	g_autoptr(GSocket) control = NULL;
	const gchar *home = argv[argc - 1];
	const gchar *at;

	if (argc < 4 || !g_file_get_contents(argv[2], &config, NULL, NULL))
		return 3;

	g_string_append_printf(saw, "net=%s\nruntime=%s\nbus=%s\n", net,
		g_getenv("XDG_RUNTIME_DIR"), g_getenv("DBUS_SESSION_BUS_ADDRESS"));

	/* home is http://127.0.0.1:PORT/ when there is something to reach. */
	if (g_str_has_prefix(home, "http://127.0.0.1:")) {
		guint16 port = (guint16)g_ascii_strtoull(home + 17, NULL, 10);
		g_autofree gchar *get = g_strdup_printf(
			"GET %s HTTP/1.1\r\nHost: x\r\n\r\n", home);
		g_autofree gchar *direct = ask("127.0.0.1", port, get);
		g_autofree gchar *gated = ask("127.0.0.1", CLAWT_EGRESS_PROXY_PORT,
		                              get);

		g_string_append_printf(saw, "direct=%s\ngated=%s\n", direct, gated);
		g_string_append_printf(saw, "resolved=%d\nbus-socket=%d\n",
			g_file_test("/run/systemd/resolve", G_FILE_TEST_EXISTS),
			g_file_test("/run/dbus", G_FILE_TEST_EXISTS));
	}
	g_file_set_contents("saw", saw->str, -1, NULL);

	at = strstr(config, "\n  name: ");
	if (at == NULL)
		return 3;
	name = g_strndup(at + 9, strcspn(at + 9, "\n"));
	dir = g_build_filename(g_getenv("XDG_RUNTIME_DIR"), "gsurf", NULL);
	g_mkdir_with_parents(dir, 0700);
	path = g_strdup_printf("%s/%s.sock", dir, name);
	control = bind_socket(path);

	for (;;) {
		g_autoptr(GSocket) caller = g_socket_accept(control, NULL, NULL);
		g_autoptr(GCredentials) who = NULL;
		g_autoptr(JsonNode) request = NULL;
		g_autofree gchar *reply = NULL;
		gchar line[4096] = { 0 };
		gsize got = 0;

		if (caller == NULL)
			continue;
		who = g_socket_get_credentials(caller, NULL);
		if (who == NULL || g_credentials_get_unix_user(who, NULL) != getuid())
			continue;
		/* The whole line: it may be sent in more than one piece. */
		while (strchr(line, '\n') == NULL && got < sizeof(line) - 1) {
			gssize n = g_socket_receive(caller, line + got,
			                            sizeof(line) - 1 - got, NULL, NULL);

			if (n <= 0)
				break;
			got += (gsize)n;
		}
		if (strchr(line, '\n') == NULL)
			continue;
		request = json_from_string(line, NULL);
		reply = g_strdup_printf("{\"jsonrpc\":\"2.0\",\"id\":%" G_GINT64_FORMAT
			",\"result\":\"answered\"}\n", json_object_get_int_member(
				json_node_get_object(request), "id"));
		g_socket_send(caller, reply, strlen(reply), NULL, NULL);
	}
}

/* ── The fixture ──────────────────────────────────────────────────── */

typedef struct {
	gchar        *dir;
	gchar        *bin;       /* all of PATH: what is not here is missing */
	gchar        *x11;
	gchar        *xvfb;
	gchar        *gsurf;
	gchar        *relay;     /* the stand-in, which also writes its argv */
	gchar        *old_path;
	ClawtBrowser *browser;
} Fixture;

static void
write_program(const gchar *path, const gchar *text)
{
	g_assert_true(g_file_set_contents(path, text, -1, NULL));
	g_assert_cmpint(g_chmod(path, 0755), ==, 0);
}

static void
fixture_setup(Fixture *fixture)
{
	g_autofree gchar *self = g_file_read_link("/proc/self/exe", NULL);
	g_autofree gchar *bwrap = NULL;
	g_autofree gchar *script = NULL;
	g_autofree gchar *profile = NULL;

	fixture->dir = g_dir_make_tmp("cbg-XXXXXX", NULL);
	fixture->bin = g_build_filename(fixture->dir, "bin", NULL);
	fixture->x11 = g_build_filename(fixture->dir, "x11", NULL);
	g_assert_cmpint(g_mkdir(fixture->bin, 0700), ==, 0);
	g_assert_cmpint(g_mkdir(fixture->x11, 0700), ==, 0);
	fixture->xvfb = g_build_filename(fixture->bin, "Xvfb", NULL);
	fixture->gsurf = g_build_filename(fixture->bin, "gsurf", NULL);
	g_assert_cmpint(symlink(self, fixture->xvfb), ==, 0);
	g_assert_cmpint(symlink(self, fixture->gsurf), ==, 0);

	/* Each writes down what it was given and becomes what follows `--`. */
	script = g_strdup_printf(
		"#!/bin/sh\nprintf '%%s\\n' \"$@\" > '%s'/\"${0##*/}.argv\"\n"
		"while [ \"$1\" != -- ]; do shift; done\nshift\nexec \"$@\"\n",
		fixture->dir);
	bwrap = g_build_filename(fixture->bin, "bwrap", NULL);
	fixture->relay = g_build_filename(fixture->bin, "clawtilla-relay", NULL);
	write_program(bwrap, script);
	write_program(fixture->relay, script);

	fixture->old_path = g_strdup(g_getenv("PATH"));
	g_setenv("PATH", fixture->bin, TRUE);
	g_setenv("CLAWT_FAKE_X11", fixture->x11, TRUE);

	profile = g_build_filename(fixture->dir, "agent.g", NULL);
	fixture->browser = clawt_browser_new("g", profile);
	clawt_browser_test_set_programs(fixture->browser, fixture->xvfb,
		fixture->gsurf, fixture->relay, fixture->x11);
}

static void
fixture_teardown(Fixture *fixture)
{
	g_clear_object(&fixture->browser);
	g_setenv("PATH", fixture->old_path, TRUE);
	g_unsetenv("CLAWT_FAKE_X11");
	clawt_test_remove_tree(fixture->dir);
	g_free(fixture->dir);
	g_free(fixture->bin);
	g_free(fixture->x11);
	g_free(fixture->xvfb);
	g_free(fixture->gsurf);
	g_free(fixture->relay);
	g_free(fixture->old_path);
}

/* A file under the fixture, or NULL when nobody wrote it. */
static gchar *
contents(Fixture *fixture, const gchar *name)
{
	g_autofree gchar *path = g_build_filename(fixture->dir, name, NULL);
	gchar *text = NULL;

	g_file_get_contents(path, &text, NULL, NULL);
	return text;
}

static void
forget(Fixture *fixture, const gchar *name)
{
	g_autofree gchar *path = g_build_filename(fixture->dir, name, NULL);

	g_unlink(path);
}

/* How many entries the runtime directory holds for gated browsers. */
static guint
private_runtime_dirs(void)
{
	g_autoptr(GDir) dir = g_dir_open(g_get_user_runtime_dir(), 0, NULL);
	const gchar *name;
	guint found = 0;

	while (dir != NULL && (name = g_dir_read_name(dir)) != NULL)
		found += g_str_has_prefix(name, "clawt-b-");
	return found;
}

/* ── Hermetic ─────────────────────────────────────────────────────── */

/* Where @word is in @argv, or -1. */
static gint
index_of(GStrv argv, const gchar *word)
{
	gint i;

	for (i = 0; argv[i] != NULL; i++)
		if (g_strcmp0(argv[i], word) == 0)
			return i;
	return -1;
}

/*
 * The box as data.  The namespace is the wall; /run and the runtime
 * directory are hidden because a unix socket in a file is not in any
 * namespace; and what the session needs from under them comes back after,
 * since bwrap applies its operations in order.
 */
static void
test_the_box(void)
{
	const gchar *argv[] = { "/usr/bin/gsurf", "-c", "x.yaml", NULL };
	g_auto(GStrv) boxed = clawt_browser_gated_argv(argv, "/usr/bin/bwrap",
		"/usr/bin/clawtilla-relay", "/run/user/7/state/g.sock",
		"/run/user/7/state/agent.g", "/run/user/7/clawt-b-1", "/tmp/.X11-unix",
		42);
	g_auto(GStrv) elsewhere = clawt_browser_gated_argv(argv, "/usr/bin/bwrap",
		"/usr/bin/clawtilla-relay", "/clawt-nowhere/g.sock", "/clawt-nowhere/agent.g",
		"/clawt-nowhere/rt/clawt-b-1", "/tmp/.X11-unix", 42);
	gint end = index_of(boxed, "--");
	gint run = index_of(boxed, "/run");
	gint x11 = index_of(boxed, "/tmp/.X11-unix");

	g_assert_cmpstr(boxed[0], ==, "/usr/bin/bwrap");
	g_assert_cmpint(index_of(boxed, "--unshare-net"), >, 0);
	g_assert_cmpint(index_of(boxed, "--unshare-net"), <, end);
	g_assert_cmpint(index_of(boxed, "--die-with-parent"), >, 0);
	g_assert_cmpint(index_of(boxed, "--share-net"), ==, -1);

	g_assert_cmpstr(boxed[run - 1], ==, "--tmpfs");
	g_assert_cmpint(index_of(boxed, "/run/user/7"), ==, -1);
	g_assert_cmpint(index_of(boxed, "/run/user/7/clawt-b-1"), >, run);
	g_assert_cmpint(index_of(boxed, "/run/user/7/state/g.sock"), >, run);
	g_assert_cmpint(index_of(boxed, "/run/user/7/state/agent.g"), >, run);

	g_assert_cmpstr(boxed[x11 - 1], ==, "--tmpfs");
	g_assert_cmpstr(boxed[x11 + 1], ==, "--bind");
	g_assert_cmpstr(boxed[x11 + 2], ==, "/tmp/.X11-unix/X42");

	g_assert_cmpstr(boxed[end + 1], ==, "/usr/bin/clawtilla-relay");
	g_assert_cmpstr(boxed[end + 3], ==,
	                "127.0.0.1:3128=/run/user/7/state/g.sock");
	g_assert_cmpstr(boxed[end + 5], ==, "/usr/bin/gsurf");

	/* A runtime directory that is not under /run is hidden as well. */
	run = index_of(elsewhere, "/clawt-nowhere/rt");
	g_assert_cmpint(run, >, 0);
	g_assert_cmpstr(elsewhere[run - 1], ==, "--tmpfs");
	g_assert_cmpint(index_of(elsewhere, "/clawt-nowhere/rt/clawt-b-1"), >, run);
	/* and what is under neither needs no bind of its own */
	g_assert_cmpint(index_of(elsewhere, "/clawt-nowhere/agent.g"), ==, -1);
}

/*
 * A gated session starts through bwrap and the relay, is told where its
 * proxy is with nothing exempted, and leaves nothing behind.
 */
static void
test_a_gated_session_is_boxed(void)
{
	Fixture fixture = { 0 };
	g_autoptr(GError) error = NULL;
	g_autoptr(JsonNode) reply = NULL;
	g_autofree gchar *box = NULL;
	g_autofree gchar *relay = NULL;
	g_autofree gchar *config = NULL;
	g_autofree gchar *saw = NULL;
	g_autofree gchar *runtime = NULL;

	fixture_setup(&fixture);
	clawt_browser_set_gate(fixture.browser, "/clawt-nowhere/gate/g.sock", NULL);

	reply = clawt_browser_call(fixture.browser, "page.title", NULL, 20, &error);
	g_assert_no_error(error);
	g_assert_cmpstr(json_node_get_string(reply), ==, "answered");

	box = contents(&fixture, "bwrap.argv");
	g_assert_nonnull(box);
	g_assert_nonnull(strstr(box, "\n--unshare-net\n"));
	relay = contents(&fixture, "clawtilla-relay.argv");
	g_assert_nonnull(relay);
	g_assert_true(g_str_has_prefix(relay,
		"--forward\n127.0.0.1:3128=/clawt-nowhere/gate/g.sock\n--\n"));

	config = contents(&fixture, "agent.g/gsurf.yaml");
	g_assert_nonnull(strstr(config, "network:\n  proxy:\n    mode: custom\n"
	                                "    uri: \"http://127.0.0.1:3128\"\n"));

	saw = contents(&fixture, "agent.g/saw");
	runtime = g_strdup_printf("\nruntime=%s/clawt-b-", g_get_user_runtime_dir());
	g_assert_nonnull(strstr(saw, runtime));
	g_assert_nonnull(strstr(saw, "\nbus=disabled:\n"));
	g_assert_cmpuint(private_runtime_dirs(), ==, 1);

	clawt_browser_stop(fixture.browser);
	g_assert_cmpuint(private_runtime_dirs(), ==, 0);

	fixture_teardown(&fixture);
}

/* A browser that is not gated starts as it always did. */
static void
test_an_open_session_is_not(void)
{
	Fixture fixture = { 0 };
	g_autoptr(GError) error = NULL;
	g_autofree gchar *box = NULL;
	g_autofree gchar *config = NULL;
	g_autofree gchar *saw = NULL;
	g_autofree gchar *runtime = NULL;

	fixture_setup(&fixture);
	g_assert_true(clawt_browser_start(fixture.browser, &error));
	g_assert_no_error(error);

	box = contents(&fixture, "bwrap.argv");
	g_assert_null(box);
	config = contents(&fixture, "agent.g/gsurf.yaml");
	g_assert_null(strstr(config, "proxy"));
	saw = contents(&fixture, "agent.g/saw");
	runtime = g_strdup_printf("\nruntime=%s\n", g_get_user_runtime_dir());
	g_assert_nonnull(strstr(saw, runtime));
	g_assert_null(strstr(saw, "disabled:"));

	fixture_teardown(&fixture);
}

/*
 * Whatever is missing, a gated browser does not run, and one that was
 * running on the open network when its agent became gated is stopped.
 */
static void
test_no_gate_no_browser(void)
{
	Fixture fixture = { 0 };
	g_autoptr(GError) error = NULL;
	g_autofree gchar *missing = NULL;
	g_autofree gchar *bwrap = NULL;
	g_autofree gchar *saw = NULL;

	fixture_setup(&fixture);

	/* Running and open; then the gate cannot be made. */
	g_assert_true(clawt_browser_start(fixture.browser, &error));
	g_assert_no_error(error);
	clawt_browser_set_gate(fixture.browser, NULL, "the disk is full");
	g_assert_null(clawt_browser_call(fixture.browser, "page.title", NULL, 5,
	                                 &error));
	g_assert_error(error, CLAWT_ERROR, CLAWT_ERROR_CONFINEMENT);
	g_assert_nonnull(strstr(error->message, "the disk is full"));
	g_clear_error(&error);
	g_assert_false(clawt_browser_is_running(fixture.browser));
	forget(&fixture, "agent.g/saw");

	/* No relay. */
	clawt_browser_set_gate(fixture.browser, "/clawt-nowhere/gate/g.sock", NULL);
	missing = g_build_filename(fixture.dir, "nothing-here", NULL);
	clawt_browser_test_set_programs(fixture.browser, fixture.xvfb,
		fixture.gsurf, missing, fixture.x11);
	g_assert_false(clawt_browser_start(fixture.browser, &error));
	g_assert_error(error, CLAWT_ERROR, CLAWT_ERROR_CONFINEMENT);
	g_assert_nonnull(strstr(error->message, "clawtilla-relay"));
	g_clear_error(&error);

	/* An X server that can only be reached by its abstract socket. */
	clawt_browser_test_set_programs(fixture.browser, fixture.xvfb,
		fixture.gsurf, fixture.relay, fixture.x11);
	{
		g_autofree gchar *x = g_strdup_printf("%s/X%d", fixture.x11,
		                                      FAKE_DISPLAY);

		g_unlink(x);
	}
	g_setenv("CLAWT_FAKE_X11_NO_SOCKET", "1", TRUE);
	g_assert_false(clawt_browser_start(fixture.browser, &error));
	g_assert_error(error, CLAWT_ERROR, CLAWT_ERROR_RUNTIME_SPAWN);
	g_clear_error(&error);
	g_unsetenv("CLAWT_FAKE_X11_NO_SOCKET");

	/* No bubblewrap. */
	bwrap = g_build_filename(fixture.bin, "bwrap", NULL);
	g_unlink(bwrap);
	g_assert_false(clawt_browser_start(fixture.browser, &error));
	g_assert_error(error, CLAWT_ERROR, CLAWT_ERROR_CONFINEMENT);
	g_assert_nonnull(strstr(error->message, "bubblewrap"));
	g_clear_error(&error);

	/* No browser ran in any of them, and nothing is left. */
	saw = contents(&fixture, "agent.g/saw");
	g_assert_null(saw);
	g_assert_cmpuint(private_runtime_dirs(), ==, 0);

	fixture_teardown(&fixture);
}

/* A session is started again when how it should run has changed. */
static void
test_a_changed_network_restarts_it(void)
{
	Fixture fixture = { 0 };
	g_autoptr(GError) error = NULL;
	g_autofree gchar *box = NULL;
	g_autofree gchar *still = NULL;
	g_autofree gchar *back = NULL;

	fixture_setup(&fixture);
	g_assert_true(clawt_browser_start(fixture.browser, &error));
	g_assert_no_error(error);

	clawt_browser_set_gate(fixture.browser, "/clawt-nowhere/gate/g.sock", NULL);
	g_assert_true(clawt_browser_start(fixture.browser, &error));
	g_assert_no_error(error);
	box = contents(&fixture, "bwrap.argv");
	g_assert_nonnull(box);

	/* Asked again the same way, it is left alone. */
	forget(&fixture, "bwrap.argv");
	forget(&fixture, "agent.g/saw");
	clawt_browser_set_gate(fixture.browser, "/clawt-nowhere/gate/g.sock", NULL);
	g_assert_true(clawt_browser_start(fixture.browser, &error));
	still = contents(&fixture, "agent.g/saw");
	g_assert_null(still);

	clawt_browser_set_gate(fixture.browser, NULL, NULL);
	g_assert_true(clawt_browser_start(fixture.browser, &error));
	back = contents(&fixture, "agent.g/saw");
	g_assert_nonnull(back);
	g_free(box);
	box = contents(&fixture, "bwrap.argv");
	g_assert_null(box);

	fixture_teardown(&fixture);
}

/* ── Who is gated ─────────────────────────────────────────────────── */

static JsonNode *
count_calls(ClawtBrowser *browser, const gchar *method, JsonNode *params,
            GError **error, gpointer user_data)
{
	(void)browser;
	(void)method;
	(void)params;
	(void)error;

	(*(guint *)user_data)++;
	return json_node_new(JSON_NODE_NULL);
}

static void
drop_warning(const gchar *domain, GLogLevelFlags level, const gchar *message,
             gpointer user_data)
{
	(void)domain;
	(void)level;
	(void)message;
	(void)user_data;
}

/* The gate socket the daemon gave @key's session, or NULL. */
static gchar *
gate_of(ClawtDaemon *daemon, const gchar *key)
{
	g_autoptr(ClawtBrowser) browser = clawt_browser_manager_obtain(
		daemon->browsers, key);

	return clawt_browser_dup_gate_socket(browser);
}

/*
 * The daemon decides, for every door: an agent's own browser follows its
 * runtime.network, and a shared one is gated when any agent using it is.
 * A gate that cannot be opened stops the browser and nothing else.
 */
static void
test_the_daemon_says_who_is_gated(void)
{
	g_autofree gchar *dir = g_dir_make_tmp("cbd-XXXXXX", NULL);
	g_autofree gchar *path = g_build_filename(dir, "clawtilla.yaml", NULL);
	g_autofree gchar *egress = g_build_filename(dir, "state", "egress", NULL);
	g_autofree gchar *yaml = NULL;
	g_autofree gchar *walled = NULL;
	g_autofree gchar *mixed = NULL;
	g_autoptr(GMainContext) context = g_main_context_new();
	g_autoptr(ClawtDaemon) daemon = NULL;
	g_autoptr(ClawtBrowser) refused = NULL;
	g_autoptr(ClawtBrowser) open = NULL;
	g_autoptr(GError) error = NULL;
	GLogLevelFlags fatal;
	guint handler;
	guint calls = 0;
	guint pass;

	yaml = g_strdup_printf(
		"daemon:\n  tailscale: false\n  state_dir: \"%s/state\"\n"
		"  socket: \"%s/d.sock\"\n  automation_dir: \"%s/pods\"\n"
		"defaults:\n  workspace_root: \"%s/agents\"\n"
		"browsers:\n  - id: mixed\n  - id: public\n"
		"agents:\n"
		"  - id: walled\n    browser: {mode: own}\n"
		"    runtime: {confine: bwrap, network: gated, autostart: false}\n"
		"  - id: free\n    browser: {mode: own}\n"
		"    runtime: {autostart: false}\n"
		"  - id: one\n    browser: {mode: shared, use: mixed}\n"
		"    runtime: {autostart: false}\n"
		"  - id: two\n    browser: {mode: shared, use: mixed}\n"
		"    runtime: {confine: bwrap, network: gated, autostart: false}\n"
		"  - id: three\n    browser: {mode: shared, use: public}\n"
		"    runtime: {autostart: false}\n", dir, dir, dir, dir);
	g_assert_true(g_file_set_contents(path, yaml, -1, NULL));

	/*
	 * A build without GSURF=1 disables the agents that have a
	 * browser, and says so.  Who is gated is read off the configuration.
	 */
	fatal = g_log_set_always_fatal(G_LOG_FATAL_MASK | G_LOG_LEVEL_CRITICAL);
	handler = g_log_set_handler(G_LOG_DOMAIN, G_LOG_LEVEL_WARNING, drop_warning,
	                            NULL);

	/* Twice: with a gate that opens, then with one that cannot. */
	for (pass = 0; pass < 2; pass++) {
		g_autofree gchar *free_gate = NULL;
		g_autofree gchar *public_gate = NULL;

		daemon = clawt_daemon_new(path, context);
		g_assert_true(clawt_daemon_start(daemon, &error));
		g_assert_no_error(error);
		clawt_browser_manager_set_transport(daemon->browsers, count_calls,
		                                    &calls);
		if (pass == 1) {
			g_assert_true(clawt_remove_tree(egress, dir, NULL));
			g_assert_true(g_file_set_contents(egress, "", -1, NULL));
		}

		free_gate = gate_of(daemon, "agent:free");
		public_gate = gate_of(daemon, "shared:public");
		g_assert_null(free_gate);
		g_assert_null(public_gate);

		walled = gate_of(daemon, "agent:walled");
		mixed = gate_of(daemon, "shared:mixed");
		if (pass == 0) {
			g_assert_true(g_str_has_suffix(walled,
			                               "/egress/gate/walled.sock"));
			g_assert_true(g_file_test(walled, G_FILE_TEST_EXISTS));
			g_assert_true(g_str_has_suffix(mixed,
			                               "/egress/gate/browser:mixed.sock"));
			g_assert_true(g_file_test(mixed, G_FILE_TEST_EXISTS));
		} else {
			g_assert_null(walled);
			g_assert_null(mixed);
			calls = 0;
			refused = clawt_browser_manager_obtain(daemon->browsers,
			                                       "agent:walled");
			g_assert_null(clawt_browser_call(refused, "navigate", NULL, 5,
			                                 &error));
			g_assert_error(error, CLAWT_ERROR, CLAWT_ERROR_CONFINEMENT);
			g_clear_error(&error);
			g_assert_cmpuint(calls, ==, 0);

			open = clawt_browser_manager_obtain(daemon->browsers,
			                                    "agent:free");
			{
				g_autoptr(JsonNode) reply = clawt_browser_call(open,
					"navigate", NULL, 5, &error);

				g_assert_no_error(error);
				g_assert_cmpuint(calls, ==, 1);
			}
		}
		g_clear_pointer(&walled, g_free);
		g_clear_pointer(&mixed, g_free);

		clawt_daemon_stop(daemon);
		clawt_test_daemon_stopped();
		g_clear_object(&daemon);
		while (g_main_context_iteration(context, FALSE))
			;
	}

	g_log_remove_handler(G_LOG_DOMAIN, handler);
	g_log_set_always_fatal(fatal);
	clawt_test_remove_tree(dir);
}

/* ── With a real box ──────────────────────────────────────────────── */

/* A call to the session from a thread, while the gate's loop runs here. */
typedef struct {
	ClawtBrowser *browser;
	const gchar  *method;
	const gchar  *param;    /* "name=value", or NULL */
	JsonNode     *reply;
	GError       *error;
	gint          done;
} Call;

static gpointer
call_thread(gpointer data)
{
	Call *call = data;
	g_autoptr(JsonNode) params = NULL;

	if (call->param != NULL) {
		JsonObject *object = json_object_new();
		g_auto(GStrv) pair = g_strsplit(call->param, "=", 2);

		json_object_set_string_member(object, pair[0], pair[1]);
		params = json_node_new(JSON_NODE_OBJECT);
		json_node_take_object(params, object);
	}
	call->reply = clawt_browser_call(call->browser, call->method, params, 30,
	                                 &call->error);
	g_atomic_int_set(&call->done, TRUE);
	g_main_context_wakeup(NULL);
	return NULL;
}

static gboolean
on_overdue(gpointer data)
{
	(void)data;
	g_error("the browser had not answered after two minutes");
	return G_SOURCE_REMOVE;
}

/* The reply as text, "" for one that is not. */
static gchar *
call_on_a_thread(ClawtBrowser *browser, const gchar *method, const gchar *param)
{
	Call call = { browser, method, param, NULL, NULL, FALSE };
	guint watchdog = g_timeout_add_seconds(120, on_overdue, NULL);
	GThread *thread = g_thread_new("call", call_thread, &call);
	gchar *text;

	while (!g_atomic_int_get(&call.done))
		g_main_context_iteration(NULL, TRUE);
	g_thread_join(thread);
	g_source_remove(watchdog);
	g_assert_no_error(call.error);

	text = g_strdup(JSON_NODE_HOLDS_VALUE(call.reply) &&
	                json_node_get_value_type(call.reply) == G_TYPE_STRING
	                ? json_node_get_string(call.reply) : "");
	json_node_unref(call.reply);
	return text;
}

/* The real relay and bwrap, or NULL having skipped the test. */
static gchar *
real_relay(void)
{
	g_autofree gchar *bwrap = NULL;
	gchar *relay;

	if (g_getenv("CLAWT_TEST_INTEGRATION") == NULL) {
		g_test_skip("set CLAWT_TEST_INTEGRATION=1 to run a real box");
		return NULL;
	}
	bwrap = g_find_program_in_path("bwrap");
	relay = clawt_process_runtime_resolve_relay(NULL);
	if (bwrap == NULL || relay == NULL) {
		g_test_skip("needs bubblewrap and clawtilla-relay (make relay)");
		g_clear_pointer(&relay, g_free);
	}
	return relay;
}

static void
on_request(SoupServer *server, SoupServerMessage *message, const char *path,
           GHashTable *query, gpointer user_data)
{
	(void)server;
	(void)path;
	(void)query;

	(*(guint *)user_data)++;
	soup_server_message_set_status(message, 200, NULL);
}

static guint
port_of(SoupServer *server)
{
	GSList *uris = soup_server_get_uris(server);
	guint port = (guint)g_uri_get_port(uris->data);

	g_slist_free_full(uris, (GDestroyNotify)g_uri_unref);
	return port;
}

/*
 * The wall itself: from inside, a server on this machine's loopback has
 * no route, and the way there is through the gate, which refuses it and
 * counts it against the agent.  The name service and the bus are gone,
 * and the control socket still knows its caller.
 */
static void
test_a_real_box_has_only_the_gate(void)
{
	Fixture fixture = { 0 };
	g_autofree gchar *relay = real_relay();
	g_autofree gchar *gates = NULL;
	g_autofree gchar *socket = NULL;
	g_autofree gchar *home = NULL;
	g_autofree gchar *answer = NULL;
	g_autofree gchar *saw = NULL;
	g_autofree gchar *here = g_file_read_link("/proc/self/ns/net", NULL);
	g_autoptr(ClawtEgressGate) gate = NULL;
	g_autoptr(SoupServer) server = NULL;
	g_autoptr(GError) error = NULL;
	guint hits = 0;

	if (relay == NULL)
		return;

	fixture_setup(&fixture);
	g_setenv("PATH", fixture.old_path, TRUE);
	clawt_browser_test_set_programs(fixture.browser, fixture.xvfb,
		fixture.gsurf, relay, fixture.x11);

	server = soup_server_new(NULL, NULL);
	soup_server_add_handler(server, NULL, on_request, &hits, NULL);
	g_assert_true(soup_server_listen_local(server, 0,
		SOUP_SERVER_LISTEN_IPV4_ONLY, &error));
	g_assert_no_error(error);
	home = g_strdup_printf("http://127.0.0.1:%u/", port_of(server));

	gates = g_build_filename(fixture.dir, "gate", NULL);
	gate = clawt_egress_gate_new(NULL, gates);
	socket = clawt_egress_gate_open(gate, "g", &error);
	g_assert_no_error(error);

	clawt_browser_configure(fixture.browser, home, 0, 0, 0);
	clawt_browser_set_gate(fixture.browser, socket, NULL);
	answer = call_on_a_thread(fixture.browser, "page.title", NULL);
	g_assert_cmpstr(answer, ==, "answered");

	saw = contents(&fixture, "agent.g/saw");
	g_test_message("%s", saw);
	g_assert_null(strstr(saw, here));
	g_assert_nonnull(strstr(saw, "\ndirect=no-route\n"));
	g_assert_nonnull(strstr(saw, "\ngated=HTTP/1.1 403 Forbidden\n"));
	g_assert_nonnull(strstr(saw, "\nresolved=0\nbus-socket=0\n"));
	g_assert_cmpuint(hits, ==, 0);
	g_assert_cmpuint(clawt_egress_gate_refused_today(gate, "g"), ==, 1);

	clawt_browser_stop(fixture.browser);
	g_assert_cmpuint(private_runtime_dirs(), ==, 0);
	clawt_egress_gate_stop(gate);
	fixture_teardown(&fixture);
}

/* What the page tries, each by a road of its own; the title keeps score. */
static const gchar PAGE[] =
	"<html><body><script>\n"
	"const site = location.host, other = '127.0.0.1:%u', score = [];\n"
	"const want = 6;\n"
	"function note(name, how) { score.push(name + '=' + how);\n"
	"  document.title = (score.length == want ? 'done ' : 'so far ') +\n"
	"    score.join(' '); }\n"
	"function get(name, url) { fetch(url).then(r => note(name, r.status))\n"
	"  .catch(e => note(name, 'error')); }\n"
	"function ws(name, url) { const s = new WebSocket(url);\n"
	"  s.onopen = () => note(name, 'open'); s.onerror = () => note(name, 'error'); }\n"
	"function img(name, url) { const i = new Image();\n"
	"  i.onload = () => note(name, 'loaded'); i.onerror = () => note(name, 'error');\n"
	"  i.src = url; }\n"
	"get('own-fetch', '/ok'); ws('own-ws', 'ws://' + site + '/ws');\n"
	"get('fetch', 'http://' + other + '/f'); img('img', 'http://' + other + '/i');\n"
	"ws('ws', 'ws://' + other + '/w'); ws('wss', 'wss://' + other + '/s');\n"
	"</script><video autoplay src='rtsp://%s/v'></video>\n"
	"<form id=f method=post target=t action='http://%s/form'></form>\n"
	"<iframe name=t></iframe><script>f.submit()</script></body></html>";

static void
on_page(SoupServer *server, SoupServerMessage *message, const char *path,
        GHashTable *query, gpointer user_data)
{
	(void)server;
	(void)query;

	if (g_strcmp0(path, "/ok") == 0) {
		soup_server_message_set_status(message, 200, NULL);
		return;
	}
	soup_server_message_set_status(message, 200, NULL);
	soup_server_message_set_response(message, "text/html", SOUP_MEMORY_COPY,
	                                 user_data, strlen(user_data));
}

static void
on_websocket(SoupServer *server, SoupServerMessage *message, const char *path,
             SoupWebsocketConnection *connection, gpointer user_data)
{
	(void)server;
	(void)message;
	(void)path;

	g_ptr_array_add(user_data, g_object_ref(connection));
}

/*
 * A real gsurf on a real Xvfb.  The page is on a server egress.allow
 * names; another on this machine is not named, and nothing the page tries
 * -- fetch, an image, a form, a WebSocket of either kind, a media stream --
 * reaches it, while a WebSocket to its own server opens.
 */
static void
test_a_real_page_has_only_the_gate(void)
{
	Fixture fixture = { 0 };
	g_autofree gchar *relay = real_relay();
	g_autofree gchar *gsurf = NULL;
	g_autofree gchar *xvfb = NULL;
	g_autofree gchar *gates = NULL;
	g_autofree gchar *socket = NULL;
	g_autofree gchar *home = NULL;
	g_autofree gchar *page = NULL;
	g_autofree gchar *address = NULL;
	g_autofree gchar *entry = NULL;
	g_autofree gchar *title = NULL;
	g_autoptr(GPtrArray) sockets = g_ptr_array_new_with_free_func(g_object_unref);
	g_autoptr(ClawtEgressAllowlist) allow = NULL;
	g_autoptr(ClawtEgressGate) gate = NULL;
	g_autoptr(SoupServer) site = NULL;
	g_autoptr(SoupServer) other = NULL;
	g_autoptr(GError) error = NULL;
	const gchar *entries[2] = { NULL, NULL };
	guint hits = 0;
	guint i;

	if (relay == NULL)
		return;
	gsurf = g_getenv("CLAWT_TEST_GSURF") != NULL
		? g_strdup(g_getenv("CLAWT_TEST_GSURF"))
		: clawt_browser_resolve_gsurf(NULL);
	xvfb = g_find_program_in_path("Xvfb");
	if (gsurf == NULL || xvfb == NULL) {
		g_test_skip("needs Xvfb and a gsurf (CLAWT_TEST_GSURF names one)");
		return;
	}

	fixture_setup(&fixture);
	g_setenv("PATH", fixture.old_path, TRUE);
	clawt_browser_test_set_programs(fixture.browser, xvfb, gsurf, relay, NULL);

	other = soup_server_new(NULL, NULL);
	soup_server_add_handler(other, NULL, on_request, &hits, NULL);
	g_assert_true(soup_server_listen_local(other, 0,
		SOUP_SERVER_LISTEN_IPV4_ONLY, &error));
	address = g_strdup_printf("127.0.0.1:%u", port_of(other));
	page = g_strdup_printf(PAGE, port_of(other), address, address);

	site = soup_server_new(NULL, NULL);
	soup_server_add_handler(site, NULL, on_page, page, NULL);
	soup_server_add_websocket_handler(site, "/ws", NULL, NULL, on_websocket,
	                                  sockets, NULL);
	g_assert_true(soup_server_listen_local(site, 0,
		SOUP_SERVER_LISTEN_IPV4_ONLY, &error));
	home = g_strdup_printf("http://127.0.0.1:%u/", port_of(site));
	entry = g_strdup_printf("127.0.0.1:%u", port_of(site));
	entries[0] = entry;

	gates = g_build_filename(fixture.dir, "gate", NULL);
	gate = clawt_egress_gate_new(NULL, gates);
	allow = clawt_egress_allowlist_new(entries, &error);
	g_assert_no_error(error);
	clawt_egress_gate_set_allowlist(gate, allow);
	socket = clawt_egress_gate_open(gate, "g", &error);
	g_assert_no_error(error);

	clawt_browser_configure(fixture.browser, home, 800, 600, 0);
	clawt_browser_set_gate(fixture.browser, socket, NULL);

	for (i = 0; i < 240; i++) {
		gint64 until = g_get_monotonic_time() + 250 * 1000;

		g_free(title);
		title = call_on_a_thread(fixture.browser, "page.title", NULL);
		if (g_str_has_prefix(title, "done "))
			break;
		while (g_get_monotonic_time() < until)
			if (!g_main_context_iteration(NULL, FALSE))
				g_usleep(5000);
	}
	g_test_message("%s; refused %u", title,
	               clawt_egress_gate_refused_today(gate, "g"));

	g_assert_nonnull(strstr(title, " own-fetch=200"));
	g_assert_nonnull(strstr(title, " own-ws=open"));
	g_assert_nonnull(strstr(title, " img=error"));
	g_assert_nonnull(strstr(title, " ws=error"));
	g_assert_nonnull(strstr(title, " wss=error"));
	g_assert_null(strstr(title, " fetch=200"));
	g_assert_cmpuint(hits, ==, 0);
	g_assert_cmpuint(clawt_egress_gate_refused_today(gate, "g"), >=, 4);

	clawt_browser_stop(fixture.browser);
	g_assert_cmpuint(private_runtime_dirs(), ==, 0);
	clawt_egress_gate_stop(gate);
	while (g_main_context_iteration(NULL, FALSE))
		;
	fixture_teardown(&fixture);
}

int
main(int argc, char *argv[])
{
	g_autofree gchar *name = g_path_get_basename(argv[0]);
	g_autofree gchar *runtime = NULL;
	int status;

	if (g_strcmp0(name, "Xvfb") == 0)
		fake_xvfb();
	if (g_strcmp0(name, "gsurf") == 0)
		return fake_gsurf(argc, argv);

	/* Never the operator's own, and read once by GLib. */
	runtime = g_dir_make_tmp("cbr-XXXXXX", NULL);
	g_setenv("XDG_RUNTIME_DIR", runtime, TRUE);
	clawt_test_init(&argc, &argv);

	g_test_add_func("/browser-gate/the-box", test_the_box);
	g_test_add_func("/browser-gate/a-gated-session-is-boxed",
	                test_a_gated_session_is_boxed);
	g_test_add_func("/browser-gate/an-open-session-is-not",
	                test_an_open_session_is_not);
	g_test_add_func("/browser-gate/no-gate-no-browser", test_no_gate_no_browser);
	g_test_add_func("/browser-gate/a-changed-network-restarts-it",
	                test_a_changed_network_restarts_it);
	g_test_add_func("/browser-gate/the-daemon-says-who-is-gated",
	                test_the_daemon_says_who_is_gated);
	g_test_add_func("/browser-gate/integration/only-the-gate",
	                test_a_real_box_has_only_the_gate);
	g_test_add_func("/browser-gate/integration/a-real-page",
	                test_a_real_page_has_only_the_gate);

	status = g_test_run();
	clawt_test_remove_tree(runtime);
	return status;
}
