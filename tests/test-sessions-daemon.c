/*
 * test-sessions-daemon.c - Sweep, tombstone, drop identity, reset
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * VENTURE #150 review.  Each test is the behaviour the review named,
 * against a daemon in a private directory:
 *
 *   /sessions/sweep-after-hello
 *     an archived row past the window is dropped when the link
 *     connects after start, not only from the sweep at start
 *   /sessions/delete-drop-after-connect
 *     delete with no link keeps the row, and the drop after hello
 *     removes it
 *   /sessions/drop-answer-ignores-other-agent
 *     another agent's session_dropped does not finish the wait
 *   /sessions/reset-fails-when-link-closes
 *     session.reset answers with an error when that link goes
 *   /sessions/new-refuses-without-session-key
 *     an up link without session_key is refused, naming 0.30.18
 *   /sessions/restore-skips-unknown-and-archives-past-cap
 *     a transcript for an agent not in the config is not a row, and
 *     a restore past max_open is archived
 *   /sessions/deleted-row-removed-when-agent-leaves
 *     a deleted row whose agent is gone from the config is removed
 *     by the sweep, and no drop is sent
 *   /sessions/deleted-row-removed-on-invalid
 *     a deleted row is removed when the agent answers invalid
 *   /sessions/deleted-row-stays-on-busy
 *     a deleted row stays when the agent answers busy, and the next
 *     sweep asks again
 */

#include <clawtilla.h>

#include <gio/gunixsocketaddress.h>
#include <glib/gstdio.h>
#include <string.h>

#include "clawt-test-util.h"
#include "core/clawt-daemon-private.h"
#include "clawt-store-writer.h"

#define MAX_TURNS (4000)

typedef struct {
	gchar        *dir;
	gchar        *config_path;
	ClawtDaemon  *daemon;
	GMainContext *context;
} Fixture;

typedef struct {
	GSocketConnection *connection;
	GString           *pending;
} AgentLink;

static void
fixture_setup_full(Fixture *fixture, const gchar *body, gboolean start)
{
	g_autofree gchar *yaml = NULL;
	g_autoptr(GError) error = NULL;

	fixture->dir = g_dir_make_tmp("clawt-sessd-XXXXXX", NULL);
	fixture->config_path = g_build_filename(fixture->dir, "config.yaml",
						NULL);
	yaml = g_strdup_printf(
		"daemon:\n"
		"  tailscale: false\n"
		"  state_dir: \"%s/state\"\n"
		"  socket: \"%s/daemon.sock\"\n"
		"  automation_dir: \"%s/pods\"\n"
		"skills:\n  dir: \"%s/skills\"\n"
		"defaults:\n  workspace_root: \"%s/agents\"\n"
		"%s",
		fixture->dir, fixture->dir, fixture->dir, fixture->dir,
		fixture->dir, body);

	g_assert_true(g_file_set_contents(fixture->config_path, yaml, -1,
					  NULL));

	if (!start)
		return;

	fixture->context = g_main_context_new();
	fixture->daemon = clawt_daemon_new(fixture->config_path,
					   fixture->context);
	g_assert_true(clawt_daemon_start(fixture->daemon, &error));
	g_assert_no_error(error);
	g_assert_nonnull(fixture->daemon->sessions);
}

static void
fixture_setup(Fixture *fixture, const gchar *agents_yaml)
{
	g_autofree gchar *body = g_strdup_printf(
		"sessions:\n  archive_drop_days: 0\n%s", agents_yaml);

	fixture_setup_full(fixture, body, TRUE);
}

static void
fixture_teardown(Fixture *fixture)
{
	if (fixture->daemon != NULL) {
		clawt_daemon_stop(fixture->daemon);
		clawt_test_daemon_stopped();
		g_clear_object(&fixture->daemon);
	}

	if (fixture->context != NULL) {
		while (g_main_context_iteration(fixture->context, FALSE))
			;
	}

	g_clear_pointer(&fixture->context, g_main_context_unref);
	clawt_test_remove_tree(fixture->dir);
	g_free(fixture->dir);
	g_free(fixture->config_path);
}

static JsonNode *
request(Fixture *fixture, const gchar *kind, const gchar *payload_json)
{
	g_autoptr(JsonNode) frame = clawt_ipc_request_new(kind, "r1");

	if (payload_json != NULL) {
		g_autoptr(JsonParser) parser = json_parser_new();

		g_assert_true(json_parser_load_from_data(parser, payload_json,
							 -1, NULL));
		clawt_ipc_frame_set_payload(
			frame, json_node_copy(json_parser_get_root(parser)));
	}

	return clawt_daemon_handle_request(fixture->daemon, frame);
}

