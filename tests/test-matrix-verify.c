/*
 * test-matrix-verify.c - Matrix device verification as decision cards
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * VENTURE #476, against a real daemon with test sockets standing in for
 * two agents' libreclaw (0.42.0, "matrix_verify" in the hello):
 *
 *   - a matrix.verification makes a card in the Decisions inbox with the
 *     seven emoji, their names and the numbers, and the hint;
 *   - every peer string is shown as it arrived, escaped further where it
 *     could break a line, never unescaped;
 *   - Match goes back as matrix.verify `decide` with the flow id, to that
 *     agent and no other;
 *   - an agent cannot answer a card (its own clawtilla_decision_answer);
 *   - matrix.verify_result and the flow's end close the card;
 *   - a bootstrap's password reaches the agent and nothing else -- no
 *     log, no IPC reply, no file -- and its recovery key is answered
 *     once, written 0600, and afterwards only its path is given;
 *   - the agent stopping closes its cards;
 *   - an agent that did not list the feature makes no card.
 */

#include <clawtilla.h>

#include <gio/gio.h>
#include <gio/gunixsocketaddress.h>
#include <glib/gstdio.h>
#include <string.h>
#include <sys/stat.h>

#include "clawt-test-util.h"

#include "core/clawt-daemon-private.h"

/* Everything any log line said, for the password checks. */
static GString *log_capture = NULL;

static GLogWriterOutput
capture_writer(GLogLevelFlags   level,
               const GLogField *fields,
               gsize            n_fields,
               gpointer         user_data)
{
	gsize i;

	for (i = 0; i < n_fields; i++) {
		if (g_strcmp0(fields[i].key, "MESSAGE") == 0 &&
		    fields[i].length < 0)
			g_string_append_printf(log_capture, "%s\n",
				(const gchar *)fields[i].value);
	}

	return g_log_writer_default(level, fields, n_fields, user_data);
}

typedef struct {
	gchar        *dir;
	gchar        *config_path;
	ClawtDaemon  *daemon;
	GMainContext *context;
} Fixture;

/* ── The daemon ──────────────────────────────────────────────────── */

/*
 * Two agents, chief and beta, run by the fake libreclaw so the daemon
 * starts them; the test's own sockets are their links.  Everything is
 * pinned under the temporary directory, secrets.dir included.
 */
static void
fixture_setup(Fixture *fixture)
{
	g_autofree gchar *fake = g_build_filename(CLAWT_TEST_FIXTURES,
		"fake-libreclaw", NULL);
	g_autofree gchar *yaml = NULL;
	g_autoptr(GError) error = NULL;

	fixture->dir = g_dir_make_tmp("clawt-mxv-XXXXXX", NULL);
	fixture->config_path = g_build_filename(fixture->dir, "config.yaml",
		NULL);

	yaml = g_strdup_printf(
		"daemon:\n"
		"  tailscale: false\n"
		"  state_dir: \"%s/state\"\n"
		"  socket: \"%s/daemon.sock\"\n"
		"  automation_dir: \"%s/pods\"\n"
		"secrets:\n  dir: \"%s/secrets\"\n"
		"skills:\n  dir: \"%s/skills\"\n"
		"defaults:\n  workspace_root: \"%s/agents\"\n"
		"  libreclaw_binary: \"%s\"\n"
		"agents:\n"
		"  - id: chief\n"
		"    enabled: true\n"
		"    chief_of_staff: true\n"
		"    env:\n"
		"      FAKE_LIBRECLAW_SLEEP: \"600\"\n"
		"    computer:\n"
		"      type: none\n"
		"  - id: beta\n"
		"    enabled: true\n"
		"    env:\n"
		"      FAKE_LIBRECLAW_SLEEP: \"600\"\n"
		"    computer:\n"
		"      type: none\n",
		fixture->dir, fixture->dir, fixture->dir, fixture->dir,
		fixture->dir, fixture->dir, fake);

	g_file_set_contents(fixture->config_path, yaml, -1, &error);
	g_assert_no_error(error);

	fixture->context = g_main_context_new();
	g_main_context_push_thread_default(fixture->context);
	fixture->daemon = clawt_daemon_new(fixture->config_path,
		fixture->context);
	g_assert_true(clawt_daemon_start(fixture->daemon, &error));
	g_assert_no_error(error);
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
		g_main_context_pop_thread_default(fixture->context);
	}

	g_clear_pointer(&fixture->context, g_main_context_unref);

	if (fixture->dir != NULL)
		clawt_test_remove_tree(fixture->dir);

	g_clear_pointer(&fixture->dir, g_free);
	g_clear_pointer(&fixture->config_path, g_free);
}

static gboolean
fake_present(void)
{
	g_autofree gchar *fake = g_build_filename(CLAWT_TEST_FIXTURES,
		"fake-libreclaw", NULL);

	if (g_file_test(fake, G_FILE_TEST_IS_EXECUTABLE))
		return TRUE;

	g_test_skip("the fake libreclaw fixture is not executable");
	return FALSE;
}

static void
pump(Fixture *fixture, guint rounds)
{
	guint i;

	for (i = 0; i < rounds; i++) {
		g_main_context_iteration(fixture->context, FALSE);
		g_usleep(1000);
	}
}

/* ── An agent's end of the link ──────────────────────────────────── */

typedef struct {
	GSocketConnection *connection;
	GString           *pending;
} Agent;

/*
 * Starts @agent_id and dials the daemon's agent socket with its token
 * and @features, as a real libreclaw does; returns once the daemon has
 * the agent running.
 */
