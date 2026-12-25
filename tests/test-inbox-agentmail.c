/*
 * test-inbox-agentmail.c - Inboxes end to end, against a fake AgentMail
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * A SoupServer speaking AgentMail's REST shapes and its push stream,
 * listening on a unix socket -- `make test` may open no network socket,
 * and the session reaches it through `remote-connectable`, so the URL's
 * host is never resolved.  Through it, the whole path a real inbox
 * takes: the daemon builds the account from the config; the tools are
 * offered to the agent that has one and nobody else; listing, reading
 * (which marks read), marking, sending and replying reach the service in
 * its own spellings with the inbox key and nothing more; and the wake
 * service delivers a delayed wake into the inbox's room for unread mail,
 * not for mail read first, at once for a priority sender with wake off,
 * once an hour past the cap, and -- when the service will not say --
 * with the read state called unconfirmed rather than assumed.
 */

#include <clawtilla.h>
#include "core/clawt-daemon-private.h"

#include <gio/gunixsocketaddress.h>
#include <glib/gstdio.h>
#include <string.h>

#include "clawt-test-util.h"

#define INBOX   "scout@agentmail.test"
#define KEY     "am_test_inbox_key"

/* ── The fake service ────────────────────────────────────────────── */

typedef struct {
	SoupServer              *server;
	gchar                   *dir;
	gchar                   *path;
	GSocketAddress          *address;
	JsonArray               *messages;     /* newest first */
	GPtrArray               *patches;      /* gchar *: "id body" */
	GPtrArray               *sent;         /* gchar *: "path body" */
	guint                    unauthorised;
	guint                    gets;
	gboolean                 fail_gets;    /* 500 for a message GET */
	SoupWebsocketConnection *socket;
	gchar                   *subscription;
} Fake;

static Fake fake;

static gchar *
iso_now(
	gint64 offset_seconds
){
	return clawt_inbox_time_to_iso8601(g_get_real_time() +
	                                   offset_seconds * G_USEC_PER_SEC);
}

/* A message the fake holds, unread, newest first. */
static void
fake_add(
	const gchar *id,
	const gchar *from,
	const gchar *subject,
	const gchar *text
){
	JsonObject *message = json_object_new();
	JsonArray *labels = json_array_new();
	g_autofree gchar *when = iso_now(0);

	json_object_set_string_member(message, "message_id", id);
	json_object_set_string_member(message, "thread_id", "thread-1");
	json_object_set_string_member(message, "from", from);
	json_object_set_string_member(message, "subject", subject);
	json_object_set_string_member(message, "preview", subject);
	json_object_set_string_member(message, "text", text);
	json_object_set_string_member(message, "timestamp", when);
	json_array_add_string_element(labels, "received");
	json_array_add_string_element(labels, "unread");
	json_object_set_array_member(message, "labels", labels);

	/* newest first: a fresh array with this one at the front */
	{
		JsonArray *now = json_array_new();
		guint i;

		json_array_add_object_element(now, message);
		for (i = 0; i < json_array_get_length(fake.messages); i++)
			json_array_add_element(now, json_node_copy(
				json_array_get_element(fake.messages, i)));
		json_array_unref(fake.messages);
		fake.messages = now;
	}
}

/* Dates the message just added; both are taken, @created may be NULL. */
static void
fake_date(
	gchar *timestamp,
	gchar *created
){
	JsonObject *message = json_array_get_object_element(fake.messages, 0);

	json_object_set_string_member(message, "timestamp", timestamp);
	if (created != NULL)
		json_object_set_string_member(message, "created_at", created);
	g_free(timestamp);
	g_free(created);
}

static JsonObject *
fake_find(
	const gchar *id
){
	guint i;

	for (i = 0; i < json_array_get_length(fake.messages); i++) {
		JsonObject *message = json_array_get_object_element(fake.messages, i);

		if (g_strcmp0(json_object_get_string_member(message, "message_id"),
		              id) == 0)
			return message;
	}
	return NULL;
}

static void
reply_json(
	SoupServerMessage *message,
	guint              status,
	JsonNode          *root
){
	g_autofree gchar *text = json_to_string(root, FALSE);

	soup_server_message_set_status(message, status, NULL);
	soup_server_message_set_response(message, "application/json",
	                                 SOUP_MEMORY_COPY, text, strlen(text));
}

static void
reply_object(
	SoupServerMessage *message,
	guint              status,
	JsonObject        *object
){
	g_autoptr(JsonNode) root = json_node_new(JSON_NODE_OBJECT);

	/* take, not set: the caller hands its reference over */
	json_node_take_object(root, object);
	reply_json(message, status, root);
}

static gchar *
request_body(
	SoupServerMessage *message
){
	SoupMessageBody *body = soup_server_message_get_request_body(message);
	g_autoptr(GBytes) bytes = soup_message_body_flatten(body);
	gsize length = 0;
	const gchar *data = g_bytes_get_data(bytes, &length);

	return g_strndup(data != NULL ? data : "", length);
}

static void
handle_rest(
	SoupServer        *server,
	SoupServerMessage *message,
	const char        *path,
	GHashTable        *query,
	gpointer           data
){
	const gchar *method = soup_server_message_get_method(message);
	const gchar *auth = soup_message_headers_get_one(
		soup_server_message_get_request_headers(message), "Authorization");
	/* the address in the path, escaped or not: libsoup may hand either */
	static const gchar *const prefixes[] = {
		"/v0/inboxes/scout%40agentmail.test", "/v0/inboxes/" INBOX, NULL
	};
	const gchar *rest = NULL;
	guint p;

	(void)server;
	(void)data;

	/* the inbox key, and nothing else, opens it */
	if (g_strcmp0(auth, "Bearer " KEY) != 0) {
		JsonObject *problem = json_object_new();

		fake.unauthorised++;
		json_object_set_string_member(problem, "message", "bad key");
		reply_object(message, 401, problem);
		return;
	}

	for (p = 0; prefixes[p] != NULL && rest == NULL; p++) {
		if (g_str_has_prefix(path, prefixes[p]))
			rest = path + strlen(prefixes[p]);
	}
	if (rest == NULL) {
		soup_server_message_set_status(message, 404, NULL);
		return;
	}

	if (g_strcmp0(rest, "/messages") == 0 && g_strcmp0(method, "GET") == 0) {
		JsonObject *listing = json_object_new();
		JsonArray *page = json_array_new();
		const gchar *limit_text = query != NULL
			? g_hash_table_lookup(query, "limit") : NULL;
		const gchar *token = query != NULL
			? g_hash_table_lookup(query, "page_token") : NULL;
		guint total = json_array_get_length(fake.messages);
		guint offset = token != NULL ? (guint)g_ascii_strtoull(token, NULL, 10)
		                             : 0;
		guint limit = limit_text != NULL
			? (guint)g_ascii_strtoull(limit_text, NULL, 10) : total;
		guint i;

		/* newest first, a page at a time, as the service pages */
		for (i = offset; i < total && i < offset + limit; i++)
			json_array_add_element(page, json_node_copy(
				json_array_get_element(fake.messages, i)));
		json_object_set_array_member(listing, "messages", page);
		if (offset + limit < total) {
			g_autofree gchar *next = g_strdup_printf("%u", offset + limit);

			json_object_set_string_member(listing, "next_page_token", next);
		}
		reply_object(message, 200, listing);
		return;
	}

	if (g_strcmp0(rest, "/messages/send") == 0 && g_strcmp0(method, "POST") == 0) {
		JsonObject *answer = json_object_new();
		g_autofree gchar *body = request_body(message);

		g_ptr_array_add(fake.sent, g_strdup_printf("send %s", body));
		json_object_set_string_member(answer, "message_id", "sent-1");
		reply_object(message, 200, answer);
		return;
	}

	if (g_str_has_prefix(rest, "/messages/")) {
		g_autofree gchar *id = g_strdup(rest + strlen("/messages/"));
		gchar *slash = strchr(id, '/');
		JsonObject *found;

		if (slash != NULL) {
			JsonObject *answer = json_object_new();
			g_autofree gchar *body = request_body(message);

			*slash = '\0';
			g_ptr_array_add(fake.sent, g_strdup_printf("%s %s %s", slash + 1,
			                                           id, body));
			json_object_set_string_member(answer, "message_id", "reply-1");
			reply_object(message, 200, answer);
			return;
		}

		found = fake_find(id);
		if (found == NULL) {
			soup_server_message_set_status(message, 404, NULL);
			return;
		}

		if (g_strcmp0(method, "GET") == 0) {
			fake.gets++;
			if (fake.fail_gets) {
				soup_server_message_set_status(message, 500, NULL);
				return;
			}
			reply_object(message, 200, json_object_ref(found));
			return;
		}

		if (g_strcmp0(method, "PATCH") == 0) {
			g_autofree gchar *body = request_body(message);
			JsonArray *labels = json_array_new();

			g_ptr_array_add(fake.patches, g_strdup_printf("%s %s", id, body));
			/* the label pair the request named */
			json_array_add_string_element(labels, "received");
			json_array_add_string_element(labels,
				strstr(body, "\"add_labels\":[\"read\"]") != NULL
				? "read" : "unread");
			json_object_set_array_member(found, "labels", labels);
			reply_object(message, 200, json_object_new());
			return;
		}
	}

	soup_server_message_set_status(message, 404, NULL);
}