static JsonObject *
ok_payload(JsonNode *reply)
{
	g_assert_nonnull(reply);
	g_assert_false(clawt_ipc_frame_is_error(reply));

	return clawt_ipc_frame_get_payload(reply);
}

static gchar *
agent_token(Fixture *fixture, const gchar *agent_id)
{
	g_autofree gchar *state_dir = NULL;
	g_autofree gchar *token_path = NULL;
	gchar *token = NULL;

	/* Written by the render worker since VENTURE #358: waited for. */
	clawt_daemon_render_flush(fixture->daemon);

	state_dir = clawt_config_agent_state_dir(
		clawt_daemon_get_config(fixture->daemon), agent_id);
	token_path = g_build_filename(state_dir, "token", NULL);
	g_assert_true(g_file_get_contents(token_path, &token, NULL, NULL));
	g_strstrip(token);

	return token;
}

static void
agent_open(Fixture *fixture, AgentLink *link, const gchar *agent_id,
	   const gchar *features)
{
	g_autofree gchar *socket_path = NULL;
	g_autofree gchar *token = NULL;
	g_autofree gchar *hello = NULL;
	g_autoptr(GSocketClient) client = g_socket_client_new();
	g_autoptr(GSocketAddress) address = NULL;
	g_autoptr(GError) error = NULL;

	token = agent_token(fixture, agent_id);
	socket_path = g_build_filename(fixture->dir, "state", "agents.sock",
				       NULL);
	address = g_unix_socket_address_new(socket_path);
	link->connection = g_socket_client_connect(
		client, G_SOCKET_CONNECTABLE(address), NULL, &error);
	g_assert_no_error(error);
	g_assert_nonnull(link->connection);
	link->pending = g_string_new(NULL);
	g_socket_set_blocking(
		g_socket_connection_get_socket(link->connection), FALSE);

	if (features != NULL)
		hello = g_strdup_printf(
			"{\"v\":1,\"kind\":\"control.hello\",\"payload\":{"
			"\"agent_id\":\"%s\",\"token\":\"%s\","
			"\"features\":[%s]}}\n",
			agent_id, token, features);
	else
		hello = g_strdup_printf(
			"{\"v\":1,\"kind\":\"control.hello\",\"payload\":{"
			"\"agent_id\":\"%s\",\"token\":\"%s\"}}\n",
			agent_id, token);

	g_assert_true(g_output_stream_write_all(
		g_io_stream_get_output_stream(G_IO_STREAM(link->connection)),
		hello, strlen(hello), NULL, NULL, &error));
	g_assert_no_error(error);
}

static void
agent_close(AgentLink *link)
{
	if (link->connection != NULL) {
		g_io_stream_close(G_IO_STREAM(link->connection), NULL, NULL);
		g_clear_object(&link->connection);
	}

	if (link->pending != NULL)
		g_string_free(link->pending, TRUE);

	link->pending = NULL;
}

/*
 * One JSON line, pumping the daemon between attempts.  Bytes past the
 * newline stay in the link, because welcome and the drop often arrive
 * in one read.
 */
static JsonObject *
agent_read(Fixture *fixture, AgentLink *link, gchar **kind)
{
	GSocket *socket;
	guint turn;
	gchar *newline;
	gchar chunk[2048];

	if (kind != NULL)
		*kind = NULL;

	socket = g_socket_connection_get_socket(link->connection);

	for (turn = 0; turn < MAX_TURNS; turn++) {
		gssize got;
		g_autoptr(GError) error = NULL;

		newline = strchr(link->pending->str, '\n');

		if (newline != NULL)
			break;

		got = g_socket_receive(socket, chunk, sizeof(chunk), NULL,
				       &error);

		if (got > 0)
			g_string_append_len(link->pending, chunk, (gssize)got);

		g_main_context_iteration(fixture->context, FALSE);
		g_usleep(1000);
	}

	newline = strchr(link->pending->str, '\n');

	if (newline == NULL)
		return NULL;

	{
		g_autofree gchar *line = g_strndup(
			link->pending->str,
			(gsize)(newline - link->pending->str));
		g_autoptr(JsonParser) parser = json_parser_new();
		JsonObject *object;

		g_string_erase(link->pending, 0,
			       (gssize)(newline - link->pending->str) + 1);

		if (!json_parser_load_from_data(parser, line, -1, NULL))
			return NULL;

		object = json_object_ref(json_node_get_object(
			json_parser_get_root(parser)));

		if (kind != NULL && json_object_has_member(object, "kind"))
			*kind = g_strdup(json_object_get_string_member(object,
								       "kind"));

		return object;
	}
}