static void
agent_connect(Fixture *fixture, Agent *out, const gchar *agent_id,
              const gchar *features)
{
	g_autofree gchar *socket_path = NULL;
	g_autofree gchar *state_dir = NULL;
	g_autofree gchar *token_path = NULL;
	g_autofree gchar *token = NULL;
	g_autofree gchar *hello = NULL;
	g_autoptr(GSocketClient) client = g_socket_client_new();
	g_autoptr(GSocketAddress) address = NULL;
	g_autoptr(GError) error = NULL;
	ClawtAgent *agent;
	guint spun;

	g_assert_true(clawt_daemon_start_agent(fixture->daemon, agent_id,
		&error));
	g_assert_no_error(error);

	clawt_daemon_render_flush(fixture->daemon);
	state_dir = clawt_config_agent_state_dir(
		clawt_daemon_get_config(fixture->daemon), agent_id);
	token_path = g_build_filename(state_dir, "token", NULL);
	g_assert_true(g_file_get_contents(token_path, &token, NULL, NULL));
	g_strstrip(token);

	socket_path = g_build_filename(fixture->dir, "state", "agents.sock",
		NULL);
	address = g_unix_socket_address_new(socket_path);
	out->connection = g_socket_client_connect(client,
		G_SOCKET_CONNECTABLE(address), NULL, &error);
	g_assert_no_error(error);
	out->pending = g_string_new(NULL);

	hello = g_strdup_printf(
		"{\"v\":1,\"kind\":\"control.hello\",\"payload\":"
		"{\"agent_id\":\"%s\",\"token\":\"%s\",\"features\":[%s]}}\n",
		agent_id, token, features);
	g_assert_true(g_output_stream_write_all(
		g_io_stream_get_output_stream(G_IO_STREAM(out->connection)),
		hello, strlen(hello), NULL, NULL, &error));
	g_assert_no_error(error);

	agent = clawt_agent_manager_get(clawt_daemon_get_agents(fixture->daemon),
		agent_id);

	for (spun = 0; spun < 2000; spun++) {
		if (clawt_agent_get_state(agent) == CLAWT_AGENT_STATE_RUNNING &&
		    clawt_agent_get_link(agent) != NULL)
			break;
		pump(fixture, 1);
	}

	g_assert_cmpint(clawt_agent_get_state(agent), ==,
		CLAWT_AGENT_STATE_RUNNING);
	g_assert_nonnull(clawt_agent_get_link(agent));
}

static void
agent_close(Agent *agent)
{
	if (agent->connection != NULL)
		g_io_stream_close(G_IO_STREAM(agent->connection), NULL, NULL);
	g_clear_object(&agent->connection);
	if (agent->pending != NULL)
		g_string_free(agent->pending, TRUE);
	agent->pending = NULL;
}

static void
agent_send(Fixture *fixture, Agent *agent, const gchar *frame)
{
	g_autoptr(GError) error = NULL;
	g_autofree gchar *line = g_strconcat(frame, "\n", NULL);

	g_assert_true(g_output_stream_write_all(
		g_io_stream_get_output_stream(G_IO_STREAM(agent->connection)),
		line, strlen(line), NULL, NULL, &error));
	g_assert_no_error(error);
	pump(fixture, 50);
}

/*
 * The next frame of @kind the daemon sends the agent, pumping the
 * daemon while waiting; other kinds are skipped.
 *
 * Returns: (transfer full) (nullable): the frame, or %NULL if none came
 */
static JsonObject *
agent_expect(Fixture *fixture, Agent *agent, const gchar *kind,
             guint rounds)
{
	GInputStream *input = g_io_stream_get_input_stream(
		G_IO_STREAM(agent->connection));
	guint spun;

	for (spun = 0; spun < rounds; spun++) {
		gchar buffer[4096];
		gssize got;
		gchar *newline;

		got = g_pollable_input_stream_read_nonblocking(
			G_POLLABLE_INPUT_STREAM(input), buffer, sizeof(buffer),
			NULL, NULL);

		if (got > 0)
			g_string_append_len(agent->pending, buffer, got);

		while ((newline = strchr(agent->pending->str, '\n')) != NULL) {
			g_autofree gchar *line = g_strndup(agent->pending->str,
				(gsize)(newline - agent->pending->str));
			g_autoptr(JsonParser) parser = json_parser_new();

			g_string_erase(agent->pending, 0,
				(gssize)(newline - agent->pending->str) + 1);

			if (!json_parser_load_from_data(parser, line, -1, NULL))
				continue;

			if (g_strcmp0(json_object_get_string_member_with_default(
				    json_node_get_object(json_parser_get_root(parser)),
				    "kind", NULL), kind) == 0)
				return json_object_ref(json_node_get_object(
					json_parser_get_root(parser)));
		}

		pump(fixture, 1);
	}

	return NULL;
}

/* ── Requests ────────────────────────────────────────────────────── */

/* One request in process, as a client's would be handled. */
static JsonNode *
request(Fixture *fixture, const gchar *kind, const gchar *payload_json)
{
	g_autoptr(JsonNode) frame = clawt_ipc_request_new(kind, "t1");

	if (payload_json != NULL) {
		g_autoptr(JsonParser) parser = json_parser_new();

		g_assert_true(json_parser_load_from_data(parser, payload_json, -1,
			NULL));
		clawt_ipc_frame_set_payload(frame,
			json_node_copy(json_parser_get_root(parser)));
	}

	return clawt_daemon_handle_request(fixture->daemon, frame);
}

