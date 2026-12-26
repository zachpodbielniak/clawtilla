/*
 * test-web-pages.c - The web client answering real requests
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * The other web tests include a page's source and call its renderer.
 * What they cannot see is a handler that reads the wrong half of a
 * request, a refusal nobody shows, or a fragment that forgets where it is
 * going -- each of those shipped, and each was right in the function a
 * test would have called (VENTURE #997, #1001, #1002).
 *
 * So this one is linked with the whole client except main.c and sends it
 * HTTP: bytes down a socket pair handed to the server's own libsoup, with
 * the gate and the routes installed as main() installs them.  Nothing
 * listens and nothing leaves the process.  Behind it is a daemon made of
 * canned answers on a thread, which also keeps what it was asked.
 */

#include "clawtilla.h"

#include <gio/gio.h>
#include <gio/gunixsocketaddress.h>
#include <string.h>
#include <sys/socket.h>

#include "clawt-test-util.h"
#include "web-pages.h"

/* ── A daemon of canned answers ──────────────────────────────────── */

typedef struct {
	GSocketListener   *listener;
	GCancellable      *stop;
	GThread           *thread;
	GMutex             lock;
	GHashTable        *replies;     /* kind -> payload JSON */
	GHashTable        *refusals;    /* kind -> message */
	GHashTable        *asked;       /* kind -> its last payload JSON */
	GHashTable        *held;        /* kind -> its frame; "" until asked */
	GPtrArray         *log;         /* every kind asked, in order */
	GPtrArray         *bodies;      /* "KIND {payload}", the same way */
	gchar             *freed_by;    /* asking this ... */
	gchar             *frees;       /* ... answers that one */
	GSocketConnection *connection;  /* the client talking now */
} FakeDaemon;

/* Answers one frame.  With the lock held: two threads may answer. */
static void
reply_to(FakeDaemon *daemon, GSocketConnection *connection, JsonNode *frame)
{
	const gchar *kind = clawt_ipc_frame_get_kind(frame);
	const gchar *refusal = g_hash_table_lookup(daemon->refusals, kind);
	const gchar *payload = g_hash_table_lookup(daemon->replies, kind);
	const gchar *before = clawt_ipc_payload_string(
		clawt_ipc_frame_get_payload(frame), "before");
	g_autoptr(JsonNode) reply = NULL;
	g_autofree gchar *text = NULL;

	/* a page of its own, said as "KIND before ID" */
	if (before != NULL) {
		g_autofree gchar *page = g_strdup_printf("%s before %s", kind,
		                                         before);

		payload = g_hash_table_lookup(daemon->replies, page);
	}

	if (refusal != NULL)
		reply = clawt_ipc_error_new(frame, CLAWT_ERROR_INVALID_ARGUMENT,
		                            refusal);
	else
		reply = clawt_ipc_response_new(
			frame, json_from_string(payload != NULL ? payload : "{}",
			                        NULL));

	text = clawt_ipc_frame_to_line(reply);
	g_output_stream_write_all(
		g_io_stream_get_output_stream(G_IO_STREAM(connection)), text,
		strlen(text), NULL, NULL, NULL);
}

/* Answers the @kind that was kept waiting, if one was.  Lock held. */
static void
release_locked(FakeDaemon *daemon, const gchar *kind)
{
	const gchar *line = g_hash_table_lookup(daemon->held, kind);

	if (line != NULL && *line != '\0' && daemon->connection != NULL) {
		g_autoptr(JsonNode) frame = clawt_ipc_frame_from_line(line, NULL);

		reply_to(daemon, daemon->connection, frame);
	}
	g_hash_table_remove(daemon->held, kind);
}

static void
answer(FakeDaemon *daemon, GSocketConnection *connection, const gchar *line)
{
	g_autoptr(JsonNode) frame = clawt_ipc_frame_from_line(line, NULL);
	const gchar *kind;
	JsonObject *asked;

	g_assert_nonnull(frame);
	kind = clawt_ipc_frame_get_kind(frame);
	asked = clawt_ipc_frame_get_payload(frame);

	g_mutex_lock(&daemon->lock);
	g_ptr_array_add(daemon->log, g_strdup(kind));

	if (asked != NULL) {
		g_autoptr(JsonNode) node = json_node_new(JSON_NODE_OBJECT);

		json_node_set_object(node, asked);
		g_hash_table_replace(daemon->asked, g_strdup(kind),
		                     json_to_string(node, FALSE));
	} else {
		g_hash_table_replace(daemon->asked, g_strdup(kind),
		                     g_strdup("{}"));
	}
	g_ptr_array_add(daemon->bodies, g_strdup_printf("%s %s", kind,
		(const gchar *)g_hash_table_lookup(daemon->asked, kind)));

	if (g_hash_table_contains(daemon->held, kind))
		g_hash_table_replace(daemon->held, g_strdup(kind),
		                     g_strdup(line));
	else
		reply_to(daemon, connection, frame);

	if (daemon->frees != NULL && g_strcmp0(kind, daemon->freed_by) == 0)
		release_locked(daemon, daemon->frees);

	g_mutex_unlock(&daemon->lock);
}

/* One client at a time, until the listener is closed. */
static gpointer
daemon_thread(gpointer data)
{
	FakeDaemon *daemon = data;

	for (;;) {
		g_autoptr(GSocketConnection) connection =
			g_socket_listener_accept(daemon->listener, NULL, daemon->stop,
			                         NULL);
		g_autoptr(GDataInputStream) input = NULL;
		gchar *line;

		if (connection == NULL)
			return NULL;

		g_mutex_lock(&daemon->lock);
		g_set_object(&daemon->connection, connection);
		g_mutex_unlock(&daemon->lock);

		input = g_data_input_stream_new(
			g_io_stream_get_input_stream(G_IO_STREAM(connection)));

		while ((line = g_data_input_stream_read_line(input, NULL, NULL,
		                                             NULL)) != NULL) {
			answer(daemon, connection, line);
			g_free(line);
		}
	}
}

static FakeDaemon *
fake_daemon_new(const gchar *path)
{
	FakeDaemon *daemon = g_new0(FakeDaemon, 1);
	g_autoptr(GSocketAddress) address = g_unix_socket_address_new(path);
	g_autoptr(GError) error = NULL;

	g_mutex_init(&daemon->lock);
	daemon->replies = g_hash_table_new_full(g_str_hash, g_str_equal, g_free,
	                                        g_free);
	daemon->refusals = g_hash_table_new_full(g_str_hash, g_str_equal,
	                                         g_free, g_free);
	daemon->asked = g_hash_table_new_full(g_str_hash, g_str_equal, g_free,
	                                      g_free);
	daemon->held = g_hash_table_new_full(g_str_hash, g_str_equal, g_free,
	                                     g_free);
	daemon->log = g_ptr_array_new_with_free_func(g_free);
	daemon->bodies = g_ptr_array_new_with_free_func(g_free);
	daemon->stop = g_cancellable_new();
	daemon->listener = g_socket_listener_new();
	g_socket_listener_add_address(daemon->listener, address,
	                              G_SOCKET_TYPE_STREAM,
	                              G_SOCKET_PROTOCOL_DEFAULT, NULL, NULL,
	                              &error);
	g_assert_no_error(error);
	daemon->thread = g_thread_new("fake-daemon", daemon_thread, daemon);

	return daemon;
}

/* The daemon goes away under whoever is connected. */
static void
fake_daemon_hang_up(FakeDaemon *daemon)
{
	g_mutex_lock(&daemon->lock);
	if (daemon->connection != NULL)
		g_socket_shutdown(
			g_socket_connection_get_socket(daemon->connection), TRUE,
			TRUE, NULL);
	g_mutex_unlock(&daemon->lock);
}

static void
fake_daemon_free(FakeDaemon *daemon)
{
	/* closing the listener does not wake an accept(); this does */
	g_cancellable_cancel(daemon->stop);
	fake_daemon_hang_up(daemon);
	g_thread_join(daemon->thread);
	g_socket_listener_close(daemon->listener);
	g_clear_object(&daemon->stop);
	g_clear_object(&daemon->connection);
	g_clear_object(&daemon->listener);
	g_hash_table_unref(daemon->replies);
	g_hash_table_unref(daemon->refusals);
	g_hash_table_unref(daemon->asked);
	g_hash_table_unref(daemon->held);
	g_ptr_array_unref(daemon->log);
	g_ptr_array_unref(daemon->bodies);
	g_free(daemon->freed_by);
	g_free(daemon->frees);
	g_mutex_clear(&daemon->lock);
	g_free(daemon);
}

/* @kind is answered with @json from now on. */
static void
says(FakeDaemon *daemon, const gchar *kind, const gchar *json)
{
	g_mutex_lock(&daemon->lock);
	g_hash_table_replace(daemon->replies, g_strdup(kind), g_strdup(json));
	g_mutex_unlock(&daemon->lock);
}

static void
refuses(FakeDaemon *daemon, const gchar *kind, const gchar *message)
{
	g_mutex_lock(&daemon->lock);
	g_hash_table_replace(daemon->refusals, g_strdup(kind),
	                     g_strdup(message));
	g_mutex_unlock(&daemon->lock);
}

/* @kind is not answered until release(). */
static void
holds(FakeDaemon *daemon, const gchar *kind)
{
	g_mutex_lock(&daemon->lock);
	g_hash_table_replace(daemon->held, g_strdup(kind), g_strdup(""));
	g_mutex_unlock(&daemon->lock);
}

static void
release(FakeDaemon *daemon, const gchar *kind)
{
	g_mutex_lock(&daemon->lock);
	release_locked(daemon, kind);
	g_mutex_unlock(&daemon->lock);
}

/* What @kind was last asked with, or NULL when it never was. */
static JsonNode *
asked(FakeDaemon *daemon, const gchar *kind)
{
	JsonNode *node = NULL;
	const gchar *text;

	g_mutex_lock(&daemon->lock);
	text = g_hash_table_lookup(daemon->asked, kind);
	if (text != NULL)
		node = json_from_string(text, NULL);
	g_mutex_unlock(&daemon->lock);

	return node;
}

static JsonObject *
asked_object(FakeDaemon *daemon, const gchar *kind, JsonNode **holder)
{
	*holder = asked(daemon, kind);
	g_assert_nonnull(*holder);

	return json_node_get_object(*holder);
}

/* ── The web client in front of it ───────────────────────────────── */

typedef struct {
	gchar        *dir;
	gchar        *path;
	FakeDaemon   *daemon;
	GMainContext *context;
	ClawtClient  *client;
	ClawtWebApp  *app;
	HtmxServer   *server;
} Fixture;

static void
fixture_setup(Fixture *fixture)
{
	static const gchar *const names[] = { "fleet.example.org", NULL };
	g_autoptr(GError) error = NULL;
	HtmxRouter *router;

	fixture->dir = g_dir_make_tmp("clawt-web-pages-XXXXXX", NULL);
	fixture->path = g_build_filename(fixture->dir, "d.sock", NULL);
	fixture->daemon = fake_daemon_new(fixture->path);

	says(fixture->daemon, "agent.list",
	     "{\"agents\":[{\"id\":\"beta\",\"name\":\"Beta\","
	     "\"state\":\"stopped\",\"dm_room\":\"dm:beta:user\"},"
	     "{\"id\":\"gamma\",\"name\":\"Gamma\","
	     "\"state\":\"stopped\",\"dm_room\":\"dm:gamma:user\"}]}");
	says(fixture->daemon, "room.list",
	     "{\"rooms\":[{\"id\":\"ops\",\"name\":\"Ops\","
	     "\"members\":[\"beta\"]}]}");

	fixture->context = g_main_context_new();
	g_main_context_push_thread_default(fixture->context);
	fixture->client = clawt_client_new(fixture->path);
	clawt_client_set_auto_reconnect(fixture->client, FALSE);
	clawt_client_connect(fixture->client, &error);
	g_assert_no_error(error);

	fixture->app = clawt_web_app_new(fixture->client);
	fixture->server = htmx_server_new();
	router = htmx_server_get_router(fixture->server);

	clawt_web_guard_install(fixture->server, "workstation.lan", names);
	clawt_web_register_fleet(router, fixture->app);
	clawt_web_register_chat(router, fixture->app);
	clawt_web_register_agent(router, fixture->app);
	clawt_web_register_mailbox(router, fixture->app);
	clawt_web_register_browser(router, fixture->app);
	clawt_web_register_work(router, fixture->app);
	clawt_web_register_routine_builder(router, fixture->app);
	clawt_web_register_office(router, fixture->app);
	clawt_web_register_triggers(router, fixture->app);
	clawt_web_register_settings(router, fixture->app);
	clawt_web_register_events(router, fixture->app);
	clawt_web_register_memory(router, fixture->app);
	clawt_web_register_creation(router, fixture->app);
	clawt_web_register_review(router, fixture->app);
	clawt_web_register_extras(router, fixture->app);
	clawt_web_register_decisions(router, fixture->app);
	clawt_web_register_calls(router, fixture->app);
	clawt_web_register_views(router, fixture->app);
}

static void
fixture_teardown(Fixture *fixture)
{
	ClawtClient *current = clawt_web_app_get_client(fixture->app);

	clawt_client_set_auto_reconnect(current, FALSE);
	clawt_client_disconnect(current);
	g_clear_object(&fixture->server);
	while (g_main_context_iteration(fixture->context, FALSE))
		;
	g_clear_object(&fixture->app);
	clawt_client_disconnect(fixture->client);
	g_clear_object(&fixture->client);
	while (g_main_context_iteration(fixture->context, FALSE))
		;
	g_main_context_pop_thread_default(fixture->context);
	g_clear_pointer(&fixture->context, g_main_context_unref);

	fake_daemon_free(fixture->daemon);
	clawt_test_remove_tree(fixture->dir);
	g_free(fixture->dir);
	g_free(fixture->path);
}

/* One end of a pair, the other given to the server as a new connection. */
static GSocketConnection *
dial(Fixture *fixture)
{
	g_autoptr(GSocket) ours = NULL;
	g_autoptr(GSocket) theirs = NULL;
	g_autoptr(GSocketConnection) accepted = NULL;
	g_autoptr(GSocketAddress) address = NULL;   /* a name; nothing binds it */
	g_autoptr(GError) error = NULL;
	gint fds[2];

	g_assert_cmpint(socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, fds),
	                ==, 0);
	ours = g_socket_new_from_fd(fds[0], &error);
	g_assert_no_error(error);
	theirs = g_socket_new_from_fd(fds[1], &error);
	g_assert_no_error(error);

	address = g_inet_socket_address_new_from_string("127.0.0.1", 8790);
	accepted = g_socket_connection_factory_create_connection(theirs);
	soup_server_accept_iostream(
		htmx_server_get_soup_server(fixture->server),
		G_IO_STREAM(accepted), address, address, &error);
	g_assert_no_error(error);

	g_socket_set_blocking(ours, FALSE);
	return g_socket_connection_factory_create_connection(ours);
}

static void
send_text(GSocketConnection *connection, const gchar *text)
{
	GSocket *socket = g_socket_connection_get_socket(connection);

	g_assert_cmpint(g_socket_send(socket, text, strlen(text), NULL, NULL),
	                ==, (gssize)strlen(text));
}

/*
 * Everything the server says until it closes, or until @needle has come.
 * Ten seconds is a watchdog: what is missing then is missing.
 */
