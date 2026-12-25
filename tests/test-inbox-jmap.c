/*
 * test-inbox-jmap.c - The JMAP inbox backend against a fake server
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * A SoupServer speaking just enough JMAP -- the session resource,
 * Mailbox/get, Identity/get, Email/changes and Email/get -- on a unix
 * socket, reached through `remote-connectable` so `make test` opens no
 * network socket.  It holds the backend to two things RFC 8620 asks of a
 * client and the backend did not do:
 *
 * - an Email/get names at most the session's maxObjectsInGet ids
 *   (VENTURE #867): a poll collects up to a thousand created ids, and a
 *   server that refuses them as requestTooLarge refuses them on every
 *   poll after, since a failed poll keeps its cursor;
 * - the session is fetched again when a response's sessionState
 *   differs, or the API answers 401 (VENTURE #907): discovery used to
 *   happen once for the account's whole life.
 */

#include <clawtilla.h>

#include <gio/gunixsocketaddress.h>
#include <string.h>

#include "clawt-test-util.h"

#define ADDRESS "scout@agents.test"

typedef struct {
	SoupServer     *server;
	gchar          *dir;
	GSocketAddress *address;
	guint           max_objects;     /* the session's maxObjectsInGet */
	guint           created;         /* how many Email/changes reports */
	const gchar    *changes_error;   /* Email/changes refuses with this */
	gchar          *session_state;   /* the session resource's state */
	gchar          *response_state;  /* what API responses carry */
	gboolean        unauthorised;    /* the API answers 401 */
	guint           sessions;        /* session fetches */
	guint           gets;            /* Email/get calls naming ids */
	guint           largest_get;     /* the most ids one of them named */
	const gchar    *hold;            /* the method whose answer waits */
	SoupServerMessage *held;         /* that answer, or NULL */
} Fake;

static Fake fake;

static void
reply_json(SoupServerMessage *message, guint status, JsonNode *root)
{
	g_autofree gchar *text = json_to_string(root, FALSE);

	soup_server_message_set_status(message, status, NULL);
	soup_server_message_set_response(message, "application/json",
	                                 SOUP_MEMORY_COPY, text, strlen(text));
}

static JsonNode *
parse(const gchar *text)
{
	g_autoptr(JsonParser) parser = json_parser_new();

	g_assert_true(json_parser_load_from_data(parser, text, -1, NULL));
	return json_node_copy(json_parser_get_root(parser));
}

static void
handle_session(SoupServer *server, SoupServerMessage *message,
               const char *path, GHashTable *query, gpointer data)
{
	g_autofree gchar *text = NULL;
	g_autoptr(JsonNode) root = NULL;

	(void)server;
	(void)path;
	(void)query;
	(void)data;

	fake.sessions++;
	text = g_strdup_printf(
		"{\"capabilities\":{\"urn:ietf:params:jmap:core\":"
		"{\"maxObjectsInGet\":%u},\"urn:ietf:params:jmap:mail\":{}},"
		"\"primaryAccounts\":{\"urn:ietf:params:jmap:mail\":\"A\"},"
		"\"apiUrl\":\"http://jmap.test/api\",\"state\":\"%s\"}",
		fake.max_objects, fake.session_state);
	root = parse(text);
	reply_json(message, 200, root);
}