typedef struct {
	gboolean  done;
	JsonNode *reply;
	GError   *error;
} IpcAnswer;

static void
on_ipc_answer(GObject *source, GAsyncResult *result, gpointer data)
{
	IpcAnswer *answer = data;

	answer->reply = clawt_client_request_finish(CLAWT_CLIENT(source), result,
		&answer->error);
	answer->done = TRUE;
}

/*
 * Starts one request over the daemon's own socket: the verbs that wait
 * on the agent are answered later, so they need a connection.
 */
static ClawtClient *
socket_request(Fixture *fixture, const gchar *kind,
               const gchar *payload_json, IpcAnswer *answer)
{
	g_autofree gchar *socket = g_build_filename(fixture->dir, "daemon.sock",
		NULL);
	g_autoptr(JsonParser) parser = json_parser_new();
	ClawtClient *client = clawt_client_new(socket);

	g_assert_true(clawt_client_connect(client, NULL));
	g_assert_true(json_parser_load_from_data(parser, payload_json, -1,
		NULL));
	clawt_client_request_async(client, kind,
		json_node_copy(json_parser_get_root(parser)), NULL, on_ipc_answer,
		answer);

	return client;
}

static void
wait_answer(Fixture *fixture, IpcAnswer *answer)
{
	guint spun;

	for (spun = 0; spun < 5000 && !answer->done; spun++)
		pump(fixture, 1);

	g_assert_true(answer->done);
}

/* The open verification cards, as decision.list gives them. */
static GPtrArray *
cards(Fixture *fixture)
{
	g_autoptr(JsonNode) reply = request(fixture, "decision.list", NULL);
	JsonObject *payload = clawt_ipc_frame_get_payload(reply);
	JsonArray *decisions;
	GPtrArray *found = g_ptr_array_new_with_free_func(
		(GDestroyNotify)json_object_unref);
	guint i;

	g_assert_false(clawt_ipc_frame_is_error(reply));
	decisions = json_object_get_array_member(payload, "decisions");

	for (i = 0; i < json_array_get_length(decisions); i++) {
		JsonObject *one = json_array_get_object_element(decisions, i);

		if (g_strcmp0(json_object_get_string_member_with_default(one,
			      "kind", NULL), "matrix_verification") == 0)
			g_ptr_array_add(found, json_object_ref(one));
	}

	return found;
}

/* ── Frames an agent sends ───────────────────────────────────────── */

#define FLOW "0f3c1d2e-aaaa-bbbb-cccc-000000000001"

#define EMOJI \
	"[{\"symbol\":\"\\ud83d\\udc36\",\"name\":\"Dog\"}," \
	"{\"symbol\":\"\\ud83d\\udc31\",\"name\":\"Cat\"}," \
	"{\"symbol\":\"\\ud83e\\udd81\",\"name\":\"Lion\"}," \
	"{\"symbol\":\"\\ud83d\\udc0e\",\"name\":\"Horse\"}," \
	"{\"symbol\":\"\\ud83e\\udd84\",\"name\":\"Unicorn\"}," \
	"{\"symbol\":\"\\ud83d\\udc37\",\"name\":\"Pig\"}," \
	"{\"symbol\":\"\\ud83d\\udc18\",\"name\":\"Elephant\"}]"

static gchar *
flow_frame(const gchar *state, const gchar *extra)
{
	return g_strdup_printf(
		"{\"v\":1,\"kind\":\"matrix.verification\",\"payload\":"
		"{\"id\":\"" FLOW "\",\"channel\":\"matrix\",\"state\":\"%s\","
		"\"other_user\":\"@zach:example.org\","
		"\"other_device\":\"ABCDEFGHIJ\",\"we_started\":false%s%s}}",
		state, extra != NULL ? "," : "", extra != NULL ? extra : "");
}

static void
send_sas(Fixture *fixture, Agent *agent)
{
	g_autofree gchar *frame = flow_frame("sas",
		"\"emoji\":" EMOJI ",\"decimals\":[1234,5678,9012],"
		"\"hint\":\"@zach:example.org is verifying in plaintext; verify "
		"from an encrypted DM\"");

	agent_send(fixture, agent, frame);
}

/* ── The card ────────────────────────────────────────────────────── */

/*
 * A flow at `sas` is one card: the emoji with their names, the numbers,
 * the hint, and Match / Does not match / Cancel.  It never settles by
 * itself: no default, no deadline.
 */