static gchar *
read_until(Fixture *fixture, GSocketConnection *connection,
           const gchar *needle)
{
	GSocket *socket = g_socket_connection_get_socket(connection);
	g_autoptr(GString) out = g_string_new(NULL);
	gint64 deadline = g_get_monotonic_time() + 10 * G_USEC_PER_SEC;

	while (g_get_monotonic_time() < deadline) {
		gchar buffer[4096];
		gssize n;

		while (g_main_context_iteration(fixture->context, FALSE))
			;

		n = g_socket_receive(socket, buffer, sizeof buffer, NULL, NULL);
		if (n == 0)
			break;
		if (n > 0)
			g_string_append_len(out, buffer, n);
		else
			g_usleep(1000);

		if (needle != NULL && strstr(out->str, needle) != NULL)
			break;
	}

	return g_string_free(g_steal_pointer(&out), FALSE);
}

/* Sends one request and does not wait. */
static GSocketConnection *
ask_for(Fixture *fixture, const gchar *method, const gchar *path,
        const gchar *host, const gchar *extra, const gchar *form)
{
	GSocketConnection *connection = dial(fixture);
	g_autofree gchar *request = g_strdup_printf(
		"%s %s HTTP/1.1\r\nHost: %s\r\nConnection: close\r\n%s"
		"Content-Type: application/x-www-form-urlencoded\r\n"
		"Content-Length: %u\r\n\r\n%s",
		method, path, host, extra != NULL ? extra : "",
		(guint)(form != NULL ? strlen(form) : 0),
		form != NULL ? form : "");

	send_text(connection, request);
	return connection;
}

/* One whole answer.  @extra is further headers, each ending in CRLF. */
static gchar *
fetch(Fixture *fixture, const gchar *method, const gchar *path,
      const gchar *host, const gchar *extra, const gchar *form)
{
	g_autoptr(GSocketConnection) connection =
		ask_for(fixture, method, path, host, extra, form);

	return read_until(fixture, connection, NULL);
}

static gchar *
get(Fixture *fixture, const gchar *path)
{
	return fetch(fixture, "GET", path, "127.0.0.1:8790", NULL, NULL);
}

static gchar *
post(Fixture *fixture, const gchar *path, const gchar *form)
{
	return fetch(fixture, "POST", path, "127.0.0.1:8790",
	             "Sec-Fetch-Site: same-origin\r\n", form);
}

static gboolean
status_is(const gchar *reply, guint status)
{
	g_autofree gchar *line = g_strdup_printf("HTTP/1.1 %u ", status);

	return g_str_has_prefix(reply, line);
}

/* A header's value, or NULL. */
static gchar *
header(const gchar *reply, const gchar *name)
{
	g_autofree gchar *wanted = g_strdup_printf("\r\n%s: ", name);
	const gchar *end = strstr(reply, "\r\n\r\n");
	const gchar *at = strstr(reply, wanted);

	if (at == NULL || end == NULL || at > end)
		return NULL;

	at += strlen(wanted);
	return g_strndup(at, strcspn(at, "\r"));
}

/* ── The gate ────────────────────────────────────────────────────── */

/* A form that makes a room, so a refusal is the gate's and not its own. */
static const gchar a_room[] = "room=standup&beta=true&gamma=true";

/* Which names are this server's, and that an address always is. */
static void
test_the_names_that_are_ours(void)
{
	static const gchar *const ours[] = {
		"127.0.0.1:8790", "127.0.0.1", "100.84.12.7:8790", "[::1]:8790",
		"[fd7a:115c:a1e0::1]", "localhost:8790", "LocalHost.",
		"fleet.localhost:8790", "workstation:8790", "WORKSTATION.lan:8790",
		"workstation.local", "workstation.tail1234.ts.net:8790",
		"fleet.example.org", NULL
	};
	static const gchar *const not_ours[] = {
		"evil.example:8790", "evil.example", "localhost.evil.example",
		"127.0.0.1.evil.example:8790", "workstation.evil.example",
		"workstation.lan.evil.example", "other.tail1234.ts.net",
		"workstationx.local", "notlocalhost", "fleet.example.org.evil",
		"evil-fleet.example.org", "", " ", "[::1", NULL
	};
	static const gchar *const allowed[] = { "Fleet.example.org:443", NULL };
	guint i;

	for (i = 0; ours[i] != NULL; i++) {
		if (!clawt_web_host_is_ours(ours[i], "Workstation.lan", allowed))
			g_error("%s was refused", ours[i]);
	}
	for (i = 0; not_ours[i] != NULL; i++) {
		if (clawt_web_host_is_ours(not_ours[i], "Workstation.lan",
		                           allowed))
			g_error("%s was accepted", not_ours[i]);
	}

	g_assert_false(clawt_web_host_is_ours(NULL, "workstation", NULL));
	g_assert_false(clawt_web_host_is_ours("workstation", NULL, NULL));
	g_assert_false(clawt_web_host_is_ours(".local", "", NULL));
}

/*
 * A page whose own name was pointed here is same-origin with itself, and
 * is still not us: it can neither read a page nor post a form.
 */
static void
test_a_foreign_name_reaches_nothing(void)
{
	Fixture fixture = { 0 };
	g_autofree gchar *wrote = NULL;
	g_autofree gchar *said = NULL;
	g_autofree gchar *read = NULL;
	g_autofree gchar *proxied = NULL;
	g_autofree gchar *ours = NULL;
	g_autoptr(JsonNode) created = NULL;
	g_autoptr(JsonNode) now = NULL;

	fixture_setup(&fixture);

	wrote = fetch(&fixture, "POST", "/new-room", "evil.example:8790",
	              "Origin: http://evil.example:8790\r\n"
	              "Sec-Fetch-Site: same-origin\r\n", a_room);
	g_assert_true(status_is(wrote, 403));

	/* the same from a browser that does not send Sec-Fetch-Site */
	said = fetch(&fixture, "POST", "/new-room", "evil.example:8790",
	             "Origin: http://evil.example:8790\r\n", a_room);
	g_assert_true(status_is(said, 403));
	created = asked(fixture.daemon, "room.create");
	g_assert_null(created);

	read = fetch(&fixture, "GET", "/a/beta/chat", "evil.example:8790", NULL,
	             NULL);
	g_assert_true(status_is(read, 403));
	g_assert_null(strstr(read, "Beta"));

	/* a name somebody gave it, and an address, still work */
	proxied = fetch(&fixture, "GET", "/a/beta/chat", "fleet.example.org",
	                NULL, NULL);
	g_assert_true(status_is(proxied, 200));
	ours = post(&fixture, "/new-room", a_room);
	g_assert_false(status_is(ours, 403));
	now = asked(fixture.daemon, "room.create");
	g_assert_nonnull(now);

	fixture_teardown(&fixture);
}

/* A post from another site is refused through the gate, not only by it. */
static void
test_a_cross_site_post_is_refused(void)
{
	Fixture fixture = { 0 };
	g_autofree gchar *reply = NULL;
	g_autoptr(JsonNode) created = NULL;

	fixture_setup(&fixture);
	reply = fetch(&fixture, "POST", "/new-room", "127.0.0.1:8790",
	              "Origin: http://evil.example\r\n", a_room);
	g_assert_true(status_is(reply, 403));
	created = asked(fixture.daemon, "room.create");
	g_assert_null(created);
	fixture_teardown(&fixture);
}

/*
 * A write from an origin that names nobody is refused wherever it is
 * sent, before the daemon hears of it; the same write from our own page
 * and from a client that is no browser goes through.
 */
static void
test_an_unnamed_origin_writes_nothing(void)
{
	Fixture fixture = { 0 };
	static const struct {
		const gchar *path;
		const gchar *form;
		const gchar *kind;
	} writes[] = {
		{ "/new-room", "id=war&name=War", "room.create" },
		{ "/a/beta/start", "", "agent.start" },
		{ "/a/beta/exec", "command=id", "computer.exec" },
		{ "/settings/connectors/forge/authorize", "", "connector.begin" },
		{ "/tasks/t1/cancel", "", "task.cancel" },
	};
	static const gchar *const unnamed[] = {
		"Origin: null\r\n",
		"Origin: null\r\nSec-Fetch-Site: none\r\n",
		"Origin: null\r\nSec-Fetch-Site: cross-site\r\n",
		"Origin: null\r\nReferer: http://127.0.0.1:8790/a/beta/chat\r\n",
		"Origin: null\r\nHX-Request: true\r\n",
	};
	g_autofree gchar *htmx = NULL;
	g_autofree gchar *form = NULL;
	g_autofree gchar *curl = NULL;
	g_autoptr(JsonNode) now = NULL;
	guint i;
	guint k;

	fixture_setup(&fixture);

	for (i = 0; i < G_N_ELEMENTS(writes); i++) {
		g_autoptr(JsonNode) sent = NULL;

		for (k = 0; k < G_N_ELEMENTS(unnamed); k++) {
			g_autofree gchar *reply =
				fetch(&fixture, "POST", writes[i].path,
				      "127.0.0.1:8790", unnamed[k], writes[i].form);

			if (!status_is(reply, 403))
				g_error("%s took a write with %s", writes[i].path,
				        unnamed[k]);
		}

		sent = asked(fixture.daemon, writes[i].kind);
		g_assert_null(sent);
	}

	/* htmx in our page, on plain http: an Origin and no Sec-Fetch-Site */
	htmx = fetch(&fixture, "POST", "/new-room", "127.0.0.1:8790",
	             "Origin: http://127.0.0.1:8790\r\nHX-Request: true\r\n",
	             a_room);
	g_assert_false(status_is(htmx, 403));
	form = post(&fixture, "/new-room", a_room);
	g_assert_false(status_is(form, 403));
	curl = fetch(&fixture, "POST", "/new-room", "127.0.0.1:8790", NULL,
	             a_room);
	g_assert_false(status_is(curl, 403));
	now = asked(fixture.daemon, "room.create");
	g_assert_nonnull(now);

	fixture_teardown(&fixture);
}

/*
 * What keeps the rule above from refusing our own forms: a page that
 * sent no referrer would have its browser send "Origin: null" with them.
 */
static void
test_our_pages_say_whose_they_are(void)
{
	Fixture fixture = { 0 };
	g_autofree gchar *reply = NULL;
	g_autofree gchar *policy = NULL;

	fixture_setup(&fixture);
	reply = get(&fixture, "/a/beta/chat");
	policy = header(reply, "Referrer-Policy");
	g_assert_cmpstr(policy, ==, "same-origin");
	g_assert_null(strstr(reply, "no-referrer"));
	fixture_teardown(&fixture);
}

/* Starting a sign-in is a write, so following a link never starts one. */
static void
test_a_link_starts_no_sign_in(void)
{
	Fixture fixture = { 0 };
	g_autofree gchar *followed = NULL;
	g_autofree gchar *pressed = NULL;
	g_autoptr(JsonNode) before = NULL;
	g_autoptr(JsonNode) after = NULL;

	fixture_setup(&fixture);
	followed = get(&fixture, "/settings/connectors/forge/authorize");
	g_assert_false(status_is(followed, 200));
	before = asked(fixture.daemon, "connector.begin");
	g_assert_null(before);

	pressed = post(&fixture, "/settings/connectors/forge/authorize", "");
	g_assert_true(status_is(pressed, 200));
	after = asked(fixture.daemon, "connector.begin");
	g_assert_nonnull(after);
	fixture_teardown(&fixture);
}

/* Nobody else's page may draw one of ours inside it. */
static void
test_no_page_can_be_framed(void)
{
	Fixture fixture = { 0 };
	static const gchar *const paths[] = {
		"/a/beta/chat", "/f/sidebar", "/no/such/page/at/all", NULL
	};
	guint i;

	fixture_setup(&fixture);
	for (i = 0; paths[i] != NULL; i++) {
		g_autofree gchar *reply = get(&fixture, paths[i]);
		g_autofree gchar *frame = header(reply, "X-Frame-Options");
		g_autofree gchar *policy = header(reply,
		                                  "Content-Security-Policy");

		g_assert_cmpstr(frame, ==, "DENY");
		g_assert_cmpstr(policy, ==, "frame-ancestors 'none'; frame-src 'none'");
	}
	fixture_teardown(&fixture);
}

/* ── Integrations ────────────────────────────────────────────────── */

static const gchar an_inbox[] =
	"{\"integrations\":[{\"name\":\"mail\",\"type\":\"email\"}]}";

/*
 * A number left empty goes up as "no value", never as 0, and one that is
 * not a number is not sent at all.
 */
static void
test_an_empty_number_is_not_zero(void)
{
	Fixture fixture = { 0 };
	g_autofree gchar *saved = NULL;
	g_autofree gchar *refused = NULL;
	g_autoptr(JsonNode) sent = NULL;
	g_autoptr(JsonNode) after = NULL;
	JsonObject *object;

	fixture_setup(&fixture);
	says(fixture.daemon, "integration.list", an_inbox);

	saved = post(&fixture, "/settings/integrations/mail/save",
	             "imap_host=imap.example.org&imap_port=&smtp_port=2525");
	g_assert_true(status_is(saved, 303));
	sent = asked(fixture.daemon, "integration.update");
	g_assert_nonnull(sent);
	object = json_node_get_object(sent);
	g_assert_true(json_object_get_null_member(object, "imap_port"));
	g_assert_cmpint(json_object_get_int_member(object, "smtp_port"), ==,
	                2525);

	refused = post(&fixture, "/settings/integrations/mail/save",
	               "imap_host=other.example.org&imap_port=99x");
	g_assert_true(status_is(refused, 200));
	g_assert_nonnull(strstr(refused, "whole number"));
	after = asked(fixture.daemon, "integration.update");
	g_assert_cmpstr(json_object_get_string_member(
	                        json_node_get_object(after), "imap_host"),
	                ==, "imap.example.org");
	fixture_teardown(&fixture);
}

/*
 * A list is one line of text in the form, so an item with a comma in it
 * has to survive being shown and saved: opening an integration and
 * pressing Save used to turn one argument into two.
 */
static void
test_an_unchanged_list_is_saved_as_it_was(void)
{
	Fixture fixture = { 0 };
	g_autofree gchar *page = NULL;
	g_autofree gchar *value = NULL;
	g_autofree gchar *form = NULL;
	g_autofree gchar *saved = NULL;
	g_autoptr(JsonNode) sent = NULL;
	JsonArray *args;
	const gchar *at;

	fixture_setup(&fixture);
	says(fixture.daemon, "integration.list",
	     "{\"integrations\":[{\"name\":\"files\",\"type\":\"mcp\","
	     "\"command\":\"serve\",\"args\":[\"--only=a,b\",\"/srv\"]}]}");

	page = get(&fixture, "/settings/integrations/files");
	at = strstr(page, "name=\"args\"");
	g_assert_nonnull(at);
	while (at > page && *at != '<')
		at--;
	at = strstr(at, "value=\"");
	g_assert_nonnull(at);
	at += strlen("value=\"");
	value = g_strndup(at, strcspn(at, "\""));

	/* sent back exactly as the form showed it */
	{
		g_autofree gchar *encoded = g_uri_escape_string(value, NULL, FALSE);

		form = g_strdup_printf("command=serve&args=%s", encoded);
	}
	saved = post(&fixture, "/settings/integrations/files/save", form);
	g_assert_true(status_is(saved, 303));

	sent = asked(fixture.daemon, "integration.update");
	g_assert_nonnull(sent);
	args = json_object_get_array_member(json_node_get_object(sent), "args");
	g_assert_cmpuint(json_array_get_length(args), ==, 2);
	g_assert_cmpstr(json_array_get_string_element(args, 0), ==,
	                "--only=a,b");
	g_assert_cmpstr(json_array_get_string_element(args, 1), ==, "/srv");
	fixture_teardown(&fixture);
}

/* ── What the daemon said, still there when it is drawn ──────────── */

/*
 * A page asks the daemon more questions on its way to being drawn, and
 * each one frees the reason the last was refused with.  The reason is
 * shown all the same.
 */