/* One method call's answer, as [name, arguments, id]. */
static void
answer_call(JsonBuilder *b, const gchar *name, JsonObject *args,
            const gchar *id)
{
	json_builder_begin_array(b);

	if (g_strcmp0(name, "Mailbox/get") == 0) {
		json_builder_add_string_value(b, name);
		json_builder_begin_object(b);
		json_builder_set_member_name(b, "list");
		json_builder_add_value(b, parse(
			"[{\"id\":\"in\",\"role\":\"inbox\"},"
			"{\"id\":\"out\",\"role\":\"sent\"}]"));
		json_builder_end_object(b);
	} else if (g_strcmp0(name, "Identity/get") == 0) {
		json_builder_add_string_value(b, name);
		json_builder_begin_object(b);
		json_builder_set_member_name(b, "list");
		json_builder_add_value(b, parse(
			"[{\"id\":\"I\",\"email\":\"" ADDRESS "\"}]"));
		json_builder_end_object(b);
	} else if (g_strcmp0(name, "Email/changes") == 0 &&
	           fake.changes_error != NULL) {
		json_builder_add_string_value(b, "error");
		json_builder_begin_object(b);
		json_builder_set_member_name(b, "type");
		json_builder_add_string_value(b, fake.changes_error);
		json_builder_end_object(b);
	} else if (g_strcmp0(name, "Email/query") == 0) {
		json_builder_add_string_value(b, name);
		json_builder_begin_object(b);
		json_builder_set_member_name(b, "ids");
		json_builder_add_value(b, parse("[\"q1\",\"q2\"]"));
		json_builder_end_object(b);
	} else if (g_strcmp0(name, "Email/changes") == 0) {
		guint i;

		json_builder_add_string_value(b, name);
		json_builder_begin_object(b);
		json_builder_set_member_name(b, "newState");
		json_builder_add_string_value(b, "s1");
		json_builder_set_member_name(b, "hasMoreChanges");
		json_builder_add_boolean_value(b, FALSE);
		json_builder_set_member_name(b, "created");
		json_builder_begin_array(b);
		for (i = 0; i < fake.created; i++) {
			g_autofree gchar *mid = g_strdup_printf("e%02u", i);

			json_builder_add_string_value(b, mid);
		}
		json_builder_end_array(b);
		json_builder_end_object(b);
	} else if (g_strcmp0(name, "Email/get") == 0) {
		JsonArray *ids = json_object_get_array_member(args, "ids");
		guint n = (ids != NULL) ? json_array_get_length(ids) : 0;
		guint i;

		if (n > 0) {
			fake.gets++;
			fake.largest_get = MAX(fake.largest_get, n);
		}

		if (n > fake.max_objects) {
			json_builder_add_string_value(b, "error");
			json_builder_begin_object(b);
			json_builder_set_member_name(b, "type");
			json_builder_add_string_value(b, "requestTooLarge");
			json_builder_end_object(b);
		} else {
			json_builder_add_string_value(b, name);
			json_builder_begin_object(b);
			json_builder_set_member_name(b, "state");
			json_builder_add_string_value(b, "s1");
			json_builder_set_member_name(b, "list");
			json_builder_begin_array(b);
			for (i = 0; i < n; i++) {
				const gchar *mid = json_array_get_string_element(ids, i);
				g_autofree gchar *email = g_strdup_printf(
					"{\"id\":\"%s\",\"mailboxIds\":{\"in\":true},"
					"\"keywords\":{},\"from\":[{\"email\":\"jane@x.test\"}],"
					"\"to\":[{\"email\":\"" ADDRESS "\"}],"
					"\"subject\":\"%s\","
					"\"receivedAt\":\"2026-12-20T10:00:%02uZ\"}",
					mid, mid, i);

				json_builder_add_value(b, parse(email));
			}
			json_builder_end_array(b);
			json_builder_end_object(b);
		}
	} else {
		json_builder_add_string_value(b, "error");
		json_builder_begin_object(b);
		json_builder_set_member_name(b, "type");
		json_builder_add_string_value(b, "unknownMethod");
		json_builder_end_object(b);
	}

	json_builder_add_string_value(b, id);
	json_builder_end_array(b);
}