static void
on_frame(
	SoupWebsocketConnection *connection,
	gint                     type,
	GBytes                  *bytes,
	gpointer                 data
){
	gsize length = 0;
	const gchar *text = g_bytes_get_data(bytes, &length);

	(void)connection;
	(void)type;
	(void)data;
	g_free(fake.subscription);
	fake.subscription = g_strndup(text, length);
}

static void
handle_socket(
	SoupServer              *server,
	SoupServerMessage       *message,
	const char              *path,
	SoupWebsocketConnection *connection,
	gpointer                 data
){
	(void)server;
	(void)message;
	(void)path;
	(void)data;

	g_set_object(&fake.socket, connection);
	g_signal_connect(connection, "message", G_CALLBACK(on_frame), NULL);
}

static void
fake_start(
	void
){
	g_autoptr(GError) error = NULL;

	fake.dir = g_dir_make_tmp("clawt-agentmail-XXXXXX", NULL);
	fake.path = g_build_filename(fake.dir, "agentmail.sock", NULL);
	fake.address = g_unix_socket_address_new(fake.path);
	fake.messages = json_array_new();
	fake.patches = g_ptr_array_new_with_free_func(g_free);
	fake.sent = g_ptr_array_new_with_free_func(g_free);
	fake.server = soup_server_new(NULL, NULL);
	soup_server_add_websocket_handler(fake.server, "/", NULL, NULL,
	                                  handle_socket, NULL, NULL);
	soup_server_add_handler(fake.server, "/v0", handle_rest, NULL, NULL);
	g_assert_true(soup_server_listen(fake.server, fake.address, 0, &error));
	g_assert_no_error(error);
}

static void
fake_stop(
	void
){
	g_clear_object(&fake.socket);
	soup_server_disconnect(fake.server);
	g_clear_object(&fake.server);
	g_clear_object(&fake.address);
	g_clear_pointer(&fake.messages, json_array_unref);
	g_clear_pointer(&fake.patches, g_ptr_array_unref);
	g_clear_pointer(&fake.sent, g_ptr_array_unref);
	g_clear_pointer(&fake.subscription, g_free);
	clawt_test_remove_tree(fake.dir);
	g_clear_pointer(&fake.dir, g_free);
	g_clear_pointer(&fake.path, g_free);
	fake.unauthorised = 0;
	fake.gets = 0;
	fake.fail_gets = FALSE;
}

static SoupSession *
fake_session(
	ClawtDaemon *daemon
){
	(void)daemon;
	return soup_session_new_with_options("remote-connectable", fake.address,
	                                     NULL);
}

/* ── A daemon with an inbox ──────────────────────────────────────── */

typedef struct {
	gchar        *dir;
	GMainContext *context;
	ClawtDaemon  *daemon;
} Fixture;

/* The token line; a test may name another credential. */
static const gchar *token_yaml =
	"    token: {env: CLAWT_TEST_AGENTMAIL_KEY}\n";

static gchar *
config_text(
	const gchar *dir,
	const gchar *wake_yaml
){
	return g_strdup_printf(
		"daemon:\n  tailscale: false\n  state_dir: \"%s/state\"\n"
		"  socket: \"%s/d.sock\"\n  automation_dir: \"%s/pods\"\n"
		"secrets:\n  dir: \"%s/secrets\"\n"
		"skills:\n  dir: \"%s/skills\"\n"
		"defaults:\n  workspace_root: \"%s/agents\"\n"
		"  exchange_dir: \"%s/exchange\"\n"
		"integrations:\n"
		"  - name: mail\n    type: agentmail\n    scope: selected\n"
		"    agents: [alpha]\n    address: \"" INBOX "\"\n"
		"%s"
		"    url: \"http://127.0.0.1:1\"\n%s"
		"agents:\n"
		"  - id: alpha\n    computer:\n      type: none\n"
		"    runtime:\n      autostart: false\n"
		"  - id: beta\n    computer:\n      type: none\n"
		"    runtime:\n      autostart: false\n",
		dir, dir, dir, dir, dir, dir, dir, token_yaml, wake_yaml);
}

static void
setup(
	Fixture     *fixture,
	const gchar *wake_yaml
){
	g_autoptr(GError) error = NULL;
	g_autofree gchar *path = NULL;
	g_autofree gchar *yaml = NULL;

	fixture->dir = g_dir_make_tmp("clawt-inbox-daemon-XXXXXX", NULL);
	path = g_build_filename(fixture->dir, "config.yaml", NULL);
	yaml = config_text(fixture->dir, wake_yaml);
	g_assert_true(g_file_set_contents(path, yaml, -1, &error));

	fixture->context = g_main_context_new();
	g_main_context_push_thread_default(fixture->context);
	fake_start();

	fixture->daemon = clawt_daemon_new(path, fixture->context);
	/* the seam, before start: the account is built at start */
	fixture->daemon->inbox_session_factory = fake_session;
	g_assert_true(clawt_daemon_start(fixture->daemon, NULL));
}

static void
teardown(
	Fixture *fixture
){
	clawt_daemon_stop(fixture->daemon);
	clawt_test_daemon_stopped();
	g_clear_object(&fixture->daemon);
	while (g_main_context_iteration(fixture->context, FALSE))
		;
	fake_stop();
	g_main_context_pop_thread_default(fixture->context);
	g_clear_pointer(&fixture->context, g_main_context_unref);
	clawt_test_remove_tree(fixture->dir);
	g_free(fixture->dir);
}

static JsonNode *
tools_call(
	const gchar *tool,
	const gchar *arguments
){
	g_autofree gchar *json = g_strdup_printf(
		"{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"tools/call\","
		"\"params\":{\"name\":\"%s\",\"arguments\":%s}}", tool, arguments);

	return json_from_string(json, NULL);
}

typedef struct {
	JsonNode *response;
	gboolean  done;
} Waiter;

static void
on_called(
	GObject      *source,
	GAsyncResult *result,
	gpointer      data
){
	Waiter *waiter = data;

	waiter->response = clawt_mcp_tools_call_finish(CLAWT_MCP_TOOLS(source),
	                                               result);
	waiter->done = TRUE;
}

static gboolean
on_watchdog(
	gpointer data
){
	(void)data;
	g_error("the inbox call did not answer");
	return G_SOURCE_REMOVE;
}