static void
test_a_refused_action_says_why(void)
{
	Fixture fixture = { 0 };
	static const struct {
		const gchar *path;
		const gchar *form;
		const gchar *kind;
	} actions[] = {
		{ "/routines/add", "id=daily&agent=beta&prompt=x&schedule=0+9+*+*+*",
		  "routine.add" },
		{ "/routines/daily/run", "", "routine.run" },
		{ "/tasks/t1/comment", "text=hello", "task.comment" },
		{ "/tasks/t1/cancel", "", "task.cancel" },
		{ "/tasks/t1/link", "to=t2&kind=blocks", "task.link" },
	};
	g_autoptr(GString) silent = g_string_new(NULL);
	guint i;

	fixture_setup(&fixture);
	clawt_web_register_work(htmx_server_get_router(fixture.server),
	                        fixture.app);
	says(fixture.daemon, "task.show",
	     "{\"task\":{\"id\":\"t1\",\"title\":\"One\","
	     "\"state\":\"running\",\"assignee\":\"beta\"}}");

	for (i = 0; i < G_N_ELEMENTS(actions); i++) {
		g_autofree gchar *reason = g_strdup_printf(
			"because the %s moon is in the wrong house tonight",
			actions[i].kind);
		g_autofree gchar *reply = NULL;
		g_autoptr(JsonNode) sent = NULL;

		refuses(fixture.daemon, actions[i].kind, reason);
		reply = post(&fixture, actions[i].path, actions[i].form);
		sent = asked(fixture.daemon, actions[i].kind);
		if (sent == NULL)
			g_error("%s asked no %s", actions[i].path, actions[i].kind);
		if (strstr(reply, reason) == NULL)
			g_string_append_printf(silent, " %s", actions[i].path);
	}

	/* every one of them, not only the first */
	g_assert_cmpstr(silent->str, ==, "");

	fixture_teardown(&fixture);
}

/* What a task is held for, and whom one waits on: a list, and a name. */
static void
test_a_task_says_what_it_waits_for(void)
{
	Fixture fixture = { 0 };
	g_autoptr(HtmxElement) body = NULL;
	g_autofree gchar *page = NULL;

	fixture_setup(&fixture);
	says(fixture.daemon, "task.list",
	     "{\"tasks\":["
	     "{\"id\":\"t1\",\"title\":\"One\",\"state\":\"pending\","
	     "\"assignee\":\"beta\",\"after\":[\"t0\"],\"waiting_on\":[\"t0\"]},"
	     "{\"id\":\"t2\",\"title\":\"Two\",\"state\":\"blocked\","
	     "\"assignee\":\"beta\",\"waiting_on\":\"operator\","
	     "\"question\":\"red <or> blue?\"}]}");
	body = clawt_web_tasks_body(fixture.app, "beta");
	page = htmx_element_render(body);
	g_assert_nonnull(strstr(page, "waiting for t0 to complete"));
	g_assert_nonnull(strstr(page,
	                        "waiting on operator: red &lt;or&gt; blue?"));
	fixture_teardown(&fixture);
}

/* A save that was taken with something refused says the something. */
static void
test_a_routine_saved_in_part_says_so(void)
{
	Fixture fixture = { 0 };
	g_autofree gchar *reply = NULL;

	fixture_setup(&fixture);
	clawt_web_register_work(htmx_server_get_router(fixture.server),
	                        fixture.app);
	says(fixture.daemon, "routine.add",
	     "{\"ok\":true,\"refused\":[{\"agent\":\"beta\","
	     "\"message\":\"its computer cannot be confined\"}]}");
	reply = post(&fixture, "/routines/add",
	             "id=daily&agent=beta&prompt=x&schedule=0+9+*+*+*");
	g_assert_nonnull(strstr(reply, "its computer cannot be confined"));
	fixture_teardown(&fixture);
}

/*
 * The new-routine form shows what a blank box would mean: `at` was empty,
 * and saving it as it was drawn ran the routine at midnight.
 */
static void
test_a_new_routine_shows_its_time(void)
{
	Fixture fixture = { 0 };
	g_autofree gchar *page = NULL;
	const gchar *at;

	fixture_setup(&fixture);
	says(fixture.daemon, "routine.list", "{\"routines\":[]}");
	page = get(&fixture, "/a/beta/routines");
	at = strstr(page, "name=\"at\"");
	g_assert_nonnull(at);
	at = g_strstr_len(at, 400, "value=\"");
	g_assert_nonnull(at);
	g_assert_true(g_str_has_prefix(at, "value=\"09:00\""));
	fixture_teardown(&fixture);
}

/* The sidebar names what the daemon refused the fleet with. */
static void
test_the_sidebar_says_why_it_is_empty(void)
{
	Fixture fixture = { 0 };
	g_autofree gchar *reply = NULL;

	fixture_setup(&fixture);
	refuses(fixture.daemon, "agent.list", "the fleet is being moved");
	reply = get(&fixture, "/f/sidebar");
	g_assert_nonnull(strstr(reply, "the fleet is being moved"));
	fixture_teardown(&fixture);
}

/* Both of an integration's references go up when both were filled in. */
static void
test_every_secret_is_sent(void)
{
	Fixture fixture = { 0 };
	g_autofree gchar *saved = NULL;
	g_autoptr(JsonNode) sent = NULL;
	JsonObject *object;
	JsonObject *second;
	JsonArray *more;

	fixture_setup(&fixture);
	says(fixture.daemon, "integration.list",
	     "{\"integrations\":[{\"name\":\"inbox\",\"type\":\"agentmail\"}]}");
	saved = post(&fixture, "/settings/integrations/inbox/save",
	             "token=env%3AT1&admin_token=file%3AT2");
	g_assert_true(status_is(saved, 303));

	sent = asked(fixture.daemon, "integration.update");
	object = json_node_get_object(sent);
	g_assert_cmpstr(json_object_get_string_member(object, "secret_key"),
	                ==, "token");
	g_assert_cmpstr(json_object_get_string_member(object,
	                                              "secret_locator"),
	                ==, "T1");
	more = json_object_get_array_member(object, "secrets");
	g_assert_cmpuint(json_array_get_length(more), ==, 1);
	second = json_array_get_object_element(more, 0);
	g_assert_cmpstr(json_object_get_string_member(second, "key"), ==,
	                "admin_token");
	g_assert_cmpstr(json_object_get_string_member(second, "backend"), ==,
	                "file");
	g_assert_cmpstr(json_object_get_string_member(second, "locator"), ==,
	                "T2");
	fixture_teardown(&fixture);
}

/* What the daemon refused is on the page that comes back. */
static void
test_a_refused_save_says_so(void)
{
	static const struct {
		const gchar *kind;
		const gchar *path;
		const gchar *form;
	} cases[] = {
		{ "integration.update", "/settings/integrations/mail/save",
		  "imap_host=x" },
		{ "integration.matrix_login",
		  "/settings/integrations/mail/matrix-login",
		  "homeserver=https%3A%2F%2Fm.example.org&user=a&password=b" },
		{ "integration.matrix_login",
		  "/settings/integrations/mail/matrix-login",
		  "homeserver=https%3A%2F%2Fm.example.org&flow=sso" },
		{ "connector.key", "/settings/connectors/mail/key",
		  "key=not-a-real-key" },
		{ "operator.set", "/memory/operator", "text=hello" },
		{ "decision.answer", "/decisions/answer",
		  "decision=d1&answer=blue" },
		{ "decision.dismiss", "/decisions/dismiss?decision=d1", "" },
		{ "decision.delete", "/decisions/delete?decision=d1", "" },
		{ "design.discard", "/design/discard", "draft=d1" },
	};
	guint i;

	for (i = 0; i < G_N_ELEMENTS(cases); i++) {
		Fixture fixture = { 0 };
		g_autofree gchar *reply = NULL;
		g_autofree gchar *where = NULL;
		g_autofree gchar *page = NULL;

		fixture_setup(&fixture);
		says(fixture.daemon, "integration.list", an_inbox);
		refuses(fixture.daemon, cases[i].kind, "the daemon said no here");

		reply = post(&fixture, cases[i].path, cases[i].form);
		where = header(reply, "Location");
		page = (where != NULL) ? get(&fixture, where)
		                       : g_strdup(reply);

		if (strstr(page, "the daemon said no here") == NULL)
			g_error("%s was refused and %s did not say so",
			        cases[i].kind, cases[i].path);
		fixture_teardown(&fixture);
	}
}

/* ── The browser view ────────────────────────────────────────────── */

/* Its three forms are read as forms. */
static void
test_the_browser_forms_are_read(void)
{
	Fixture fixture = { 0 };
	g_autofree gchar *opened = NULL;
	g_autofree gchar *clicked = NULL;
	g_autofree gchar *revoked = NULL;
	g_autoptr(JsonNode) open = NULL;
	g_autoptr(JsonNode) click = NULL;
	g_autoptr(JsonNode) set = NULL;
	JsonObject *object;

	fixture_setup(&fixture);
	says(fixture.daemon, "vault.list",
	     "{\"entries\":[{\"name\":\"shop\",\"granted\":true},"
	     "{\"name\":\"bank\",\"granted\":true}]}");

	opened = post(&fixture, "/a/beta/browser/open",
	              "url=https%3A%2F%2Fexample.org%2F");
	g_assert_true(status_is(opened, 303));
	open = asked(fixture.daemon, "browser.open");
	g_assert_cmpstr(json_object_get_string_member_with_default(
	                        json_node_get_object(open), "url", NULL),
	                ==, "https://example.org/");

	clicked = post(&fixture, "/a/beta/browser/click", "x=10&y=20");
	g_assert_true(status_is(clicked, 303));
	click = asked(fixture.daemon, "browser.click");
	object = json_node_get_object(click);
	g_assert_cmpint(json_object_get_int_member(object, "x"), ==, 10);
	g_assert_cmpint(json_object_get_int_member(object, "y"), ==, 20);

	revoked = post(&fixture, "/a/beta/browser/secret",
	               "name=shop&grant=0");
	g_assert_true(status_is(revoked, 303));
	set = asked(fixture.daemon, "agent.set");
	object = json_node_get_object(set);
	g_assert_cmpstr(json_object_get_string_member(object, "key"), ==,
	                "browser.secrets");
	g_assert_null(strstr(json_object_get_string_member(object, "value"),
	                     "shop"));
	g_assert_nonnull(strstr(json_object_get_string_member(object, "value"),
	                        "bank"));
	fixture_teardown(&fixture);
}

/* ── The designer ────────────────────────────────────────────────── */

/*
 * No form starts inside another, anywhere on the draft's page.  A browser
 * drops the inner one, and its button submits the outer.
 */
static void
test_discard_is_a_form_of_its_own(void)
{
	Fixture fixture = { 0 };
	g_autofree gchar *page = NULL;
	const gchar *at;
	gint depth = 0;

	fixture_setup(&fixture);
	says(fixture.daemon, "design.agent",
	     "{\"draft\":\"d1\",\"preview\":\"id: gamma\"}");
	page = post(&fixture, "/design", "description=a+helper");
	g_assert_nonnull(strstr(page, "action=\"/design/commit\""));
	g_assert_nonnull(strstr(page, "action=\"/design/discard\""));

	for (at = page; (at = strchr(at, '<')) != NULL; at++) {
		if (g_str_has_prefix(at, "<form"))
			depth++;
		else if (g_str_has_prefix(at, "</form"))
			depth--;
		g_assert_cmpint(depth, <=, 1);
	}
	g_assert_cmpint(depth, ==, 0);
	fixture_teardown(&fixture);
}

/* ── The sidebar ─────────────────────────────────────────────────── */

/* The address the element with @id re-fetches itself from. */
static gchar *
refetch_url(const gchar *page, const gchar *id)
{
	g_autofree gchar *mark = g_strdup_printf("id=\"%s\"", id);
	const gchar *at = strstr(page, mark);
	const gchar *start;
	const gchar *url;
	g_auto(GStrv) parts = NULL;
	g_autofree gchar *raw = NULL;

	g_assert_nonnull(at);
	for (start = at; *start != '<'; start--)
		;
	url = strstr(start, "hx-get=\"");
	g_assert_nonnull(url);
	g_assert_true(url < strchr(at, '>') );
	url += strlen("hx-get=\"");
	raw = g_strndup(url, strcspn(url, "\""));
	parts = g_strsplit(raw, "&amp;", -1);

	return g_strjoinv("&", parts);
}

/*
 * The sidebar that replaces the sidebar still has the open agent
 * selected, with its move and team controls.
 */
static void
test_the_sidebar_keeps_its_selection(void)
{
	Fixture fixture = { 0 };
	g_autofree gchar *page = NULL;
	g_autofree gchar *url = NULL;
	g_autofree gchar *fragment = NULL;
	g_autofree gchar *again = NULL;

	fixture_setup(&fixture);
	page = get(&fixture, "/a/beta/chat");
	g_assert_nonnull(strstr(page, "/a/beta/reorder?direction=up"));

	url = refetch_url(page, "sidebar");
	fragment = get(&fixture, url);
	g_assert_nonnull(strstr(fragment, "/a/beta/reorder?direction=up"));
	g_assert_nonnull(strstr(fragment, "agent-row selected"));

	/* and the one after that, which is fetched from this one */
	again = refetch_url(fragment, "sidebar");
	g_assert_cmpstr(again, ==, url);
	fixture_teardown(&fixture);
}

/* A room stays the room being read when its transcript refreshes. */
static void
test_a_room_stays_selected(void)
{
	Fixture fixture = { 0 };
	g_autofree gchar *page = NULL;
	g_autofree gchar *url = NULL;
	g_autofree gchar *fragment = NULL;
	g_autofree gchar *sidebar = NULL;

	fixture_setup(&fixture);
	page = get(&fixture, "/r/ops");
	g_assert_cmpstr(clawt_web_app_get_viewing_room(fixture.app), ==, "ops");

	url = refetch_url(page, "transcript");
	fragment = get(&fixture, url);
	g_assert_true(status_is(fragment, 200));
	g_assert_cmpstr(clawt_web_app_get_viewing_room(fixture.app), ==, "ops");
	g_assert_null(clawt_web_app_get_viewing(fixture.app));

	sidebar = get(&fixture, "/f/sidebar");
	g_assert_nonnull(strstr(sidebar, "/r/ops/reorder?direction=up"));
	fixture_teardown(&fixture);
}

/* ── The chat ────────────────────────────────────────────────────── */

/* An export carries when each message was sent, and is never made up. */
static void
test_an_export_keeps_the_dates(void)
{
	Fixture fixture = { 0 };
	g_autofree gchar *document = NULL;
	g_autofree gchar *failed = NULL;
	g_autofree gchar *kind = NULL;

	fixture_setup(&fixture);
	says(fixture.daemon, "room.history",
	     "{\"room\":\"dm:beta:user\",\"messages\":["
	     "{\"id\":\"m1\",\"sender\":\"user\",\"body\":\"first\","
	     "\"ts\":1000000000},"
	     "{\"id\":\"m2\",\"sender\":\"beta\",\"body\":\"second\","
	     "\"ts\":1200000000}]}");
	document = get(&fixture, "/a/beta/export?format=markdown");
	g_assert_nonnull(strstr(document, "2001-09-"));
	g_assert_nonnull(strstr(document, "2008-01-"));

	refuses(fixture.daemon, "room.history", "no history for you");
	failed = get(&fixture, "/a/beta/export?format=markdown");
	kind = header(failed, "Content-Disposition");
	g_assert_null(kind);
	g_assert_nonnull(strstr(failed, "no history for you"));
	fixture_teardown(&fixture);
}