static void
handle_api(SoupServer *server, SoupServerMessage *message,
           const char *path, GHashTable *query, gpointer data)
{
	SoupMessageBody *body = soup_server_message_get_request_body(message);
	g_autoptr(JsonParser) parser = json_parser_new();
	g_autoptr(JsonBuilder) b = json_builder_new();
	g_autoptr(JsonNode) root = NULL;
	JsonArray *calls;
	guint i;

	(void)server;
	(void)path;
	(void)query;
	(void)data;

	if (fake.unauthorised) {
		root = parse("{\"type\":\"about:blank\",\"status\":401}");
		reply_json(message, 401, root);
		return;
	}

	g_assert_true(json_parser_load_from_data(parser, body->data,
	                                         body->length, NULL));
	calls = json_object_get_array_member(
		json_node_get_object(json_parser_get_root(parser)), "methodCalls");

	json_builder_begin_object(b);
	json_builder_set_member_name(b, "methodResponses");
	json_builder_begin_array(b);
	for (i = 0; i < json_array_get_length(calls); i++) {
		JsonArray *call = json_array_get_array_element(calls, i);

		answer_call(b, json_array_get_string_element(call, 0),
		            json_array_get_object_element(call, 1),
		            json_array_get_string_element(call, 2));
	}
	json_builder_end_array(b);
	json_builder_set_member_name(b, "sessionState");
	json_builder_add_string_value(b, fake.response_state);
	json_builder_end_object(b);

	root = json_builder_get_root(b);
	reply_json(message, 200, root);

	if (fake.hold != NULL && g_strcmp0(json_array_get_string_element(
	        json_array_get_array_element(calls, 0), 0), fake.hold) == 0) {
		fake.hold = NULL;
		fake.held = g_object_ref(message);
		soup_server_message_pause(message);
	}
}

static void
fake_start(guint max_objects)
{
	g_autoptr(GError) error = NULL;
	g_autofree gchar *path = NULL;

	memset(&fake, 0, sizeof fake);
	fake.max_objects = max_objects;
	fake.session_state = g_strdup("S1");
	fake.response_state = g_strdup("S1");
	fake.dir = g_dir_make_tmp("clawt-jmap-XXXXXX", NULL);
	path = g_build_filename(fake.dir, "jmap.sock", NULL);
	fake.address = g_unix_socket_address_new(path);
	fake.server = soup_server_new(NULL, NULL);
	soup_server_add_handler(fake.server, "/.well-known/jmap", handle_session,
	                        NULL, NULL);
	soup_server_add_handler(fake.server, "/api", handle_api, NULL, NULL);
	g_assert_true(soup_server_listen(fake.server, fake.address, 0, &error));
	g_assert_no_error(error);
}

static void
fake_stop(void)
{
	soup_server_disconnect(fake.server);
	g_clear_object(&fake.server);
	g_clear_object(&fake.address);
	g_clear_pointer(&fake.session_state, g_free);
	g_clear_pointer(&fake.response_state, g_free);
	clawt_test_remove_tree(fake.dir);
	g_clear_pointer(&fake.dir, g_free);
}

static ClawtInboxJmap *
fake_backend(void)
{
	g_autoptr(SoupSession) session = soup_session_new_with_options(
		"remote-connectable", fake.address, "idle-timeout", 0, NULL);

	return clawt_inbox_jmap_new(session, "http://jmap.test", ADDRESS,
	                            "Bearer test");
}

typedef struct {
	gboolean   done;
	GPtrArray *arrivals;
	gchar     *cursor;
	GError    *error;
} PollWait;

static void
on_polled(GObject *source, GAsyncResult *result, gpointer data)
{
	PollWait *wait = data;

	wait->arrivals = clawt_inbox_backend_poll_finish(
		CLAWT_INBOX_BACKEND(source), result, &wait->cursor, &wait->error);
	wait->done = TRUE;
}

static gboolean
on_watchdog(gpointer data)
{
	*(gboolean *)data = TRUE;
	return G_SOURCE_REMOVE;
}

/* One poll from @cursor, waited for with a watchdog. */
static void
poll_once(ClawtInboxJmap *backend, const gchar *cursor, PollWait *wait)
{
	gboolean fired = FALSE;
	GSource *watchdog = g_timeout_source_new_seconds(20);

	memset(wait, 0, sizeof *wait);
	g_source_set_callback(watchdog, on_watchdog, &fired, NULL);
	g_source_attach(watchdog, NULL);

	clawt_inbox_backend_poll_async(CLAWT_INBOX_BACKEND(backend), cursor,
	                               NULL, on_polled, wait);
	while (!wait->done && !fired)
		g_main_context_iteration(NULL, TRUE);

	g_source_destroy(watchdog);
	g_source_unref(watchdog);
	g_assert_false(fired);
}