static void
agent_write(AgentLink *link, const gchar *line)
{
	g_autoptr(GError) error = NULL;
	gsize written = 0;
	guint turn;

	g_socket_set_blocking(
		g_socket_connection_get_socket(link->connection), FALSE);

	for (turn = 0; turn < MAX_TURNS && written < strlen(line); turn++) {
		gssize got = g_socket_send(
			g_socket_connection_get_socket(link->connection),
			line + written, strlen(line) - written, NULL, &error);

		if (got > 0)
			written += (gsize)got;
		else
			g_clear_error(&error);
	}

	g_assert_cmpuint(written, ==, strlen(line));
}

static void
pump(Fixture *fixture, guint turns)
{
	guint i;

	for (i = 0; i < turns; i++)
		g_main_context_iteration(fixture->context, FALSE);
}

static gchar *
session_new_sid(Fixture *fixture, const gchar *agent)
{
	g_autofree gchar *payload = g_strdup_printf("{\"agent\":\"%s\"}",
						    agent);
	g_autoptr(JsonNode) reply = request(fixture, "session.new", payload);
	JsonObject *body = ok_payload(reply);

	return g_strdup(json_object_get_string_member(body, "sid"));
}

static JsonObject *
read_kind(Fixture *fixture, AgentLink *link, const gchar *want)
{
	guint i;

	for (i = 0; i < 8; i++) {
		g_autofree gchar *kind = NULL;
		JsonObject *frame = agent_read(fixture, link, &kind);

		if (frame == NULL)
			return NULL;

		if (g_strcmp0(kind, want) == 0)
			return frame;

		json_object_unref(frame);
	}

	return NULL;
}

/*
 * An archived session whose window has already passed is not dropped
 * at start, because no link exists yet.  The link that connects
 * afterwards is what the drop goes out on.
 */
static void
test_sweep_after_hello(void)
{
	Fixture fixture = { 0 };
	AgentLink link = { 0 };
	g_autoptr(JsonNode) archived = NULL;
	g_autoptr(JsonObject) drop = NULL;
	g_autofree gchar *sid = NULL;
	g_autofree gchar *payload = NULL;
	g_autofree gchar *room = NULL;
	g_autofree gchar *key = NULL;
	g_autoptr(ClawtSessionRow) row = NULL;
	JsonObject *body;

	fixture_setup(&fixture, "agents:\n  - id: alpha\n");
	sid = session_new_sid(&fixture, "alpha");
	payload = g_strdup_printf(
		"{\"agent\":\"alpha\",\"sid\":\"%s\"}", sid);
	archived = request(&fixture, "session.archive", payload);
	g_assert_false(clawt_ipc_frame_is_error(archived));

	row = clawt_session_store_get(fixture.daemon->sessions, "alpha", sid);
	g_assert_nonnull(row);
	g_assert_cmpint(row->dropped_at, ==, 0);
	g_clear_pointer(&row, clawt_session_row_free);

	agent_open(&fixture, &link, "alpha",
		   "\"session_key\",\"session_drop\"");
	drop = read_kind(&fixture, &link, "chat.session_drop");
	g_assert_nonnull(drop);
	body = json_object_get_object_member(drop, "payload");
	room = clawt_session_room_id("alpha", sid);
	key = clawt_session_key_for_room(room);
	g_assert_cmpstr(json_object_get_string_member(body, "session_key"),
			==, key);

	agent_close(&link);
	fixture_teardown(&fixture);
}

/*
 * Delete with nobody connected keeps the row out of session.list and
 * still in the store.  The link that connects later is asked to drop,
 * and the answer is what removes the row.
 */