/* A call on the deferred path, waited for with a watchdog; its text. */
static gchar *
call(
	Fixture     *fixture,
	const gchar *tool,
	const gchar *arguments,
	gboolean    *is_error
){
	g_autoptr(JsonNode) request = tools_call(tool, arguments);
	g_autoptr(JsonNode) response = NULL;
	Waiter waiter = { NULL, FALSE };
	GSource *watchdog = g_timeout_source_new_seconds(20);
	JsonObject *result;
	JsonArray *content;
	GString *out = g_string_new(NULL);
	guint i;

	g_source_set_callback(watchdog, on_watchdog, NULL, NULL);
	g_source_attach(watchdog, fixture->context);

	g_assert_true(clawt_mcp_tools_call_defers(fixture->daemon->mcp_tools,
	                                          "alpha", request));
	clawt_mcp_tools_call_async(fixture->daemon->mcp_tools, "alpha", NULL,
	                           request, on_called, &waiter);
	while (!waiter.done)
		g_main_context_iteration(fixture->context, TRUE);
	g_source_destroy(watchdog);
	g_source_unref(watchdog);

	response = waiter.response;
	result = json_object_get_object_member(json_node_get_object(response),
	                                       "result");
	if (is_error != NULL)
		*is_error = json_object_get_boolean_member_with_default(result,
		                                                        "isError",
		                                                        FALSE);
	content = json_object_get_array_member(result, "content");
	for (i = 0; i < json_array_get_length(content); i++)
		g_string_append(out, json_object_get_string_member(
			json_array_get_object_element(content, i), "text"));
	return g_string_free(out, FALSE);
}

/* Runs the inbox service until it is idle. */
static void
settle(
	Fixture *fixture
){
	ClawtInboxService *service = fixture->daemon->inbox_service;
	gint64 deadline = g_get_monotonic_time() + 20 * G_USEC_PER_SEC;

	while (g_get_monotonic_time() < deadline) {
		while (g_main_context_iteration(fixture->context, FALSE))
			;
		if (!clawt_inbox_service_is_busy(service))
			return;
		g_main_context_iteration(fixture->context, TRUE);
	}
	g_assert_false(clawt_inbox_service_is_busy(service));
}

/* One pass: a poll, then the due wakes. */
static void
pass(
	Fixture *fixture
){
	clawt_inbox_service_poll_now(fixture->daemon->inbox_service, "alpha", "mail");
	settle(fixture);
	clawt_inbox_service_tick(fixture->daemon->inbox_service);
	settle(fixture);
}

/* How many wakes the inbox room holds. */
static guint
wakes(
	Fixture *fixture
){
	ClawtRoom *room = clawt_room_manager_get(fixture->daemon->rooms,
	                                         "inbox:alpha:mail");
	g_autoptr(GPtrArray) history = NULL;

	if (room == NULL)
		return 0;
	history = clawt_room_get_history(room, 0);
	return history->len;
}

static gchar *
last_wake(
	Fixture *fixture
){
	ClawtRoom *room = clawt_room_manager_get(fixture->daemon->rooms,
	                                         "inbox:alpha:mail");
	g_autoptr(GPtrArray) history = clawt_room_get_history(room, 0);

	g_assert_cmpuint(history->len, >, 0);
	return g_strdup(clawt_message_get_body(
		g_ptr_array_index(history, history->len - 1)));
}

/* ── The tests ───────────────────────────────────────────────────── */

static void
test_gate(
	void
){
	Fixture fixture = { 0 };

	setup(&fixture, "");
	g_assert_true(clawt_mcp_tools_is_permitted(fixture.daemon->mcp_tools,
	                                           "alpha", "clawtilla_inbox_messages"));
	g_assert_true(clawt_mcp_tools_is_permitted(fixture.daemon->mcp_tools,
	                                           "alpha", "clawtilla_inbox_send"));
	g_assert_false(clawt_mcp_tools_is_permitted(fixture.daemon->mcp_tools,
	                                            "beta", "clawtilla_inbox_list"));
	teardown(&fixture);
}

static void
test_tools(
	void
){
	Fixture fixture = { 0 };
	g_autofree gchar *listing = NULL;
	g_autofree gchar *read = NULL;
	g_autofree gchar *again = NULL;
	g_autofree gchar *sent = NULL;
	g_autofree gchar *replied = NULL;
	g_autofree gchar *refused = NULL;
	g_autofree gchar *inboxes = NULL;
	gboolean is_error = FALSE;

	setup(&fixture, "");
	fake_add("m1", "Signup Bot <noreply@service.test>", "Confirm your email",
	         "Click https://service.test/confirm?code=777 ````````` to finish.");

	listing = call(&fixture, "clawtilla_inbox_messages", "{\"unread\":true}",
	               &is_error);
	g_assert_false(is_error);
	g_assert_nonnull(strstr(listing, "Confirm your email"));
	g_assert_nonnull(strstr(listing, "untrusted-email-list"));

	/* reading marks it read on the service, as the label pair */
	read = call(&fixture, "clawtilla_inbox_read", "{\"id\":\"m1\"}", &is_error);
	g_assert_false(is_error);
	g_assert_nonnull(strstr(read, "code=777"));
	g_assert_cmpuint(clawt_test_count_substrings(read, "`````````"), ==, 2);
	g_assert_cmpuint(fake.patches->len, ==, 1);
	g_assert_nonnull(strstr(g_ptr_array_index(fake.patches, 0),
	                        "\"add_labels\":[\"read\"]"));
	g_assert_nonnull(strstr(g_ptr_array_index(fake.patches, 0),
	                        "\"remove_labels\":[\"unread\"]"));

	/* mark_read false: no second PATCH */
	again = call(&fixture, "clawtilla_inbox_read",
	             "{\"id\":\"m1\",\"mark_read\":false}", &is_error);
	g_assert_false(is_error);
	g_assert_cmpuint(fake.patches->len, ==, 1);

	sent = call(&fixture, "clawtilla_inbox_send",
	            "{\"to\":\"Jane <jane@x.test>, bob@y.test\",\"subject\":\"Hi\","
	            "\"text\":\"Hello\"}", &is_error);
	g_assert_false(is_error);
	g_assert_nonnull(strstr(sent, INBOX));
	g_assert_nonnull(strstr(g_ptr_array_index(fake.sent, 0),
	                        "\"to\":[\"jane@x.test\",\"bob@y.test\"]"));

	replied = call(&fixture, "clawtilla_inbox_reply",
	               "{\"id\":\"m1\",\"text\":\"Done\"}", &is_error);
	g_assert_false(is_error);
	g_assert_true(g_str_has_prefix(g_ptr_array_index(fake.sent, 1), "reply m1 "));

	/* a recipient that is not an address is refused before anything leaves */
	refused = call(&fixture, "clawtilla_inbox_send",
	               "{\"to\":\"nobody\",\"subject\":\"x\",\"text\":\"y\"}", &is_error);
	g_assert_true(is_error);
	g_assert_cmpuint(fake.sent->len, ==, 2);

	inboxes = call(&fixture, "clawtilla_inbox_list", "{}", &is_error);
	g_assert_false(is_error);
	g_assert_nonnull(strstr(inboxes, INBOX));

	/* every request carried the inbox key: nothing was refused */
	g_assert_cmpuint(fake.unauthorised, ==, 0);
	teardown(&fixture);
}