static void
poll_wait_clear(PollWait *wait)
{
	g_clear_pointer(&wait->arrivals, g_ptr_array_unref);
	g_clear_pointer(&wait->cursor, g_free);
	g_clear_error(&wait->error);
}

/*
 * Five created messages and a server that takes two ids per Email/get:
 * three requests, none over the limit, all five arrivals, oldest first,
 * and the cursor moves on (VENTURE #867).
 */
static void
test_email_get_is_batched_to_the_session_limit(void)
{
	g_autoptr(ClawtInboxJmap) backend = NULL;
	PollWait wait;
	guint i;

	fake_start(2);
	fake.created = 5;
	backend = fake_backend();

	poll_once(backend, "s0", &wait);
	g_assert_no_error(wait.error);
	g_assert_nonnull(wait.arrivals);
	g_assert_cmpuint(wait.arrivals->len, ==, 5);
	g_assert_cmpstr(wait.cursor, ==, "s1");
	g_assert_cmpuint(fake.largest_get, <=, 2);
	g_assert_cmpuint(fake.gets, ==, 3);

	for (i = 1; i < wait.arrivals->len; i++)
		g_assert_cmpint(clawt_inbox_message_get_received_at(
		                    g_ptr_array_index(wait.arrivals, i - 1)), <=,
		                clawt_inbox_message_get_received_at(
		                    g_ptr_array_index(wait.arrivals, i)));

	poll_wait_clear(&wait);
	g_clear_object(&backend);
	fake_stop();
}

/*
 * The session is fetched again when it has changed (VENTURE #907 item
 * 5): a response carrying a different sessionState, or an API that
 * answers 401 -- a rotated credential, a moved apiUrl -- makes the next
 * operation discover afresh instead of failing until a restart.
 */
static void
test_a_changed_session_is_discovered_again(void)
{
	g_autoptr(ClawtInboxJmap) backend = NULL;
	PollWait wait;

	fake_start(500);
	backend = fake_backend();

	poll_once(backend, "s0", &wait);
	g_assert_no_error(wait.error);
	poll_wait_clear(&wait);
	g_assert_cmpuint(fake.sessions, ==, 1);

	/* Unchanged: no second discovery. */
	poll_once(backend, "s1", &wait);
	g_assert_no_error(wait.error);
	poll_wait_clear(&wait);
	g_assert_cmpuint(fake.sessions, ==, 1);

	/* The server's session moved on; the next call rediscovers. */
	g_free(fake.session_state);
	fake.session_state = g_strdup("S2");
	g_free(fake.response_state);
	fake.response_state = g_strdup("S2");
	poll_once(backend, "s1", &wait);
	poll_wait_clear(&wait);
	poll_once(backend, "s1", &wait);
	g_assert_no_error(wait.error);
	poll_wait_clear(&wait);
	g_assert_cmpuint(fake.sessions, ==, 2);

	/* A 401 fails that call, and the next one discovers again. */
	fake.unauthorised = TRUE;
	poll_once(backend, "s1", &wait);
	g_assert_nonnull(wait.error);
	poll_wait_clear(&wait);
	fake.unauthorised = FALSE;
	poll_once(backend, "s1", &wait);
	g_assert_no_error(wait.error);
	poll_wait_clear(&wait);
	g_assert_cmpuint(fake.sessions, ==, 3);

	g_clear_object(&backend);
	fake_stop();
}

/* Iterates until @flag, or fails after twenty seconds. */
static void
wait_until(gboolean (*flag)(gpointer), gpointer data)
{
	gboolean fired = FALSE;
	GSource *watchdog = g_timeout_source_new_seconds(20);

	g_source_set_callback(watchdog, on_watchdog, &fired, NULL);
	g_source_attach(watchdog, NULL);
	while (!flag(data) && !fired)
		g_main_context_iteration(NULL, TRUE);
	g_source_destroy(watchdog);
	g_source_unref(watchdog);
	g_assert_false(fired);
}

static gboolean
an_answer_is_held(gpointer data)
{
	(void)data;
	return fake.held != NULL;
}