static void
test_delete_drop_after_connect(void)
{
	Fixture fixture = { 0 };
	AgentLink link = { 0 };
	g_autoptr(JsonNode) deleted = NULL;
	g_autoptr(JsonNode) listed = NULL;
	g_autoptr(JsonObject) drop = NULL;
	g_autofree gchar *sid = NULL;
	g_autofree gchar *payload = NULL;
	g_autofree gchar *answer = NULL;
	g_autoptr(ClawtSessionRow) row = NULL;
	JsonObject *body;
	JsonArray *sessions;
	const gchar *envelope;
	const gchar *session_key;

	fixture_setup(&fixture, "agents:\n  - id: alpha\n");
	sid = session_new_sid(&fixture, "alpha");
	payload = g_strdup_printf(
		"{\"agent\":\"alpha\",\"sid\":\"%s\",\"confirm\":true}", sid);
	deleted = request(&fixture, "session.delete", payload);
	g_assert_false(clawt_ipc_frame_is_error(deleted));

	row = clawt_session_store_get(fixture.daemon->sessions, "alpha", sid);
	g_assert_nonnull(row);
	g_clear_pointer(&row, clawt_session_row_free);

	listed = request(&fixture, "session.list",
			 "{\"agent\":\"alpha\",\"archived\":true}");
	sessions = json_object_get_array_member(ok_payload(listed),
						"sessions");
	g_assert_cmpuint(json_array_get_length(sessions), ==, 0);

	agent_open(&fixture, &link, "alpha",
		   "\"session_key\",\"session_drop\"");
	drop = read_kind(&fixture, &link, "chat.session_drop");
	g_assert_nonnull(drop);
	envelope = json_object_get_string_member(drop, "id");
	body = json_object_get_object_member(drop, "payload");
	session_key = json_object_get_string_member(body, "session_key");
	g_assert_nonnull(envelope);
	g_assert_nonnull(session_key);

	answer = g_strdup_printf(
		"{\"v\":1,\"kind\":\"chat.session_dropped\",\"id\":\"%s\","
		"\"payload\":{\"session_key\":\"%s\",\"dropped\":true,"
		"\"reason\":\"absent\"}}\n",
		envelope, session_key);
	agent_write(&link, answer);
	pump(&fixture, 200);

	row = clawt_session_store_get(fixture.daemon->sessions, "alpha", sid);
	g_assert_null(row);

	agent_close(&link);
	fixture_teardown(&fixture);
}

/*
 * The envelope id is not enough.  A link that is not the agent the
 * drop was sent to must leave the wait pending and the row undropped.
 */
static void
test_drop_answer_ignores_other_agent(void)
{
	Fixture fixture = { 0 };
	AgentLink alpha = { 0 };
	AgentLink beta = { 0 };
	g_autoptr(JsonNode) archived = NULL;
	g_autoptr(JsonObject) drop = NULL;
	g_autofree gchar *sid = NULL;
	g_autofree gchar *payload = NULL;
	g_autofree gchar *wrong = NULL;
	g_autofree gchar *right = NULL;
	g_autoptr(ClawtSessionRow) row = NULL;
	JsonObject *body;
	const gchar *envelope;
	const gchar *session_key;

	fixture_setup(&fixture,
		      "agents:\n  - id: alpha\n  - id: beta\n");
	agent_open(&fixture, &alpha, "alpha",
		   "\"session_key\",\"session_drop\"");
	agent_open(&fixture, &beta, "beta",
		   "\"session_key\",\"session_drop\"");
	{
		g_autoptr(JsonObject) welcome_alpha = read_kind(
			&fixture, &alpha, "control.welcome");
		g_autoptr(JsonObject) welcome_beta = read_kind(
			&fixture, &beta, "control.welcome");

		g_assert_nonnull(welcome_alpha);
		g_assert_nonnull(welcome_beta);
	}

	sid = session_new_sid(&fixture, "alpha");
	payload = g_strdup_printf(
		"{\"agent\":\"alpha\",\"sid\":\"%s\"}", sid);
	archived = request(&fixture, "session.archive", payload);
	g_assert_false(clawt_ipc_frame_is_error(archived));

	drop = read_kind(&fixture, &alpha, "chat.session_drop");
	g_assert_nonnull(drop);
	envelope = json_object_get_string_member(drop, "id");
	body = json_object_get_object_member(drop, "payload");
	session_key = json_object_get_string_member(body, "session_key");
	g_assert_cmpuint(g_hash_table_size(fixture.daemon->session_drops),
			 ==, 1);

	wrong = g_strdup_printf(
		"{\"v\":1,\"kind\":\"chat.session_dropped\",\"id\":\"%s\","
		"\"payload\":{\"session_key\":\"%s\",\"dropped\":true,"
		"\"reason\":\"absent\"}}\n",
		envelope, session_key);
	agent_write(&beta, wrong);
	pump(&fixture, 400);

	g_assert_cmpuint(g_hash_table_size(fixture.daemon->session_drops),
			 ==, 1);
	row = clawt_session_store_get(fixture.daemon->sessions, "alpha", sid);
	g_assert_nonnull(row);
	g_assert_cmpint(row->dropped_at, ==, 0);
	g_clear_pointer(&row, clawt_session_row_free);

	right = g_strdup(wrong);
	agent_write(&alpha, right);
	pump(&fixture, 400);

	g_assert_cmpuint(g_hash_table_size(fixture.daemon->session_drops),
			 ==, 0);
	row = clawt_session_store_get(fixture.daemon->sessions, "alpha", sid);
	g_assert_nonnull(row);
	g_assert_cmpint(row->dropped_at, >, 0);

	agent_close(&alpha);
	agent_close(&beta);
	fixture_teardown(&fixture);
}

