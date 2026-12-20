/*
 * test-matrix-tools.c - Matrix tools for agents, through their link
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * VENTURE #735, against a real daemon with test sockets standing in for
 * the agents' libreclaw (0.44.0, "matrix_tools" in the hello):
 *
 *   - the gate: the tools are offered, and a call is let through, only
 *     to an agent whose Matrix integration is on matrix-glib with
 *     tools_enabled on and whose hello listed the feature; anybody else
 *     is not offered them and is refused;
 *   - the targets: the integration's rooms and tools_targets, and the
 *     user ids in the channel's accept_invites_from named as user ids,
 *     nothing else, refused before a frame is sent, naming tools_targets;
 *   - the files: the root is the agent's workspace, decided by the
 *     daemon whatever the agent sent, and a path out of it is refused;
 *   - a rehearsal copy's send is stubbed and recorded, never sent;
 *   - the round trip: matrix.tool to the agent, matrix.tool_result back,
 *     the answer to the caller and matrix.sent in the event log; only the
 *     agent asked can answer; a timeout and a lost link answer too;
 *   - an unrelated timer keeps firing while a call waits on the agent.
 */

#include <clawtilla.h>

#include <gio/gio.h>
#include <gio/gunixsocketaddress.h>
#include <glib/gstdio.h>
#include <string.h>

#include "clawt-test-util.h"

#include "core/clawt-daemon-private.h"
#include "core/daemon-matrix-tools.h"

typedef struct {
	gchar        *dir;
	gchar        *config_path;
	ClawtDaemon  *daemon;
	GMainContext *context;
	GPtrArray    *sent;        /* matrix.sent events, as copies */
	gulong        bus_handler;
} Fixture;

static void
on_bus_event(ClawtEventBus *bus, ClawtEvent *event, gpointer user_data)
{
	Fixture *fixture = user_data;

	(void)bus;

	if (g_strcmp0(clawt_event_get_kind(event), CLAWT_MATRIX_TOOLS_EVENT) == 0)
		g_ptr_array_add(fixture->sent, clawt_event_copy(event));
}

static gboolean
probe_yes(void)
{
	return TRUE;
}

/*
 * Four agents, run by a copy of the fake libreclaw that says it has the
 * matrix-glib channel (the start check looks for `matrix-forget` in the
 * binary), so the daemon starts them; the test's own sockets are their
 * links.  One Matrix integration on matrix-glib reaches chief and beta,
 * beta with the tools turned off; plain has its own on libsoup.
 */