/* An export holds the pages before the last one too (VENTURE #1014). */
static void
test_an_export_holds_every_page(void)
{
	Fixture fixture = { 0 };
	g_autofree gchar *document = NULL;
	const gchar *first;
	const gchar *second;

	fixture_setup(&fixture);
	says(fixture.daemon, "room.history",
	     "{\"room\":\"dm:beta:user\",\"next\":\"m2\",\"messages\":["
	     "{\"id\":\"m2\",\"sender\":\"beta\",\"body\":\"the end of it\","
	     "\"ts\":1200000000}]}");
	says(fixture.daemon, "room.history before m2",
	     "{\"room\":\"dm:beta:user\",\"messages\":["
	     "{\"id\":\"m1\",\"sender\":\"user\",\"body\":\"how it began\","
	     "\"ts\":1000000000}]}");
	document = get(&fixture, "/a/beta/export?format=markdown");
	first = strstr(document, "how it began");
	second = strstr(document, "the end of it");
	g_assert_nonnull(first);
	g_assert_nonnull(second);
	g_assert_true(first < second);
	fixture_teardown(&fixture);
}

/* A message held behind the running turn is said to be. */
static void
test_a_held_message_is_said_to_be(void)
{
	Fixture fixture = { 0 };
	g_autofree gchar *held = NULL;
	g_autofree gchar *sent = NULL;

	fixture_setup(&fixture);
	says(fixture.daemon, "msg.send", "{\"queued\":1,\"steered\":false}");
	sent = post(&fixture, "/a/beta/send", "body=hello");
	g_assert_null(strstr(sent, "is mid-turn"));

	says(fixture.daemon, "msg.send", "{\"queued\":0,\"steered\":true}");
	held = post(&fixture, "/a/beta/send", "body=hello");
	g_assert_nonnull(strstr(held, "is mid-turn"));
	fixture_teardown(&fixture);
}

/* Pressing Delete asks; only the button behind it deletes. */
static void
test_deleting_a_session_takes_two_presses(void)
{
	Fixture fixture = { 0 };
	g_autofree gchar *page = NULL;
	g_autofree gchar *bare = NULL;
	g_autofree gchar *sure = NULL;
	g_autoptr(JsonNode) first = NULL;
	g_autoptr(JsonNode) second = NULL;
	const gchar *details;
	const gchar *form;

	fixture_setup(&fixture);
	says(fixture.daemon, "session.list",
	     "{\"sessions\":[{\"room\":\"session:beta:s1\",\"sid\":\"s1\","
	     "\"name\":\"plans\"}]}");
	page = get(&fixture, "/a/beta/chat?session=session%3Abeta%3As1");
	details = strstr(page, "class=\"session-delete\"");
	g_assert_nonnull(details);
	form = strstr(page, "value=\"delete\"");
	g_assert_nonnull(form);
	/* the form is inside the closed disclosure */
	g_assert_true(details < form);
	g_assert_null(g_strstr_len(details, form - details, "</details>"));
	g_assert_nonnull(strstr(details, "cannot come back"));

	bare = post(&fixture, "/a/beta/session", "op=delete&sid=s1");
	first = asked(fixture.daemon, "session.delete");
	g_assert_false(json_object_has_member(json_node_get_object(first),
	                                      "confirm"));
	sure = post(&fixture, "/a/beta/session",
	            "op=delete&sid=s1&confirm=true");
	second = asked(fixture.daemon, "session.delete");
	g_assert_true(json_object_has_member(json_node_get_object(second),
	                                     "confirm"));
	fixture_teardown(&fixture);
}

/*
 * An agent's page showing another of its conversations does not read the
 * operator's: its count stays, on the page and on the refreshes after it.
 */
static void
test_only_the_conversation_shown_is_read(void)
{
	static const gchar *const pages[] = {
		"/a/beta/chat?with=gamma",
		"/a/beta/chat?session=session%3Abeta%3As1", NULL
	};
	Fixture fixture = { 0 };
	g_autofree gchar *own = NULL;
	guint i;

	fixture_setup(&fixture);
	says(fixture.daemon, "room.list",
	     "{\"rooms\":[{\"id\":\"dm:beta:user\",\"unread\":3}]}");

	for (i = 0; pages[i] != NULL; i++) {
		g_autofree gchar *page = get(&fixture, pages[i]);
		g_autofree gchar *url = refetch_url(page, "transcript");
		g_autofree gchar *fragment = get(&fixture, url);
		g_autofree gchar *sidebar = get(&fixture, "/f/sidebar");

		g_assert_cmpstr(clawt_web_app_get_viewing(fixture.app), ==,
		                "beta");
		g_assert_cmpuint(clawt_web_app_unread(fixture.app,
		                                      "dm:beta:user"), ==, 3);
	}

	own = get(&fixture, "/a/beta/chat");
	g_assert_cmpuint(clawt_web_app_unread(fixture.app, "dm:beta:user"), ==,
	                 0);
	fixture_teardown(&fixture);
}

/* The steps of a conversation with a peer stay that conversation's. */
static void
test_a_peers_steps_stay_a_peers(void)
{
	Fixture fixture = { 0 };
	g_autofree gchar *page = NULL;
	g_autofree gchar *url = NULL;
	g_autofree gchar *fragment = NULL;
	g_autofree gchar *again = NULL;
	g_autoptr(JsonNode) drawn = NULL;
	g_autoptr(JsonNode) refreshed = NULL;
	g_autofree gchar *first = NULL;
	g_autofree gchar *second = NULL;

	fixture_setup(&fixture);
	page = get(&fixture, "/a/beta/chat?with=gamma");
	drawn = asked(fixture.daemon, "room.steps");
	url = refetch_url(page, "turn-steps");
	fragment = get(&fixture, url);
	refreshed = asked(fixture.daemon, "room.steps");
	again = refetch_url(fragment, "turn-steps");

	g_assert_nonnull(strstr(url, "with=gamma"));
	g_assert_cmpstr(again, ==, url);
	g_assert_nonnull(drawn);
	first = json_to_string(drawn, FALSE);
	second = json_to_string(refreshed, FALSE);
	g_assert_nonnull(strstr(first, "gamma"));
	g_assert_cmpstr(second, ==, first);
	fixture_teardown(&fixture);
}

/* A picture is served as what its name says, in either case. */
static void
test_a_picture_has_its_own_type(void)
{
	static const struct {
		const gchar *name;
		const gchar *type;
	} cases[] = {
		{ "SHOT.PNG", "image/png" },     { "logo.SVG", "image/svg+xml" },
		{ "logo.svg", "image/svg+xml" }, { "Photo.JPG", "image/jpeg" },
		{ "old.bmp", "image/bmp" },
		{ "notes.txt", "application/octet-stream" },
		{ "page.HTML", "application/octet-stream" },
	};
	Fixture fixture = { 0 };
	guint i;

	fixture_setup(&fixture);
	for (i = 0; i < G_N_ELEMENTS(cases); i++) {
		g_autofree gchar *file = g_strdup_printf(
			"{\"name\":\"%s\",\"base64\":\"aGVsbG8=\",\"bytes\":5}",
			cases[i].name);
		g_autofree gchar *reply = NULL;
		g_autofree gchar *type = NULL;

		says(fixture.daemon, "attachment.get", file);
		reply = get(&fixture, "/f/attachment/1-x");
		g_assert_true(status_is(reply, 200));
		type = header(reply, "Content-Type");
		g_assert_cmpstr(type, ==, cases[i].type);
	}
	fixture_teardown(&fixture);
}

/* ── Forms a browser sends by itself ─────────────────────────────── */

/* A text box's CRLF is not written into the file it came from. */
static void
test_a_saved_file_keeps_its_line_ends(void)
{
	Fixture fixture = { 0 };
	g_autofree gchar *saved = NULL;
	g_autofree gchar *said = NULL;
	g_autoptr(JsonNode) sent = NULL;
	g_autoptr(JsonNode) message = NULL;

	fixture_setup(&fixture);
	saved = post(&fixture, "/a/beta/file",
	             "name=SOUL.org&content=one%0D%0Atwo%0D%0A%0D%0Aa%0Db%0D");
	sent = asked(fixture.daemon, "agent.file_write");
	g_assert_nonnull(sent);
	g_assert_cmpstr(json_object_get_string_member(
	                        json_node_get_object(sent), "content"),
	                ==, "one\ntwo\n\na\rb\r");

	said = post(&fixture, "/a/beta/send", "body=one%0D%0Atwo");
	message = asked(fixture.daemon, "msg.send");
	g_assert_cmpstr(json_object_get_string_member(
	                        json_node_get_object(message), "body"),
	                ==, "one\ntwo");
	fixture_teardown(&fixture);
}

/*
 * No form on the inbox carries two fields called `answer` in a way that
 * lets an empty one replace the option pressed: a browser sends every
 * field of the form, in order, and the last one is read.
 */
static void
test_an_option_is_not_answered_with_nothing(void)
{
	Fixture fixture = { 0 };
	g_autofree gchar *page = NULL;
	g_auto(GStrv) forms = NULL;
	gboolean options = FALSE;
	gboolean box = FALSE;
	guint i;

	fixture_setup(&fixture);
	says(fixture.daemon, "decision.list",
	     "{\"decisions\":[{\"id\":\"d1\",\"agent\":\"beta\","
	     "\"question\":\"which?\",\"options\":[\"red\",\"blue\"],"
	     "\"state\":0}]}");
	page = get(&fixture, "/decisions");
	forms = g_strsplit(page, "<form", -1);

	for (i = 1; forms[i] != NULL; i++) {
		g_autofree gchar *form = g_strndup(
			forms[i], strstr(forms[i], "</form>") - forms[i]);
		gboolean has_option = strstr(form, "value=\"red\"") != NULL;
		gboolean has_box = strstr(form, "Or say something else") != NULL;

		g_assert_false(has_option && has_box);
		if (has_option || has_box)
			g_assert_nonnull(strstr(form, "value=\"d1\""));
		options = options || has_option;
		box = box || has_box;
	}
	g_assert_true(options);
	g_assert_true(box);
	fixture_teardown(&fixture);
}

/*
 * A card with a value masked says so and has a way to see it, which is a
 * press and a page of its own that nothing keeps; no other card has one
 * (#1034).
 */
static void
test_what_is_masked_is_shown_on_a_press(void)
{
	Fixture fixture = { 0 };
	g_autofree gchar *page = NULL;
	g_autofree gchar *shown = NULL;
	g_autofree gchar *cached = NULL;
	g_autofree gchar *refused = NULL;
	g_autoptr(JsonNode) holder = NULL;

	fixture_setup(&fixture);
	says(fixture.daemon, "decision.list",
	     "{\"decisions\":[{\"id\":\"policy-1\",\"agent\":\"beta\","
	     "\"question\":\"Bash curl -u bob:[REDACTED] h\","
	     "\"options\":[\"approve\",\"deny\"],\"state\":0,\"masked\":true},"
	     "{\"id\":\"policy-2\",\"agent\":\"beta\",\"question\":\"Bash ls\","
	     "\"options\":[\"approve\",\"deny\"],\"state\":0}]}");
	says(fixture.daemon, "decision.reveal",
	     "{\"text\":\"Bash curl -u bob:hunter2x <h>\"}");

	page = get(&fixture, "/decisions");
	g_assert_cmpuint(clawt_test_count_substrings(page,
		CLAWT_DECISION_REVEAL_LABEL), ==, 1);
	g_assert_null(strstr(page, "hunter2x"));
	g_assert_null(asked(fixture.daemon, "decision.reveal"));

	shown = post(&fixture, "/decisions/reveal", "decision=policy-1");
	g_assert_true(status_is(shown, 200));
	g_assert_nonnull(strstr(shown, "bob:hunter2x &lt;h&gt;"));
	cached = header(shown, "Cache-Control");
	g_assert_cmpstr(cached, ==, "no-store");
	g_assert_nonnull(strstr(shown, "hx-history=\"false\""));
	g_assert_cmpstr(json_object_get_string_member(
		asked_object(fixture.daemon, "decision.reveal", &holder),
		"decision"), ==, "policy-1");

	refuses(fixture.daemon, "decision.reveal", "no longer waiting");
	refused = post(&fixture, "/decisions/reveal", "decision=policy-1");
	g_assert_nonnull(strstr(refused, "no longer waiting"));
	fixture_teardown(&fixture);
}

/* The settled ones come a page at a time, and the page says there is more. */
static void
test_settled_decisions_have_an_older_page(void)
{
	Fixture fixture = { 0 };
	g_autofree gchar *page = NULL;
	g_autofree gchar *last = NULL;

	fixture_setup(&fixture);
	says(fixture.daemon, "decision.list",
	     "{\"decisions\":[{\"id\":\"d1\",\"agent\":\"beta\","
	     "\"question\":\"which?\",\"options\":[],\"state\":1}],"
	     "\"next\":\"99:d1\"}");
	page = get(&fixture, "/decisions?all=1");
	g_assert_nonnull(strstr(page, "before=99%3Ad1"));

	says(fixture.daemon, "decision.list",
	     "{\"decisions\":[{\"id\":\"d1\",\"agent\":\"beta\","
	     "\"question\":\"which?\",\"options\":[],\"state\":1}]}");
	last = get(&fixture, "/decisions?all=1&before=99%3Ad1");
	g_assert_null(strstr(last, "Older ones"));
	fixture_teardown(&fixture);
}

/*
 * A reaction the daemon refused is not answered as one it took: the page
 * script closes the picker, and empties it, on any answer that is good.
 */
static void
test_a_refused_reaction_is_not_a_good_answer(void)
{
	static const gchar form[] =
		"room=ops&message_id=m1&op=add&emoji_text=%3Anope%3A";
	Fixture fixture = { 0 };
	g_autofree gchar *taken = NULL;
	g_autofree gchar *refused = NULL;

	fixture_setup(&fixture);
	taken = fetch(&fixture, "POST", "/react", "127.0.0.1",
	              "Sec-Fetch-Site: same-origin\r\nHX-Request: true\r\n",
	              form);
	g_assert_true(status_is(taken, 204));

	refuses(fixture.daemon, "message.react", "no emoji by that name");
	refused = fetch(&fixture, "POST", "/react", "127.0.0.1",
	                "Sec-Fetch-Site: same-origin\r\nHX-Request: true\r\n",
	                form);
	g_assert_true(status_is(refused, 422));
	fixture_teardown(&fixture);
}

/* ── The connection ──────────────────────────────────────────────── */

/* A profile file that cannot be read is not one with nothing in it. */
static void
test_an_unreadable_profile_file_is_kept(void)
{
	static const gchar broken[] = "connections: [{name: \"old\"\n  }: [\n";
	Fixture fixture = { 0 };
	g_autofree gchar *path = clawt_connection_list_default_path();
	g_autofree gchar *dir = g_path_get_dirname(path);
	g_autofree gchar *added = NULL;
	g_autofree gchar *paired = NULL;
	g_autofree gchar *kept = NULL;

	fixture_setup(&fixture);
	g_assert_cmpint(g_mkdir_with_parents(dir, 0700), ==, 0);
	g_assert_true(g_file_set_contents(path, broken, -1, NULL));

	added = post(&fixture, "/settings/connections/add",
	             "name=two&host=192.0.2.1&port=&token=");
	g_assert_null(strstr(added, "Saved."));
	paired = post(&fixture, "/settings/connections/pair",
	              "name=two&host=192.0.2.1&port=&code=x");
	g_assert_true(status_is(paired, 200));

	g_assert_true(g_file_get_contents(path, &kept, NULL, NULL));
	g_assert_cmpstr(kept, ==, broken);
	g_assert_cmpint(g_unlink(path), ==, 0);
	fixture_teardown(&fixture);
}