/*
 * session.reset has already sent the drop.  The link going away is
 * the answer: an error, not a client left waiting.
 */
static void
test_reset_fails_when_link_closes(void)
{
	Fixture fixture = { 0 };
	AgentLink link = { 0 };
	g_autoptr(GSocketClient) client = g_socket_client_new();
	g_autoptr(GSocketConnection) operator = NULL;
	g_autoptr(GSocketAddress) address = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *socket_path = NULL;
	g_autofree gchar *sid = NULL;
	g_autofree gchar *payload = NULL;
	g_autofree gchar *reply = NULL;
	guint turn;

	fixture_setup(&fixture, "agents:\n  - id: alpha\n");
	sid = session_new_sid(&fixture, "alpha");
	agent_open(&fixture, &link, "alpha",
		   "\"session_key\",\"session_drop\"");
	{
		g_autoptr(JsonObject) welcome = read_kind(
			&fixture, &link, "control.welcome");

		g_assert_nonnull(welcome);
	}

	socket_path = g_build_filename(fixture.dir, "daemon.sock", NULL);
	address = g_unix_socket_address_new(socket_path);
	operator = g_socket_client_connect(client,
					   G_SOCKET_CONNECTABLE(address),
					   NULL, &error);
	g_assert_no_error(error);

	payload = g_strdup_printf(
		"{\"agent\":\"alpha\",\"sid\":\"%s\"}", sid);

	{
		g_autoptr(JsonNode) frame = clawt_ipc_request_new(
			"session.reset", "r-reset");
		g_autoptr(JsonParser) parser = json_parser_new();
		g_autofree gchar *line = NULL;
		GSocket *socket;

		g_assert_true(json_parser_load_from_data(parser, payload, -1,
							 NULL));
		clawt_ipc_frame_set_payload(
			frame, json_node_copy(json_parser_get_root(parser)));
		line = clawt_ipc_frame_to_line(frame);
		socket = g_socket_connection_get_socket(operator);
		g_socket_set_blocking(socket, FALSE);
		g_socket_send(socket, line, strlen(line), NULL, NULL);
	}

	for (turn = 0; turn < MAX_TURNS; turn++) {
		if (fixture.daemon->session_drops != NULL &&
		    g_hash_table_size(fixture.daemon->session_drops) == 1)
			break;

		g_main_context_iteration(fixture.context, FALSE);
		g_usleep(1000);
	}

	g_assert_cmpuint(g_hash_table_size(fixture.daemon->session_drops),
			 ==, 1);

	agent_close(&link);

	{
		GString *buf = g_string_new(NULL);
		GSocket *socket = g_socket_connection_get_socket(operator);
		gchar chunk[2048];
		gchar *newline = NULL;

		for (turn = 0; turn < MAX_TURNS && newline == NULL; turn++) {
			gssize got;
			g_autoptr(GError) local = NULL;

			got = g_socket_receive(socket, chunk, sizeof(chunk),
					       NULL, &local);

			if (got > 0)
				g_string_append_len(buf, chunk, (gssize)got);

			newline = strchr(buf->str, '\n');
			g_main_context_iteration(fixture.context, FALSE);
			g_usleep(1000);
		}

		g_assert_nonnull(newline);
		reply = g_strndup(buf->str, (gsize)(newline - buf->str));
		g_string_free(buf, TRUE);
	}

	g_assert_nonnull(strstr(reply, "link closed"));
	g_assert_cmpuint(g_hash_table_size(fixture.daemon->session_drops),
			 ==, 0);

	fixture_teardown(&fixture);
}

/*
 * A link that is up and did not offer session_key cannot be given a
 * session: deliveries would share the main conversation.  No link at
 * all still may, and the refusal names the libreclaw that can.
 */
static void
test_new_refuses_without_session_key(void)
{
	Fixture fixture = { 0 };
	AgentLink link = { 0 };
	g_autoptr(JsonNode) first = NULL;
	g_autoptr(JsonNode) refused = NULL;
	const gchar *message;

	fixture_setup(&fixture, "agents:\n  - id: alpha\n");
	first = request(&fixture, "session.new", "{\"agent\":\"alpha\"}");
	g_assert_false(clawt_ipc_frame_is_error(first));

	agent_open(&fixture, &link, "alpha", NULL);
	{
		g_autoptr(JsonObject) welcome = read_kind(
			&fixture, &link, "control.welcome");

		g_assert_nonnull(welcome);
	}

	refused = request(&fixture, "session.new", "{\"agent\":\"alpha\"}");
	g_assert_true(clawt_ipc_frame_is_error(refused));
	message = json_object_get_string_member(json_node_get_object(refused),
						 "error");
	g_assert_nonnull(message);
	g_assert_nonnull(strstr(message, "0.30.18"));

	agent_close(&link);
	fixture_teardown(&fixture);
}