static void
fixture_setup(Fixture *fixture)
{
	g_autofree gchar *fake = g_build_filename(CLAWT_TEST_FIXTURES,
		"fake-libreclaw", NULL);
	g_autofree gchar *script = NULL;
	g_autofree gchar *binary = NULL;
	g_autofree gchar *yaml = NULL;
	g_autoptr(GError) error = NULL;

	fixture->dir = g_dir_make_tmp("clawt-mxt-XXXXXX", NULL);
	fixture->config_path = g_build_filename(fixture->dir, "config.yaml",
		NULL);
	fixture->sent = g_ptr_array_new_with_free_func(
		(GDestroyNotify)clawt_event_free);

	g_assert_true(g_file_get_contents(fake, &script, NULL, NULL));
	binary = g_build_filename(fixture->dir, "libreclaw", NULL);
	{
		g_autofree gchar *marked = g_strconcat(script,
			"\n# matrix-forget: this stand-in has the channel\n", NULL);

		g_assert_true(g_file_set_contents(binary, marked, -1, NULL));
		g_assert_cmpint(g_chmod(binary, 0755), ==, 0);
	}

	yaml = g_strdup_printf(
		"daemon:\n"
		"  tailscale: false\n"
		"  state_dir: \"%s/state\"\n"
		"  socket: \"%s/daemon.sock\"\n"
		"  automation_dir: \"%s/pods\"\n"
		"secrets:\n  dir: \"%s/secrets\"\n"
		"skills:\n  dir: \"%s/skills\"\n"
		"rehearsal:\n  budget_usd: 1.0\n  max_turns: 5\n  max_agents: 2\n"
		"defaults:\n  workspace_root: \"%s/agents\"\n"
		"  libreclaw_binary: \"%s\"\n"
		"integrations:\n"
		"  - name: home\n"
		"    type: matrix\n"
		"    scope: selected\n"
		"    agents: [chief, beta]\n"
		"    homeserver: https://matrix.example.org\n"
		"    access_token: {env: CLAWT_TEST_MATRIX_TOOLS_TOKEN}\n"
		"    backend: matrix-glib\n"
		"    rooms: [\"!room:example.org\"]\n"
		"    tools_targets: [\"@zach:example.org\"]\n"
		"    per_agent:\n"
		"      chief: {user_id: \"@chief:example.org\"}\n"
		"      beta: {user_id: \"@beta:example.org\", tools_enabled: false}\n"
		"agents:\n"
		"  - id: chief\n"
		"    enabled: true\n"
		"    model:\n      provider: claude-code\n"
		"    runtime:\n      type: process\n"
		"    env:\n      FAKE_LIBRECLAW_SLEEP: \"600\"\n"
		"    computer:\n      type: none\n"
		"    libreclaw:\n"
		"      channels:\n"
		"        matrix:\n"
		"          accept_invites_from: [\"@owner:example.org\",\n"
		"            \"trusted.example.net\"]\n"
		"  - id: beta\n"
		"    enabled: true\n"
		"    runtime:\n      type: process\n"
		"    env:\n      FAKE_LIBRECLAW_SLEEP: \"600\"\n"
		"    computer:\n      type: none\n"
		"  - id: plain\n"
		"    enabled: true\n"
		"    runtime:\n      type: process\n"
		"    env:\n      FAKE_LIBRECLAW_SLEEP: \"600\"\n"
		"    computer:\n      type: none\n"
		"    integrations:\n"
		"      matrix:\n"
		"        enabled: true\n"
		"        homeserver: https://matrix.example.org\n"
		"        user_id: \"@plain:example.org\"\n"
		"        access_token: {env: CLAWT_TEST_MATRIX_TOOLS_TOKEN}\n"
		"        backend: libsoup\n"
		"        rooms: [\"!room:example.org\"]\n"
		"  - id: lonely\n"
		"    enabled: true\n"
		"    runtime:\n      type: process\n"
		"    env:\n      FAKE_LIBRECLAW_SLEEP: \"600\"\n"
		"    computer:\n      type: none\n",
		fixture->dir, fixture->dir, fixture->dir, fixture->dir,
		fixture->dir, fixture->dir, binary);

	g_file_set_contents(fixture->config_path, yaml, -1, &error);
	g_assert_no_error(error);

	fixture->context = g_main_context_new();
	g_main_context_push_thread_default(fixture->context);
	fixture->daemon = clawt_daemon_new(fixture->config_path,
		fixture->context);
	g_assert_true(clawt_daemon_start(fixture->daemon, &error));
	g_assert_no_error(error);

	/* A rehearsal copy is played by the test: no process, no box. */
	fixture->daemon->rehearsal_no_start = TRUE;
	fixture->daemon->rehearsal_bwrap_probe = probe_yes;
	fixture->bus_handler = g_signal_connect(fixture->daemon->bus, "event",
		G_CALLBACK(on_bus_event), fixture);
}