/* A second profile by a name in use is refused, and no port is ours. */
static void
test_a_profile_name_is_used_once(void)
{
	Fixture fixture = { 0 };
	g_autofree gchar *path = clawt_connection_list_default_path();
	g_autofree gchar *first = NULL;
	g_autofree gchar *second = NULL;
	g_autofree gchar *wrong = NULL;
	g_autoptr(GPtrArray) list = NULL;
	ClawtConnection *saved;

	fixture_setup(&fixture);
	first = post(&fixture, "/settings/connections/add",
	             "name=two&host=192.0.2.1&port=&token=");
	g_assert_nonnull(strstr(first, "Saved."));
	second = post(&fixture, "/settings/connections/add",
	              "name=two&host=192.0.2.9&port=9000&token=");
	g_assert_nonnull(strstr(second, "already a profile by that name"));
	wrong = post(&fixture, "/settings/connections/add",
	             "name=three&host=192.0.2.9&port=70000&token=");
	g_assert_nonnull(strstr(wrong, "That is not a port."));

	list = clawt_connection_list_load(path, NULL);
	g_assert_nonnull(list);
	g_assert_cmpuint(list->len, ==, 1);
	saved = g_ptr_array_index(list, 0);
	g_assert_cmpstr(clawt_connection_get_host(saved), ==, "192.0.2.1");
	g_assert_cmpuint(clawt_connection_get_port(saved), ==,
	                 CLAWT_DEFAULT_TCP_PORT);

	g_assert_cmpint(g_unlink(path), ==, 0);
	fixture_teardown(&fixture);
}

/* ── Waiting ─────────────────────────────────────────────────────── */

typedef struct {
	FakeDaemon  *daemon;
	const gchar *kind;
	GSocket     *peer;      /* or: this is closed */
	GMutex       lock;
	GCond        cond;
	gboolean     done;
	gboolean     fired;
} Watchdog;

/* Ends the wait after ten seconds, so a page held by it fails, not hangs. */
static gpointer
watchdog_thread(gpointer data)
{
	Watchdog *dog = data;
	gint64 end = g_get_monotonic_time() + 10 * G_USEC_PER_SEC;

	g_mutex_lock(&dog->lock);
	while (!dog->done && g_cond_wait_until(&dog->cond, &dog->lock, end))
		;
	dog->fired = !dog->done;
	g_mutex_unlock(&dog->lock);

	if (dog->fired && dog->kind != NULL)
		release(dog->daemon, dog->kind);
	if (dog->fired && dog->peer != NULL)
		g_socket_close(dog->peer, NULL);

	return NULL;
}

static gboolean
watchdog_stop(Watchdog *dog, GThread *thread)
{
	g_mutex_lock(&dog->lock);
	dog->done = TRUE;
	g_cond_signal(&dog->cond);
	g_mutex_unlock(&dog->lock);
	g_thread_join(thread);
	g_mutex_clear(&dog->lock);
	g_cond_clear(&dog->cond);

	return dog->fired;
}

/*
 * A page that was already waiting on the daemon is answered while a
 * sign-in, an app's call or a new link is still waited for.
 */
static void
test_a_long_wait_holds_no_other_page(void)
{
	static const struct {
		const gchar *kind;
		const gchar *path;
		const gchar *form;
	} cases[] = {
		{ "integration.matrix_login_await",
		  "/settings/integrations/mail/matrix-login-await", "flow=f1" },
		{ "connector.await", "/settings/connectors/f1/await", "" },
		{ "federation.invite.accept",
		  "/settings/federation/accept", "invite=x&tier=chat" },
		{ "connector.app_call", "/a/beta/app/a1/call",
		  "{\"jsonrpc\":\"2.0\",\"id\":7,\"method\":\"tools/call\","
		  "\"params\":{\"name\":\"add\",\"arguments\":{}}}" },
	};
	guint i;

	for (i = 0; i < G_N_ELEMENTS(cases); i++) {
		Fixture fixture = { 0 };
		Watchdog dog = { 0 };
		GThread *thread;
		g_autoptr(GSocketConnection) page = NULL;
		g_autoptr(GSocketConnection) wait = NULL;
		g_autofree gchar *shown = NULL;
		g_autofree gchar *waited = NULL;
		g_autoptr(JsonNode) both = NULL;

		fixture_setup(&fixture);
		says(fixture.daemon, "integration.list", an_inbox);
		holds(fixture.daemon, "integration.matrix_rooms");
		holds(fixture.daemon, cases[i].kind);
		fixture.daemon->freed_by = g_strdup(cases[i].kind);
		fixture.daemon->frees = g_strdup("integration.matrix_rooms");

		g_mutex_init(&dog.lock);
		g_cond_init(&dog.cond);
		dog.daemon = fixture.daemon;
		dog.kind = cases[i].kind;
		thread = g_thread_new("watchdog", watchdog_thread, &dog);

		page = ask_for(&fixture, "POST",
		               "/settings/integrations/mail/matrix-rooms",
		               "127.0.0.1", "Sec-Fetch-Site: same-origin\r\n",
		               "");
		wait = ask_for(&fixture, "POST", cases[i].path, "127.0.0.1",
		               "Sec-Fetch-Site: same-origin\r\n",
		               cases[i].form);
		shown = read_until(&fixture, page, NULL);
		both = asked(fixture.daemon, cases[i].kind);
		g_assert_nonnull(both);

		if (watchdog_stop(&dog, thread))
			g_error("%s held a page that was not its own",
			        cases[i].kind);
		g_assert_true(status_is(shown, 200));

		release(fixture.daemon, cases[i].kind);
		waited = read_until(&fixture, wait, NULL);
		g_assert_true(status_is(waited, 200) || status_is(waited, 303));
		fixture_teardown(&fixture);
	}
}

/* Checking a daemon that never answers holds nothing but its own page. */
static void
test_a_check_holds_no_other_page(void)
{
	Fixture fixture = { 0 };
	Watchdog dog = { 0 };
	GThread *thread;
	g_autofree gchar *path = clawt_connection_list_default_path();
	g_autofree gchar *asleep = NULL;
	g_autofree gchar *form = NULL;
	g_autofree gchar *added = NULL;
	g_autofree gchar *other = NULL;
	g_autofree gchar *checked = NULL;
	g_autoptr(GSocketConnection) check = NULL;
	g_autoptr(GSocket) listener = NULL;
	g_autoptr(GSocketAddress) address = NULL;
	g_autoptr(GError) error = NULL;

	fixture_setup(&fixture);
	asleep = g_build_filename(fixture.dir, "z.sock", NULL);
	address = g_unix_socket_address_new(asleep);
	listener = g_socket_new(G_SOCKET_FAMILY_UNIX, G_SOCKET_TYPE_STREAM,
	                        G_SOCKET_PROTOCOL_DEFAULT, &error);
	g_assert_no_error(error);
	g_assert_true(g_socket_bind(listener, address, TRUE, &error));
	g_assert_true(g_socket_listen(listener, &error));

	form = g_strdup_printf("name=asleep&socket=%s", asleep);
	added = post(&fixture, "/settings/connections/add", form);
	g_assert_nonnull(strstr(added, "Saved."));

	g_mutex_init(&dog.lock);
	g_cond_init(&dog.cond);
	dog.peer = listener;
	thread = g_thread_new("watchdog", watchdog_thread, &dog);

	check = ask_for(&fixture, "POST", "/settings/connections/asleep/check",
	                "127.0.0.1", "Sec-Fetch-Site: same-origin\r\n", "");
	other = get(&fixture, "/f/sidebar");
	if (watchdog_stop(&dog, thread))
		g_error("the check held another page");
	g_assert_true(status_is(other, 200));

	g_socket_close(listener, NULL);
	checked = read_until(&fixture, check, NULL);
	g_assert_nonnull(strstr(checked, "asleep is "));

	g_assert_cmpint(g_unlink(path), ==, 0);
	fixture_teardown(&fixture);
}

/* The daemon somebody switched to is watched as the first one was. */
static void
test_a_switched_daemon_is_watched(void)
{
	Fixture fixture = { 0 };
	g_autofree gchar *path = NULL;
	FakeDaemon *second;
	g_autoptr(ClawtConnection) connection = NULL;
	g_autoptr(GSocketConnection) stream = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *ready = NULL;
	g_autofree gchar *heard = NULL;

	fixture_setup(&fixture);
	path = g_build_filename(fixture.dir, "two.sock", NULL);
	second = fake_daemon_new(path);
	connection = clawt_connection_new_local("two", path);
	clawt_web_app_switch(fixture.app, connection, &error);
	g_assert_no_error(error);
	clawt_client_set_auto_reconnect(clawt_web_app_get_client(fixture.app),
	                                FALSE);

	stream = dial(&fixture);
	send_text(stream, "GET /events HTTP/1.1\r\nHost: 127.0.0.1\r\n\r\n");
	ready = read_until(&fixture, stream, "connected");
	g_assert_nonnull(strstr(ready, "connected"));

	fake_daemon_hang_up(second);
	heard = read_until(&fixture, stream, "connection.changed");
	g_assert_nonnull(strstr(heard, "connection.changed"));

	g_io_stream_close(G_IO_STREAM(stream), NULL, NULL);
	fixture_teardown(&fixture);
	fake_daemon_free(second);
}

/* ── What a form sends back ──────────────────────────────────────── */

/*
 * A page's forms, posted the way a browser posts them.
 *
 * The rule: saving a form nobody touched changes nothing, whatever its
 * values contain.  Every form had to be read to know whether it held, and
 * a dozen did not -- each in the difference between what the page was
 * given and what a browser sends back for it.  So this reads the HTML and
 * applies the browser's half: an unticked box is not sent, a one-line box
 * has no line breaks, a text box loses its first one and sends the rest as
 * CRLF.
 */
typedef struct {
	gchar     *action;
	GPtrArray *names;
	GPtrArray *values;
} PageForm;

static void
page_form_free(gpointer data)
{
	PageForm *form = data;

	g_free(form->action);
	g_ptr_array_unref(form->names);
	g_ptr_array_unref(form->values);
	g_free(form);
}

static gchar *
unescaped(const gchar *text, gsize length)
{
	static const struct { const gchar *entity; const gchar *is; } all[] = {
		{ "&amp;", "&" }, { "&lt;", "<" }, { "&gt;", ">" },
		{ "&quot;", "\"" }, { "&#39;", "'" }, { "&#x27;", "'" },
		{ "&apos;", "'" }, { "&#10;", "\n" }, { "&#13;", "\r" }
	};
	GString *out = g_string_new(NULL);
	gsize i = 0;

	while (i < length) {
		guint e;

		for (e = 0; e < G_N_ELEMENTS(all); e++)
			if (g_str_has_prefix(text + i, all[e].entity))
				break;

		if (e < G_N_ELEMENTS(all)) {
			g_string_append(out, all[e].is);
			i += strlen(all[e].entity);
		} else {
			g_string_append_c(out, text[i++]);
		}
	}

	return g_string_free(out, FALSE);
}

/* An attribute of the tag that starts at @tag, or NULL. */
static gchar *
attribute(const gchar *tag, const gchar *name)
{
	const gchar *at = tag + 1 + strcspn(tag + 1, " \t\r\n>");

	while (*at != '\0' && *at != '>') {
		const gchar *start;
		gsize length;

		at += strspn(at, " \t\r\n/");
		start = at;
		length = strcspn(at, " \t\r\n=>/");
		at += length;

		if (length == 0) {
			if (*at != '\0' && *at != '>')
				at++;
			continue;
		}

		if (at[0] == '=' && at[1] == '"') {
			gsize value = strcspn(at + 2, "\"");

			if (length == strlen(name) &&
			    strncmp(start, name, length) == 0)
				return unescaped(at + 2, value);
			at += 2 + value + 1;
		} else if (length == strlen(name) &&
		           strncmp(start, name, length) == 0) {
			return g_strdup("");
		}
	}

	return NULL;
}

static const gchar *
tag_end(const gchar *tag)
{
	gboolean quoted = FALSE;

	for (; *tag != '\0'; tag++) {
		if (*tag == '"')
			quoted = !quoted;
		else if (*tag == '>' && !quoted)
			return tag + 1;
	}

	return tag;
}

static gboolean
is_tag(const gchar *at, const gchar *name)
{
	gsize length = strlen(name);

	return strncmp(at, name, length) == 0 &&
	       strchr(" \t\r\n>/", at[length]) != NULL;
}

static const gchar *
form_value(const PageForm *form, const gchar *name)
{
	guint i;

	for (i = 0; i < form->names->len; i++)
		if (g_strcmp0(g_ptr_array_index(form->names, i), name) == 0)
			return g_ptr_array_index(form->values, i);

	return NULL;
}

/* Types @value into the control called @name, ticking it if it was off. */
static void
form_type(PageForm *form, const gchar *name, const gchar *value)
{
	guint i;

	for (i = 0; i < form->names->len; i++) {
		if (g_strcmp0(g_ptr_array_index(form->names, i), name) == 0) {
			g_free(form->values->pdata[i]);
			form->values->pdata[i] = g_strdup(value);
			return;
		}
	}

	g_ptr_array_add(form->names, g_strdup(name));
	g_ptr_array_add(form->values, g_strdup(value));
}

static GPtrArray *
page_forms(const gchar *html)
{
	GPtrArray *forms = g_ptr_array_new_with_free_func(page_form_free);
	PageForm *form = NULL;
	const gchar *at = html;

	while ((at = strchr(at, '<')) != NULL) {
		const gchar *after;

		if (g_str_has_prefix(at, "<!--")) {
			at = strstr(at, "-->");
			if (at == NULL)
				break;
			continue;
		}

		after = tag_end(at);

		if (is_tag(at, "<script")) {
			at = strstr(at, "</script");
			if (at == NULL)
				break;
			at++;
			continue;
		}

		/* a form inside a form is not one: the tag is dropped */
		if (is_tag(at, "<form") && form == NULL) {
			form = g_new0(PageForm, 1);
			form->action = attribute(at, "action");
			form->names = g_ptr_array_new_with_free_func(g_free);
			form->values = g_ptr_array_new_with_free_func(g_free);
		} else if (is_tag(at, "</form") && form != NULL) {
			g_ptr_array_add(forms, form);
			form = NULL;
		} else if (form != NULL && is_tag(at, "<input")) {
			g_autofree gchar *name = attribute(at, "name");
			g_autofree gchar *type = attribute(at, "type");
			g_autofree gchar *value = attribute(at, "value");
			g_autofree gchar *ticked = attribute(at, "checked");
			g_autofree gchar *off = attribute(at, "disabled");
			gboolean box = g_strcmp0(type, "checkbox") == 0 ||
			               g_strcmp0(type, "radio") == 0;

			if (name != NULL && off == NULL &&
			    g_strcmp0(type, "submit") != 0 &&
			    g_strcmp0(type, "file") != 0 &&
			    (!box || ticked != NULL)) {
				if (value == NULL)
					value = g_strdup(box ? "on" : "");

				/* one line, whatever it was given */
				if (!box && g_strcmp0(type, "hidden") != 0) {
					g_auto(GStrv) parts =
						g_strsplit_set(value, "\r\n", -1);

					g_free(value);
					value = g_strjoinv("", parts);
				}

				g_ptr_array_add(form->names, g_steal_pointer(&name));
				g_ptr_array_add(form->values,
				                g_steal_pointer(&value));
			}
		} else if (form != NULL && is_tag(at, "<textarea")) {
			g_autofree gchar *name = attribute(at, "name");
			const gchar *end = strstr(after, "</textarea");
			const gchar *start = after;

			g_assert_nonnull(end);
			if (*start == '\n')
				start++;
			if (name != NULL) {
				g_ptr_array_add(form->names, g_steal_pointer(&name));
				g_ptr_array_add(form->values, unescaped(
					start, end > start ? (gsize)(end - start) : 0));
			}
			after = end + 1;
		} else if (form != NULL && is_tag(at, "<select")) {
			g_autofree gchar *name = attribute(at, "name");
			const gchar *end = strstr(after, "</select");
			const gchar *option = after;
			g_autofree gchar *chosen = NULL;
			gboolean marked = FALSE;

			g_assert_nonnull(end);
			while ((option = strstr(option, "<option")) != NULL &&
			       option < end) {
				g_autofree gchar *is = attribute(option, "selected");

				if (chosen == NULL || (is != NULL && !marked)) {
					g_free(chosen);
					chosen = attribute(option, "value");
					marked = is != NULL;
				}
				option++;
			}
			if (name != NULL && chosen != NULL) {
				g_ptr_array_add(form->names, g_steal_pointer(&name));
				g_ptr_array_add(form->values,
				                g_steal_pointer(&chosen));
			}
			after = end + 1;
		}

		at = after;
	}

	g_assert_null(form);

	return forms;
}