static void
test_restore_skips_unknown_and_archives_past_cap(void)
{
	Fixture fixture = { 0 };
	g_autofree gchar *transcripts = NULL;
	g_autofree gchar *older = NULL;
	g_autofree gchar *newer = NULL;
	g_autofree gchar *older_room = NULL;
	g_autofree gchar *newer_room = NULL;
	g_autofree gchar *ghost_room = NULL;
	g_autoptr(GError) error = NULL;
	g_autoptr(ClawtSessionRow) old_row = NULL;
	g_autoptr(ClawtSessionRow) new_row = NULL;
	g_autoptr(ClawtSessionRow) ghost = NULL;

	fixture_setup_full(
		&fixture,
		"sessions:\n  archive_drop_days: 0\n"
		"agents:\n"
		"  - id: alpha\n"
		"    sessions:\n"
		"      max_open: 1\n",
		FALSE);

	transcripts = g_build_filename(fixture.dir, "state", "transcripts",
				       NULL);
	g_assert_true(g_mkdir_with_parents(transcripts, 0700) == 0);

	older = clawt_generate_id(NULL);
	g_usleep(2000);
	newer = clawt_generate_id(NULL);
	g_assert_cmpstr(newer, >, older);

	older_room = clawt_session_room_id("alpha", older);
	newer_room = clawt_session_room_id("alpha", newer);
	ghost_room = clawt_session_room_id("ghost", "notconfigured");

	{
		g_autofree gchar *name = g_strdup_printf("%s.ndjson",
							older_room);
		g_autofree gchar *path = NULL;
		g_autofree gchar *line = NULL;

		path = g_build_filename(transcripts, name, NULL);
		line = g_strdup_printf(
			"{\"id\":\"m1\",\"room\":\"%s\",\"sender\":\"user\","
			"\"body\":\"old\",\"ts\":1,\"depth\":0}\n",
			older_room);
		g_assert_true(g_file_set_contents(path, line, -1, &error));
		g_assert_no_error(error);
	}

	{
		g_autofree gchar *name = g_strdup_printf("%s.ndjson",
							newer_room);
		g_autofree gchar *path = NULL;
		g_autofree gchar *line = NULL;

		path = g_build_filename(transcripts, name, NULL);
		line = g_strdup_printf(
			"{\"id\":\"m1\",\"room\":\"%s\",\"sender\":\"user\","
			"\"body\":\"new\",\"ts\":1,\"depth\":0}\n",
			newer_room);
		g_assert_true(g_file_set_contents(path, line, -1, &error));
		g_assert_no_error(error);
	}

	{
		g_autofree gchar *name = g_strdup_printf("%s.ndjson",
							ghost_room);
		g_autofree gchar *path = NULL;
		g_autofree gchar *line = NULL;

		path = g_build_filename(transcripts, name, NULL);
		line = g_strdup_printf(
			"{\"id\":\"m1\",\"room\":\"%s\",\"sender\":\"user\","
			"\"body\":\"nope\",\"ts\":1,\"depth\":0}\n",
			ghost_room);
		g_assert_true(g_file_set_contents(path, line, -1, &error));
		g_assert_no_error(error);
	}

	fixture.context = g_main_context_new();
	fixture.daemon = clawt_daemon_new(fixture.config_path,
					  fixture.context);
	g_assert_true(clawt_daemon_start(fixture.daemon, &error));
	g_assert_no_error(error);

	ghost = clawt_session_store_get(fixture.daemon->sessions, "ghost",
					"notconfigured");
	g_assert_null(ghost);

	new_row = clawt_session_store_get(fixture.daemon->sessions, "alpha",
					  newer);
	old_row = clawt_session_store_get(fixture.daemon->sessions, "alpha",
					  older);
	g_assert_nonnull(new_row);
	g_assert_nonnull(old_row);
	g_assert_false(new_row->archived);
	g_assert_true(old_row->archived);
	g_assert_cmpuint(
		clawt_session_store_count_open(fixture.daemon->sessions,
					       "alpha"),
		==, 1);

	fixture_teardown(&fixture);
}

static void
delete_alpha(Fixture *fixture, const gchar *sid)
{
	g_autofree gchar *payload = g_strdup_printf(
		"{\"agent\":\"alpha\",\"sid\":\"%s\",\"confirm\":true}", sid);
	g_autoptr(JsonNode) deleted = request(fixture, "session.delete",
					      payload);

	g_assert_false(clawt_ipc_frame_is_error(deleted));
}