static void
test_delayed_wake(
	void
){
	Fixture fixture = { 0 };
	g_autofree gchar *notice = NULL;
	g_autofree gchar *read = NULL;
	ClawtInboxState state;

	setup(&fixture, "    wake: delayed\n    wake_delay_minutes: 0\n");

	/* the first poll establishes the cursor; the backlog is history */
	fake_add("old", "a@x.test", "Before we started", "old");
	pass(&fixture);
	g_assert_cmpuint(wakes(&fixture), ==, 0);

	/* unread at its deadline: one wake, in the inbox's own room */
	g_usleep(2000);
	fake_add("n1", "Ann <ann@x.test>", "Lunch on Friday?", "Are you free?");
	pass(&fixture);
	g_assert_cmpuint(wakes(&fixture), ==, 1);
	notice = last_wake(&fixture);
	g_assert_nonnull(strstr(notice, "Lunch on Friday?"));
	g_assert_null(strstr(notice, "Are you free?"));    /* never the body */
	g_assert_true(clawt_inbox_store_get_state(fixture.daemon->inbox_store,
	                                          "alpha", "mail", "n1", &state));
	g_assert_cmpint(state, ==, CLAWT_INBOX_STATE_WOKEN);

	/* read with the tool before its deadline: no turn */
	g_usleep(2000);
	fake_add("n2", "Ann <ann@x.test>", "Never mind", "Sorted.");
	clawt_inbox_service_poll_now(fixture.daemon->inbox_service, "alpha", "mail");
	settle(&fixture);
	read = call(&fixture, "clawtilla_inbox_read", "{\"id\":\"n2\"}", NULL);
	clawt_inbox_service_tick(fixture.daemon->inbox_service);
	settle(&fixture);
	g_assert_cmpuint(wakes(&fixture), ==, 1);
	g_assert_true(clawt_inbox_store_get_state(fixture.daemon->inbox_store,
	                                          "alpha", "mail", "n2", &state));
	g_assert_true(state == CLAWT_INBOX_STATE_READ ||
	              state == CLAWT_INBOX_STATE_SUPPRESSED);

	teardown(&fixture);
}

/*
 * An arrival the store refused keeps the cursor where it was (VENTURE
 * #756).  The poll went on past the refusal and moved the cursor
 * anyway, so the message was never polled again: mail lost to one busy
 * moment.  The next poll brings it back and it is recorded then.
 */
/* Counts the refusal's own warning, which is expected. */
static void
count_refusals(
	const gchar    *domain,
	GLogLevelFlags  level,
	const gchar    *message,
	gpointer        user_data
){
	guint *refusals = user_data;

	(void)domain;
	(void)level;

	if (message != NULL && strstr(message, "refused by the test") != NULL)
		(*refusals)++;
}

static void
test_a_refused_arrival_is_polled_again(
	void
){
	Fixture fixture = { 0 };
	ClawtInboxState state;
	GLogLevelFlags fatal;
	guint handler;
	guint refusals = 0;

	setup(&fixture, "    wake: delayed\n    wake_delay_minutes: 60\n");
	pass(&fixture);

	g_usleep(2000);
	fake_add("lost", "Ann <ann@x.test>", "Do not lose me", "...");
	clawt_inbox_store_test_fail_records(fixture.daemon->inbox_store, 1);
	/*
	 * The store's refusal is a warning on purpose.  Swallowed with a
	 * handler rather than g_test_expect_message(), which would make
	 * every other line the daemon logs fatal.
	 */
	fatal = g_log_set_always_fatal(G_LOG_FATAL_MASK);
	handler = g_log_set_handler("Clawtilla", G_LOG_LEVEL_WARNING,
	                            count_refusals, &refusals);
	pass(&fixture);
	g_log_remove_handler("Clawtilla", handler);
	g_log_set_always_fatal(fatal);
	g_assert_cmpuint(refusals, ==, 1);
	g_assert_false(clawt_inbox_store_get_state(fixture.daemon->inbox_store,
	                                           "alpha", "mail", "lost",
	                                           &state));

	pass(&fixture);
	g_assert_true(clawt_inbox_store_get_state(fixture.daemon->inbox_store,
	                                          "alpha", "mail", "lost",
	                                          &state));

	teardown(&fixture);
}

static void
test_priority_with_wake_off(
	void
){
	Fixture fixture = { 0 };

	setup(&fixture, "    wake: \"off\"\n    priority_senders: [\"@boss.test\"]\n");
	pass(&fixture);

	g_usleep(2000);
	fake_add("p1", "Someone <x@y.test>", "Newsletter", "...");
	fake_add("p2", "The Boss <ceo@boss.test>", "Call me", "Now please.");

	/* the poll alone wakes for the priority sender, nothing else */
	clawt_inbox_service_poll_now(fixture.daemon->inbox_service, "alpha", "mail");
	settle(&fixture);
	g_assert_cmpuint(wakes(&fixture), ==, 1);
	{
		g_autofree gchar *notice = last_wake(&fixture);

		g_assert_nonnull(strstr(notice, "Call me"));
		g_assert_null(strstr(notice, "Newsletter"));
	}
	teardown(&fixture);
}

static void
test_hourly_cap_folds(
	void
){
	Fixture fixture = { 0 };
	ClawtInboxState state;

	setup(&fixture, "    wake: immediate\n    max_wakes_per_hour: 1\n");
	pass(&fixture);

	g_usleep(2000);
	fake_add("c1", "a@x.test", "One", "1");
	pass(&fixture);
	g_assert_cmpuint(wakes(&fixture), ==, 1);

	/* the cap is spent: the next waits, scheduled, not lost */
	g_usleep(2000);
	fake_add("c2", "a@x.test", "Two", "2");
	pass(&fixture);
	g_assert_cmpuint(wakes(&fixture), ==, 1);
	g_assert_true(clawt_inbox_store_get_state(fixture.daemon->inbox_store,
	                                          "alpha", "mail", "c2", &state));
	g_assert_cmpint(state, ==, CLAWT_INBOX_STATE_SCHEDULED);
	g_assert_cmpint(clawt_inbox_store_next_wake(fixture.daemon->inbox_store), >,
	                g_get_real_time());
	teardown(&fixture);
}

static void
test_unconfirmed_is_not_read(
	void
){
	Fixture fixture = { 0 };
	g_autofree gchar *notice = NULL;
	gint64 now;

	setup(&fixture, "    wake: delayed\n    wake_delay_minutes: 0\n");
	pass(&fixture);

	g_usleep(2000);
	fake_add("u1", "a@x.test", "Can you hear me", "...");
	clawt_inbox_service_poll_now(fixture.daemon->inbox_service, "alpha", "mail");
	settle(&fixture);

	/* the service stops answering at the deadline, every attempt */
	fake.fail_gets = TRUE;
	now = g_get_real_time();
	while (wakes(&fixture) == 0 && fake.gets < 10) {
		clawt_inbox_service_tick(fixture.daemon->inbox_service);
		settle(&fixture);
		/* bring a retry's later time forward, rather than waiting it out */
		if (wakes(&fixture) == 0)
			clawt_inbox_store_defer(fixture.daemon->inbox_store, "alpha",
			                        "mail", "u1", now, NULL);
	}
	g_assert_cmpuint(wakes(&fixture), ==, 1);
	g_assert_cmpuint(fake.gets, ==, CLAWT_INBOX_CHECK_ATTEMPTS);
	notice = last_wake(&fixture);
	g_assert_nonnull(strstr(notice, "Can you hear me"));
	g_assert_nonnull(strstr(notice, "may have been read"));
	teardown(&fixture);
}

static void
test_push_subscribes(
	void
){
	Fixture fixture = { 0 };
	gint64 deadline = g_get_monotonic_time() + 20 * G_USEC_PER_SEC;

	setup(&fixture, "");

	/* the stream opens at start and subscribes to this inbox alone */
	while (fake.subscription == NULL && g_get_monotonic_time() < deadline)
		g_main_context_iteration(fixture.context, TRUE);
	g_assert_nonnull(fake.subscription);
	g_assert_nonnull(strstr(fake.subscription, "\"type\":\"subscribe\""));
	g_assert_nonnull(strstr(fake.subscription, "\"inbox_ids\":[\"" INBOX "\"]"));
	g_assert_nonnull(strstr(fake.subscription, "message.received"));
	g_assert_true(clawt_inbox_service_is_streaming(fixture.daemon->inbox_service,
	                                               "alpha", "mail"));
	teardown(&fixture);
}