/* The form on @html that goes to @action, and has @control when given. */
static PageForm *
form_on(const gchar *html, const gchar *action, const gchar *control)
{
	g_autoptr(GPtrArray) forms = page_forms(html);
	guint i;

	for (i = 0; i < forms->len; i++) {
		PageForm *form = g_ptr_array_index(forms, i);

		if (g_strcmp0(form->action, action) == 0 &&
		    (control == NULL || form_value(form, control) != NULL))
			return g_ptr_array_steal_index(forms, i);
	}

	g_error("no form goes to %s", action);
	return NULL;
}

static gchar *
form_body(const PageForm *form)
{
	GString *body = g_string_new(NULL);
	guint i;

	for (i = 0; i < form->names->len; i++) {
		g_auto(GStrv) lines = g_strsplit(
			g_ptr_array_index(form->values, i), "\n", -1);
		g_autofree gchar *crlf = g_strjoinv("\r\n", lines);
		g_autofree gchar *name = g_uri_escape_string(
			g_ptr_array_index(form->names, i), NULL, FALSE);
		g_autofree gchar *value = g_uri_escape_string(crlf, NULL, FALSE);

		g_string_append_printf(body, "%s%s=%s", i > 0 ? "&" : "", name,
		                       value);
	}

	return g_string_free(body, FALSE);
}

static gchar *
submit(Fixture *fixture, const PageForm *form)
{
	g_autofree gchar *body = form_body(form);

	return post(fixture, form->action, body);
}

/* The kinds asked since the last call that @reads does not hold. */
static gchar *
asked_beside(FakeDaemon *daemon, GHashTable *reads)
{
	GString *out = g_string_new(NULL);
	guint i;

	g_mutex_lock(&daemon->lock);
	for (i = 0; i < daemon->log->len; i++) {
		const gchar *kind = g_ptr_array_index(daemon->log, i);

		if (!g_hash_table_contains(reads, kind))
			g_string_append_printf(out, "%s ", kind);
	}
	g_ptr_array_set_size(daemon->log, 0);
	g_mutex_unlock(&daemon->lock);

	return g_string_free(out, FALSE);
}

/* Notes what was asked so far as what drawing a page asks. */
static void
note_reads(FakeDaemon *daemon, GHashTable *reads)
{
	guint i;

	g_mutex_lock(&daemon->lock);
	for (i = 0; i < daemon->log->len; i++)
		g_hash_table_add(reads, g_strdup(
			g_ptr_array_index(daemon->log, i)));
	g_ptr_array_set_size(daemon->log, 0);
	g_mutex_unlock(&daemon->lock);
}

/*
 * A fleet whose every value is one a form could spoil: line breaks at
 * both ends and in the middle, spaces at the ends, markup, quotes, empty
 * lists, blanks beside answers, and settings the daemon left out because
 * they are at their defaults.
 */
#define NASTY "\\nfirst \\\"line\\\" & <b>\\n\\nlast line \\n"

static void
an_awkward_fleet(FakeDaemon *daemon)
{
	says(daemon, "agent.show",
	     "{\"agent\":{\"id\":\"beta\",\"name\":\"Beta\","
	     "\"description\":\"" NASTY "\",\"face_configured\":\"\","
	     "\"color\":\"\",\"state\":\"stopped\"},"
	     "\"settings\":{\"description\":\"" NASTY "\","
	     "\"name\":\" Beta \",\"model.provider\":\"claude-code\","
	     "\"model.model\":\"a-model-nobody-lists\","
	     "\"model.fallbacks\":\"\",\"policy.rules\":\"\","
	     "\"runtime.autostart\":\"true\",\"steer\":\"\","
	     "\"computer.type\":\"host\"}}");
	says(daemon, "agent.file_read",
	     "{\"name\":\"SOUL.org\",\"content\":\"" NASTY "\"}");
	says(daemon, "agent.files",
	     "{\"files\":[{\"name\":\"SOUL.org\",\"exists\":true}]}");
	says(daemon, "project.list",
	     "{\"projects\":[{\"id\":\"site\",\"name\":\"Site \","
	     "\"goal\":\"" NASTY "\",\"directory\":\"/srv/site\","
	     "\"agents\":[\"beta\",\"gamma\"],\"review_by\":\"beta\","
	     "\"monthly_budget_usd\":12.5,\"budget_warn_percent\":80,"
	     "\"budget_hard_stop\":true}]}");
	says(daemon, "team.list",
	     "{\"teams\":[{\"id\":\"crew\",\"name\":\"Crew\","
	     "\"description\":\"" NASTY "\",\"color\":\"\","
	     "\"tags\":[\"ephemeral\",\"acme:night\"],"
	     "\"members\":[\"beta\"],\"running\":0,\"total\":1}]}");
	says(daemon, "integration.list",
	     "{\"integrations\":["
	     "{\"name\":\"tools\",\"type\":\"mcp\",\"enabled\":true,"
	     "\"command\":\"npx\",\"args\":[\"-y\",\"\",\"a b\"],"
	     "\"effective_agents\":[\"beta\"]},"
	     "{\"name\":\"bell\",\"type\":\"notify\",\"enabled\":true,"
	     "\"backend\":\"desktop\",\"effective_agents\":[\"beta\"]},"
	     "{\"name\":\"quiet\",\"type\":\"notify\",\"enabled\":false,"
	     "\"backend\":\"desktop\",\"events\":[],"
	     "\"effective_agents\":[]}]}");
	says(daemon, "orchestration.get",
	     "{\"ack_check_model\":\"a-model-nobody-lists\","
	     "\"tree_message_budget\":60,\"rooms\":[{\"id\":\"ops\","
	     "\"name\":\"Ops\",\"max_chain\":3,\"round\":1}]}");
	says(daemon, "connector.list",
	     "{\"directory_min_tools\":40,\"directory_min_chars\":9000,"
	     "\"max_result_bytes\":-1,"
	     "\"connectors\":[{\"id\":\"forge\",\"name\":\"forge\","
	     "\"connected\":true,\"directory\":\"always\","
	     "\"max_result_bytes\":-1,\"show_apps\":true}]}");
	says(daemon, "operator.get", "{\"name\":\"Zed \","
	     "\"about\":\"" NASTY "\",\"profile\":\"" NASTY "\","
	     "\"content\":\"" NASTY "\",\"text\":\"" NASTY "\"}");
	says(daemon, "incident.list",
	     "{\"enabled\":true,\"to\":\"\",\"incidents\":[]}");
	says(daemon, "routine.list",
	     "{\"routines\":["
	     "{\"id\":\"daily\",\"agent\":\"beta\",\"enabled\":true,"
	     "\"kind\":\"simple\",\"schedule\":\"daily\",\"at\":\"09:00\","
	     "\"description\":\"" NASTY "\","
	     "\"instructions\":\"" NASTY "\",\"max_start_failures\":3},"
	     "{\"id\":\"gate\",\"agent\":\"beta\",\"enabled\":true,"
	     "\"kind\":\"conditional\",\"every\":\"5m\",\"fire\":\"on_change\","
	     "\"schedule\":\"daily\",\"at\":\"09:00\",\"weekday\":\"monday\","
	     "\"once\":false,\"error_limit\":3,\"max_runs_per_day\":0,"
	     "\"instructions\":\"" NASTY "\",\"when\":{\"all\":["
	     "{\"kind\":\"url\",\"url\":\"http://127.0.0.1/x\",\"json\":"
	     "{\"path\":\"ok\",\"op\":\"eq\",\"value\":true}},"
	     "{\"kind\":\"file\",\"path\":\"a.json\",\"json_path\":"
	     "{\"path\":\"state\",\"op\":\"eq\",\"value\":\"\"}},"
	     "{\"kind\":\"file\",\"path\":\"a.txt\","
	     "\"contains\":\"one\\ntwo \"},"
	     "{\"not\":{\"kind\":\"script_file\",\"path\":\"bin/x\","
	     "\"expect_exit\":1,\"args\":[\"-m\",\"\",\" a \",\"b\\nc\"],"
	     "\"for\":2}}]}}]}");
	says(daemon, "trigger.list",
	     "{\"triggers\":[{\"id\":\"push\",\"agent\":\"beta\","
	     "\"kind\":\"webhook\",\"enabled\":true,\"mode\":\"\","
	     "\"instructions\":\"" NASTY "\","
	     "\"match\":[{\"path\":\"a.b\",\"value\":\" x y \"},"
	     "{\"path\":\"c\",\"value\":\"\"}]}]}");
	says(daemon, "federation.status",
	     "{\"enabled\":true,\"fleet_id\":\"f1\",\"name\":\"Home\","
	     "\"endpoint\":\"https://a.example\"}");
	says(daemon, "federation.peer.list",
	     "{\"peers\":[{\"alias\":\"cave\",\"name\":\"Cave\","
	     "\"tier\":\"talk\",\"status\":\"active\"}]}");
	says(daemon, "office.layout", "{\"enabled\":true}");
	says(daemon, "office.worlds",
	     "{\"enabled\":true,\"current\":\"gone\","
	     "\"worlds\":[{\"id\":\"attic\",\"name\":\"Attic\"}]}");
	says(daemon, "mailbox.list",
	     "{\"items\":[{\"id\":\"m1\",\"from\":\"user\",\"body\":\"hi\","
	     "\"state\":\"pending\"}]}");
}

/*
 * Every page with something on it to edit.  A page is listed even when it
 * has only buttons, so that an edit form added to one is tested the day it
 * is added.
 */
static const gchar *const edit_pages[] = {
	"/a/beta/agent", "/a/beta/routines", "/a/beta/triggers",
	"/a/beta/tasks", "/a/beta/mailbox", "/a/beta/office",
	"/a/beta/file?name=SOUL.org", "/r/ops", "/memory",
	"/routines/gate/condition",
	"/settings/projects", "/settings/teams", "/settings/integrations",
	"/settings/integrations/tools", "/settings/integrations/bell",
	"/settings/integrations/quiet", "/settings/connectors",
	"/settings/orchestration", "/settings/federation",
	"/settings/fleet", "/settings/folders", "/settings/devices",
	"/settings/images", "/settings/pack", NULL
};

/*
 * The forms that do something rather than save something: pressing one is
 * the change.  Everything not named here is held to the rule, so a new
 * form is too.
 */
static gboolean
form_is_a_verb(const PageForm *form)
{
	static const gchar *const verbs[] = {
		"/add", "/new", "/remove", "/start", "/avatar/set", "/pause",
		"/resume", "/invite", "/inspect", "/install", "/import",
		"/export", "/pair", "/purge", "/send", "/exec",
		"/custodians", "/download", "/preview", NULL
	};
	guint i;

	for (i = 0; verbs[i] != NULL; i++)
		if (g_str_has_suffix(form->action, verbs[i]))
			return TRUE;

	return FALSE;
}

static void
test_an_untouched_form_changes_nothing(void)
{
	Fixture fixture = { 0 };
	g_autoptr(GHashTable) reads = g_hash_table_new_full(
		g_str_hash, g_str_equal, g_free, NULL);
	g_autoptr(GPtrArray) all = g_ptr_array_new_with_free_func(
		page_form_free);
	g_autoptr(GString) wrong = g_string_new(NULL);
	guint held = 0;
	guint i;

	fixture_setup(&fixture);
	an_awkward_fleet(fixture.daemon);

	/* some saves land on the chat, whose reads are not a write */
	{
		g_autofree gchar *chat = get(&fixture, "/a/beta/chat");

		g_assert_true(status_is(chat, 200));
	}

	for (i = 0; edit_pages[i] != NULL; i++) {
		g_autofree gchar *page = get(&fixture, edit_pages[i]);
		g_autoptr(GPtrArray) forms = page_forms(page);

		if (!status_is(page, 200))
			g_error("%s: %.200s", edit_pages[i], page);

		while (forms->len > 0)
			g_ptr_array_add(all, g_ptr_array_steal_index(forms, 0));
	}

	note_reads(fixture.daemon, reads);

	for (i = 0; i < all->len; i++) {
		PageForm *form = g_ptr_array_index(all, i);
		g_autofree gchar *said = NULL;
		g_autofree gchar *wrote = NULL;

		if (form_is_a_verb(form))
			continue;

		held++;

		/* the builder has several buttons, and this one saves */
		if (g_str_has_suffix(form->action, "/conditional/build"))
			form_type(form, "action", "save");

		said = submit(&fixture, form);
		wrote = asked_beside(fixture.daemon, reads);

		if (*wrote != '\0' || strstr(said, "changed elsewhere") != NULL ||
		    strstr(said, "Changed elsewhere") != NULL ||
		    !(status_is(said, 200) || status_is(said, 303)))
			g_string_append_printf(wrong, "\n%s: %s(%.60s)",
			                       form->action, wrote, said);
	}

	if (wrong->len > 0)
		g_error("saved untouched, these changed something:%s",
		        wrong->str);

	/* an empty page passes everything above */
	g_assert_cmpuint(held, >=, 30);

	fixture_teardown(&fixture);
}

static PageForm *
form_at(Fixture *fixture, const gchar *path, const gchar *action,
        const gchar *control)
{
	g_autofree gchar *page = get(fixture, path);

	return form_on(page, action, control);
}