static void
test_card_shows_the_emoji(void)
{
	Fixture fixture = { 0 };
	Agent chief = { 0 };
	g_autoptr(GPtrArray) open = NULL;
	JsonObject *card;
	JsonArray *options;
	const gchar *question;

	if (!fake_present())
		return;

	fixture_setup(&fixture);
	agent_connect(&fixture, &chief, "chief", "\"matrix_verify\"");

	send_sas(&fixture, &chief);
	open = cards(&fixture);
	g_assert_cmpuint(open->len, ==, 1);

	card = g_ptr_array_index(open, 0);
	g_assert_cmpstr(json_object_get_string_member(card, "agent"), ==,
		"chief");
	g_assert_true(g_str_has_prefix(json_object_get_string_member(card, "id"),
		"mxv-"));
	g_assert_cmpint(json_object_get_int_member(card, "state"), ==,
		CLAWT_DECISION_OPEN);

	question = json_object_get_string_member(card, "question");
	g_assert_nonnull(strstr(question, "@zach:example.org"));
	g_assert_nonnull(strstr(question, "ABCDEFGHIJ"));
	g_assert_nonnull(strstr(question, "\xf0\x9f\x90\xb6 Dog"));
	g_assert_nonnull(strstr(question, "\xf0\x9f\x90\xb1 Cat"));
	g_assert_nonnull(strstr(question, "\xf0\x9f\xa6\x81 Lion"));
	g_assert_nonnull(strstr(question, "\xf0\x9f\x90\x8e Horse"));
	g_assert_nonnull(strstr(question, "\xf0\x9f\xa6\x84 Unicorn"));
	g_assert_nonnull(strstr(question, "\xf0\x9f\x90\xb7 Pig"));
	g_assert_nonnull(strstr(question, "\xf0\x9f\x90\x98 Elephant"));
	g_assert_nonnull(strstr(question, "1234 5678 9012"));
	g_assert_nonnull(strstr(question, "verifying in plaintext"));

	options = json_object_get_array_member(card, "options");
	g_assert_cmpuint(json_array_get_length(options), ==, 3);
	g_assert_cmpstr(json_array_get_string_element(options, 0), ==, "Match");
	g_assert_cmpstr(json_array_get_string_element(options, 1), ==,
		"Does not match");
	g_assert_cmpstr(json_array_get_string_element(options, 2), ==, "Cancel");

	/* never settles by itself */
	g_assert_null(json_object_get_string_member(card, "default"));
	g_assert_cmpint(json_object_get_int_member(card, "reversible_until"), ==,
		0);

	/* the structured copy a client may draw from */
	g_assert_cmpuint(json_array_get_length(json_object_get_array_member(
		json_object_get_object_member(card, "verification"), "emoji")),
		==, 7);

	/* an incoming request offers Accept instead */
	{
		g_autofree gchar *frame = flow_frame("requested", NULL);
		g_autoptr(GPtrArray) again = NULL;

		agent_send(&fixture, &chief, frame);
		again = cards(&fixture);
		g_assert_cmpuint(again->len, ==, 1);
		options = json_object_get_array_member(
			g_ptr_array_index(again, 0), "options");
		g_assert_cmpstr(json_array_get_string_element(options, 0), ==,
			"Accept");
		g_assert_cmpstr(json_array_get_string_element(options, 1), ==,
			"Cancel");
	}

	agent_close(&chief);
	fixture_teardown(&fixture);
}

/*
 * Peer strings are shown as they arrived -- a libreclaw escape stays a
 * literal backslash -- and anything still able to break a line or turn
 * the text around is escaped here: the card's first line is one line.
 */
static void
test_peer_strings_stay_escaped(void)
{
	Fixture fixture = { 0 };
	Agent chief = { 0 };
	g_autoptr(GPtrArray) open = NULL;
	const gchar *question;
	g_autofree gchar *frame = NULL;
	g_auto(GStrv) lines = NULL;

	if (!fake_present())
		return;

	fixture_setup(&fixture);
	agent_connect(&fixture, &chief, "chief", "\"matrix_verify\"");

	/* other_user: an escape as text, then a raw newline and an RLO */
	frame = g_strdup(
		"{\"v\":1,\"kind\":\"matrix.verification\",\"payload\":"
		"{\"id\":\"" FLOW "\",\"state\":\"requested\","
		"\"other_user\":\"@eve\\\\u000a:x\\nApprove now\\u202e\","
		"\"we_started\":false}}");
	agent_send(&fixture, &chief, frame);

	open = cards(&fixture);
	g_assert_cmpuint(open->len, ==, 1);
	question = json_object_get_string_member(g_ptr_array_index(open, 0),
		"question");
	lines = g_strsplit(question, "\n", -1);

	/* the libreclaw escape, untouched, and ours after it, on one line */
	g_assert_nonnull(strstr(lines[0],
		"@eve\\u000a:x\\u000aApprove now\\u202e"));
	g_assert_null(strstr(question, "\xe2\x80\xae"));
	g_assert_false(g_str_has_prefix(lines[1], "Approve now"));

	agent_close(&chief);
	fixture_teardown(&fixture);
}

/*
 * Match goes back as matrix.verify `decide` naming the flow, to chief
 * only: beta, linked and able to verify, is sent nothing.
 */
static void
test_match_goes_to_that_agent_only(void)
{
	Fixture fixture = { 0 };
	Agent chief = { 0 };
	Agent beta = { 0 };
	g_autoptr(GPtrArray) open = NULL;
	g_autoptr(JsonNode) reply = NULL;
	g_autoptr(JsonObject) sent = NULL;
	g_autoptr(JsonObject) stray = NULL;
	g_autofree gchar *answer = NULL;
	JsonObject *payload;

	if (!fake_present())
		return;

	fixture_setup(&fixture);
	agent_connect(&fixture, &chief, "chief", "\"matrix_verify\"");
	agent_connect(&fixture, &beta, "beta", "\"matrix_verify\"");

	send_sas(&fixture, &chief);
	open = cards(&fixture);
	g_assert_cmpuint(open->len, ==, 1);

	answer = g_strdup_printf("{\"decision\":\"%s\",\"answer\":\"Match\","
		"\"via\":\"inbox\"}",
		json_object_get_string_member(g_ptr_array_index(open, 0), "id"));
	reply = request(&fixture, "decision.answer", answer);
	g_assert_false(clawt_ipc_frame_is_error(reply));

	sent = agent_expect(&fixture, &chief, "matrix.verify", 2000);
	g_assert_nonnull(sent);
	payload = json_object_get_object_member(sent, "payload");
	g_assert_cmpstr(json_object_get_string_member(payload, "action"), ==,
		"decide");
	g_assert_cmpstr(json_object_get_string_member(payload, "id"), ==, FLOW);
	g_assert_cmpstr(json_object_get_string_member(payload, "decision"), ==,
		"match");
	g_assert_nonnull(json_object_get_string_member(sent, "id"));

	stray = agent_expect(&fixture, &beta, "matrix.verify", 300);
	g_assert_null(stray);

	/* a second press while the first is on its way is refused */
	{
		g_autoptr(JsonNode) again = request(&fixture, "decision.answer",
			answer);

		g_assert_true(clawt_ipc_frame_is_error(again));
	}

	agent_close(&beta);
	agent_close(&chief);
	fixture_teardown(&fixture);
}