static void
test_ipc_list(
	void
){
	Fixture fixture = { 0 };
	g_autoptr(JsonNode) request = clawt_ipc_request_new("inbox.list", "1");
	g_autoptr(JsonNode) reply = NULL;
	gboolean handled = FALSE;
	JsonObject *payload;
	JsonArray *rows;
	g_autofree gchar *text = NULL;

	setup(&fixture, "    wake: delayed\n");
	reply = clawt_daemon_handle_inbox(fixture.daemon, "inbox.list", request,
	                                  NULL, &handled);
	g_assert_true(handled);
	payload = json_object_get_object_member(json_node_get_object(reply),
	                                        "payload");
	rows = json_object_get_array_member(payload, "inboxes");
	g_assert_cmpuint(json_array_get_length(rows), ==, 1);
	g_assert_cmpstr(json_object_get_string_member(
		json_array_get_object_element(rows, 0), "address"), ==, INBOX);
	g_assert_cmpstr(json_object_get_string_member(
		json_array_get_object_element(rows, 0), "wake"), ==, "delayed");

	/* the reply never carries the key */
	text = json_to_string(reply, FALSE);
	g_assert_null(strstr(text, KEY));
	teardown(&fixture);
}

/* ── A flood larger than one poll reads ──────────────────────────── */

typedef struct {
	gboolean   done;
	GPtrArray *arrivals;
	gchar     *cursor;
	GError    *error;
} PollWait;

static void
on_polled(
	GObject      *source,
	GAsyncResult *result,
	gpointer      data
){
	PollWait *wait = data;

	wait->arrivals = clawt_inbox_backend_poll_finish(
		CLAWT_INBOX_BACKEND(source), result, &wait->cursor, &wait->error);
	wait->done = TRUE;
}

static gboolean
on_poll_watchdog(
	gpointer data
){
	*(gboolean *)data = TRUE;
	return G_SOURCE_REMOVE;
}

static void
poll_once(
	ClawtInboxBackend *backend,
	const gchar       *cursor,
	PollWait          *wait
){
	gboolean fired = FALSE;
	GSource *watchdog = g_timeout_source_new_seconds(20);

	memset(wait, 0, sizeof *wait);
	g_source_set_callback(watchdog, on_poll_watchdog, &fired, NULL);
	g_source_attach(watchdog, NULL);
	clawt_inbox_backend_poll_async(backend, cursor, NULL, on_polled, wait);
	while (!wait->done && !fired)
		g_main_context_iteration(NULL, TRUE);
	g_source_destroy(watchdog);
	g_source_unref(watchdog);
	g_assert_false(fired);
}

/*
 * Three hundred messages since the last poll, and a poll reads five
 * pages of fifty (VENTURE #907 item 1).  The cursor used to jump to the
 * newest seen, so the fifty oldest -- newer than the old cursor, older
 * than page five -- were returned by no poll ever again.  The poll that
 * runs out of pages leaves a cursor to resume from, and the next one
 * pages on to the old cursor and returns the rest.
 */
static void
test_a_flood_is_read_over_two_polls(
	void
){
	g_autoptr(SoupSession) session = NULL;
	g_autoptr(ClawtInboxAgentmail) backend = NULL;
	g_autoptr(GHashTable) seen = g_hash_table_new_full(g_str_hash,
	                                                   g_str_equal,
	                                                   g_free, NULL);
	PollWait wait;
	g_autofree gchar *cursor = NULL;
	guint i;

	fake_start();
	session = fake_session(NULL);
	backend = clawt_inbox_agentmail_new(session, "http://agentmail.test",
	                                    NULL, INBOX, KEY);

	/* all in the past, and in order: a cursor never goes past now */
	fake_add("old", "jane@x.test", "before", "already seen");
	fake_date(iso_now(-400), NULL);
	poll_once(CLAWT_INBOX_BACKEND(backend), NULL, &wait);
	g_assert_no_error(wait.error);
	cursor = g_steal_pointer(&wait.cursor);
	g_clear_pointer(&wait.arrivals, g_ptr_array_unref);

	for (i = 0; i < 300; i++) {
		g_autofree gchar *id = g_strdup_printf("m%03u", i);

		fake_add(id, "jane@x.test", id, "flood");
		fake_date(iso_now(-310 + (gint64)i), NULL);
	}

	for (i = 0; i < 2; i++) {
		guint m;

		poll_once(CLAWT_INBOX_BACKEND(backend), cursor, &wait);
		g_assert_no_error(wait.error);
		for (m = 0; m < wait.arrivals->len; m++)
			g_hash_table_add(seen, g_strdup(clawt_inbox_message_get_id(
				g_ptr_array_index(wait.arrivals, m))));
		g_free(cursor);
		cursor = g_steal_pointer(&wait.cursor);
		g_clear_pointer(&wait.arrivals, g_ptr_array_unref);
	}

	/* every one of the three hundred, and not the one seen before */
	g_assert_cmpuint(g_hash_table_size(seen), ==, 300);
	g_assert_true(g_hash_table_contains(seen, "m000"));
	g_assert_false(g_hash_table_contains(seen, "old"));

	/* and the cursor is an ordinary one again, at the newest */
	g_assert_false(g_str_has_prefix(cursor, "resume"));
	poll_once(CLAWT_INBOX_BACKEND(backend), cursor, &wait);
	g_assert_no_error(wait.error);
	g_assert_cmpuint(wait.arrivals->len, ==, 0);
	g_clear_pointer(&wait.arrivals, g_ptr_array_unref);
	g_clear_pointer(&wait.cursor, g_free);

	g_clear_object(&backend);
	fake_stop();
}

/* Whether @id is one of the arrivals of @wait. */
static gboolean
arrived(
	PollWait    *wait,
	const gchar *id
){
	guint i;

	for (i = 0; i < wait->arrivals->len; i++)
		if (g_strcmp0(clawt_inbox_message_get_id(
		                  g_ptr_array_index(wait->arrivals, i)), id) == 0)
			return TRUE;
	return FALSE;
}

/* Polls on from @cursor, which it replaces. */
static void
poll_on(
	ClawtInboxAgentmail  *backend,
	gchar               **cursor,
	PollWait             *wait
){
	poll_once(CLAWT_INBOX_BACKEND(backend), *cursor, wait);
	g_assert_no_error(wait->error);
	g_free(*cursor);
	*cursor = g_steal_pointer(&wait->cursor);
}

/*
 * A message's date is its sender's to write.  One dated next year moved
 * the cursor there and no mail after it was ever new; one held up on its
 * way, dated before the cursor, was never returned (#1002).
 */
static void
test_a_message_date_does_not_hide_mail(
	void
){
	g_autoptr(SoupSession) session = NULL;
	g_autoptr(ClawtInboxAgentmail) backend = NULL;
	g_autofree gchar *cursor = NULL;
	PollWait wait;

	fake_start();
	session = fake_session(NULL);
	backend = clawt_inbox_agentmail_new(session, "http://agentmail.test",
	                                    NULL, INBOX, KEY);

	fake_add("old", "jane@x.test", "before", "already seen");
	fake_date(iso_now(-400), NULL);
	poll_on(backend, &cursor, &wait);
	g_clear_pointer(&wait.arrivals, g_ptr_array_unref);

	/* dated next year, and the listing says nothing else */
	fake_add("future", "spam@x.test", "win", "dated ahead");
	fake_date(iso_now(365 * 24 * 3600), NULL);
	poll_on(backend, &cursor, &wait);
	g_assert_true(arrived(&wait, "future"));
	g_clear_pointer(&wait.arrivals, g_ptr_array_unref);

	fake_add("after", "jane@x.test", "hello", "the one that was hidden");
	poll_on(backend, &cursor, &wait);
	g_assert_true(arrived(&wait, "after"));
	g_assert_false(arrived(&wait, "old"));
	g_clear_pointer(&wait.arrivals, g_ptr_array_unref);

	/* a cursor an older release left a year ahead starts again from now */
	g_free(cursor);
	cursor = iso_now(365 * 24 * 3600);
	poll_on(backend, &cursor, &wait);
	g_clear_pointer(&wait.arrivals, g_ptr_array_unref);
	g_usleep(2000);
	fake_add("upgraded", "jane@x.test", "hello", "after the upgrade");
	poll_on(backend, &cursor, &wait);
	g_assert_true(arrived(&wait, "upgraded"));
	g_clear_pointer(&wait.arrivals, g_ptr_array_unref);

	/* written an hour ago, and only now here: it stands below the rest */
	json_array_unref(fake.messages);
	fake.messages = json_array_new();
	fake_add("held-up", "jane@x.test", "late", "greylisted");
	fake_date(iso_now(-3600), iso_now(0));
	fake_add("seen", "jane@x.test", "before", "already seen");
	fake_date(iso_now(-300), iso_now(-300));
	poll_on(backend, &cursor, &wait);
	g_assert_true(arrived(&wait, "held-up"));
	g_assert_false(arrived(&wait, "seen"));
	g_clear_pointer(&wait.arrivals, g_ptr_array_unref);

	g_clear_object(&backend);
	fake_stop();
}

