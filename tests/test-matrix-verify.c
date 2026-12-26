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
#include <glib-unix.h>
#include <glib/gstdio.h>
#include <string.h>
#include <sys/stat.h>

#include "clawt-test-util.h"

#include "core/clawt-daemon-private.h"
#include "core/daemon-matrix-verify.h"

#include "../clients/cli/matrix-verify.c"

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

/*
 * GTest prints g_message() and friends through the default log handler,
 * which never reaches the structured writer above; so that path is
 * captured too, and handed on to whatever GTest installed.
 */
static GLogFunc previous_handler = NULL;
static gpointer previous_data = NULL;

static void
capture_handler(const gchar    *domain,
                GLogLevelFlags  level,
                const gchar    *message,
                gpointer        user_data)
{
	(void)user_data;

	g_string_append_printf(log_capture, "%s\n", message);
	if (previous_handler != NULL)
		previous_handler(domain, level, message, previous_data);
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

/*
 * A recovery key in the shape libreclaw makes: base58 groups of four
 * separated by spaces.  Unique per call, so a test can look for it.
 */
static gchar *
make_recovery_key(void)
{
	static const gchar BASE58[] =
		"123456789ABCDEFGHJKLMNPQRSTUVWXYZabcdefghijkmnopqrstuvwxyz";
	GString *key = g_string_new(NULL);
	guint i;

	for (i = 0; i < 48; i++) {
		if (i > 0 && i % 4 == 0)
			g_string_append_c(key, ' ');
		g_string_append_c(key, BASE58[g_random_int_range(0, 58)]);
	}

	return g_string_free(key, FALSE);
}

/* Starts a bootstrap for chief and returns the frame the agent got. */
static JsonObject *
start_bootstrap(Fixture *fixture, Agent *chief, const gchar *password,
                IpcAnswer *answer, ClawtClient **client)
{
	g_autofree gchar *payload = g_strdup_printf(
		"{\"agent\":\"chief\",\"password\":\"%s\"}", password);
	JsonObject *sent;

	*client = socket_request(fixture, "matrix.verify.bootstrap", payload,
		answer);
	sent = agent_expect(fixture, chief, "matrix.verify", 3000);
	g_assert_nonnull(sent);

	return sent;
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
	g_autofree gchar *key = make_recovery_key();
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

/*
 * Round 2 (VENTURE #476): characters that draw nothing -- zero width
 * space and non-joiner, word joiner, byte order mark -- are escaped too,
 * as libreclaw escapes them, so a peer id cannot hide text in plain
 * sight.  The emoji's own joiner (U+200D) is left alone.
 */
static void
test_invisible_characters_escaped(void)
{
	Fixture fixture = { 0 };
	Agent chief = { 0 };
	g_autoptr(GPtrArray) open = NULL;
	const gchar *question;

	if (!fake_present())
		return;

	fixture_setup(&fixture);
	agent_connect(&fixture, &chief, "chief", "\"matrix_verify\"");

	agent_send(&fixture, &chief,
		"{\"v\":1,\"kind\":\"matrix.verification\",\"payload\":"
		"{\"id\":\"" FLOW "\",\"state\":\"requested\","
		"\"other_user\":\"@a\\u200bb\\u200cc\\u2060d\\ufeffe:x\","
		"\"we_started\":false}}");

	open = cards(&fixture);
	g_assert_cmpuint(open->len, ==, 1);
	question = json_object_get_string_member(g_ptr_array_index(open, 0),
		"question");
	g_assert_nonnull(strstr(question,
		"@a\\u200bb\\u200cc\\u2060d\\ufeffe:x"));
	g_assert_null(strstr(question, "\xe2\x80\x8b"));
	g_assert_null(strstr(question, "\xe2\x80\x8c"));
	g_assert_null(strstr(question, "\xe2\x81\xa0"));
	g_assert_null(strstr(question, "\xef\xbb\xbf"));

	agent_close(&chief);
	fixture_teardown(&fixture);
}

/*
 * A recovery key the agent sends is a recovery key or nothing: one with
 * an escape sequence or a newline in it is refused, not echoed, and no
 * file is written.
 */
static void
test_recovery_key_must_be_one(void)
{
	Fixture fixture = { 0 };
	Agent chief = { 0 };
	IpcAnswer bootstrap = { FALSE, NULL, NULL };
	g_autoptr(ClawtClient) client = NULL;
	g_autoptr(JsonObject) sent = NULL;
	g_autofree gchar *key_path = NULL;

	if (!fake_present())
		return;

	fixture_setup(&fixture);
	agent_connect(&fixture, &chief, "chief", "\"matrix_verify\"");

	sent = start_bootstrap(&fixture, &chief, "pw-escape", &bootstrap,
		&client);
	answer_verify(&fixture, &chief, sent,
		"{\"action\":\"bootstrap\",\"ok\":true,\"cross_signing\":true,"
		"\"recovery_key\":\"EsTc \\u001b[2J\\u001b]0;pwned\\u0007\\nAAAA\"}");
	wait_answer(&fixture, &bootstrap);

	g_assert_nonnull(bootstrap.error);
	g_assert_null(bootstrap.reply);
	g_assert_null(strchr(bootstrap.error->message, '\033'));
	g_assert_null(strstr(bootstrap.error->message, "pwned"));

	key_path = g_build_filename(fixture.dir, "secrets", "matrix", "chief",
		"recovery-key", NULL);
	pump(&fixture, 200);
	g_assert_false(g_file_test(key_path, G_FILE_TEST_EXISTS));

	g_clear_error(&bootstrap.error);
	g_clear_object(&client);
	agent_close(&chief);
	fixture_teardown(&fixture);
}

/*
 * A bootstrap answered after its client was told it timed out still has
 * its recovery key written: the agent made the keys, and that answer
 * holds the only recovery key there will be.
 */
static void
test_late_bootstrap_answer_is_kept(void)
{
	Fixture fixture = { 0 };
	Agent chief = { 0 };
	IpcAnswer bootstrap = { FALSE, NULL, NULL };
	g_autoptr(ClawtClient) client = NULL;
	g_autoptr(JsonObject) sent = NULL;
	g_autofree gchar *key = make_recovery_key();
	g_autofree gchar *result = NULL;
	g_autofree gchar *key_path = NULL;
	g_autofree gchar *on_disk = NULL;
	guint spun;

	if (!fake_present())
		return;

	fixture_setup(&fixture);
	agent_connect(&fixture, &chief, "chief", "\"matrix_verify\"");
	clawt_daemon_matrix_verify_set_timings(fixture.daemon, 30000, 300,
		60000);

	sent = start_bootstrap(&fixture, &chief, "pw-late", &bootstrap, &client);

	/* the client hears "timed out" first */
	wait_answer(&fixture, &bootstrap);
	g_assert_nonnull(bootstrap.error);
	g_assert_nonnull(strstr(bootstrap.error->message, "within"));

	/* then the answer comes */
	result = g_strdup_printf("{\"action\":\"bootstrap\",\"ok\":true,"
		"\"cross_signing\":true,\"recovery_key\":\"%s\"}", key);
	answer_verify(&fixture, &chief, sent, result);

	key_path = g_build_filename(fixture.dir, "secrets", "matrix", "chief",
		"recovery-key", NULL);
	/* written on a worker, then said on the loop */
	for (spun = 0; spun < 3000 &&
	     strstr(log_capture->str, key_path) == NULL; spun++)
		pump(&fixture, 1);

	g_assert_true(g_file_get_contents(key_path, &on_disk, NULL, NULL));
	g_assert_cmpstr(g_strstrip(on_disk), ==, key);
	g_assert_nonnull(strstr(log_capture->str, key_path));
	g_assert_null(strstr(log_capture->str, key));

	g_clear_error(&bootstrap.error);
	g_clear_object(&client);
	agent_close(&chief);
	fixture_teardown(&fixture);
}

/*
 * The bootstrap's secrets are overwritten where clawtilla holds them:
 * the reply's recovery key once the server has written it, and the
 * request line (with the password) in the client that sent it.
 */
static void
test_secret_copies_are_wiped(void)
{
	Fixture fixture = { 0 };
	Agent chief = { 0 };
	IpcAnswer bootstrap = { FALSE, NULL, NULL };
	g_autoptr(ClawtClient) client = NULL;
	g_autoptr(JsonObject) sent = NULL;
	g_autofree gchar *key = make_recovery_key();
	g_autofree gchar *result = NULL;
	guint scrubs_before;
	guint wipes_before;

	if (!fake_present())
		return;

	fixture_setup(&fixture);
	agent_connect(&fixture, &chief, "chief", "\"matrix_verify\"");

	scrubs_before = clawt_ipc_server_count_secret_scrubs();
	wipes_before = clawt_client_count_wiped_buffers();

	sent = start_bootstrap(&fixture, &chief, "pw-wiped", &bootstrap,
		&client);
	g_assert_cmpuint(clawt_client_count_wiped_buffers(), >, wipes_before);

	result = g_strdup_printf("{\"action\":\"bootstrap\",\"ok\":true,"
		"\"cross_signing\":true,\"recovery_key\":\"%s\"}", key);
	answer_verify(&fixture, &chief, sent, result);
	wait_answer(&fixture, &bootstrap);
	g_assert_no_error(bootstrap.error);
	g_assert_cmpstr(json_object_get_string_member(
		json_node_get_object(bootstrap.reply), "recovery_key"), ==, key);
	g_assert_cmpuint(clawt_ipc_server_count_secret_scrubs(), ==,
		scrubs_before + 1);

	json_node_unref(bootstrap.reply);
	g_clear_object(&client);
	agent_close(&chief);
	fixture_teardown(&fixture);
}

/*
 * A request too big for the socket at once: the tail queued behind the
 * short write wipes itself when it goes, as the line it came from does.
 */
static gboolean
on_quiet_incoming(GSocketService    *service,
                  GSocketConnection *connection,
                  GObject           *source,
                  gpointer           user_data)
{
	GPtrArray *held = user_data;
	g_autoptr(GDataInputStream) input = g_data_input_stream_new(
		g_io_stream_get_input_stream(G_IO_STREAM(connection)));
	g_autofree gchar *hello = NULL;
	g_autofree gchar *answer = NULL;
	g_autoptr(JsonNode) request = NULL;
	g_autoptr(JsonNode) reply = NULL;
	JsonNode *empty = json_node_new(JSON_NODE_OBJECT);

	(void)service;
	(void)source;

	/*
	 * The client's hello is already written (it waits on this context
	 * for the answer): answered, and then nothing more is ever read, so
	 * the client's next big write backs up.
	 */
	g_data_input_stream_set_newline_type(input,
		G_DATA_STREAM_NEWLINE_TYPE_LF);
	hello = g_data_input_stream_read_line(input, NULL, NULL, NULL);
	g_assert_nonnull(hello);
	request = clawt_ipc_frame_from_line(hello, NULL);
	g_assert_nonnull(request);
	json_node_take_object(empty, json_object_new());
	reply = clawt_ipc_response_new(request, empty);
	answer = clawt_ipc_frame_to_line(reply);
	g_assert_true(g_output_stream_write_all(
		g_io_stream_get_output_stream(G_IO_STREAM(connection)), answer,
		strlen(answer), NULL, NULL, NULL));

	g_ptr_array_add(held, g_object_ref(connection));
	return TRUE;
}

static void
test_client_wipes_a_queued_tail(void)
{
	g_autofree gchar *dir = g_dir_make_tmp("clawt-mxv-tail-XXXXXX", NULL);
	g_autofree gchar *path = g_build_filename(dir, "quiet.sock", NULL);
	g_autoptr(GMainContext) context = g_main_context_new();
	g_autoptr(GSocketService) service = g_socket_service_new();
	g_autoptr(GSocketAddress) address = NULL;
	g_autoptr(GPtrArray) held = g_ptr_array_new_with_free_func(
		g_object_unref);
	g_autoptr(GError) error = NULL;
	g_autoptr(JsonBuilder) builder = json_builder_new();
	g_autofree gchar *big = g_strnfill(4 * 1024 * 1024, 'p');
	ClawtClient *client;
	guint before;
	guint i;

	g_main_context_push_thread_default(context);

	address = g_unix_socket_address_new(path);
	g_assert_true(g_socket_listener_add_address(
		G_SOCKET_LISTENER(service), address, G_SOCKET_TYPE_STREAM,
		G_SOCKET_PROTOCOL_DEFAULT, NULL, NULL, &error));
	g_assert_no_error(error);
	g_signal_connect(service, "incoming", G_CALLBACK(on_quiet_incoming),
		held);
	g_socket_service_start(service);

	client = clawt_client_new(path);
	g_assert_true(clawt_client_connect(client, NULL));
	for (i = 0; i < 200 && held->len == 0; i++)
		g_main_context_iteration(context, FALSE);

	json_builder_begin_object(builder);
	json_builder_set_member_name(builder, "password");
	json_builder_add_string_value(builder, big);
	json_builder_end_object(builder);

	before = clawt_client_count_wiped_buffers();
	clawt_client_request_async(client, "matrix.verify.bootstrap",
		json_builder_get_root(builder), NULL, NULL, NULL);

	/* the line, at once */
	g_assert_cmpuint(clawt_client_count_wiped_buffers(), ==, before + 1);

	/* and the tail it left queued, when the client lets it go */
	clawt_client_disconnect(client);
	for (i = 0; i < 200; i++)
		g_main_context_iteration(context, FALSE);
	g_object_unref(client);
	for (i = 0; i < 200; i++)
		g_main_context_iteration(context, FALSE);
	g_assert_cmpuint(clawt_client_count_wiped_buffers(), >=, before + 2);

	g_socket_service_stop(service);
	g_socket_listener_close(G_SOCKET_LISTENER(service));
	g_ptr_array_set_size(held, 0);
	while (g_main_context_iteration(context, FALSE))
		;
	g_main_context_pop_thread_default(context);
	g_unlink(path);
	clawt_test_remove_tree(dir);
}

/* ── Round 3 (VENTURE #476) ───────────────────────────────────────── */

/* One request over the daemon's socket, waited for; the reply or NULL. */
static JsonNode *
socket_call(Fixture *fixture, const gchar *kind, const gchar *payload_json,
            GError **error)
{
	IpcAnswer answer = { FALSE, NULL, NULL };
	g_autoptr(ClawtClient) client = socket_request(fixture, kind,
		payload_json, &answer);

	wait_answer(fixture, &answer);
	if (answer.error != NULL)
		g_propagate_error(error, answer.error);

	return answer.reply;
}

/*
 * The notification list, as text, waited for until it names @needle --
 * a notice is written by a worker after the event that makes it.
 */
static gchar *
notices_naming(Fixture *fixture, const gchar *needle)
{
	guint spun;

	for (spun = 0; spun < 50; spun++) {
		g_autoptr(GError) error = NULL;
		g_autoptr(JsonNode) reply = socket_call(fixture, "notice.list",
			"{\"limit\":50}", &error);
		g_autofree gchar *text = (reply != NULL)
			? json_to_string(reply, FALSE) : NULL;

		if (text != NULL && strstr(text, needle) != NULL)
			return g_steal_pointer(&text);
		pump(fixture, 50);
	}

	return NULL;
}

static gchar *
key_on_disk(Fixture *fixture)
{
	g_autofree gchar *path = g_build_filename(fixture->dir, "secrets",
		"matrix", "chief", "recovery-key", NULL);
	gchar *contents = NULL;

	if (!g_file_get_contents(path, &contents, NULL, NULL))
		return NULL;

	return g_strstrip(contents);
}

/* Pumps until the key file holds @key, or gives up. */
static gboolean
wait_key(Fixture *fixture, const gchar *key)
{
	guint spun;

	for (spun = 0; spun < 3000; spun++) {
		g_autofree gchar *now = key_on_disk(fixture);

		if (g_strcmp0(now, key) == 0)
			return TRUE;
		pump(fixture, 1);
	}

	return FALSE;
}

static gchar *
ok_result(const gchar *key)
{
	return g_strdup_printf("{\"action\":\"bootstrap\",\"ok\":true,"
		"\"cross_signing\":true,\"recovery_key\":\"%s\"}", key);
}

/*
 * One bootstrap at a time.  The daemon's own timeout says not to try
 * again; a second bootstrap is refused while the first may still finish;
 * abandon_late lets it through -- and then the first one's late key is
 * not written over the second's, and the list says it came.
 */
static void
test_bootstrap_single_flight(void)
{
	Fixture fixture = { 0 };
	Agent chief = { 0 };
	IpcAnswer first = { FALSE, NULL, NULL };
	IpcAnswer third = { FALSE, NULL, NULL };
	g_autoptr(ClawtClient) first_client = NULL;
	g_autoptr(ClawtClient) third_client = NULL;
	g_autoptr(JsonObject) first_sent = NULL;
	g_autoptr(JsonObject) third_sent = NULL;
	g_autoptr(JsonObject) stray = NULL;
	g_autofree gchar *key_a = make_recovery_key();
	g_autofree gchar *key_b = make_recovery_key();
	g_autofree gchar *result = NULL;
	g_autofree gchar *listed = NULL;
	g_autofree gchar *on_disk = NULL;

	if (!fake_present())
		return;

	fixture_setup(&fixture);
	agent_connect(&fixture, &chief, "chief", "\"matrix_verify\"");
	clawt_daemon_matrix_verify_set_timings(fixture.daemon, 30000, 300,
		60000);

	first_sent = start_bootstrap(&fixture, &chief, "pw-one", &first,
		&first_client);
	wait_answer(&fixture, &first);
	g_assert_nonnull(first.error);
	g_assert_nonnull(strstr(first.error->message,
		"do not bootstrap again (and do not reset)"));

	/* refused while the first may still finish; nothing reaches the agent */
	{
		g_autoptr(GError) error = NULL;
		g_autoptr(JsonNode) reply = socket_call(&fixture,
			"matrix.verify.bootstrap",
			"{\"agent\":\"chief\",\"password\":\"pw-two\"}", &error);

		g_assert_null(reply);
		g_assert_nonnull(error);
		g_assert_nonnull(strstr(error->message, "abandon"));
		stray = agent_expect(&fixture, &chief, "matrix.verify", 200);
		g_assert_null(stray);
	}

	/* abandon_late lets the third through */
	{
		g_autofree gchar *payload = g_strdup(
			"{\"agent\":\"chief\",\"password\":\"pw-three\","
			"\"abandon_late\":true}");

		third_client = socket_request(&fixture, "matrix.verify.bootstrap",
			payload, &third);
		third_sent = agent_expect(&fixture, &chief, "matrix.verify", 3000);
		g_assert_nonnull(third_sent);
	}

	/* the third answers in time, with B ... */
	result = ok_result(key_b);
	answer_verify(&fixture, &chief, third_sent, result);
	wait_answer(&fixture, &third);
	g_assert_no_error(third.error);
	g_assert_true(wait_key(&fixture, key_b));

	/* ... and the first, late, with A: not written, but said */
	g_free(result);
	result = ok_result(key_a);
	answer_verify(&fixture, &chief, first_sent, result);
	listed = notices_naming(&fixture, "you bootstrapped again");
	g_assert_nonnull(listed);
	g_assert_null(strstr(listed, key_a));
	on_disk = key_on_disk(&fixture);
	g_assert_cmpstr(on_disk, ==, key_b);

	g_clear_error(&first.error);
	json_node_unref(third.reply);
	g_clear_object(&first_client);
	g_clear_object(&third_client);
	agent_close(&chief);
	fixture_teardown(&fixture);
}

/*
 * A late key is never silent: it is written, the notification list says
 * where (and never the key), and matrix.verify.status says it came late.
 */
static void
test_late_key_is_noticed(void)
{
	Fixture fixture = { 0 };
	Agent chief = { 0 };
	IpcAnswer bootstrap = { FALSE, NULL, NULL };
	g_autoptr(ClawtClient) client = NULL;
	g_autoptr(JsonObject) sent = NULL;
	g_autoptr(JsonNode) status = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *key = make_recovery_key();
	g_autofree gchar *result = NULL;
	g_autofree gchar *listed = NULL;
	g_autofree gchar *path = NULL;

	if (!fake_present())
		return;

	fixture_setup(&fixture);
	agent_connect(&fixture, &chief, "chief", "\"matrix_verify\"");
	clawt_daemon_matrix_verify_set_timings(fixture.daemon, 30000, 300,
		60000);

	sent = start_bootstrap(&fixture, &chief, "pw-late", &bootstrap, &client);
	wait_answer(&fixture, &bootstrap);
	g_assert_nonnull(bootstrap.error);

	result = ok_result(key);
	answer_verify(&fixture, &chief, sent, result);
	g_assert_true(wait_key(&fixture, key));

	path = g_build_filename(fixture.dir, "secrets", "matrix", "chief",
		"recovery-key", NULL);
	listed = notices_naming(&fixture, "arrived late");
	g_assert_nonnull(listed);
	g_assert_nonnull(strstr(listed, "chief"));
	g_assert_nonnull(strstr(listed, path));
	g_assert_null(strstr(listed, key));

	status = socket_call(&fixture, "matrix.verify.status",
		"{\"agent\":\"chief\"}", &error);
	g_assert_no_error(error);
	g_assert_true(json_object_get_boolean_member(json_node_get_object(status),
		"late_key_saved"));
	g_assert_cmpint(json_object_get_int_member(json_node_get_object(status),
		"late_key_saved_at"), >, 0);

	g_clear_error(&bootstrap.error);
	g_clear_object(&client);
	agent_close(&chief);
	fixture_teardown(&fixture);
}

/*
 * Only a well-formed late answer settles a timed-out bootstrap: junk, and
 * a key that is not one, are ignored, and a real key arriving after them
 * is still written.
 */
static void
test_late_junk_keeps_the_slot(void)
{
	Fixture fixture = { 0 };
	Agent chief = { 0 };
	IpcAnswer bootstrap = { FALSE, NULL, NULL };
	g_autoptr(ClawtClient) client = NULL;
	g_autoptr(JsonObject) sent = NULL;
	g_autofree gchar *key = make_recovery_key();
	g_autofree gchar *result = NULL;

	if (!fake_present())
		return;

	fixture_setup(&fixture);
	agent_connect(&fixture, &chief, "chief", "\"matrix_verify\"");
	clawt_daemon_matrix_verify_set_timings(fixture.daemon, 30000, 300,
		60000);

	sent = start_bootstrap(&fixture, &chief, "pw-junk", &bootstrap, &client);
	wait_answer(&fixture, &bootstrap);
	g_assert_nonnull(bootstrap.error);

	answer_verify(&fixture, &chief, sent, "{\"action\":\"bootstrap\"}");
	answer_verify(&fixture, &chief, sent,
		"{\"action\":\"bootstrap\",\"ok\":true,\"recovery_key\":\"0OIl\"}");
	answer_verify(&fixture, &chief, sent,
		"{\"action\":\"bootstrap\",\"ok\":false}");

	result = ok_result(key);
	answer_verify(&fixture, &chief, sent, result);
	g_assert_true(wait_key(&fixture, key));

	g_clear_error(&bootstrap.error);
	g_clear_object(&client);
	agent_close(&chief);
	fixture_teardown(&fixture);
}

static guint
count_in_log(const gchar *needle)
{
	const gchar *at = log_capture->str;
	guint n = 0;

	while ((at = strstr(at, needle)) != NULL) {
		n++;
		at += strlen(needle);
	}

	return n;
}

/* A bootstrap that has already been reported timed out. */
static JsonObject *
timed_out_bootstrap(Fixture *fixture, Agent *chief, IpcAnswer *answer,
                    ClawtClient **client)
{
	JsonObject *sent;

	fixture_setup(fixture);
	agent_connect(fixture, chief, "chief", "\"matrix_verify\"");
	clawt_daemon_matrix_verify_set_timings(fixture->daemon, 30000, 300,
		60000);
	sent = start_bootstrap(fixture, chief, "pw-627", answer, client);
	wait_answer(fixture, answer);
	g_assert_nonnull(answer->error);

	return sent;
}

/*
 * VENTURE #627: a late refusal with a reason is said, and the slot stays
 * open.  It used to settle the slot, and the agent's real key, sent
 * after it, was then dropped -- the only recovery key there would be.
 */
static void
test_late_refusal_keeps_the_slot(void)
{
	Fixture fixture = { 0 };
	Agent chief = { 0 };
	IpcAnswer bootstrap = { FALSE, NULL, NULL };
	g_autoptr(ClawtClient) client = NULL;
	g_autoptr(JsonObject) sent = NULL;
	g_autofree gchar *key = make_recovery_key();
	g_autofree gchar *result = NULL;
	g_autofree gchar *listed = NULL;

	if (!fake_present())
		return;

	sent = timed_out_bootstrap(&fixture, &chief, &bootstrap, &client);
	answer_verify(&fixture, &chief, sent,
		"{\"action\":\"bootstrap\",\"ok\":false,"
		"\"reason\":\"user-interactive auth was refused\"}");
	listed = notices_naming(&fixture, "ended later without keys");
	g_assert_nonnull(listed);

	result = ok_result(key);
	answer_verify(&fixture, &chief, sent, result);
	g_assert_true(wait_key(&fixture, key));

	g_clear_error(&bootstrap.error);
	g_clear_object(&client);
	agent_close(&chief);
	fixture_teardown(&fixture);
}

/*
 * A late frame that says ok:false but carries a valid key made keys: the
 * key is written, and nothing says "without keys".
 */
static void
test_late_refusal_with_a_key_is_written(void)
{
	Fixture fixture = { 0 };
	Agent chief = { 0 };
	IpcAnswer bootstrap = { FALSE, NULL, NULL };
	g_autoptr(ClawtClient) client = NULL;
	g_autoptr(JsonObject) sent = NULL;
	g_autofree gchar *key = make_recovery_key();
	g_autofree gchar *frame = NULL;
	g_autofree gchar *listed = NULL;

	if (!fake_present())
		return;

	sent = timed_out_bootstrap(&fixture, &chief, &bootstrap, &client);
	frame = g_strdup_printf("{\"action\":\"bootstrap\",\"ok\":false,"
		"\"reason\":\"backup upload failed\",\"recovery_key\":\"%s\"}", key);
	answer_verify(&fixture, &chief, sent, frame);
	g_assert_true(wait_key(&fixture, key));
	listed = notices_naming(&fixture, "arrived late");
	g_assert_nonnull(listed);
	g_assert_null(strstr(listed, "without keys"));

	g_clear_error(&bootstrap.error);
	g_clear_object(&client);
	agent_close(&chief);
	fixture_teardown(&fixture);
}

/*
 * Junk late frames: the first is logged, the rest counted, and the
 * count logged when the slot settles -- not a line per frame.
 */
static void
test_late_junk_is_logged_once(void)
{
	Fixture fixture = { 0 };
	Agent chief = { 0 };
	IpcAnswer bootstrap = { FALSE, NULL, NULL };
	g_autoptr(ClawtClient) client = NULL;
	g_autoptr(JsonObject) sent = NULL;
	g_autofree gchar *key = make_recovery_key();
	g_autofree gchar *result = NULL;
	guint i;

	if (!fake_present())
		return;

	sent = timed_out_bootstrap(&fixture, &chief, &bootstrap, &client);
	g_string_truncate(log_capture, 0);

	for (i = 0; i < 5; i++)
		answer_verify(&fixture, &chief, sent, "{\"action\":\"bootstrap\"}");

	result = ok_result(key);
	answer_verify(&fixture, &chief, sent, result);
	g_assert_true(wait_key(&fixture, key));
	g_assert_cmpuint(count_in_log("ignored, still waiting"), ==, 1);
	g_assert_cmpuint(count_in_log("4 more late bootstrap answers from chief"),
		==, 1);

	g_clear_error(&bootstrap.error);
	g_clear_object(&client);
	agent_close(&chief);
	fixture_teardown(&fixture);
}

/*
 * Abandoned, and the bootstrap that abandoned it wrote no key: nobody
 * was shown one, so the refusal names the agent's recovery_key_file
 * rather than "the key you were shown".
 */
static void
test_late_refusal_names_the_file(void)
{
	Fixture fixture = { 0 };
	Agent chief = { 0 };
	IpcAnswer first = { FALSE, NULL, NULL };
	IpcAnswer second = { FALSE, NULL, NULL };
	g_autoptr(ClawtClient) first_client = NULL;
	g_autoptr(ClawtClient) second_client = NULL;
	g_autoptr(JsonObject) first_sent = NULL;
	g_autoptr(JsonObject) second_sent = NULL;
	g_autofree gchar *key = make_recovery_key();
	g_autofree gchar *result = NULL;
	g_autofree gchar *listed = NULL;
	g_autofree gchar *path = NULL;

	if (!fake_present())
		return;

	first_sent = timed_out_bootstrap(&fixture, &chief, &first,
		&first_client);
	second_client = socket_request(&fixture, "matrix.verify.bootstrap",
		"{\"agent\":\"chief\",\"password\":\"pw-two\","
		"\"abandon_late\":true}", &second);
	second_sent = agent_expect(&fixture, &chief, "matrix.verify", 3000);
	g_assert_nonnull(second_sent);
	answer_verify(&fixture, &chief, second_sent,
		"{\"action\":\"bootstrap\",\"ok\":false,"
		"\"reason\":\"wrong password\"}");
	wait_answer(&fixture, &second);
	g_assert_nonnull(second.error);

	result = ok_result(key);
	answer_verify(&fixture, &chief, first_sent, result);
	listed = notices_naming(&fixture, "you bootstrapped again");
	g_assert_nonnull(listed);
	g_assert_null(strstr(listed, "you were shown"));
	path = g_build_filename(fixture.dir, "secrets", "matrix", "chief",
		"recovery-key", NULL);
	g_assert_nonnull(strstr(listed, path));
	g_assert_null(strstr(listed, key));
	g_assert_null(key_on_disk(&fixture));

	g_clear_error(&first.error);
	g_clear_error(&second.error);
	g_clear_object(&first_client);
	g_clear_object(&second_client);
	agent_close(&chief);
	fixture_teardown(&fixture);
}

/*
 * late_key_saved describes the key on disk.  A later bootstrap answered
 * in time replaces that key, and status stops saying it came late.
 */
static void
test_late_key_saved_clears(void)
{
	Fixture fixture = { 0 };
	Agent chief = { 0 };
	IpcAnswer bootstrap = { FALSE, NULL, NULL };
	IpcAnswer again = { FALSE, NULL, NULL };
	g_autoptr(ClawtClient) client = NULL;
	g_autoptr(ClawtClient) again_client = NULL;
	g_autoptr(JsonObject) sent = NULL;
	g_autoptr(JsonObject) again_sent = NULL;
	g_autoptr(JsonNode) status = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *key = make_recovery_key();
	g_autofree gchar *newer = make_recovery_key();
	g_autofree gchar *result = NULL;

	if (!fake_present())
		return;

	sent = timed_out_bootstrap(&fixture, &chief, &bootstrap, &client);
	result = ok_result(key);
	answer_verify(&fixture, &chief, sent, result);
	g_assert_true(wait_key(&fixture, key));

	again_sent = start_bootstrap(&fixture, &chief, "pw-again", &again,
		&again_client);
	g_free(result);
	result = ok_result(newer);
	answer_verify(&fixture, &chief, again_sent, result);
	wait_answer(&fixture, &again);
	g_assert_no_error(again.error);
	g_assert_true(wait_key(&fixture, newer));

	status = socket_call(&fixture, "matrix.verify.status",
		"{\"agent\":\"chief\"}", &error);
	g_assert_no_error(error);
	g_assert_false(json_object_get_boolean_member(
		json_node_get_object(status), "late_key_saved"));

	g_clear_error(&bootstrap.error);
	json_node_unref(again.reply);
	g_clear_object(&client);
	g_clear_object(&again_client);
	agent_close(&chief);
	fixture_teardown(&fixture);
}

/* ── clawtilla matrix verify --wait ───────────────────────────────── */

/*
 * The CLI's follow, run on a thread of its own with its own context and
 * client, the way the binary runs it; the test thread plays the daemon's
 * context and the agent.  Answers go in through a pipe and the prompt
 * comes out through another, as with a terminal, so the test can wait
 * for the question before it answers or cancels.
 */
typedef struct {
	gchar   *socket_path;
	gint     in_fds[2];
	gint     out_fds[2];
	GString *output;
	gint     status;
	gint     done;
} CliFollow;

static gpointer
cli_follow_thread(gpointer data)
{
	CliFollow *follow = data;
	g_autoptr(GMainContext) context = g_main_context_new();
	g_autoptr(ClawtClient) client = NULL;
	g_autoptr(GError) error = NULL;
	FILE *out;

	g_main_context_push_thread_default(context);
	client = clawt_client_new(follow->socket_path);
	g_assert_true(clawt_client_connect(client, &error));
	g_assert_no_error(error);

	out = fdopen(follow->out_fds[1], "w");
	follow->status = clawt_cli_matrix_follow(client, "chief", FLOW,
	                                         follow->in_fds[0], out, 30);
	fclose(out);

	clawt_client_disconnect(client);
	while (g_main_context_iteration(context, FALSE))
		;
	g_main_context_pop_thread_default(context);
	g_atomic_int_set(&follow->done, TRUE);

	return NULL;
}

static GThread *
cli_follow_start(Fixture *fixture, CliFollow *follow)
{
	memset(follow, 0, sizeof(*follow));
	g_assert_cmpint(pipe(follow->in_fds), ==, 0);
	g_assert_cmpint(pipe(follow->out_fds), ==, 0);
	g_assert_true(g_unix_set_fd_nonblocking(follow->out_fds[0], TRUE, NULL));
	follow->socket_path = g_build_filename(fixture->dir, "daemon.sock", NULL);
	follow->output = g_string_new(NULL);

	return g_thread_new("cli-follow", cli_follow_thread, follow);
}

/* Reads what the CLI has printed so far; FALSE once it closed. */
static gboolean
cli_follow_read(CliFollow *follow)
{
	gchar buffer[512];
	gssize got;

	while ((got = read(follow->out_fds[0], buffer, sizeof(buffer))) > 0)
		g_string_append_len(follow->output, buffer, got);

	return got != 0;
}

/* Plays the daemon's side until the CLI has printed @needle. */
static void
cli_follow_until(Fixture *fixture, CliFollow *follow, const gchar *needle)
{
	gint64 deadline = g_get_monotonic_time() + 20 * G_USEC_PER_SEC;

	while (strstr(follow->output->str, needle) == NULL) {
		g_assert_cmpint(g_get_monotonic_time(), <, deadline);
		g_assert_true(cli_follow_read(follow));
		pump(fixture, 5);
	}
}

static void
cli_follow_join(Fixture *fixture, CliFollow *follow, GThread *thread)
{
	gint64 deadline = g_get_monotonic_time() + 40 * G_USEC_PER_SEC;

	while (!g_atomic_int_get(&follow->done)) {
		g_assert_cmpint(g_get_monotonic_time(), <, deadline);
		cli_follow_read(follow);
		pump(fixture, 5);
	}

	g_thread_join(thread);
	g_assert_true(g_unix_set_fd_nonblocking(follow->out_fds[0], FALSE, NULL));
	while (cli_follow_read(follow))
		;
	close(follow->in_fds[0]);
	close(follow->in_fds[1]);
	close(follow->out_fds[0]);
	g_free(follow->socket_path);
}

/*
 * The emoji arrive: printed with their names and the numbers, "Do they
 * match? [y/n/c]" is asked, "y" sends `match` to the agent, and `done`
 * from the agent ends it: "Verified.", exit 0.
 */
static void
test_cli_wait_verifies(void)
{
	Fixture fixture = { 0 };
	Agent chief = { 0 };
	CliFollow follow;
	GThread *thread;
	g_autoptr(JsonObject) sent = NULL;
	g_autofree gchar *done = NULL;

	if (!fake_present())
		return;

	fixture_setup(&fixture);
	agent_connect(&fixture, &chief, "chief", "\"matrix_verify\"");
	thread = cli_follow_start(&fixture, &follow);

	send_sas(&fixture, &chief);
	cli_follow_until(&fixture, &follow, "Do they match? [y/n/c]");
	g_assert_cmpint(write(follow.in_fds[1], "y\n", 2), ==, 2);

	sent = agent_expect(&fixture, &chief, "matrix.verify", 10000);
	g_assert_nonnull(sent);
	g_assert_cmpstr(json_object_get_string_member(
		json_object_get_object_member(sent, "payload"), "decision"), ==,
		"match");
	answer_verify(&fixture, &chief, sent,
		"{\"action\":\"decide\",\"ok\":true}");
	done = flow_frame("done", NULL);
	agent_send(&fixture, &chief, done);

	cli_follow_join(&fixture, &follow, thread);
	g_assert_cmpint(follow.status, ==, EXIT_SUCCESS);
	g_assert_nonnull(strstr(follow.output->str, "\xf0\x9f\x90\xb6 Dog   "));
	g_assert_nonnull(strstr(follow.output->str, "Elephant"));
	g_assert_nonnull(strstr(follow.output->str, "1234 5678 9012"));
	/* The reason a flow gets nowhere is said, and not only "waiting". */
	g_assert_nonnull(strstr(follow.output->str, "Note: @zach:example.org is "
	                        "verifying in plaintext"));
	g_assert_nonnull(strstr(follow.output->str, "Verified."));
	g_string_free(follow.output, TRUE);

	agent_close(&chief);
	fixture_teardown(&fixture);
}

/*
 * Nobody has typed anything when the other side cancels: the prompt
 * still ends at once, says so, and exits non-zero.  A blocking read of
 * the terminal would have held the cancel back until somebody typed.
 */
static void
test_cli_wait_sees_a_cancel(void)
{
	Fixture fixture = { 0 };
	Agent chief = { 0 };
	CliFollow follow;
	GThread *thread;
	g_autofree gchar *cancelled = NULL;

	if (!fake_present())
		return;

	fixture_setup(&fixture);
	agent_connect(&fixture, &chief, "chief", "\"matrix_verify\"");
	thread = cli_follow_start(&fixture, &follow);

	send_sas(&fixture, &chief);
	cli_follow_until(&fixture, &follow, "Do they match? [y/n/c]");
	cancelled = flow_frame("cancelled", "\"cancel_code\":\"m.user\"");
	agent_send(&fixture, &chief, cancelled);

	cli_follow_join(&fixture, &follow, thread);
	g_assert_cmpint(follow.status, ==, EXIT_FAILURE);
	g_assert_nonnull(strstr(follow.output->str, "Cancelled."));
	g_string_free(follow.output, TRUE);

	agent_close(&chief);
	fixture_teardown(&fixture);
}

/*
 * Escaped by class: every invisible, joining or filler character in a
 * peer id comes out as \uXXXX; and an emoji slot is one emoji -- two
 * joined by a ZWJ into one glyph are not a slot, and no emoji are shown.
 */
static void
test_escape_by_class(void)
{
	static const struct {
		const gchar *json;
		const gchar *shown;
		const gchar *raw;
	} points[] = {
		{ "\\u200d", "\\u200d", "\xe2\x80\x8d" },
		{ "\\u00ad", "\\u00ad", "\xc2\xad" },
		{ "\\u034f", "\\u034f", "\xcd\x8f" },
		{ "\\u115f", "\\u115f", "\xe1\x85\x9f" },
		{ "\\u1160", "\\u1160", "\xe1\x85\xa0" },
		{ "\\u3164", "\\u3164", "\xe3\x85\xa4" },
		{ "\\u180e", "\\u180e", "\xe1\xa0\x8e" },
		{ "\\u2061", "\\u2061", "\xe2\x81\xa1" },
		{ "\\u2064", "\\u2064", "\xe2\x81\xa4" },
		{ "\\ufe00", "\\ufe00", "\xef\xb8\x80" },
		{ "\\ufe0f", "\\ufe0f", "\xef\xb8\x8f" },
		{ "\\udb40\\udc01", "\\ue0001", "\xf3\xa0\x80\x81" },
		{ "\\udb40\\udc7f", "\\ue007f", "\xf3\xa0\x81\xbf" },
	};
	Fixture fixture = { 0 };
	Agent chief = { 0 };
	GString *user = g_string_new("@x");
	g_autofree gchar *frame = NULL;
	g_autoptr(GPtrArray) open = NULL;
	const gchar *question;
	guint i;

	if (!fake_present())
		return;

	fixture_setup(&fixture);
	agent_connect(&fixture, &chief, "chief", "\"matrix_verify\"");

	for (i = 0; i < G_N_ELEMENTS(points); i++)
		g_string_append_printf(user, "%s%u", points[i].json, i);
	g_string_append(user, ":x");

	frame = g_strdup_printf(
		"{\"v\":1,\"kind\":\"matrix.verification\",\"payload\":"
		"{\"id\":\"" FLOW "\",\"state\":\"requested\","
		"\"other_user\":\"%s\",\"we_started\":false}}", user->str);
	g_string_free(user, TRUE);
	agent_send(&fixture, &chief, frame);

	open = cards(&fixture);
	g_assert_cmpuint(open->len, ==, 1);
	question = json_object_get_string_member(g_ptr_array_index(open, 0),
		"question");

	for (i = 0; i < G_N_ELEMENTS(points); i++) {
		g_autofree gchar *want = g_strdup_printf("%s%u", points[i].shown, i);

		if (strstr(question, want) == NULL)
			g_error("U+%s was not escaped: %s", points[i].shown + 2,
			        question);
		g_assert_null(strstr(question, points[i].raw));
	}

	/* a ZWJ pair in one slot: no emoji at all, only Cancel */
	agent_send(&fixture, &chief,
		"{\"v\":1,\"kind\":\"matrix.verification\",\"payload\":"
		"{\"id\":\"" FLOW "\",\"state\":\"sas\","
		"\"other_user\":\"@zach:example.org\",\"we_started\":false,"
		"\"emoji\":[{\"symbol\":\"\\ud83d\\udc36\\u200d\\ud83d\\udc31\","
		"\"name\":\"Dog\"},"
		"{\"symbol\":\"\\ud83d\\udc31\",\"name\":\"Cat\"},"
		"{\"symbol\":\"\\ud83e\\udd81\",\"name\":\"Lion\"},"
		"{\"symbol\":\"\\ud83d\\udc0e\",\"name\":\"Horse\"},"
		"{\"symbol\":\"\\ud83e\\udd84\",\"name\":\"Unicorn\"},"
		"{\"symbol\":\"\\ud83d\\udc37\",\"name\":\"Pig\"},"
		"{\"symbol\":\"\\u2764\\ufe0f\",\"name\":\"Heart\"}],"
		"\"decimals\":[1234,5678,9012]}}");
	{
		g_autoptr(GPtrArray) again = cards(&fixture);
		JsonObject *card = g_ptr_array_index(again, 0);
		const gchar *shown = json_object_get_string_member(card, "question");

		g_assert_null(strstr(shown, "\xe2\x80\x8d"));
		g_assert_null(strstr(shown, "Dog"));
		g_assert_false(json_object_has_member(
			json_object_get_object_member(card, "verification"), "emoji"));
		g_assert_cmpuint(json_array_get_length(
			json_object_get_array_member(card, "options")), ==, 1);
	}

	/* the SAS table's own U+FE0F is kept on a symbol */
	agent_send(&fixture, &chief,
		"{\"v\":1,\"kind\":\"matrix.verification\",\"payload\":"
		"{\"id\":\"" FLOW "\",\"state\":\"sas\","
		"\"other_user\":\"@zach:example.org\",\"we_started\":false,"
		"\"emoji\":[{\"symbol\":\"\\ud83d\\udc36\",\"name\":\"Dog\"},"
		"{\"symbol\":\"\\ud83d\\udc31\",\"name\":\"Cat\"},"
		"{\"symbol\":\"\\ud83e\\udd81\",\"name\":\"Lion\"},"
		"{\"symbol\":\"\\ud83d\\udc0e\",\"name\":\"Horse\"},"
		"{\"symbol\":\"\\ud83e\\udd84\",\"name\":\"Unicorn\"},"
		"{\"symbol\":\"\\ud83d\\udc37\",\"name\":\"Pig\"},"
		"{\"symbol\":\"\\u2764\\ufe0f\",\"name\":\"Heart\"}],"
		"\"decimals\":[1234,5678,9012]}}");
	{
		g_autoptr(GPtrArray) again = cards(&fixture);
		const gchar *shown = json_object_get_string_member(
			g_ptr_array_index(again, 0), "question");

		g_assert_nonnull(strstr(shown, "\xe2\x9d\xa4\xef\xb8\x8f Heart"));
	}

	agent_close(&chief);
	fixture_teardown(&fixture);
}

/*
 * matrix.verify.status reads on a worker, and its GTask was made with
 * whatever context was thread-default (VENTURE #774).  The daemon's
 * context is iterated here with another one pushed, as an embedder's
 * may be.  A guard, not a reproduction: today the IPC handler runs inside
 * GInputStream's GTask callback, which pushes the daemon's context, so
 * the answer came by luck -- the shape AGENTS.md says is not a plan.
 */
static void
test_status_answers_with_nothing_pushed(void)
{
	Fixture fixture = { 0 };
	IpcAnswer answer = { FALSE, NULL, NULL };
	g_autoptr(ClawtClient) client = NULL;
	g_autoptr(GMainContext) elsewhere = g_main_context_new();
	guint spun;

	fixture_setup(&fixture);

	client = socket_request(&fixture, "matrix.verify.status",
		"{\"agent\":\"chief\"}", &answer);

	/* An embedder's thread-default: a context nobody iterates. */
	g_main_context_push_thread_default(elsewhere);
	for (spun = 0; spun < 3000 && !answer.done; spun++) {
		g_main_context_iteration(fixture.context, FALSE);
		g_usleep(1000);
	}
	g_main_context_pop_thread_default(elsewhere);

	g_assert_true(answer.done);
	g_assert_no_error(answer.error);
	g_clear_pointer(&answer.reply, json_node_unref);

	g_clear_object(&client);
	fixture_teardown(&fixture);
}

int
main(int argc, char *argv[])
{
	/* before anything can log, so every line is seen */
	log_capture = g_string_new(NULL);
	g_log_set_writer_func(capture_writer, NULL, NULL);

	clawt_test_init(&argc, &argv);
	previous_handler = g_log_set_default_handler(capture_handler, NULL);
	previous_data = NULL;

	g_test_add_func("/matrix-verify/status-answers-with-nothing-pushed",
		test_status_answers_with_nothing_pushed);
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

	g_test_add_func("/matrix-verify/invisible-characters-escaped",
		test_invisible_characters_escaped);
	g_test_add_func("/matrix-verify/recovery-key-must-be-one",
		test_recovery_key_must_be_one);
	g_test_add_func("/matrix-verify/late-bootstrap-answer-is-kept",
		test_late_bootstrap_answer_is_kept);
	g_test_add_func("/matrix-verify/secret-copies-are-wiped",
		test_secret_copies_are_wiped);
	g_test_add_func("/matrix-verify/client-wipes-a-queued-tail",
		test_client_wipes_a_queued_tail);
	g_test_add_func("/matrix-verify/bootstrap-single-flight",
		test_bootstrap_single_flight);
	g_test_add_func("/matrix-verify/late-key-is-noticed",
		test_late_key_is_noticed);
	g_test_add_func("/matrix-verify/late-junk-keeps-the-slot",
		test_late_junk_keeps_the_slot);
	g_test_add_func("/matrix-verify/late-refusal-keeps-the-slot",
		test_late_refusal_keeps_the_slot);
	g_test_add_func("/matrix-verify/late-refusal-with-a-key-is-written",
		test_late_refusal_with_a_key_is_written);
	g_test_add_func("/matrix-verify/late-junk-is-logged-once",
		test_late_junk_is_logged_once);
	g_test_add_func("/matrix-verify/late-refusal-names-the-file",
		test_late_refusal_names_the_file);
	g_test_add_func("/matrix-verify/late-key-saved-clears",
		test_late_key_saved_clears);
	g_test_add_func("/matrix-verify/cli-wait-verifies",
		test_cli_wait_verifies);
	g_test_add_func("/matrix-verify/cli-wait-sees-a-cancel",
		test_cli_wait_sees_a_cancel);
	g_test_add_func("/matrix-verify/escape-by-class", test_escape_by_class);

	return g_test_run();
}