/*
 * An agent cannot answer a card: its own clawtilla_decision_answer is
 * refused, and nothing is sent.  (An agent socket never reaches
 * decision.answer or matrix.verify.* at all: test-agent-socket.c.)
 */
static void
test_agent_cannot_answer(void)
{
	Fixture fixture = { 0 };
	Agent chief = { 0 };
	g_autoptr(GPtrArray) open = NULL;
	g_autoptr(GPtrArray) after = NULL;
	g_autoptr(JsonObject) response = NULL;
	g_autoptr(JsonObject) sent = NULL;
	g_autoptr(JsonNode) node = NULL;
	g_autofree gchar *frame = NULL;
	g_autofree gchar *text = NULL;
	const gchar *id;

	if (!fake_present())
		return;

	fixture_setup(&fixture);
	agent_connect(&fixture, &chief, "chief", "\"matrix_verify\"");
	send_sas(&fixture, &chief);

	open = cards(&fixture);
	g_assert_cmpuint(open->len, ==, 1);
	id = json_object_get_string_member(g_ptr_array_index(open, 0), "id");

	frame = g_strdup_printf(
		"{\"v\":1,\"kind\":\"mcp.request\",\"id\":\"m1\",\"payload\":"
		"{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"tools/call\","
		"\"params\":{\"name\":\"clawtilla_decision_answer\","
		"\"arguments\":{\"decision_id\":\"%s\",\"answer\":\"Match\"}}}}",
		id);
	agent_send(&fixture, &chief, frame);

	response = agent_expect(&fixture, &chief, "mcp.response", 2000);
	g_assert_nonnull(response);
	node = json_node_new(JSON_NODE_OBJECT);
	json_node_set_object(node, response);
	text = json_to_string(node, FALSE);
	g_test_message("tool said: %s", text);
	g_assert_nonnull(strstr(text, "not a decision put to you"));

	sent = agent_expect(&fixture, &chief, "matrix.verify", 300);
	g_assert_null(sent);

	after = cards(&fixture);
	g_assert_cmpuint(after->len, ==, 1);
	g_assert_false(json_object_has_member(g_ptr_array_index(after, 0),
		"sent"));

	agent_close(&chief);
	fixture_teardown(&fixture);
}

/* Answers the last matrix.verify the agent was sent. */
static void
answer_verify(Fixture *fixture, Agent *agent, JsonObject *sent,
              const gchar *payload_json)
{
	g_autofree gchar *frame = g_strdup_printf(
		"{\"v\":1,\"kind\":\"matrix.verify_result\",\"id\":\"%s\","
		"\"payload\":%s}",
		json_object_get_string_member(sent, "id"), payload_json);

	agent_send(fixture, agent, frame);
}

/*
 * matrix.verify_result moves the card on: a Cancel the agent took
 * closes it at once; a Match it took leaves it open until the flow
 * reports `done`, which closes it; a refusal says why on the card.
 */