/* ── Credentials that take a while, and ones that fail ──────────── */

static gboolean
on_resolve_watchdog(
	gpointer data
){
	*(gboolean *)data = TRUE;
	return G_SOURCE_REMOVE;
}

/* Iterates until no credential is resolving, or ten seconds. */
static void
wait_for_resolutions(
	Fixture *fixture
){
	gboolean fired = FALSE;
	GSource *watchdog = g_timeout_source_new_seconds(10);
	GHashTable *pending;

	g_source_set_callback(watchdog, on_resolve_watchdog, &fired, NULL);
	g_source_attach(watchdog, fixture->context);
	for (;;) {
		pending = g_object_get_data(G_OBJECT(fixture->daemon),
		                            "clawt-inbox-pending");
		if (fired || pending == NULL || g_hash_table_size(pending) == 0)
			break;
		g_main_context_iteration(fixture->context, TRUE);
	}
	g_source_destroy(watchdog);
	g_source_unref(watchdog);
	g_assert_false(fired);
}

/*
 * A `command:` credential is resolved off the daemon's loop (VENTURE
 * #907 item 3): the account is not there when start returns, and is
 * once the command has answered.  Start used to run the command in
 * place, once per account, for up to secrets.command_timeout_seconds.
 */
static void
test_a_command_credential_does_not_hold_the_loop(
	void
){
	Fixture fixture = { 0 };

	token_yaml = "    token: {command: \"printf " KEY "\"}\n";
	setup(&fixture, "");
	token_yaml = "    token: {env: CLAWT_TEST_AGENTMAIL_KEY}\n";

	g_assert_cmpuint(g_hash_table_size(fixture.daemon->inbox_prints), ==, 0);
	wait_for_resolutions(&fixture);
	g_assert_cmpuint(g_hash_table_size(fixture.daemon->inbox_prints), ==, 1);

	teardown(&fixture);
}

/*
 * A working account survives a rebuild whose credential fails (VENTURE
 * #907 item 4).  A reload that changed one setting while the secret
 * command failed once took the running account away until the next
 * reload; it keeps running on its previous settings instead.
 */
static void
test_a_failed_rebuild_keeps_the_running_account(
	void
){
	Fixture fixture = { 0 };
	g_autofree gchar *path = NULL;
	g_autofree gchar *yaml = NULL;
	GLogLevelFlags fatal;

	setup(&fixture, "");
	g_assert_cmpuint(g_hash_table_size(fixture.daemon->inbox_prints), ==, 1);

	token_yaml = "    token: {command: \"false\"}\n";
	path = g_build_filename(fixture.dir, "config.yaml", NULL);
	yaml = config_text(fixture.dir, "    wake: delayed\n");
	token_yaml = "    token: {env: CLAWT_TEST_AGENTMAIL_KEY}\n";
	g_assert_true(g_file_set_contents(path, yaml, -1, NULL));

	/* the failure is warned about; g_test_init() makes warnings fatal */
	fatal = g_log_set_always_fatal(G_LOG_FATAL_MASK);
	g_assert_true(clawt_daemon_reload(fixture.daemon, NULL));
	wait_for_resolutions(&fixture);
	g_log_set_always_fatal(fatal);

	/* still there, on the settings it had */
	g_assert_cmpuint(g_hash_table_size(fixture.daemon->inbox_prints), ==, 1);

	teardown(&fixture);
}

/* The config with @from written as @to, taken up by a reload. */
static void
reload_with(
	Fixture     *fixture,
	const gchar *from,
	const gchar *to
){
	g_autofree gchar *path = g_build_filename(fixture->dir, "config.yaml",
	                                          NULL);
	g_autofree gchar *yaml = config_text(fixture->dir, "");
	g_autoptr(GString) edited = g_string_new(yaml);

	if (from != NULL)
		g_assert_cmpuint(g_string_replace(edited, from, to, 1), ==, 1);
	g_assert_true(g_file_set_contents(path, edited->str, -1, NULL));
	g_assert_true(clawt_daemon_reload(fixture->daemon, NULL));
	wait_for_resolutions(fixture);
}

/*
 * A cursor belongs to the mailbox it came from.  An AgentMail inbox taken
 * out and a Stalwart one put in under the same name handed the new one
 * the old one's timestamp, which its server refused at every poll, so no
 * mail ever arrived.  The same inbox put back carries on where it was.
 */
static void
test_a_cursor_does_not_outlive_its_mailbox(
	void
){
	static const gchar *const others[][2] = {
		{ "type: agentmail", "type: stalwart" },
		{ "address: \"" INBOX "\"", "address: \"other@agentmail.test\"" }
	};
	guint i;

	for (i = 0; i < G_N_ELEMENTS(others); i++) {
		Fixture fixture = { 0 };
		ClawtInboxStore *store;
		g_autoptr(GPtrArray) labels = NULL;
		g_autofree gchar *kept = NULL;
		g_autofree gchar *after = NULL;
		const gchar *label;

		setup(&fixture, "");
		store = fixture.daemon->inbox_store;
		labels = clawt_inbox_service_labels_for(fixture.daemon->inbox_service,
		                                        "alpha");
		g_assert_cmpuint(labels->len, ==, 1);
		label = g_ptr_array_index(labels, 0);
		clawt_inbox_store_set_cursor(store, "alpha", label, "theirs");

		/* out, and the same one back: it is the same mailbox */
		reload_with(&fixture, "agents: [alpha]", "agents: [beta]");
		reload_with(&fixture, NULL, NULL);
		kept = clawt_inbox_store_get_cursor(store, "alpha", label);
		g_assert_cmpstr(kept, ==, "theirs");

		/* out, and another under the same name */
		reload_with(&fixture, "agents: [alpha]", "agents: [beta]");
		reload_with(&fixture, others[i][0], others[i][1]);
		g_assert_nonnull(clawt_inbox_service_get_backend(
			fixture.daemon->inbox_service, "alpha", label));
		after = clawt_inbox_store_get_cursor(store, "alpha", label);
		g_assert_cmpstr(after, ==, NULL);

		teardown(&fixture);
	}
}

/*
 * A running account and its credential, at a reload somebody asked for:
 * the same one leaves the account and its stream alone, a new one is
 * taken up, a locked store changes nothing, and one that was taken away
 * stops the account.  It read mail with the old one until a restart.
 */