/* One edit sends that and nothing else, spelled as it was typed. */
static void
test_an_edit_sends_only_itself(void)
{
	Fixture fixture = { 0 };
	g_autoptr(JsonNode) sent = NULL;
	g_autoptr(JsonNode) kept = NULL;
	JsonObject *root;

	fixture_setup(&fixture);
	an_awkward_fleet(fixture.daemon);
	says(fixture.daemon, "team.set", "{}");
	says(fixture.daemon, "integration.update", "{}");

	{
		g_autoptr(GPtrArray) hold = g_ptr_array_new_with_free_func(
			page_form_free);
		PageForm *form = form_at(&fixture, "/settings/teams",
		                         "/settings/teams/crew/save", NULL);
		g_autofree gchar *said = NULL;

		g_ptr_array_add(hold, form);
		form_type(form, "description", "one\n\ntwo\n");
		said = submit(&fixture, form);

		root = asked_object(fixture.daemon, "team.set", &sent);
		g_assert_cmpstr(json_object_get_string_member(root, "key"), ==,
		                "description");
		g_assert_cmpstr(json_object_get_string_member(root, "value"), ==,
		                "one\n\ntwo\n");
	}

	/* every switch of a list off is an answer: an empty list, sent */
	{
		g_autoptr(GPtrArray) hold = g_ptr_array_new_with_free_func(
			page_form_free);
		PageForm *form = form_at(&fixture, "/settings/integrations/bell",
		                         "/settings/integrations/bell/save", NULL);
		g_autofree gchar *said = NULL;
		guint i;

		g_ptr_array_add(hold, form);

		/* drawn as what is sent while nothing is written */
		g_assert_nonnull(form_value(form, "events.question"));

		for (i = form->names->len; i-- > 0;) {
			const gchar *name = g_ptr_array_index(form->names, i);

			if (g_str_has_prefix(name, "events.") &&
			    strstr(name, "__") == NULL) {
				g_ptr_array_remove_index(form->names, i);
				g_ptr_array_remove_index(form->values, i);
			}
		}

		said = submit(&fixture, form);
		root = asked_object(fixture.daemon, "integration.update", &kept);
		g_assert_true(json_object_has_member(root, "events"));
		g_assert_cmpuint(json_array_get_length(
			json_object_get_array_member(root, "events")), ==, 0);
		g_assert_false(json_object_has_member(root, "title"));
	}

	/* and an empty list is drawn as one */
	{
		g_autoptr(GPtrArray) hold = g_ptr_array_new_with_free_func(
			page_form_free);
		PageForm *form = form_at(&fixture, "/settings/integrations/quiet",
		                         "/settings/integrations/quiet/save", NULL);

		g_ptr_array_add(hold, form);
		g_assert_null(form_value(form, "events.question"));
	}

	fixture_teardown(&fixture);
}

/*
 * The condition builder edits one leaf of a tree.  Every other leaf keeps
 * the value it had, of the type it had: a probe for `true` is not one for
 * the word, and an empty argument or one with a line break in it is one a
 * script is given.
 */
static void
test_the_builder_changes_one_leaf(void)
{
	Fixture fixture = { 0 };
	g_autoptr(GPtrArray) hold = g_ptr_array_new_with_free_func(
		page_form_free);
	g_autoptr(JsonNode) sent = NULL;
	g_autofree gchar *said = NULL;
	g_autofree gchar *when = NULL;
	PageForm *form;
	JsonObject *root;

	fixture_setup(&fixture);
	an_awkward_fleet(fixture.daemon);
	says(fixture.daemon, "routine.update", "{}");

	form = form_at(&fixture, "/routines/gate/condition",
	               "/routines/conditional/build", NULL);
	g_ptr_array_add(hold, form);
	form_type(form, "w.0.f.url", "http://127.0.0.1/y");
	form_type(form, "action", "save");
	said = submit(&fixture, form);
	g_assert_true(status_is(said, 303));

	root = asked_object(fixture.daemon, "routine.update", &sent);
	g_assert_cmpuint(json_object_get_size(root), ==, 2);
	when = json_to_string(json_object_get_member(root, "when"), FALSE);

	g_assert_nonnull(strstr(when, "http://127.0.0.1/y"));
	g_assert_nonnull(strstr(when, "\"value\":true"));
	g_assert_nonnull(strstr(when, "\"value\":\"\""));
	g_assert_nonnull(strstr(when, "\"one\\ntwo \""));
	g_assert_nonnull(strstr(when, "[\"-m\",\"\",\" a \",\"b\\nc\"]"));

	fixture_teardown(&fixture);
}

/*
 * A refusal keeps what was typed, and says what was saved before it: a
 * project is saved a field at a time.
 */
static void
test_a_refused_save_keeps_the_text(void)
{
	Fixture fixture = { 0 };
	g_autoptr(GPtrArray) hold = g_ptr_array_new_with_free_func(
		page_form_free);
	PageForm *form;
	g_autofree gchar *said = NULL;
	g_autofree gchar *number = NULL;
	g_autofree gchar *again = NULL;

	fixture_setup(&fixture);
	an_awkward_fleet(fixture.daemon);
	refuses(fixture.daemon, "project.set", "No such directory.");
	refuses(fixture.daemon, "agent.set", "Not a number.");
	refuses(fixture.daemon, "routine.update", "No such agent.");

	form = form_at(&fixture, "/settings/projects",
	               "/settings/projects/site/save", NULL);
	g_ptr_array_add(hold, form);
	form_type(form, "goal", "typed\n<for> ten minutes");
	said = submit(&fixture, form);
	g_assert_nonnull(strstr(said, "No such directory."));

	{
		PageForm *back = form_on(said, "/settings/projects/site/save",
		                         NULL);

		g_ptr_array_add(hold, back);
		g_assert_cmpstr(form_value(back, "goal"), ==,
		                "typed\n<for> ten minutes");

		/* what the page first showed, so pressing Save again tries again */
		g_assert_cmpstr(form_value(back, "goal__shown"), ==,
		                form_value(form, "goal__shown"));
	}

	/* one refused by the page itself, before anything is asked */
	says(fixture.daemon, "integration.list", an_inbox);
	form = form_at(&fixture, "/settings/integrations/mail",
	               "/settings/integrations/mail/save", NULL);
	g_ptr_array_add(hold, form);
	form_type(form, "imap_port", "99x");
	form_type(form, "imap_host", "other.example.org");
	number = submit(&fixture, form);
	{
		PageForm *back = form_on(number,
		                         "/settings/integrations/mail/save", NULL);

		g_ptr_array_add(hold, back);
		g_assert_cmpstr(form_value(back, "imap_port"), ==, "99x");
		g_assert_cmpstr(form_value(back, "imap_host"), ==,
		                "other.example.org");
	}

	form = form_at(&fixture, "/a/beta/routines", "/routines/daily/save",
	               NULL);
	g_ptr_array_add(hold, form);
	form_type(form, "instructions", "a long new text");
	again = submit(&fixture, form);
	g_assert_nonnull(strstr(again, "No such agent."));
	{
		PageForm *back = form_on(again, "/routines/daily/save", NULL);

		g_ptr_array_add(hold, back);
		g_assert_cmpstr(form_value(back, "instructions"), ==,
		                "a long new text");
	}

	fixture_teardown(&fixture);
}

/*
 * A page left open does not undo what was changed elsewhere: the control
 * nobody touched is not sent, and one changed in both places is refused
 * once, with the choice left to whoever is typing.
 */
static void
test_a_stale_form_undoes_nothing(void)
{
	Fixture fixture = { 0 };
	g_autoptr(GPtrArray) hold = g_ptr_array_new_with_free_func(
		page_form_free);
	g_autoptr(JsonNode) sent = NULL;
	g_autoptr(JsonNode) none = NULL;
	g_autoptr(JsonNode) finally = NULL;
	g_autofree gchar *said = NULL;
	g_autofree gchar *refused = NULL;
	g_autofree gchar *third = NULL;
	PageForm *form;
	JsonObject *root;

	fixture_setup(&fixture);
	an_awkward_fleet(fixture.daemon);
	says(fixture.daemon, "team.set", "{}");
	form = form_at(&fixture, "/settings/teams", "/settings/teams/crew/save",
	               NULL);
	g_ptr_array_add(hold, form);

	/* somebody else renames it meanwhile */
	says(fixture.daemon, "team.list",
	     "{\"teams\":[{\"id\":\"crew\",\"name\":\"Renamed\","
	     "\"description\":\"" NASTY "\",\"color\":\"\","
	     "\"tags\":[\"ephemeral\",\"acme:night\"],"
	     "\"members\":[\"beta\"],\"running\":0,\"total\":1}]}");

	form_type(form, "color", "blue");
	said = submit(&fixture, form);
	root = asked_object(fixture.daemon, "team.set", &sent);
	g_assert_cmpstr(json_object_get_string_member(root, "key"), ==, "color");

	/* the same field, changed in both places */
	form_type(form, "color", "");
	form_type(form, "name", "Mine");
	says(fixture.daemon, "team.set", "{}");
	refused = submit(&fixture, form);
	none = asked(fixture.daemon, "team.set");
	if (none != NULL)
		g_assert_cmpstr(json_object_get_string_member(
			json_node_get_object(none), "key"), !=, "name");

	{
		PageForm *back = form_on(refused, "/settings/teams/crew/save",
		                         NULL);

		g_ptr_array_add(hold, back);
		g_assert_cmpstr(form_value(back, "name"), ==, "Mine");

		/* said once: saving again is the answer to it */
		third = submit(&fixture, back);
	}

	root = asked_object(fixture.daemon, "team.set", &finally);
	g_assert_cmpstr(json_object_get_string_member(root, "key"), ==, "name");
	g_assert_cmpstr(json_object_get_string_member(root, "value"), ==, "Mine");

	fixture_teardown(&fixture);
}

/*
 * A setting drawn as several boxes is saved whole, so the one that was
 * edited sends the others with it: the edit has to reach the daemon, and
 * another part changed elsewhere meanwhile must not be put back.
 */
static void
test_a_setting_of_several_boxes(void)
{
	Fixture fixture = { 0 };
	g_autoptr(GPtrArray) hold = g_ptr_array_new_with_free_func(
		page_form_free);
	g_autoptr(JsonNode) filter = NULL;
	g_autoptr(JsonNode) none = NULL;
	g_autoptr(JsonNode) events = NULL;
	g_autofree gchar *said = NULL;
	g_autofree gchar *refused = NULL;
	g_autofree gchar *again = NULL;
	PageForm *form;
	PageForm *back;
	JsonObject *root;
	JsonArray *lines;

	fixture_setup(&fixture);
	an_awkward_fleet(fixture.daemon);
	says(fixture.daemon, "trigger.update", "{}");
	says(fixture.daemon, "integration.update", "{}");

	/* a trigger's filter, and a number emptied, which is not 0 */
	form = form_at(&fixture, "/a/beta/triggers", "/triggers/push/save",
	               NULL);
	g_ptr_array_add(hold, form);
	form_type(form, "match_value_1", "z");
	form_type(form, "max_pending", "");
	said = submit(&fixture, form);
	g_assert_null(strstr(said, "Nothing changed."));

	root = asked_object(fixture.daemon, "trigger.update", &filter);
	lines = json_object_get_array_member(root, "match");
	g_assert_cmpuint(json_array_get_length(lines), ==, 2);
	g_assert_cmpstr(json_array_get_string_element(lines, 0), ==,
	                "a.b= x y ");
	g_assert_cmpstr(json_array_get_string_element(lines, 1), ==, "c=z");
	g_assert_cmpstr(json_object_get_string_member(root, "max_pending"), ==,
	                "");

	/* one event switched here and another there, while the page was open */
	form = form_at(&fixture, "/settings/integrations/quiet",
	               "/settings/integrations/quiet/save", NULL);
	g_ptr_array_add(hold, form);
	form_type(form, "events.question", "true");
	says(fixture.daemon, "integration.list",
	     "{\"integrations\":[{\"name\":\"quiet\",\"type\":\"notify\","
	     "\"enabled\":false,\"backend\":\"desktop\","
	     "\"events\":[\"error\"],\"effective_agents\":[]}]}");
	refused = submit(&fixture, form);
	none = asked(fixture.daemon, "integration.update");
	g_assert_null(none);
	g_assert_nonnull(strstr(refused, "events.error"));

	/* and saving again is both */
	back = form_on(refused, "/settings/integrations/quiet/save", NULL);
	g_ptr_array_add(hold, back);
	again = submit(&fixture, back);
	root = asked_object(fixture.daemon, "integration.update", &events);
	g_assert_cmpuint(json_array_get_length(
		json_object_get_array_member(root, "events")), ==, 2);

	fixture_teardown(&fixture);
}

/* What a refusal draws again holds no token and no pairing code. */
static void
test_a_refusal_returns_no_credential(void)
{
	Fixture fixture = { 0 };
	g_autofree gchar *added = NULL;
	g_autofree gchar *paired = NULL;

	fixture_setup(&fixture);

	added = post(&fixture, "/settings/connections/add",
	             "name=&socket=&host=cave.example&port=7654"
	             "&token=fake-bearer-value");
	g_assert_nonnull(strstr(added, "It needs a name."));
	g_assert_nonnull(strstr(added, "cave.example"));
	g_assert_null(strstr(added, "fake-bearer-value"));

	paired = post(&fixture, "/settings/connections/pair",
	              "name=cave&host=cave.example&port=99999999&code=918273");
	g_assert_nonnull(strstr(paired, "cave.example"));
	g_assert_null(strstr(paired, "918273"));

	fixture_teardown(&fixture);
}

/*
 * An account comes off before the provider changes.  That is a change
 * made: a refusal after it says so, and taking the account off alone is
 * not "Nothing changed."
 */
static void
test_an_account_taken_off_is_said(void)
{
	Fixture fixture = { 0 };
	static const gchar agent[] =
		"{\"agent\":{\"id\":\"beta\",\"name\":\"Beta\","
		"\"face_configured\":\"%s\",\"color\":\"\","
		"\"state\":\"stopped\"},\"settings\":{\"name\":\"Beta\","
		"\"model.provider\":\"claude-code\","
		"\"model.account\":\"work\"}}";
	g_autoptr(GPtrArray) hold = g_ptr_array_new_with_free_func(
		page_form_free);
	g_autoptr(JsonNode) none = NULL;
	g_autofree gchar *plain = g_strdup_printf(agent, "");
	g_autofree gchar *faced = g_strdup_printf(agent, "cat");
	g_autofree gchar *said = NULL;
	g_autofree gchar *stale = NULL;
	PageForm *form;

	fixture_setup(&fixture);
	an_awkward_fleet(fixture.daemon);
	says(fixture.daemon, "agent.show", plain);
	says(fixture.daemon, "agent.set", "{}");

	form = form_at(&fixture, "/a/beta/agent", "/a/beta/set",
	               "k:model.account");
	g_ptr_array_add(hold, form);
	g_assert_cmpstr(form_value(form, "k:model.account"), ==, "work");
	form_type(form, "k:model.account", "");
	said = submit(&fixture, form);
	g_assert_null(strstr(said, "Nothing changed."));
	g_assert_nonnull(strstr(said, "Saved 1 setting."));

	/* the face picker keeps a face somebody else picked meanwhile */
	form = form_at(&fixture, "/a/beta/agent", "/a/beta/face", NULL);
	g_ptr_array_add(hold, form);
	fixture_teardown(&fixture);

	memset(&fixture, 0, sizeof fixture);
	fixture_setup(&fixture);
	an_awkward_fleet(fixture.daemon);
	says(fixture.daemon, "agent.show", faced);
	form_type(form, "face", "robot");
	stale = submit(&fixture, form);
	none = asked(fixture.daemon, "agent.set");
	g_assert_null(none);
	g_assert_nonnull(strstr(stale, "changed somewhere else"));

	fixture_teardown(&fixture);
}

/*
 * Removing a connector gives its credential up first, as the other clients
 * do, and Revoke reports what the daemon said rather than its own hope.
 */