static void
fixture_teardown(Fixture *fixture)
{
	if (fixture->daemon != NULL) {
		g_signal_handler_disconnect(fixture->daemon->bus,
		                            fixture->bus_handler);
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
	g_clear_pointer(&fixture->sent, g_ptr_array_unref);

	if (fixture->dir != NULL)
		clawt_test_remove_tree(fixture->dir);

	g_clear_pointer(&fixture->dir, g_free);
	g_clear_pointer(&fixture->config_path, g_free);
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
 * the agent running with this link.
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

/* ── Calls ───────────────────────────────────────────────────────── */

typedef struct {
	gboolean  done;
	gboolean  is_error;
	gchar    *text;
} Call;

static void
on_call_answer(GObject *source, GAsyncResult *result, gpointer data)
{
	Call *call = data;
	g_autoptr(JsonNode) reply = clawt_mcp_tools_call_finish(
		CLAWT_MCP_TOOLS(source), result);
	JsonObject *answer = json_object_get_object_member(
		json_node_get_object(reply), "result");

	call->is_error = json_object_get_boolean_member(answer, "isError");
	call->text = g_strdup(json_object_get_string_member(
		json_array_get_object_element(
			json_object_get_array_member(answer, "content"), 0), "text"));
	call->done = TRUE;
}

/*
 * Starts one tool call as @agent the way the daemon's IPC handler does:
 * deferred when the tools say it defers, synchronous otherwise.
 */
static void
call_start(Fixture *fixture, Call *call, const gchar *agent,
           const gchar *tool, const gchar *arguments)
{
	g_autofree gchar *wire = g_strdup_printf(
		"{\"jsonrpc\":\"2.0\",\"id\":7,\"method\":\"tools/call\","
		"\"params\":{\"name\":\"%s\",\"arguments\":%s}}",
		tool, arguments);
	g_autoptr(JsonParser) parser = json_parser_new();
	JsonNode *request;
	ClawtMcpTools *tools = fixture->daemon->mcp_tools;

	memset(call, 0, sizeof(*call));
	g_assert_true(json_parser_load_from_data(parser, wire, -1, NULL));
	request = json_parser_get_root(parser);

	if (clawt_mcp_tools_call_defers(tools, agent, request)) {
		clawt_mcp_tools_call_async(tools, agent, NULL, request,
		                           on_call_answer, call);
		return;
	}

	{
		g_autoptr(JsonNode) reply = clawt_mcp_tools_call(tools, agent, NULL,
		                                                 request);
		JsonObject *answer = json_object_get_object_member(
			json_node_get_object(reply), "result");

		call->is_error = json_object_get_boolean_member(answer, "isError");
		call->text = g_strdup(json_object_get_string_member(
			json_array_get_object_element(
				json_object_get_array_member(answer, "content"), 0),
			"text"));
		call->done = TRUE;
	}
}

static void
call_wait(Fixture *fixture, Call *call)
{
	guint spun;

	for (spun = 0; spun < 5000 && !call->done; spun++)
		pump(fixture, 1);

	g_assert_true(call->done);
	g_test_message("answered%s: %s", call->is_error ? " (error)" : "",
	               call->text);
}

static void
call_clear(Call *call)
{
	g_clear_pointer(&call->text, g_free);
}

/* Whether @agent is offered @tool, by its tools/list. */
static gboolean
listed(Fixture *fixture, const gchar *agent, const gchar *tool)
{
	g_autoptr(JsonNode) list = clawt_mcp_tools_list(
		fixture->daemon->mcp_tools, agent);
	g_autoptr(JsonGenerator) generator = json_generator_new();
	g_autofree gchar *text = NULL;
	g_autofree gchar *quoted = g_strdup_printf("\"%s\"", tool);

	json_generator_set_root(generator, list);
	text = json_generator_to_data(generator, NULL);

	return strstr(text, quoted) != NULL;
}

static const gchar *const ALL_TOOLS[] = {
	"clawtilla_matrix_send", "clawtilla_matrix_rooms",
	"clawtilla_matrix_history", "clawtilla_matrix_media_download",
	"clawtilla_matrix_media_upload", "clawtilla_matrix_react", NULL
};

/* ── The gate ────────────────────────────────────────────────────── */

/*
 * Offered, and called through, only with all three: matrix-glib, the
 * toggle on, the feature in the hello.  Each other agent is offered
 * none of them, and a direct call is refused without a frame.
 */
static void
test_gate(void)
{
	Fixture fixture = { 0 };
	Agent chief = { 0 };
	Agent beta = { 0 };
	Agent plain = { 0 };
	Agent lonely = { 0 };
	static const struct {
		const gchar *agent;
		const gchar *why;
	} refused[] = {
		{ "beta",   "tools_enabled" },
		{ "plain",  "libsoup" },
		{ "lonely", "no Matrix integration" },
	};
	Agent *links[] = { &beta, &plain, &lonely };
	guint i;
	guint t;

	fixture_setup(&fixture);
	agent_connect(&fixture, &chief, "chief", "\"matrix_tools\"");
	agent_connect(&fixture, &beta, "beta", "\"matrix_tools\"");
	agent_connect(&fixture, &plain, "plain", "\"matrix_tools\"");
	agent_connect(&fixture, &lonely, "lonely", "\"matrix_tools\"");

	for (t = 0; ALL_TOOLS[t] != NULL; t++) {
		g_assert_true(listed(&fixture, "chief", ALL_TOOLS[t]));
		g_assert_true(clawt_mcp_tools_is_permitted(
			fixture.daemon->mcp_tools, "chief", ALL_TOOLS[t]));

		for (i = 0; i < G_N_ELEMENTS(refused); i++) {
			g_assert_false(listed(&fixture, refused[i].agent,
			                      ALL_TOOLS[t]));
			g_assert_false(clawt_mcp_tools_is_permitted(
				fixture.daemon->mcp_tools, refused[i].agent,
				ALL_TOOLS[t]));
		}
	}

	/*
	 * TOOLS.org says so too.  It was written at start, before the hello
	 * named the feature, and an agent believes that file over its
	 * tools/list -- so the link's arrival rewrote it.
	 */
	clawt_daemon_render_flush(fixture.daemon);
	{
		static const struct {
			const gchar *agent;
			gboolean     has;
		} files[] = { { "chief", TRUE }, { "beta", FALSE } };

		for (i = 0; i < G_N_ELEMENTS(files); i++) {
			g_autofree gchar *workspace = clawt_agent_config_get_workspace(
				clawt_config_get_agent(fixture.daemon->config,
				                       files[i].agent));
			g_autofree gchar *path = g_build_filename(workspace,
			                                          "TOOLS.org", NULL);
			g_autofree gchar *text = NULL;

			g_assert_true(g_file_get_contents(path, &text, NULL, NULL));
			g_assert_cmpint(strstr(text, "clawtilla_matrix_send") != NULL,
			                ==, files[i].has);
		}
	}

	/* A direct call from each is refused, and nothing reaches its link. */
	for (i = 0; i < G_N_ELEMENTS(refused); i++) {
		Call call;
		g_autofree gchar *why = NULL;

		call_start(&fixture, &call, refused[i].agent,
		           "clawtilla_matrix_send",
		           "{\"room\":\"!room:example.org\",\"body\":\"hi\"}");
		call_wait(&fixture, &call);
		g_assert_true(call.is_error);
		call_clear(&call);
		g_assert_null(agent_expect(&fixture, links[i], "matrix.tool", 50));

		/* And the daemon's own gate says why, for the refusal it gives. */
		g_assert_false(clawt_daemon_matrix_tools_available(
			fixture.daemon, refused[i].agent, &why));
		g_assert_nonnull(strstr(why, refused[i].why));
	}

	agent_close(&lonely);
	agent_close(&plain);
	agent_close(&beta);
	agent_close(&chief);
	fixture_teardown(&fixture);
}

/* Without the feature in its hello, chief is not offered them either. */
static void
test_gate_needs_the_feature(void)
{
	Fixture fixture = { 0 };
	Agent chief = { 0 };
	Call call;
	guint t;

	fixture_setup(&fixture);
	agent_connect(&fixture, &chief, "chief", "\"matrix_verify\"");

	for (t = 0; ALL_TOOLS[t] != NULL; t++)
		g_assert_false(listed(&fixture, "chief", ALL_TOOLS[t]));

	call_start(&fixture, &call, "chief", "clawtilla_matrix_rooms", "{}");
	call_wait(&fixture, &call);
	g_assert_true(call.is_error);
	call_clear(&call);
	g_assert_null(agent_expect(&fixture, &chief, "matrix.tool", 50));

	agent_close(&chief);
	fixture_teardown(&fixture);
}

/* ── The targets ─────────────────────────────────────────────────── */

/*
 * The integration's rooms and tools_targets go out; anything else is
 * refused before a frame is sent, naming tools_targets -- for a send, a
 * read and a reaction alike.
 */
static void
test_targets(void)
{
	Fixture fixture = { 0 };
	Agent chief = { 0 };
	static const gchar *const allowed[] = {
		"!room:example.org", "@zach:example.org", NULL
	};
	static const struct {
		const gchar *tool;
		const gchar *arguments;
	} elsewhere[] = {
		{ "clawtilla_matrix_send",
		  "{\"room\":\"!other:example.org\",\"body\":\"hi\"}" },
		{ "clawtilla_matrix_send",
		  "{\"room\":\"@stranger:example.org\",\"body\":\"hi\","
		  "\"create_dm\":true}" },
		{ "clawtilla_matrix_history", "{\"room\":\"#elsewhere:example.org\"}" },
		{ "clawtilla_matrix_react",
		  "{\"room\":\"!other:example.org\",\"event_id\":\"$e\","
		  "\"key\":\"+\"}" },
	};
	guint i;

	fixture_setup(&fixture);
	agent_connect(&fixture, &chief, "chief", "\"matrix_tools\"");

	for (i = 0; i < G_N_ELEMENTS(elsewhere); i++) {
		Call call;

		call_start(&fixture, &call, "chief", elsewhere[i].tool,
		           elsewhere[i].arguments);
		call_wait(&fixture, &call);
		g_assert_true(call.is_error);
		g_assert_nonnull(strstr(call.text, "tools_targets"));
		call_clear(&call);
		g_assert_null(agent_expect(&fixture, &chief, "matrix.tool", 50));
	}

	/* A room that is not a string was not checked, so it is not sent. */
	{
		Call call;

		call_start(&fixture, &call, "chief", "clawtilla_matrix_send",
		           "{\"room\":42,\"body\":\"hi\"}");
		call_wait(&fixture, &call);
		g_assert_true(call.is_error);
		call_clear(&call);
		g_assert_null(agent_expect(&fixture, &chief, "matrix.tool", 50));
	}

	for (i = 0; allowed[i] != NULL; i++) {
		Call call;
		g_autoptr(JsonObject) frame = NULL;
		g_autofree gchar *arguments = g_strdup_printf(
			"{\"room\":\"%s\",\"body\":\"hi\"}", allowed[i]);
		g_autofree gchar *answer = NULL;
		JsonObject *payload;

		call_start(&fixture, &call, "chief", "clawtilla_matrix_send",
		           arguments);
		frame = agent_expect(&fixture, &chief, "matrix.tool", 2000);
		g_assert_nonnull(frame);
		payload = json_object_get_object_member(frame, "payload");
		g_assert_cmpstr(json_object_get_string_member(payload, "room"), ==,
		                allowed[i]);

		answer = g_strdup_printf(
			"{\"v\":1,\"kind\":\"matrix.tool_result\",\"id\":\"%s\","
			"\"payload\":{\"action\":\"send\",\"ok\":true,"
			"\"room_id\":\"!dm:example.org\",\"event_id\":\"$x\","
			"\"encrypted\":true}}",
			json_object_get_string_member(frame, "id"));
		agent_send(&fixture, &chief, answer);
		call_wait(&fixture, &call);
		g_assert_false(call.is_error);
		call_clear(&call);
	}

	agent_close(&chief);
	fixture_teardown(&fixture);
}

/*
 * A user id in the Matrix channel's accept_invites_from (chief's
 * `libreclaw:` passthrough) is a target without being listed again: the
 * operator's direct chat, by their user id, which libreclaw resolves.
 * Nothing else that list could be taken to mean is: another user on the
 * same server, a user on a server the list names only as a server, and
 * the direct chat's own room id, which the daemon cannot tell apart from
 * any other room -- even after the agent's own answer named it.
 */
static void
test_targets_accept_invites_from(void)
{
	Fixture fixture = { 0 };
	Agent chief = { 0 };
	static const gchar *const refused[] = {
		"@stranger:example.org", "@someone:trusted.example.net",
		"!ownerdm:example.org", NULL
	};
	g_autoptr(JsonObject) frame = NULL;
	g_autofree gchar *answer = NULL;
	JsonObject *payload;
	Call call;
	guint i;

	fixture_setup(&fixture);
	agent_connect(&fixture, &chief, "chief", "\"matrix_tools\"");

	/* The operator, by user id: sent as that user id, for libreclaw. */
	call_start(&fixture, &call, "chief", "clawtilla_matrix_send",
	           "{\"room\":\"@owner:example.org\",\"body\":\"done\"}");
	frame = agent_expect(&fixture, &chief, "matrix.tool", 2000);
	g_assert_nonnull(frame);
	payload = json_object_get_object_member(frame, "payload");
	g_assert_cmpstr(json_object_get_string_member(payload, "room"), ==,
	                "@owner:example.org");

	answer = g_strdup_printf(
		"{\"v\":1,\"kind\":\"matrix.tool_result\",\"id\":\"%s\","
		"\"payload\":{\"action\":\"send\",\"ok\":true,"
		"\"room_id\":\"!ownerdm:example.org\",\"event_id\":\"$x\","
		"\"encrypted\":true}}",
		json_object_get_string_member(frame, "id"));
	agent_send(&fixture, &chief, answer);
	call_wait(&fixture, &call);
	g_assert_false(call.is_error);
	call_clear(&call);

	/* A read of the same chat by user id is let through as well. */
	{
		g_autoptr(JsonObject) history = NULL;

		call_start(&fixture, &call, "chief", "clawtilla_matrix_history",
		           "{\"room\":\"@owner:example.org\"}");
		history = agent_expect(&fixture, &chief, "matrix.tool", 2000);
		g_assert_nonnull(history);
		g_free(answer);
		answer = g_strdup_printf(
			"{\"v\":1,\"kind\":\"matrix.tool_result\",\"id\":\"%s\","
			"\"payload\":{\"action\":\"history\",\"ok\":true,"
			"\"room_id\":\"!ownerdm:example.org\",\"messages\":[]}}",
			json_object_get_string_member(history, "id"));
		agent_send(&fixture, &chief, answer);
		call_wait(&fixture, &call);
		g_assert_false(call.is_error);
		call_clear(&call);
	}

	for (i = 0; refused[i] != NULL; i++) {
		g_autofree gchar *arguments = g_strdup_printf(
			"{\"room\":\"%s\",\"body\":\"hi\"}", refused[i]);

		call_start(&fixture, &call, "chief", "clawtilla_matrix_send",
		           arguments);
		call_wait(&fixture, &call);
		g_assert_true(call.is_error);
		g_assert_nonnull(strstr(call.text, "accept_invites_from"));
		g_assert_nonnull(strstr(call.text, "tools_targets"));
		call_clear(&call);
		g_assert_null(agent_expect(&fixture, &chief, "matrix.tool", 50));
	}

	agent_close(&chief);
	fixture_teardown(&fixture);
}

/* ── The files ───────────────────────────────────────────────────── */

/*
 * The root is chief's workspace, whatever chief sent for it; a path is
 * sent made absolute under it; one that leaves it is refused before
 * anything is sent.
 */
static void
test_root_is_the_workspace(void)
{
	Fixture fixture = { 0 };
	Agent chief = { 0 };
	g_autofree gchar *workspace = NULL;
	g_autofree gchar *root = NULL;
	g_autofree gchar *expected = NULL;
	g_autoptr(JsonObject) frame = NULL;
	JsonObject *payload;
	Call call;
	static const gchar *const outside[] = {
		"{\"room\":\"!room:example.org\",\"path\":\"../escape.txt\"}",
		"{\"room\":\"!room:example.org\",\"path\":\"/etc/passwd\"}",
		"{\"room\":\"!room:example.org\",\"path\":\"a/../../b\"}",
		NULL
	};
	guint i;

	fixture_setup(&fixture);
	agent_connect(&fixture, &chief, "chief", "\"matrix_tools\"");

	workspace = clawt_agent_config_get_workspace(
		clawt_config_get_agent(fixture.daemon->config, "chief"));
	root = g_canonicalize_filename(workspace, NULL);
	expected = g_build_filename(root, "inbox", "photo.png", NULL);

	/* A root of the agent's own choosing is not the root sent. */
	call_start(&fixture, &call, "chief", "clawtilla_matrix_media_download",
	           "{\"room\":\"!room:example.org\",\"event_id\":\"$e\","
	           "\"root\":\"/\",\"path\":\"inbox/photo.png\"}");
	frame = agent_expect(&fixture, &chief, "matrix.tool", 2000);
	g_assert_nonnull(frame);
	payload = json_object_get_object_member(frame, "payload");
	g_assert_cmpstr(json_object_get_string_member(payload, "action"), ==,
	                "media_download");
	g_assert_cmpstr(json_object_get_string_member(payload, "root"), ==, root);
	g_assert_cmpstr(json_object_get_string_member(payload, "path"), ==,
	                expected);

	{
		g_autofree gchar *answer = g_strdup_printf(
			"{\"v\":1,\"kind\":\"matrix.tool_result\",\"id\":\"%s\","
			"\"payload\":{\"action\":\"media_download\",\"ok\":false,"
			"\"reason\":\"not_found\",\"error\":\"no such event\"}}",
			json_object_get_string_member(frame, "id"));

		agent_send(&fixture, &chief, answer);
	}
	call_wait(&fixture, &call);
	g_assert_true(call.is_error);
	g_assert_nonnull(strstr(call.text, "not_found"));
	call_clear(&call);

	/* Out of the workspace: refused here, nothing sent. */
	for (i = 0; outside[i] != NULL; i++) {
		call_start(&fixture, &call, "chief",
		           "clawtilla_matrix_media_upload", outside[i]);
		call_wait(&fixture, &call);
		g_assert_true(call.is_error);
		g_assert_nonnull(strstr(call.text, "outside your workspace"));
		call_clear(&call);
		g_assert_null(agent_expect(&fixture, &chief, "matrix.tool", 50));
	}

	agent_close(&chief);
	fixture_teardown(&fixture);
}

/* ── Rehearsal ───────────────────────────────────────────────────── */

/*
 * A rehearsal copy of chief is offered the tools as chief is, and its
 * send is stubbed and recorded: answered as a rehearsal, never a frame
 * to chief's libreclaw, and in the rehearsal's calls.
 */
static void
test_rehearsal_stubs(void)
{
	Fixture fixture = { 0 };
	Agent chief = { 0 };
	g_autoptr(JsonParser) parser = json_parser_new();
	g_autoptr(GError) error = NULL;
	g_autofree gchar *copy = NULL;
	g_autofree gchar *spec = NULL;
	g_autoptr(JsonNode) report = NULL;
	const gchar *rid;
	JsonArray *calls;
	gboolean found = FALSE;
	Call call;
	guint i;

	/* The predicate the rehearsal asks: three stubbed, three contained. */
	for (i = 0; ALL_TOOLS[i] != NULL; i++) {
		gboolean outward = g_str_has_suffix(ALL_TOOLS[i], "_send") ||
		                   g_str_has_suffix(ALL_TOOLS[i], "_upload") ||
		                   g_str_has_suffix(ALL_TOOLS[i], "_react");

		g_assert_cmpint(clawt_mcp_tools_rehearsal_disposition(
		                    ALL_TOOLS[i], CLAWT_COMPUTER_HOST, NULL), ==,
		                outward ? CLAWT_REHEARSAL_STUB
		                        : CLAWT_REHEARSAL_CONTAINED);
	}

	fixture_setup(&fixture);
	agent_connect(&fixture, &chief, "chief", "\"matrix_tools\"");

	spec = g_strdup("{\"agent_id\":\"chief\",\"brief\":\"Post it.\"}");
	g_assert_true(json_parser_load_from_data(parser, spec, -1, NULL));
	rid = clawt_daemon_rehearsal_begin(fixture.daemon,
		json_node_get_object(json_parser_get_root(parser)), "user", &error);
	g_assert_no_error(error);
	g_assert_nonnull(rid);
	copy = g_strdup_printf("%s-chief", rid);
	g_assert_cmpstr(clawt_daemon_rehearsal_live_of(fixture.daemon, copy),
	                ==, "chief");

	g_assert_true(clawt_mcp_tools_is_permitted(fixture.daemon->mcp_tools,
	                                           copy,
	                                           "clawtilla_matrix_send"));

	call_start(&fixture, &call, copy, "clawtilla_matrix_send",
	           "{\"room\":\"!room:example.org\",\"body\":\"hi\"}");
	call_wait(&fixture, &call);
	g_assert_false(call.is_error);
	g_assert_nonnull(strstr(call.text, "This is a rehearsal"));
	call_clear(&call);
	g_assert_null(agent_expect(&fixture, &chief, "matrix.tool", 100));
	g_assert_cmpuint(fixture.sent->len, ==, 0);

	{
		g_autoptr(JsonParser) ask = json_parser_new();
		g_autofree gchar *payload = g_strdup_printf("{\"id\":\"%s\"}", rid);
		g_autoptr(JsonNode) frame = clawt_ipc_request_new("rehearsal.get",
		                                                  "r1");

		g_assert_true(json_parser_load_from_data(ask, payload, -1, NULL));
		clawt_ipc_frame_set_payload(frame,
			json_node_copy(json_parser_get_root(ask)));
		report = clawt_daemon_handle_request(fixture.daemon, frame);
	}

	calls = json_object_get_array_member(
		clawt_ipc_frame_get_payload(report), "calls");
	for (i = 0; calls != NULL && i < json_array_get_length(calls); i++) {
		JsonObject *one = json_array_get_object_element(calls, i);

		if (g_strcmp0(json_object_get_string_member_with_default(one,
		              "tool", NULL), "clawtilla_matrix_send") == 0 &&
		    g_strcmp0(json_object_get_string_member_with_default(one,
		              "disposition", NULL), "stub") == 0)
			found = TRUE;
	}
	g_assert_true(found);

	agent_close(&chief);
	fixture_teardown(&fixture);
}

/* ── The round trip ──────────────────────────────────────────────── */

typedef struct {
	guint ticks;
} Ticker;

static gboolean
on_tick(gpointer data)
{
	((Ticker *)data)->ticks++;
	return G_SOURCE_CONTINUE;
}

/*
 * matrix.tool reaches the agent with the wire's members; while it waits
 * an unrelated timer keeps firing; another agent echoing the id settles
 * nothing; the agent's answer is the caller's, and the send is in the
 * event log with its room, event id and size.
 *
 * The start of the call has an upper bound on wall-clock time: a call
 * that waited for the agent's answer on the caller's stack -- however it
 * waited -- would take the whole timeout to return.
 *
 * clawt-test: serial /matrix-tools/round-trip
 */
static void
test_round_trip(void)
{
	Fixture fixture = { 0 };
	Agent chief = { 0 };
	Agent beta = { 0 };
	g_autoptr(JsonObject) frame = NULL;
	g_autoptr(GSource) timer = NULL;
	Ticker ticker = { 0 };
	JsonObject *payload;
	JsonArray *mentions;
	ClawtEvent *sent;
	Call call;
	guint spun;
	gint64 started;

	fixture_setup(&fixture);
	agent_connect(&fixture, &chief, "chief", "\"matrix_tools\"");
	agent_connect(&fixture, &beta, "beta", "\"matrix_tools\"");

	/* Long enough for this test's answer; far longer than the bound. */
	clawt_daemon_matrix_tools_set_timeout_ms(fixture.daemon, 5000);
	started = g_get_monotonic_time();
	call_start(&fixture, &call, "chief", "clawtilla_matrix_send",
	           "{\"room\":\"@zach:example.org\",\"body\":\"The report is "
	           "done.\",\"mentions\":\"@zach:example.org, @a:example.org\","
	           "\"thread_root\":\"$root\",\"root\":\"/\"}");
	g_assert_cmpint(g_get_monotonic_time() - started, <, G_USEC_PER_SEC);
	g_assert_false(call.done);

	frame = agent_expect(&fixture, &chief, "matrix.tool", 2000);
	g_assert_nonnull(frame);
	payload = json_object_get_object_member(frame, "payload");
	g_assert_cmpstr(json_object_get_string_member(payload, "action"), ==,
	                "send");
	g_assert_cmpstr(json_object_get_string_member(payload, "body"), ==,
	                "The report is done.");
	g_assert_cmpstr(json_object_get_string_member(payload, "thread_root"),
	                ==, "$root");
	mentions = json_object_get_array_member(payload, "mentions");
	g_assert_cmpuint(json_array_get_length(mentions), ==, 2);
	g_assert_cmpstr(json_array_get_string_element(mentions, 1), ==,
	                "@a:example.org");
	/* A send carries no root, least of all the agent's own. */
	g_assert_false(json_object_has_member(payload, "root"));

	/*
	 * While it waits: the loop is free.  An unrelated timer fires many
	 * times, and the call is still not answered.
	 */
	timer = g_timeout_source_new(5);
	g_source_set_callback(timer, on_tick, &ticker, NULL);
	g_source_attach(timer, fixture.context);
	for (spun = 0; spun < 200 && ticker.ticks < 10; spun++)
		pump(&fixture, 5);
	g_assert_cmpuint(ticker.ticks, >=, 10);
	g_assert_false(call.done);

	/* beta echoing chief's id settles nothing. */
	{
		g_autofree gchar *forged = g_strdup_printf(
			"{\"v\":1,\"kind\":\"matrix.tool_result\",\"id\":\"%s\","
			"\"payload\":{\"action\":\"send\",\"ok\":true,"
			"\"room_id\":\"!dm:example.org\",\"event_id\":\"$forged\"}}",
			json_object_get_string_member(frame, "id"));

		agent_send(&fixture, &beta, forged);
		g_assert_false(call.done);
	}

	{
		g_autofree gchar *answer = g_strdup_printf(
			"{\"v\":1,\"kind\":\"matrix.tool_result\",\"id\":\"%s\","
			"\"payload\":{\"action\":\"send\",\"ok\":true,"
			"\"room_id\":\"!dm:example.org\",\"event_id\":\"$abc\","
			"\"encrypted\":true}}",
			json_object_get_string_member(frame, "id"));

		agent_send(&fixture, &chief, answer);
	}

	call_wait(&fixture, &call);
	g_assert_false(call.is_error);
	g_assert_nonnull(strstr(call.text, "$abc"));
	call_clear(&call);
	g_source_destroy(timer);

	g_assert_cmpuint(fixture.sent->len, ==, 1);
	sent = g_ptr_array_index(fixture.sent, 0);
	g_assert_cmpstr(clawt_event_get_subject(sent), ==, "chief");
	g_assert_cmpstr(clawt_event_get_detail(sent, "action"), ==, "send");
	g_assert_cmpstr(clawt_event_get_detail(sent, "room"), ==,
	                "!dm:example.org");
	g_assert_cmpstr(clawt_event_get_detail(sent, "event_id"), ==, "$abc");
	g_assert_cmpstr(clawt_event_get_detail(sent, "size"), ==, "19");
	g_assert_cmpstr(clawt_event_get_detail(sent, "encrypted"), ==, "true");

	/* A read is not a send: answered, and not in the log. */
	call_start(&fixture, &call, "chief", "clawtilla_matrix_rooms", "{}");
	g_clear_pointer(&frame, json_object_unref);
	frame = agent_expect(&fixture, &chief, "matrix.tool", 2000);
	g_assert_nonnull(frame);
	{
		g_autofree gchar *answer = g_strdup_printf(
			"{\"v\":1,\"kind\":\"matrix.tool_result\",\"id\":\"%s\","
			"\"payload\":{\"action\":\"rooms\",\"ok\":true,\"rooms\":[]}}",
			json_object_get_string_member(frame, "id"));

		agent_send(&fixture, &chief, answer);
	}
	call_wait(&fixture, &call);
	g_assert_false(call.is_error);
	call_clear(&call);
	g_assert_cmpuint(fixture.sent->len, ==, 1);

	agent_close(&beta);
	agent_close(&chief);
	fixture_teardown(&fixture);
}

/* An agent that never answers: the call is answered at the timeout. */
static void
test_timeout_and_lost_link(void)
{
	Fixture fixture = { 0 };
	Agent chief = { 0 };
	g_autoptr(JsonObject) frame = NULL;
	Call call;

	fixture_setup(&fixture);
	agent_connect(&fixture, &chief, "chief", "\"matrix_tools\"");
	clawt_daemon_matrix_tools_set_timeout_ms(fixture.daemon, 200);

	call_start(&fixture, &call, "chief", "clawtilla_matrix_history",
	           "{\"room\":\"!room:example.org\"}");
	frame = agent_expect(&fixture, &chief, "matrix.tool", 2000);
	g_assert_nonnull(frame);
	call_wait(&fixture, &call);
	g_assert_true(call.is_error);
	g_assert_nonnull(strstr(call.text, "did not answer"));
	call_clear(&call);

	/* And one whose link closes is answered then, not at the timeout. */
	clawt_daemon_matrix_tools_set_timeout_ms(fixture.daemon, 600000);
	call_start(&fixture, &call, "chief", "clawtilla_matrix_history",
	           "{\"room\":\"!room:example.org\"}");
	g_clear_pointer(&frame, json_object_unref);
	frame = agent_expect(&fixture, &chief, "matrix.tool", 2000);
	g_assert_nonnull(frame);
	agent_close(&chief);
	call_wait(&fixture, &call);
	g_assert_true(call.is_error);
	g_assert_nonnull(strstr(call.text, "link"));
	call_clear(&call);

	fixture_teardown(&fixture);
}

int
main(int argc, char **argv)
{
	g_setenv("CLAWT_TEST_MATRIX_TOOLS_TOKEN", "syt_not_a_real_token", TRUE);
	g_test_init(&argc, &argv, G_TEST_OPTION_ISOLATE_DIRS, NULL);

	g_test_add_func("/matrix-tools/gate", test_gate);
	g_test_add_func("/matrix-tools/gate-needs-the-feature",
	                test_gate_needs_the_feature);
	g_test_add_func("/matrix-tools/targets", test_targets);
	g_test_add_func("/matrix-tools/targets-accept-invites-from",
	                test_targets_accept_invites_from);
	g_test_add_func("/matrix-tools/root-is-the-workspace",
	                test_root_is_the_workspace);
	g_test_add_func("/matrix-tools/rehearsal-stubs", test_rehearsal_stubs);
	g_test_add_func("/matrix-tools/round-trip", test_round_trip);
	g_test_add_func("/matrix-tools/timeout-and-lost-link",
	                test_timeout_and_lost_link);

	return g_test_run();
}