static void
test_a_reload_reads_the_credential_again(
	void
){
	enum { SAME, ROTATED, LOCKED, GONE };
	guint program;
	guint what;

	for (program = 0; program < 2; program++) {
		for (what = SAME; what <= GONE; what++) {
			Fixture fixture = { 0 };
			g_autofree gchar *dir = g_dir_make_tmp("clawt-inbox-key-XXXXXX",
			                                       NULL);
			g_autofree gchar *key = g_build_filename(dir, "key", NULL);
			g_autofree gchar *token = program
				? g_strdup_printf("    token: {command: \"cat %s\"}\n", key)
				: g_strdup_printf("    token: {file: \"%s\"}\n", key);
			g_autoptr(ClawtInboxBackend) before = NULL;
			g_autoptr(GPtrArray) labels = NULL;
			g_autofree gchar *label = NULL;
			ClawtInboxBackend *after;
			GLogLevelFlags fatal;

			/* a file that is missing has been taken away, not locked */
			if (!program && what == LOCKED) {
				clawt_test_remove_tree(dir);
				continue;
			}

			g_test_message("%u %u", program, what);
			g_assert_true(g_file_set_contents(key, KEY, -1, NULL));
			token_yaml = token;
			setup(&fixture, "");
			wait_for_resolutions(&fixture);
			labels = clawt_inbox_service_labels_for(
				fixture.daemon->inbox_service, "alpha");
			g_assert_cmpuint(labels->len, ==, 1);
			label = g_strdup(g_ptr_array_index(labels, 0));
			before = g_object_ref(clawt_inbox_service_get_backend(
				fixture.daemon->inbox_service, "alpha", label));

			if (what == ROTATED)
				g_assert_true(g_file_set_contents(key, "another", -1, NULL));
			else if (what == LOCKED || (what == GONE && !program))
				g_assert_cmpint(g_unlink(key), ==, 0);
			else if (what == GONE)
				g_assert_true(g_file_set_contents(key, "\n", -1, NULL));

			fatal = g_log_set_always_fatal(G_LOG_FATAL_MASK);
			g_assert_true(clawt_daemon_reload(fixture.daemon, NULL));
			wait_for_resolutions(&fixture);
			g_log_set_always_fatal(fatal);

			after = clawt_inbox_service_get_backend(
				fixture.daemon->inbox_service, "alpha", label);
			if (what == SAME || what == LOCKED)
				g_assert_true(after == before);
			else if (what == ROTATED)
				g_assert_true(after != NULL && after != before);
			else
				g_assert_null(after);

			token_yaml = "    token: {env: CLAWT_TEST_AGENTMAIL_KEY}\n";
			g_clear_object(&before);
			teardown(&fixture);
			clawt_test_remove_tree(dir);
		}
	}
}

/*
 * A credential that fails the first time is tried again: a password
 * manager still locked at daemon start left the inbox off until somebody
 * reloaded, while an account already running was retried every minute.
 */
static void
test_a_first_failure_is_tried_again(
	void
){
	Fixture fixture = { 0 };
	g_autofree gchar *dir = g_dir_make_tmp("clawt-inbox-key-XXXXXX", NULL);
	g_autofree gchar *unlocked = g_build_filename(dir, "unlocked", NULL);
	g_autofree gchar *token = g_strdup_printf(
		"    token: {command: \"cat %s\"}\n", unlocked);
	GLogLevelFlags fatal;
	GSource *retry;

	token_yaml = token;
	fatal = g_log_set_always_fatal(G_LOG_FATAL_MASK);
	setup(&fixture, "");
	token_yaml = "    token: {env: CLAWT_TEST_AGENTMAIL_KEY}\n";
	wait_for_resolutions(&fixture);
	g_log_set_always_fatal(fatal);
	g_assert_cmpuint(g_hash_table_size(fixture.daemon->inbox_prints), ==, 0);

	/* unlocked now; the minute is not waited for */
	g_assert_true(g_file_set_contents(unlocked, KEY, -1, NULL));
	retry = g_object_get_data(G_OBJECT(fixture.daemon), "clawt-inbox-retry");
	g_assert_nonnull(retry);
	g_source_set_ready_time(retry, 0);
	while (g_object_get_data(G_OBJECT(fixture.daemon),
	                         "clawt-inbox-retry") != NULL)
		g_main_context_iteration(fixture.context, TRUE);
	wait_for_resolutions(&fixture);
	g_assert_cmpuint(g_hash_table_size(fixture.daemon->inbox_prints), ==, 1);

	teardown(&fixture);
	clawt_test_remove_tree(dir);
}

/* Lines in @path: how often the program there has run. */
static guint
runs(
	const gchar *path
){
	g_autofree gchar *text = NULL;
	guint count = 0;
	const gchar *p;

	if (!g_file_get_contents(path, &text, NULL, NULL))
		return 0;
	for (p = text; *p != '\0'; p++)
		count += *p == '\n';
	return count;
}

/* @minutes pass; whatever is due then is done. */
static void
minutes_pass(
	Fixture *fixture,
	guint    minutes
){
	GSource *retry;

	clawt_daemon_inbox_test_age(fixture->daemon,
	                            (gint64)minutes * 60 * G_USEC_PER_SEC);
	retry = g_object_get_data(G_OBJECT(fixture->daemon), "clawt-inbox-retry");
	if (retry != NULL &&
	    g_source_get_ready_time(retry) <= g_get_monotonic_time()) {
		while (g_object_get_data(G_OBJECT(fixture->daemon),
		                         "clawt-inbox-retry") == retry)
			g_main_context_iteration(fixture->context, TRUE);
	}
	wait_for_resolutions(fixture);
}

/*
 * A running account's command that fails after a reload is run again after
 * 1, 2, 5 and then every 15 minutes, not every minute: it may be a prompt.
 * A save meanwhile does not run it, a reload does and starts over, and so
 * does a read that worked.
 */
static void
test_a_failing_command_is_run_less_often(
	void
){
	static const guint steps[] = { 1, 2, 5, 15, 15 };
	Fixture fixture = { 0 };
	g_autofree gchar *dir = g_dir_make_tmp("clawt-inbox-key-XXXXXX", NULL);
	g_autofree gchar *key = g_build_filename(dir, "key", NULL);
	g_autofree gchar *ran = g_build_filename(dir, "ran", NULL);
	g_autofree gchar *script = g_build_filename(dir, "program", NULL);
	g_autofree gchar *text = g_strdup_printf(
		"#!/bin/sh\necho >> '%s'\nexec cat '%s'\n", ran, key);
	g_autofree gchar *token = g_strdup_printf(
		"    token: {command: \"%s\"}\n", script);
	GLogLevelFlags fatal;
	guint before;
	guint i;

	g_assert_true(g_file_set_contents(script, text, -1, NULL));
	g_assert_cmpint(g_chmod(script, 0755), ==, 0);
	g_assert_true(g_file_set_contents(key, KEY, -1, NULL));
	token_yaml = token;
	fatal = g_log_set_always_fatal(G_LOG_FATAL_MASK);
	setup(&fixture, "");
	token_yaml = "    token: {env: CLAWT_TEST_AGENTMAIL_KEY}\n";
	wait_for_resolutions(&fixture);
	g_assert_cmpuint(runs(ran), ==, 1);

	g_assert_cmpint(g_unlink(key), ==, 0);
	g_assert_true(clawt_daemon_reload(fixture.daemon, NULL));
	wait_for_resolutions(&fixture);
	g_assert_cmpuint(runs(ran), ==, 2);

	for (i = 0; i < G_N_ELEMENTS(steps); i++) {
		before = runs(ran);
		if (steps[i] > 1) {
			minutes_pass(&fixture, steps[i] - 1);
			clawt_daemon_inbox_sync(fixture.daemon, FALSE);
			wait_for_resolutions(&fixture);
			g_assert_cmpuint(runs(ran), ==, before);
		}
		minutes_pass(&fixture, 1);
		g_assert_cmpuint(runs(ran), ==, before + 1);
		g_assert_cmpuint(g_hash_table_size(fixture.daemon->inbox_prints), ==,
		                 1);
	}

	/* at once, and from the first step again */
	before = runs(ran);
	g_assert_true(clawt_daemon_reload(fixture.daemon, NULL));
	wait_for_resolutions(&fixture);
	g_assert_cmpuint(runs(ran), ==, before + 1);
	minutes_pass(&fixture, 1);
	g_assert_cmpuint(runs(ran), ==, before + 2);

	/* it answers when it is next asked, and is asked no more */
	g_assert_true(g_file_set_contents(key, KEY, -1, NULL));
	minutes_pass(&fixture, 2);
	g_assert_cmpuint(runs(ran), ==, before + 3);
	minutes_pass(&fixture, 60);
	g_assert_cmpuint(runs(ran), ==, before + 3);

	g_log_set_always_fatal(fatal);
	teardown(&fixture);
	clawt_test_remove_tree(dir);
}