static gboolean
poll_is_done(gpointer data)
{
	return ((PollWait *)data)->done;
}

/*
 * A call still on its way when the session is discovered again finishes
 * with what it started with (#1002).  Discovery cleared the mailboxes
 * first and learned them last, and a poll that landed in between compared
 * against nothing: its mail was not in the inbox, and was lost.
 */
static void
test_a_poll_survives_a_rediscovery(void)
{
	g_autoptr(ClawtInboxJmap) backend = NULL;
	SoupServerMessage *mail;
	PollWait first;
	PollWait second;

	fake_start(500);
	fake.created = 3;
	backend = fake_backend();
	poll_once(backend, "s0", &first);
	g_assert_no_error(first.error);
	poll_wait_clear(&first);

	/* the session has moved on, and this poll's mail is on its way */
	g_free(fake.response_state);
	fake.response_state = g_strdup("S2");
	g_free(fake.session_state);
	fake.session_state = g_strdup("S2");
	fake.hold = "Email/get";
	memset(&first, 0, sizeof first);
	clawt_inbox_backend_poll_async(CLAWT_INBOX_BACKEND(backend), "s1", NULL,
	                               on_polled, &first);
	wait_until(an_answer_is_held, NULL);
	mail = g_steal_pointer(&fake.held);

	/* another call discovers it, as far as asking for the mailboxes */
	fake.hold = "Mailbox/get";
	memset(&second, 0, sizeof second);
	clawt_inbox_backend_poll_async(CLAWT_INBOX_BACKEND(backend), "s1", NULL,
	                               on_polled, &second);
	wait_until(an_answer_is_held, NULL);
	g_assert_cmpuint(fake.sessions, ==, 2);

	soup_server_message_unpause(mail);
	g_object_unref(mail);
	wait_until(poll_is_done, &first);
	g_assert_no_error(first.error);
	g_assert_cmpuint(first.arrivals->len, ==, 3);

	soup_server_message_unpause(fake.held);
	g_clear_object(&fake.held);
	wait_until(poll_is_done, &second);
	g_assert_no_error(second.error);
	g_assert_cmpuint(second.arrivals->len, ==, 3);

	poll_wait_clear(&first);
	poll_wait_clear(&second);
	g_clear_object(&backend);
	fake_stop();
}

/*
 * A state the server never issued: whichever of the two errors it uses to
 * say so, the poll starts again from what is in the inbox and leaves a
 * cursor that works.  Any other refusal is still a failed poll.
 */
static void
test_a_state_the_server_refuses_is_replaced(void)
{
	static const gchar *const refusals[] = {
		"cannotCalculateChanges", "invalidArguments"
	};
	PollWait wait;
	guint i;

	for (i = 0; i < G_N_ELEMENTS(refusals); i++) {
		g_autoptr(ClawtInboxJmap) backend = NULL;

		fake_start(500);
		fake.changes_error = refusals[i];
		backend = fake_backend();

		poll_once(backend, "2026-12-25T05:08:25.722832Z", &wait);
		g_assert_no_error(wait.error);
		g_assert_cmpuint(wait.arrivals->len, ==, 2);
		g_assert_cmpstr(wait.cursor, ==, "s1");
		poll_wait_clear(&wait);

		fake.changes_error = "accountNotFound";
		poll_once(backend, "s1", &wait);
		g_assert_nonnull(wait.error);
		poll_wait_clear(&wait);

		g_clear_object(&backend);
		fake_stop();
	}
}

int
main(int argc, char *argv[])
{
	clawt_test_init(&argc, &argv);

	g_test_add_func("/inbox-jmap/email-get-batched",
	                test_email_get_is_batched_to_the_session_limit);
	g_test_add_func("/inbox-jmap/changed-session-rediscovered",
	                test_a_changed_session_is_discovered_again);

	g_test_add_func("/inbox-jmap/refused-state-is-replaced",
	                test_a_state_the_server_refuses_is_replaced);
	g_test_add_func("/inbox-jmap/poll-survives-rediscovery",
	                test_a_poll_survives_a_rediscovery);

	return g_test_run();
}