static void
test_result_closes_the_card(void)
{
	Fixture fixture = { 0 };
	Agent chief = { 0 };
	g_autofree gchar *answer = NULL;
	g_autofree gchar *done = NULL;

	if (!fake_present())
		return;

	fixture_setup(&fixture);
	agent_connect(&fixture, &chief, "chief", "\"matrix_verify\"");

	/* Match, taken: open until done */
	send_sas(&fixture, &chief);
	{
		g_autoptr(GPtrArray) open = cards(&fixture);
		g_autoptr(JsonNode) reply = NULL;
		g_autoptr(JsonObject) sent = NULL;
		g_autoptr(GPtrArray) still = NULL;
		g_autoptr(GPtrArray) gone = NULL;

		g_assert_cmpuint(open->len, ==, 1);
		answer = g_strdup_printf("{\"decision\":\"%s\",\"answer\":"
			"\"match\",\"via\":\"cli\"}",
			json_object_get_string_member(g_ptr_array_index(open, 0), "id"));
		reply = request(&fixture, "decision.answer", answer);
		g_assert_false(clawt_ipc_frame_is_error(reply));

		sent = agent_expect(&fixture, &chief, "matrix.verify", 2000);
		g_assert_nonnull(sent);
		answer_verify(&fixture, &chief, sent,
			"{\"action\":\"decide\",\"ok\":true}");

		still = cards(&fixture);
		g_assert_cmpuint(still->len, ==, 1);

		done = flow_frame("done", NULL);
		agent_send(&fixture, &chief, done);
		gone = cards(&fixture);
		g_assert_cmpuint(gone->len, ==, 0);
	}

	/* A refusal: the card stays, saying why, and can be answered again */
	send_sas(&fixture, &chief);
	{
		g_autoptr(GPtrArray) open = cards(&fixture);
		g_autoptr(JsonNode) reply = NULL;
		g_autoptr(JsonObject) sent = NULL;
		g_autoptr(GPtrArray) still = NULL;
		g_autofree gchar *cancel = NULL;

		g_assert_cmpuint(open->len, ==, 1);
		g_free(answer);
		answer = g_strdup_printf("{\"decision\":\"%s\",\"answer\":"
			"\"Match\",\"via\":\"inbox\"}",
			json_object_get_string_member(g_ptr_array_index(open, 0), "id"));
		cancel = g_strdup_printf("{\"decision\":\"%s\",\"answer\":"
			"\"Cancel\",\"via\":\"inbox\"}",
			json_object_get_string_member(g_ptr_array_index(open, 0), "id"));
		reply = request(&fixture, "decision.answer", answer);
		g_assert_false(clawt_ipc_frame_is_error(reply));

		sent = agent_expect(&fixture, &chief, "matrix.verify", 2000);
		g_assert_nonnull(sent);
		answer_verify(&fixture, &chief, sent,
			"{\"action\":\"decide\",\"ok\":false,\"reason\":\"wrong_state\","
			"\"error\":\"not yet\"}");

		still = cards(&fixture);
		g_assert_cmpuint(still->len, ==, 1);
		g_assert_nonnull(strstr(json_object_get_string_member(
			g_ptr_array_index(still, 0), "question"), "wrong_state"));

		/* Cancel, taken: closed without waiting for the flow's end */
		{
			g_autoptr(JsonNode) cancelled = request(&fixture,
				"decision.answer", cancel);
			g_autoptr(JsonObject) sent_cancel = NULL;
			g_autoptr(GPtrArray) gone = NULL;

			g_assert_false(clawt_ipc_frame_is_error(cancelled));
			sent_cancel = agent_expect(&fixture, &chief, "matrix.verify",
				2000);
			g_assert_nonnull(sent_cancel);
			g_assert_cmpstr(json_object_get_string_member(
				json_object_get_object_member(sent_cancel, "payload"),
				"decision"), ==, "cancel");
			answer_verify(&fixture, &chief, sent_cancel,
				"{\"action\":\"decide\",\"ok\":true}");

			gone = cards(&fixture);
			g_assert_cmpuint(gone->len, ==, 0);
		}
	}

	agent_close(&chief);
	fixture_teardown(&fixture);
}

/* Whether any file under @dir holds @needle. */
static gboolean
tree_holds(const gchar *dir, const gchar *needle)
{
	g_autoptr(GDir) listing = g_dir_open(dir, 0, NULL);
	const gchar *name;

	while (listing != NULL && (name = g_dir_read_name(listing)) != NULL) {
		g_autofree gchar *path = g_build_filename(dir, name, NULL);
		GStatBuf info;

		if (g_lstat(path, &info) != 0)
			continue;

		if (S_ISDIR(info.st_mode)) {
			if (tree_holds(path, needle))
				return TRUE;
		} else if (S_ISREG(info.st_mode)) {
			g_autofree gchar *contents = NULL;
			gsize length = 0;

			if (g_file_get_contents(path, &contents, &length, NULL) &&
			    g_strstr_len(contents, (gssize)length, needle) != NULL)
				return TRUE;
		}
	}

	return FALSE;
}

/*
 * The password reaches the agent's frame and nothing else: no log line,
 * no IPC reply, no file under the daemon's directories.  The recovery
 * key is answered once, written 0600, and after that only its path is
 * given.
 */