#define MAIL_ROUTINES \
	"    wake: delayed\n    wake_delay_minutes: 60\n" \
	"routines:\n" \
	"  - id: looks\n    agent: alpha\n    instructions: go\n" \
	"    kind: conditional\n    every: 1h\n" \
	"    when:\n      all:\n        - kind: inbox\n          from: ann@x.test\n" \
	"        - kind: mailbox\n          depth: 99\n" \
	"  - id: wakes\n    agent: alpha\n    instructions: go\n" \
	"    kind: conditional\n    every: 1h\n" \
	"    when:\n      kind: inbox\n      from: ann@x.test\n"

static ClawtInboxState
mail_state(
	Fixture     *fixture,
	const gchar *id
){
	ClawtInboxState state = CLAWT_INBOX_STATE_RECORDED;

	g_assert_true(clawt_inbox_store_get_state(fixture->daemon->inbox_store,
	                                          "alpha", "mail", id, &state));
	return state;
}

/*
 * An `inbox` leaf leaves the mail its own wake until a check has woken
 * the agent for it.  It was claimed when it was read, so routine.test,
 * a false leaf beside it or a cooldown lost the wake and told nobody
 * (#1001).
 */
static void
test_mail_is_claimed_by_the_wake(
	void
){
	Fixture fixture = { 0 };
	g_autoptr(GError) error = NULL;
	g_autoptr(JsonNode) when = NULL;
	g_autoptr(JsonNode) tested = NULL;
	g_autoptr(JsonNode) looked = NULL;
	g_autoptr(JsonNode) woke = NULL;
	gint64 deadline;

	setup(&fixture, MAIL_ROUTINES);
	pass(&fixture);
	g_usleep(2000);
	fake_add("n1", "Ann <ann@x.test>", "Lunch on Friday?", "Are you free?");
	pass(&fixture);
	g_assert_cmpint(mail_state(&fixture, "n1"), ==,
	                CLAWT_INBOX_STATE_SCHEDULED);

	/* the checks are made here, on the thread that has the loop */
	g_assert_true(g_main_context_acquire(fixture.context));

	when = json_from_string(
		"{\"kind\": \"inbox\", \"from\": \"ann@x.test\"}", &error);
	tested = clawt_routine_runner_test(fixture.daemon->routines, NULL, when,
	                                   "alpha", &error);
	g_assert_no_error(error);
	g_assert_cmpstr(json_object_get_string_member(
		json_node_get_object(tested), "result"), ==, "true");
	g_assert_cmpint(mail_state(&fixture, "n1"), ==,
	                CLAWT_INBOX_STATE_SCHEDULED);

	looked = clawt_routine_runner_check_now(fixture.daemon->routines, "looks",
	                                        &error);
	g_assert_no_error(error);
	g_assert_cmpstr(json_object_get_string_member(
		json_node_get_object(looked), "result"), ==, "false");
	g_assert_cmpint(mail_state(&fixture, "n1"), ==,
	                CLAWT_INBOX_STATE_SCHEDULED);

	woke = clawt_routine_runner_check_now(fixture.daemon->routines, "wakes",
	                                      &error);
	g_assert_no_error(error);
	g_assert_cmpstr(json_object_get_string_member(
		json_node_get_object(woke), "result"), ==, "true");
	g_assert_cmpint(mail_state(&fixture, "n1"), ==,
	                CLAWT_INBOX_STATE_CLAIMED);

	g_main_context_release(fixture.context);

	/* and a wait that ends on mail is that mail's wake */
	g_usleep(2000);
	fake_add("n2", "Bob <bob@x.test>", "The report", "Attached.");
	pass(&fixture);
	g_assert_cmpint(mail_state(&fixture, "n2"), ==,
	                CLAWT_INBOX_STATE_SCHEDULED);
	{
		g_autoptr(JsonNode) request = tools_call(
			"clawtilla_wait_until",
			"{\"label\": \"mail\", \"kind\": \"condition\", "
			"\"when\": {\"kind\": \"inbox\", \"from\": \"bob@x.test\"}}");
		g_autoptr(JsonNode) response = clawt_mcp_tools_call(
			fixture.daemon->mcp_tools, "alpha", NULL, request);

		g_assert_false(json_object_get_boolean_member_with_default(
			json_object_get_object_member(json_node_get_object(response),
			                              "result"), "isError", FALSE));
	}
	/* the next look, without waiting its minute */
	clawt_wait_manager_tick(fixture.daemon->waits,
	                        g_get_real_time() + 2 * G_TIME_SPAN_MINUTE);
	deadline = g_get_monotonic_time() + 30 * G_USEC_PER_SEC;
	while (mail_state(&fixture, "n2") == CLAWT_INBOX_STATE_SCHEDULED &&
	       g_get_monotonic_time() < deadline)
		g_main_context_iteration(fixture.context, TRUE);
	g_assert_cmpint(mail_state(&fixture, "n2"), ==,
	                CLAWT_INBOX_STATE_CLAIMED);

	teardown(&fixture);
}

int
main(
	int   argc,
	char *argv[]
){
	g_setenv("CLAWT_TEST_AGENTMAIL_KEY", KEY, TRUE);
	clawt_test_init(&argc, &argv);

	g_test_add_func("/inbox-agentmail/flood-over-two-polls",
	                test_a_flood_is_read_over_two_polls);
	g_test_add_func("/inbox-agentmail/date-does-not-hide-mail",
	                test_a_message_date_does_not_hide_mail);
	g_test_add_func("/inbox-agentmail/command-credential-off-the-loop",
	                test_a_command_credential_does_not_hold_the_loop);
	g_test_add_func("/inbox-agentmail/reload-reads-the-credential-again",
	                test_a_reload_reads_the_credential_again);
	g_test_add_func("/inbox-agentmail/failed-rebuild-keeps-the-account",
	                test_a_failed_rebuild_keeps_the_running_account);
	g_test_add_func("/inbox-agentmail/cursor-does-not-outlive-its-mailbox",
	                test_a_cursor_does_not_outlive_its_mailbox);
	g_test_add_func("/inbox-agentmail/first-failure-is-tried-again",
	                test_a_first_failure_is_tried_again);
	g_test_add_func("/inbox-agentmail/failing-command-is-run-less-often",
	                test_a_failing_command_is_run_less_often);
	g_test_add_func("/inbox-agentmail/mail-is-claimed-by-the-wake",
	                test_mail_is_claimed_by_the_wake);
	g_test_add_func("/inbox-agentmail/gate", test_gate);
	g_test_add_func("/inbox-agentmail/tools", test_tools);
	g_test_add_func("/inbox-agentmail/delayed-wake", test_delayed_wake);
	g_test_add_func("/inbox-agentmail/refused-arrival-is-polled-again",
	                test_a_refused_arrival_is_polled_again);
	g_test_add_func("/inbox-agentmail/priority-with-wake-off",
	                test_priority_with_wake_off);
	g_test_add_func("/inbox-agentmail/hourly-cap-folds", test_hourly_cap_folds);
	g_test_add_func("/inbox-agentmail/unconfirmed-is-not-read",
	                test_unconfirmed_is_not_read);
	g_test_add_func("/inbox-agentmail/push-subscribes", test_push_subscribes);
	g_test_add_func("/inbox-agentmail/ipc-list", test_ipc_list);

	return g_test_run();
}