static void
answer_drop(Fixture *fixture, AgentLink *link, JsonObject *drop,
	    gboolean dropped, const gchar *reason)
{
	JsonObject *body;
	const gchar *envelope;
	const gchar *session_key;
	g_autofree gchar *answer = NULL;

	envelope = json_object_get_string_member(drop, "id");
	body = json_object_get_object_member(drop, "payload");
	session_key = json_object_get_string_member(body, "session_key");
	g_assert_nonnull(envelope);
	g_assert_nonnull(session_key);

	answer = g_strdup_printf(
		"{\"v\":1,\"kind\":\"chat.session_dropped\",\"id\":\"%s\","
		"\"payload\":{\"session_key\":\"%s\",\"dropped\":%s,"
		"\"reason\":\"%s\"}}\n",
		envelope, session_key,
		dropped ? "true" : "false", reason);
	agent_write(link, answer);
	pump(fixture, 200);
}

/*
 * The agent is gone from the config, so the sweep has nobody to ask.
 * The deleted row is removed and nothing is sent.  A live link is not
 * opened: reload frees the config node the agent manager still holds,
 * and stopping that link reads it.  On d571809b the row stays.
 */
static void
test_deleted_row_removed_when_agent_leaves(void)
{
	Fixture fixture = { 0 };
	g_autofree gchar *sid = NULL;
	g_autoptr(ClawtSessionRow) row = NULL;

	fixture_setup(&fixture, "agents:\n  - id: alpha\n");
	sid = session_new_sid(&fixture, "alpha");
	delete_alpha(&fixture, sid);

	row = clawt_session_store_get(fixture.daemon->sessions, "alpha", sid);
	g_assert_nonnull(row);
	g_assert_true(row->deleted);
	g_clear_pointer(&row, clawt_session_row_free);

	g_assert_true(clawt_config_remove_agent(
		clawt_daemon_get_config(fixture.daemon), "alpha"));

	clawt_daemon_sessions_sweep(fixture.daemon, 0);

	row = clawt_session_store_get(fixture.daemon->sessions, "alpha", sid);
	g_assert_null(row);

	if (fixture.daemon->session_drops != NULL)
		g_assert_cmpuint(
			g_hash_table_size(fixture.daemon->session_drops),
			==, 0);

	fixture_teardown(&fixture);
}

/*
 * invalid is a refusal that will not change on the next ask.  The
 * deleted row goes.  On d571809b the row stays and the next sweep
 * asks again.
 */
static void
test_deleted_row_removed_on_invalid(void)
{
	Fixture fixture = { 0 };
	AgentLink link = { 0 };
	g_autofree gchar *sid = NULL;
	g_autoptr(JsonObject) drop = NULL;
	g_autoptr(ClawtSessionRow) row = NULL;

	fixture_setup(&fixture, "agents:\n  - id: alpha\n");
	sid = session_new_sid(&fixture, "alpha");
	agent_open(&fixture, &link, "alpha",
		   "\"session_key\",\"session_drop\"");
	{
		g_autoptr(JsonObject) welcome = read_kind(
			&fixture, &link, "control.welcome");

		g_assert_nonnull(welcome);
	}

	delete_alpha(&fixture, sid);
	drop = read_kind(&fixture, &link, "chat.session_drop");
	g_assert_nonnull(drop);
	answer_drop(&fixture, &link, drop, FALSE, "invalid");

	row = clawt_session_store_get(fixture.daemon->sessions, "alpha", sid);
	g_assert_null(row);

	agent_close(&link);
	fixture_teardown(&fixture);
}

/*
 * busy means the turn is still going.  The row stays deleted, and the
 * next sweep asks again.  On d571809b the row also stays; the second
 * sweep's drop is answered invalid here so this test still fails
 * there, where a refusal does not remove the row.
 */