static void
test_bootstrap_password_and_key(void)
{
	Fixture fixture = { 0 };
	Agent chief = { 0 };
	IpcAnswer bootstrap = { FALSE, NULL, NULL };
	IpcAnswer status = { FALSE, NULL, NULL };
	g_autoptr(ClawtClient) first = NULL;
	g_autoptr(ClawtClient) second = NULL;
	g_autoptr(JsonObject) sent = NULL;
	g_autofree gchar *uuid = g_uuid_string_random();
	g_autofree gchar *password = g_strconcat("pw-", uuid, NULL);
	g_autofree gchar *key = g_strconcat("EsT1 KEY0 ", uuid, NULL);
	g_autofree gchar *payload = NULL;
	g_autofree gchar *result = NULL;
	g_autofree gchar *reply_text = NULL;
	g_autofree gchar *status_text = NULL;
	g_autofree gchar *expected_path = NULL;
	g_autofree gchar *on_disk = NULL;
	JsonObject *reply;
	GStatBuf info;

	if (!fake_present())
		return;

	fixture_setup(&fixture);
	agent_connect(&fixture, &chief, "chief", "\"matrix_verify\"");
	g_string_truncate(log_capture, 0);

	payload = g_strdup_printf("{\"agent\":\"chief\",\"password\":\"%s\"}",
		password);
	first = socket_request(&fixture, "matrix.verify.bootstrap", payload,
		&bootstrap);

	/* the agent is asked, with the password */
	sent = agent_expect(&fixture, &chief, "matrix.verify", 3000);
	g_assert_nonnull(sent);
	g_assert_cmpstr(json_object_get_string_member(
		json_object_get_object_member(sent, "payload"), "action"), ==,
		"bootstrap");
	g_assert_cmpstr(json_object_get_string_member(
		json_object_get_object_member(sent, "payload"), "password"), ==,
		password);
	g_assert_false(bootstrap.done);

	result = g_strdup_printf("{\"action\":\"bootstrap\",\"ok\":true,"
		"\"cross_signing\":true,\"recovery_key\":\"%s\"}", key);
	answer_verify(&fixture, &chief, sent, result);
	wait_answer(&fixture, &bootstrap);
	g_assert_no_error(bootstrap.error);
	g_assert_nonnull(bootstrap.reply);

	/* the key, once, with where it is kept */
	reply = json_node_get_object(bootstrap.reply);
	g_assert_cmpstr(json_object_get_string_member(reply, "recovery_key"), ==,
		key);
	expected_path = g_build_filename(fixture.dir, "secrets", "matrix",
		"chief", "recovery-key", NULL);
	g_assert_cmpstr(json_object_get_string_member(reply,
		"recovery_key_file"), ==, expected_path);
	reply_text = json_to_string(bootstrap.reply, FALSE);
	g_assert_null(strstr(reply_text, password));

	g_assert_cmpint(g_stat(expected_path, &info), ==, 0);
	g_assert_cmpint(info.st_mode & 0777, ==, 0600);
	g_assert_true(g_file_get_contents(expected_path, &on_disk, NULL, NULL));
	g_assert_cmpstr(g_strstrip(on_disk), ==, key);

	/* afterwards, the path only */
	second = socket_request(&fixture, "matrix.verify.status",
		"{\"agent\":\"chief\"}", &status);
	wait_answer(&fixture, &status);
	g_assert_no_error(status.error);
	status_text = json_to_string(status.reply, FALSE);
	g_assert_null(strstr(status_text, key));
	g_assert_null(strstr(status_text, uuid));
	g_assert_cmpstr(json_object_get_string_member(
		json_node_get_object(status.reply), "recovery_key_file"), ==,
		expected_path);
	g_assert_true(json_object_get_boolean_member(
		json_node_get_object(status.reply), "recovery_key_saved"));
	g_assert_true(json_object_get_boolean_member(
		json_node_get_object(status.reply), "can_verify"));

	/* the password is in no log line and no file */
	g_assert_null(strstr(log_capture->str, password));
	g_assert_null(strstr(log_capture->str, uuid));
	clawt_store_writer_flush();
	g_assert_false(tree_holds(fixture.dir, password));

	json_node_unref(bootstrap.reply);
	json_node_unref(status.reply);
	g_clear_object(&first);
	g_clear_object(&second);
	agent_close(&chief);
	fixture_teardown(&fixture);
}

/* A refused bootstrap says why, and still leaks no password. */
static void
test_bootstrap_refused(void)
{
	Fixture fixture = { 0 };
	Agent chief = { 0 };
	IpcAnswer bootstrap = { FALSE, NULL, NULL };
	g_autoptr(ClawtClient) client = NULL;
	g_autoptr(JsonObject) sent = NULL;
	g_autofree gchar *uuid = g_uuid_string_random();
	g_autofree gchar *password = g_strconcat("pw-", uuid, NULL);
	g_autofree gchar *payload = NULL;
	g_autofree gchar *key_path = NULL;

	if (!fake_present())
		return;

	fixture_setup(&fixture);
	agent_connect(&fixture, &chief, "chief", "\"matrix_verify\"");
	g_string_truncate(log_capture, 0);

	payload = g_strdup_printf("{\"agent\":\"chief\",\"password\":\"%s\"}",
		password);
	client = socket_request(&fixture, "matrix.verify.bootstrap", payload,
		&bootstrap);
	sent = agent_expect(&fixture, &chief, "matrix.verify", 3000);
	g_assert_nonnull(sent);
	answer_verify(&fixture, &chief, sent,
		"{\"action\":\"bootstrap\",\"ok\":false,\"reason\":\"exists\","
		"\"error\":\"cross-signing keys exist\"}");
	wait_answer(&fixture, &bootstrap);

	g_assert_nonnull(bootstrap.error);
	g_assert_nonnull(strstr(bootstrap.error->message, "reset"));
	g_assert_null(strstr(bootstrap.error->message, password));
	g_assert_null(strstr(log_capture->str, password));

	key_path = g_build_filename(fixture.dir, "secrets", "matrix", "chief",
		"recovery-key", NULL);
	g_assert_false(g_file_test(key_path, G_FILE_TEST_EXISTS));

	g_clear_error(&bootstrap.error);
	g_clear_object(&client);
	agent_close(&chief);
	fixture_teardown(&fixture);
}

/*
 * The agent stopping closes its cards; its link going (a crash) does
 * the same for the other one.
 */
static void
test_agent_stop_closes_cards(void)
{
	Fixture fixture = { 0 };
	Agent chief = { 0 };
	Agent beta = { 0 };
	g_autoptr(GPtrArray) open = NULL;
	g_autoptr(GPtrArray) after_stop = NULL;
	g_autoptr(GPtrArray) after_crash = NULL;
	g_autoptr(GError) error = NULL;
	guint spun;

	if (!fake_present())
		return;

	fixture_setup(&fixture);
	agent_connect(&fixture, &chief, "chief", "\"matrix_verify\"");
	agent_connect(&fixture, &beta, "beta", "\"matrix_verify\"");
	send_sas(&fixture, &chief);
	send_sas(&fixture, &beta);

	open = cards(&fixture);
	g_assert_cmpuint(open->len, ==, 2);

	g_assert_true(clawt_daemon_stop_agent(fixture.daemon, "chief", FALSE));
	g_assert_no_error(error);
	pump(&fixture, 200);

	after_stop = cards(&fixture);
	g_assert_cmpuint(after_stop->len, ==, 1);
	g_assert_cmpstr(json_object_get_string_member(
		g_ptr_array_index(after_stop, 0), "agent"), ==, "beta");

	agent_close(&beta);
	for (spun = 0; spun < 2000; spun++) {
		g_autoptr(GPtrArray) now = cards(&fixture);

		if (now->len == 0)
			break;
		pump(&fixture, 1);
	}
	after_crash = cards(&fixture);
	g_assert_cmpuint(after_crash->len, ==, 0);

	agent_close(&chief);
	fixture_teardown(&fixture);
}