static void
test_a_connector_gives_its_token_up(void)
{
	Fixture fixture = { 0 };
	g_autoptr(JsonNode) revoked = NULL;
	g_autoptr(JsonNode) removed = NULL;
	g_autofree gchar *said = NULL;
	g_autofree gchar *gone = NULL;

	fixture_setup(&fixture);
	an_awkward_fleet(fixture.daemon);
	says(fixture.daemon, "connector.revoke",
	     "{\"forgotten\":true,\"told_provider\":false,"
	     "\"note\":\"the provider has no revocation endpoint\"}");
	says(fixture.daemon, "integration.remove", "{}");

	said = post(&fixture, "/settings/connectors/forge/revoke", "");
	g_assert_null(strstr(said, "Revoked."));
	g_assert_nonnull(strstr(said, "no revocation endpoint"));

	/* asked() keeps the last one: a fresh fake tells the two apart */
	fixture_teardown(&fixture);
	memset(&fixture, 0, sizeof fixture);
	fixture_setup(&fixture);
	an_awkward_fleet(fixture.daemon);
	says(fixture.daemon, "connector.revoke",
	     "{\"forgotten\":true,\"told_provider\":true}");
	says(fixture.daemon, "integration.remove", "{}");

	gone = post(&fixture, "/settings/connectors/forge/remove", "");
	revoked = asked(fixture.daemon, "connector.revoke");
	removed = asked(fixture.daemon, "integration.remove");
	g_assert_nonnull(revoked);
	g_assert_nonnull(removed);
	g_assert_nonnull(strstr(gone, "the provider was told"));

	fixture_teardown(&fixture);
}

/* A check names the agent it is asked as, and its answers are drawn. */
static void
test_a_health_check_is_asked_and_told(void)
{
	Fixture fixture = { 0 };
	g_autoptr(JsonNode) sent = NULL;
	g_autofree gchar *said = NULL;
	g_autofree gchar *nobody = NULL;
	JsonObject *root;

	fixture_setup(&fixture);
	an_awkward_fleet(fixture.daemon);
	says(fixture.daemon, "integration.health",
	     "{\"checks\":[{\"id\":\"tools\",\"ok\":false,"
	     "\"error\":\"npx is not installed\"}]}");

	said = post(&fixture, "/settings/integrations/tools/health", "");
	root = asked_object(fixture.daemon, "integration.health", &sent);
	g_assert_cmpstr(json_object_get_string_member(root, "agent"), ==,
	                "beta");
	g_assert_nonnull(strstr(said, "npx is not installed"));
	g_assert_null(strstr(said, "Healthy."));

	nobody = post(&fixture, "/settings/integrations/quiet/health", "");
	g_assert_nonnull(strstr(nobody, "No agent has this yet"));

	fixture_teardown(&fixture);
}

/* The rules written since this last asked, or NULL.  Asking empties it. */
static JsonNode *
rules_sent(FakeDaemon *daemon)
{
	JsonNode *found = NULL;
	guint i;

	g_mutex_lock(&daemon->lock);
	for (i = 0; i < daemon->bodies->len; i++) {
		const gchar *body = g_ptr_array_index(daemon->bodies, i);

		/* a read of them has no payload */
		if (g_str_has_prefix(body, "federation.rules {\"rules\"")) {
			g_clear_pointer(&found, json_node_unref);
			found = json_from_string(
				body + strlen("federation.rules "), NULL);
		}
	}
	g_ptr_array_set_size(daemon->bodies, 0);
	g_mutex_unlock(&daemon->lock);

	return found;
}

/*
 * Remove takes out the rule its row shows.  It named the rule by its place
 * in the list, so a rule put in front of it meanwhile was removed instead.
 */
static void
test_a_rule_is_removed_by_its_text(void)
{
	Fixture fixture = { 0 };
	PageForm *form;
	g_autoptr(GPtrArray) hold = g_ptr_array_new_with_free_func(
		page_form_free);
	g_autoptr(JsonNode) sent = NULL;
	g_autoptr(JsonNode) none = NULL;
	g_autofree gchar *said = NULL;
	g_autofree gchar *gone = NULL;
	g_autofree gchar *blind = NULL;
	JsonArray *rules;

	fixture_setup(&fixture);
	says(fixture.daemon, "federation.status",
	     "{\"enabled\":true,\"fleets\":[]}");
	says(fixture.daemon, "federation.rules",
	     "{\"rules\":[\"tag:a: reach=listed\",\"tag:b: reach=all\"]}");

	form = form_at(&fixture, "/settings/federation",
	               "/settings/federation-rules/remove", "rule");
	g_ptr_array_add(hold, form);

	/* somebody puts another in front of it, and then it is pressed */
	says(fixture.daemon, "federation.rules",
	     "{\"rules\":[\"*: reach=none\",\"tag:a: reach=listed\","
	     "\"tag:b: reach=all\"]}");
	said = submit(&fixture, form);
	g_assert_nonnull(strstr(said, "Saved."));
	sent = rules_sent(fixture.daemon);
	g_assert_nonnull(sent);
	rules = json_object_get_array_member(json_node_get_object(sent),
	                                     "rules");
	g_assert_cmpuint(json_array_get_length(rules), ==, 2);
	g_assert_cmpstr(json_array_get_string_element(rules, 0), ==,
	                "*: reach=none");
	g_assert_cmpstr(json_array_get_string_element(rules, 1), ==,
	                "tag:b: reach=all");

	/* of two that read alike, the one whose button it was */
	{
		g_autofree gchar *drawn = NULL;
		g_autofree gchar *second = NULL;
		g_autoptr(JsonNode) kept = NULL;

		says(fixture.daemon, "federation.rules",
		     "{\"rules\":[\"tag:a: reach=listed\",\"tag:b: reach=all\","
		     "\"tag:a: reach=listed\"]}");
		drawn = get(&fixture, "/settings/federation");
		g_assert_nonnull(strstr(drawn, "name=\"occurrence\""));
		second = post(&fixture, "/settings/federation-rules/remove",
		              "rule=tag%3Aa%3A+reach%3Dlisted&occurrence=1");
		g_assert_nonnull(strstr(second, "Saved."));
		kept = rules_sent(fixture.daemon);
		g_assert_nonnull(kept);
		rules = json_object_get_array_member(
			json_node_get_object(kept), "rules");
		g_assert_cmpuint(json_array_get_length(rules), ==, 2);
		g_assert_cmpstr(json_array_get_string_element(rules, 0), ==,
		                "tag:a: reach=listed");
	}

	/* gone already: said, and nothing written */
	says(fixture.daemon, "federation.rules",
	     "{\"rules\":[\"tag:b: reach=all\"]}");
	gone = submit(&fixture, form);
	none = rules_sent(fixture.daemon);
	g_assert_null(none);
	g_assert_nonnull(strstr(gone, "changed or removed somewhere else"));

	/* a list that could not be read is not one to add to */
	refuses(fixture.daemon, "federation.rules", "busy");
	blind = post(&fixture, "/settings/federation-rules/add",
	             "rule=tag%3Ac%3A+reach%3Dall");
	none = rules_sent(fixture.daemon);
	g_assert_null(none);
	g_assert_nonnull(strstr(blind, "could not be read"));

	fixture_teardown(&fixture);
}

/*
 * A call held in another client is on whatever page is read, leads to the
 * session its words are written in, and can be hung up; a refusal is said
 * in the same place.
 */
static void
test_a_call_on_any_page(void)
{
	Fixture fixture = { 0 };
	g_autofree gchar *page = NULL;
	g_autofree gchar *refused = NULL;
	g_autofree gchar *none = NULL;
	g_autofree gchar *older = NULL;

	fixture_setup(&fixture);
	says(fixture.daemon, "call.status",
	     "{\"enabled\":true,\"calls\":[{\"call\":\"c1\","
	     "\"agent\":\"beta\",\"room\":\"session:beta:call-9\","
	     "\"sid\":\"call-9\",\"state\":\"live\",\"muted\":true,"
	     "\"started_at\":0},{\"call\":\"c2\",\"agent\":\"zebu\","
	     "\"state\":\"ended\"}]}");
	page = get(&fixture, "/a/beta/chat");
	g_assert_nonnull(strstr(page, "hx-trigger=\"load, sse:call\""));
	g_clear_pointer(&page, g_free);
	page = get(&fixture, "/calls");
	g_assert_null(strstr(page, "load"));
	g_assert_nonnull(strstr(page, "On a call with beta (muted)"));
	g_assert_nonnull(strstr(page,
		"/a/beta/chat?session=session%3Abeta%3Acall-9"));
	g_assert_nonnull(strstr(page, "sse:call"));
	g_assert_null(strstr(page, "zebu"));

	refuses(fixture.daemon, "call.hangup", "that call is not yours");
	refused = post(&fixture, "/calls/hangup", "call=c1");
	g_assert_nonnull(strstr(refused, "that call is not yours"));
	g_assert_nonnull(strstr(refused, "On a call with beta"));
	{
		g_autoptr(JsonNode) sent = asked(fixture.daemon, "call.hangup");

		g_assert_cmpstr(json_object_get_string_member(
			json_node_get_object(sent), "call"), ==, "c1");
	}

	says(fixture.daemon, "call.status", "{\"enabled\":true,\"calls\":[]}");
	none = get(&fixture, "/calls");
	g_assert_nonnull(strstr(none, "id=\"calls\""));
	g_assert_null(strstr(none, "call-line"));

	/* A daemon that knows of no calls is one with none, and no error. */
	refuses(fixture.daemon, "call.status", "unknown request");
	older = get(&fixture, "/calls");
	g_assert_null(strstr(older, "unknown request"));

	fixture_teardown(&fixture);
}

/*
 * An agent that is calling is on any page too, with its reason and who can
 * answer; this client can turn it down.
 */
static void
test_a_ring_on_any_page(void)
{
	Fixture fixture = { 0 };
	g_autofree gchar *page = NULL;
	g_autofree gchar *late = NULL;

	fixture_setup(&fixture);
	says(fixture.daemon, "call.status",
	     "{\"enabled\":true,\"calls\":[],\"ringing\":[{\"ring\":\"r1\","
	     "\"agent\":\"beta\",\"state\":\"ringing\","
	     "\"reason\":\"<b>the shed</b> burns\"}]}");
	page = get(&fixture, "/calls");
	g_assert_nonnull(strstr(page, "beta is calling you: "
	                              "&lt;b&gt;the shed&lt;/b&gt; burns"));
	g_assert_nonnull(strstr(page, "clawtilla call answer"));
	g_assert_nonnull(strstr(page, "action=\"/calls/decline\""));

	refuses(fixture.daemon, "call.decline",
	        "that call is not ringing any more");
	late = post(&fixture, "/calls/decline", "ring=r1");
	g_assert_nonnull(strstr(late, "that call is not ringing any more"));
	{
		g_autoptr(JsonNode) sent = asked(fixture.daemon, "call.decline");

		g_assert_cmpstr(json_object_get_string_member(
			json_node_get_object(sent), "ring"), ==, "r1");
	}
	fixture_teardown(&fixture);
}

int
main(int argc, char *argv[])
{
	g_test_init(&argc, &argv, G_TEST_OPTION_ISOLATE_DIRS, NULL);

	g_test_add_func("/web-pages/calls/ringing", test_a_ring_on_any_page);

	g_test_add_func("/web-pages/gate/names", test_the_names_that_are_ours);
	g_test_add_func("/web-pages/gate/foreign-name",
	                test_a_foreign_name_reaches_nothing);
	g_test_add_func("/web-pages/gate/cross-site",
	                test_a_cross_site_post_is_refused);
	g_test_add_func("/web-pages/gate/unnamed-origin",
	                test_an_unnamed_origin_writes_nothing);
	g_test_add_func("/web-pages/gate/referrer-policy",
	                test_our_pages_say_whose_they_are);
	g_test_add_func("/web-pages/gate/sign-in-is-a-write",
	                test_a_link_starts_no_sign_in);
	g_test_add_func("/web-pages/integration/list",
	                test_an_unchanged_list_is_saved_as_it_was);
	g_test_add_func("/web-pages/said/refused-action",
	                test_a_refused_action_says_why);
	g_test_add_func("/web-pages/new-routine-shows-its-time",
	                test_a_new_routine_shows_its_time);
	g_test_add_func("/web-pages/a-task-says-what-it-waits-for",
	                test_a_task_says_what_it_waits_for);
	g_test_add_func("/web-pages/said/routine-in-part",
	                test_a_routine_saved_in_part_says_so);
	g_test_add_func("/web-pages/said/sidebar",
	                test_the_sidebar_says_why_it_is_empty);
	g_test_add_func("/web-pages/gate/not-framed",
	                test_no_page_can_be_framed);
	g_test_add_func("/web-pages/integration/empty-number",
	                test_an_empty_number_is_not_zero);
	g_test_add_func("/web-pages/integration/refusal-is-said",
	                test_a_refused_save_says_so);
	g_test_add_func("/web-pages/browser/forms",
	                test_the_browser_forms_are_read);
	g_test_add_func("/web-pages/design/discard",
	                test_discard_is_a_form_of_its_own);
	g_test_add_func("/web-pages/sidebar/selection",
	                test_the_sidebar_keeps_its_selection);
	g_test_add_func("/web-pages/room/selection", test_a_room_stays_selected);
	g_test_add_func("/web-pages/export/dates", test_an_export_keeps_the_dates);
	g_test_add_func("/web-pages/export/every-page",
	                test_an_export_holds_every_page);
	g_test_add_func("/web-pages/integration/every-secret",
	                test_every_secret_is_sent);
	g_test_add_func("/web-pages/chat/held", test_a_held_message_is_said_to_be);
	g_test_add_func("/web-pages/chat/delete-session",
	                test_deleting_a_session_takes_two_presses);
	g_test_add_func("/web-pages/chat/viewing",
	                test_only_the_conversation_shown_is_read);
	g_test_add_func("/web-pages/chat/peer-steps",
	                test_a_peers_steps_stay_a_peers);
	g_test_add_func("/web-pages/attachment/type",
	                test_a_picture_has_its_own_type);
	g_test_add_func("/web-pages/form/line-ends",
	                test_a_saved_file_keeps_its_line_ends);
	g_test_add_func("/web-pages/decisions/option",
	                test_an_option_is_not_answered_with_nothing);
	g_test_add_func("/web-pages/decisions/masked",
	                test_what_is_masked_is_shown_on_a_press);
	g_test_add_func("/web-pages/settled-decisions-have-an-older-page",
	                test_settled_decisions_have_an_older_page);
	g_test_add_func("/web-pages/connection/one-name",
	                test_a_profile_name_is_used_once);
	g_test_add_func("/web-pages/connection/unreadable-file",
	                test_an_unreadable_profile_file_is_kept);
	g_test_add_func("/web-pages/reactions/refused",
	                test_a_refused_reaction_is_not_a_good_answer);
	g_test_add_func("/web-pages/wait/daemon",
	                test_a_long_wait_holds_no_other_page);
	g_test_add_func("/web-pages/wait/check",
	                test_a_check_holds_no_other_page);
	g_test_add_func("/web-pages/federation/rule-removed-by-its-text",
	                test_a_rule_is_removed_by_its_text);
	g_test_add_func("/web-pages/forms/untouched",
	                test_an_untouched_form_changes_nothing);
	g_test_add_func("/web-pages/forms/one-edit",
	                test_an_edit_sends_only_itself);
	g_test_add_func("/web-pages/forms/builder",
	                test_the_builder_changes_one_leaf);
	g_test_add_func("/web-pages/forms/refused",
	                test_a_refused_save_keeps_the_text);
	g_test_add_func("/web-pages/forms/stale",
	                test_a_stale_form_undoes_nothing);
	g_test_add_func("/web-pages/forms/group",
	                test_a_setting_of_several_boxes);
	g_test_add_func("/web-pages/forms/credential",
	                test_a_refusal_returns_no_credential);
	g_test_add_func("/web-pages/forms/account",
	                test_an_account_taken_off_is_said);
	g_test_add_func("/web-pages/connectors/token",
	                test_a_connector_gives_its_token_up);
	g_test_add_func("/web-pages/integrations/health",
	                test_a_health_check_is_asked_and_told);
	g_test_add_func("/web-pages/calls", test_a_call_on_any_page);
	g_test_add_func("/web-pages/connection/switched",
	                test_a_switched_daemon_is_watched);

	return g_test_run();
}