static void
test_deleted_row_stays_on_busy(void)
{
	Fixture fixture = { 0 };
	AgentLink link = { 0 };
	g_autofree gchar *sid = NULL;
	g_autoptr(JsonObject) drop = NULL;
	g_autoptr(JsonObject) again = NULL;
	g_autoptr(ClawtSessionRow) row = NULL;

	fixture_setup(&fixture, "agents:\n  - id: alpha\n");
	sid = session_new_sid(&fixture, "alpha");
	agent_open(&fixture, &link, "alpha",
		   "\"session_key\",\"session_drop\"");
	{
		g_autoptr(JsonObject) welcome = read_kind(
			&fixture, &link, "control.welcome");

		g_assert_nonnull(welcome);
	}

	delete_alpha(&fixture, sid);
	drop = read_kind(&fixture, &link, "chat.session_drop");
	g_assert_nonnull(drop);
	answer_drop(&fixture, &link, drop, FALSE, "busy");

	row = clawt_session_store_get(fixture.daemon->sessions, "alpha", sid);
	g_assert_nonnull(row);
	g_assert_true(row->deleted);
	g_assert_cmpint(row->dropped_at, ==, 0);
	g_clear_pointer(&row, clawt_session_row_free);

	clawt_daemon_sessions_sweep(fixture.daemon, 0);
	again = read_kind(&fixture, &link, "chat.session_drop");
	g_assert_nonnull(again);
	answer_drop(&fixture, &link, again, FALSE, "invalid");

	row = clawt_session_store_get(fixture.daemon->sessions, "alpha", sid);
	g_assert_null(row);

	agent_close(&link);
	fixture_teardown(&fixture);
}

/*
 * VENTURE #416: every message in a session's room touched its row and,
 * for the operator's first words, renamed it -- SQLite on the daemon's
 * context.  Those are store jobs now: with the writer slowed, a message
 * is recorded at once and the session still has its default name; after
 * a flush it is named from what the operator said, and the room with it.
 *
 * clawt-test: serial /sessions/naming-off-the-loop
 * Its bound is on wall-clock time, which a loaded machine breaks,
 * so it runs alone after the parallel run (VENTURE #426).
 */
static void
test_session_naming_off_the_loop(void)
{
	Fixture fixture = { 0 };
	g_autoptr(ClawtMessage) message = NULL;
	g_autoptr(ClawtSessionRow) before = NULL;
	g_autoptr(ClawtSessionRow) after = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *sid = NULL;
	g_autofree gchar *room = NULL;
	gint64 start;

	fixture_setup(&fixture, "agents:\n  - id: alpha\n");
	sid = session_new_sid(&fixture, "alpha");
	room = clawt_session_room_id("alpha", sid);
	clawt_store_writer_flush();

	message = clawt_message_new(room, CLAWT_SESSION_OPERATOR,
	                            "Plan the quarterly offsite");
	clawt_store_writer_set_delay(200);
	start = g_get_monotonic_time();
	g_assert_true(clawt_mailbox_router_record(fixture.daemon->router, message,
	                                          &error));
	g_assert_no_error(error);
	g_assert_cmpint(g_get_monotonic_time() - start, <, 200 * 1000);

	before = clawt_session_store_get(fixture.daemon->sessions, "alpha", sid);
	g_assert_nonnull(before);
	g_assert_cmpstr(before->name, ==, CLAWT_SESSION_DEFAULT_NAME);

	clawt_store_writer_set_delay(0);
	clawt_store_writer_flush();
	pump(&fixture, 20);

	after = clawt_session_store_get(fixture.daemon->sessions, "alpha", sid);
	g_assert_nonnull(after);
	g_assert_cmpstr(after->name, !=, CLAWT_SESSION_DEFAULT_NAME);
	g_assert_nonnull(strstr(after->name, "offsite"));
	g_assert_cmpstr(clawt_room_get_name(clawt_room_manager_get(
		fixture.daemon->rooms, room)), ==, after->name);

	fixture_teardown(&fixture);
}

int
main(int argc, char *argv[])
{
	clawt_test_init(&argc, &argv);

	g_test_add_func("/sessions/sweep-after-hello", test_sweep_after_hello);
	g_test_add_func("/sessions/naming-off-the-loop",
	                test_session_naming_off_the_loop);
	g_test_add_func("/sessions/delete-drop-after-connect",
			test_delete_drop_after_connect);
	g_test_add_func("/sessions/drop-answer-ignores-other-agent",
			test_drop_answer_ignores_other_agent);
	g_test_add_func("/sessions/reset-fails-when-link-closes",
			test_reset_fails_when_link_closes);
	g_test_add_func("/sessions/new-refuses-without-session-key",
			test_new_refuses_without_session_key);
	g_test_add_func(
		"/sessions/restore-skips-unknown-and-archives-past-cap",
		test_restore_skips_unknown_and_archives_past_cap);
	g_test_add_func("/sessions/deleted-row-removed-when-agent-leaves",
			test_deleted_row_removed_when_agent_leaves);
	g_test_add_func("/sessions/deleted-row-removed-on-invalid",
			test_deleted_row_removed_on_invalid);
	g_test_add_func("/sessions/deleted-row-stays-on-busy",
			test_deleted_row_stays_on_busy);

	return g_test_run();
}