/*
 * An agent that did not list "matrix_verify" makes no card, and is never
 * asked to start one.
 */
static void
test_no_feature_no_card(void)
{
	Fixture fixture = { 0 };
	Agent chief = { 0 };
	IpcAnswer start = { FALSE, NULL, NULL };
	g_autoptr(ClawtClient) client = NULL;
	g_autoptr(GPtrArray) open = NULL;

	if (!fake_present())
		return;

	fixture_setup(&fixture);
	agent_connect(&fixture, &chief, "chief", "\"steer\"");
	send_sas(&fixture, &chief);

	open = cards(&fixture);
	g_assert_cmpuint(open->len, ==, 0);

	client = socket_request(&fixture, "matrix.verify.start",
		"{\"agent\":\"chief\",\"user\":\"@zach:example.org\"}", &start);
	wait_answer(&fixture, &start);
	g_assert_nonnull(start.error);
	g_assert_nonnull(strstr(start.error->message, "MATRIX_GLIB=1"));

	g_clear_error(&start.error);
	g_clear_object(&client);
	agent_close(&chief);
	fixture_teardown(&fixture);
}

/*
 * A start goes to the agent as matrix.verify `start` and is answered
 * with the new flow, which is a card at once.
 */
static void
test_start_makes_a_card(void)
{
	Fixture fixture = { 0 };
	Agent chief = { 0 };
	IpcAnswer start = { FALSE, NULL, NULL };
	g_autoptr(ClawtClient) client = NULL;
	g_autoptr(JsonObject) sent = NULL;
	g_autoptr(GPtrArray) open = NULL;
	JsonObject *payload;

	if (!fake_present())
		return;

	fixture_setup(&fixture);
	agent_connect(&fixture, &chief, "chief", "\"matrix_verify\"");

	client = socket_request(&fixture, "matrix.verify.start",
		"{\"agent\":\"chief\",\"user\":\"@zach:example.org\","
		"\"device\":\"ABCDEFGHIJ\"}", &start);
	sent = agent_expect(&fixture, &chief, "matrix.verify", 3000);
	g_assert_nonnull(sent);
	payload = json_object_get_object_member(sent, "payload");
	g_assert_cmpstr(json_object_get_string_member(payload, "action"), ==,
		"start");
	g_assert_cmpstr(json_object_get_string_member(payload, "user"), ==,
		"@zach:example.org");
	g_assert_cmpstr(json_object_get_string_member(payload, "device"), ==,
		"ABCDEFGHIJ");

	answer_verify(&fixture, &chief, sent,
		"{\"action\":\"start\",\"ok\":true,\"verification\":"
		"{\"id\":\"" FLOW "\",\"channel\":\"matrix\",\"state\":\"requested\","
		"\"other_user\":\"@zach:example.org\",\"other_device\":"
		"\"ABCDEFGHIJ\",\"we_started\":true}}");
	wait_answer(&fixture, &start);
	g_assert_no_error(start.error);
	g_assert_cmpstr(json_object_get_string_member(
		json_object_get_object_member(json_node_get_object(start.reply),
			"verification"), "id"), ==, FLOW);

	open = cards(&fixture);
	g_assert_cmpuint(open->len, ==, 1);
	/* the agent asked: nothing to accept, only Cancel */
	g_assert_cmpuint(json_array_get_length(json_object_get_array_member(
		g_ptr_array_index(open, 0), "options")), ==, 1);

	json_node_unref(start.reply);
	g_clear_object(&client);
	agent_close(&chief);
	fixture_teardown(&fixture);
}

int
main(int argc, char *argv[])
{
	/* before anything can log, so every line is seen */
	log_capture = g_string_new(NULL);
	g_log_set_writer_func(capture_writer, NULL, NULL);

	clawt_test_init(&argc, &argv);

	g_test_add_func("/matrix-verify/card-shows-the-emoji",
		test_card_shows_the_emoji);
	g_test_add_func("/matrix-verify/peer-strings-stay-escaped",
		test_peer_strings_stay_escaped);
	g_test_add_func("/matrix-verify/match-goes-to-that-agent-only",
		test_match_goes_to_that_agent_only);
	g_test_add_func("/matrix-verify/agent-cannot-answer",
		test_agent_cannot_answer);
	g_test_add_func("/matrix-verify/result-closes-the-card",
		test_result_closes_the_card);
	g_test_add_func("/matrix-verify/bootstrap-password-and-key",
		test_bootstrap_password_and_key);
	g_test_add_func("/matrix-verify/bootstrap-refused",
		test_bootstrap_refused);
	g_test_add_func("/matrix-verify/agent-stop-closes-cards",
		test_agent_stop_closes_cards);
	g_test_add_func("/matrix-verify/no-feature-no-card",
		test_no_feature_no_card);
	g_test_add_func("/matrix-verify/start-makes-a-card",
		test_start_makes_a_card);

	return g_test_run();
}
