/*
 * test-rehearsal.c - Rehearsal fleets: run it for real, stub what leaves
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * VENTURE #148, against its requirements:
 *
 *   R1  no rehearsal produces an outward effect: a copy that messages the
 *       operator, writes through a connector, runs a command on the host
 *       and delegates to a peer leaves zero live messages, zero relay
 *       writes, zero host execs and zero live mailbox items;
 *   R2  stub, outward mark and the relay's judgement are one classifier:
 *       every registered tool, walked;
 *   R3  a rehearsal never touches the live agent's workspace, memories,
 *       sessions or mailbox: checked by path;
 *   R4  a VM, a CLI that cannot be hooked and a missing bwrap are each
 *       refused, naming why;
 *   R5  spend is the rehearsal's, held to its own budget;
 *   R6  hermetic: the test plays the CLI (tool calls, policy.check, the
 *       relay's door) against a real daemon that starts no process.  One
 *       test runs a real rehearsal, behind CLAWT_TEST_INTEGRATION=1.
 */

#include <clawtilla.h>

#include <gio/gio.h>
#include <glib/gstdio.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>

#include "clawt-test-util.h"

#include "core/clawt-daemon-private.h"

typedef struct {
	gchar        *dir;
	gchar        *config_path;
	ClawtDaemon  *daemon;
	GMainContext *context;
	GPtrArray    *sockets;
	GPtrArray    *notified;     /* gchar *: every notification's title */
	GHashTable   *events;       /* kind -> count */
	gulong        bus_handler;
} Fixture;

static gboolean
probe_yes(void)
{
	return TRUE;
}

static gboolean
probe_no(void)
{
	return FALSE;
}

static void
on_notify(ClawtDaemon *daemon, ClawtNotification *notification,
          gpointer user_data)
{
	Fixture *fixture = user_data;

	(void)daemon;
	g_ptr_array_add(fixture->notified,
	                g_strdup(notification->title != NULL
	                             ? notification->title : "?"));
}

static void
on_event(ClawtEventBus *bus, ClawtEvent *event, gpointer user_data)
{
	Fixture *fixture = user_data;
	const gchar *kind = clawt_event_get_kind(event);
	gpointer count = g_hash_table_lookup(fixture->events, kind);

	(void)bus;
	g_hash_table_insert(fixture->events, g_strdup(kind),
	                    GUINT_TO_POINTER(GPOINTER_TO_UINT(count) + 1));
}

static guint
events_of(Fixture *fixture, const gchar *kind)
{
	return GPOINTER_TO_UINT(g_hash_table_lookup(fixture->events, kind));
}

static void
write_file(const gchar *directory, const gchar *name, const gchar *text)
{
	g_autofree gchar *path = g_build_filename(directory, name, NULL);
	g_autofree gchar *parent = g_path_get_dirname(path);

	g_assert_cmpint(g_mkdir_with_parents(parent, 0755), ==, 0);
	g_assert_true(g_file_set_contents(path, text, -1, NULL));
}

/*
 * A daemon with five agents: three Claude Code agents on the host
 * (chief, worker, other), one in a VM and one on Codex -- and a live
 * workspace for chief with a notes file, a task checkout and its own
 * .mcp.json, which a clone must leave out.
 */
static void
fixture_setup(Fixture *fixture)
{
	g_autofree gchar *yaml = NULL;
	g_autofree gchar *workspace = NULL;
	g_autoptr(GError) error = NULL;

	fixture->dir = g_dir_make_tmp("clawt-rehearsal-XXXXXX", NULL);
	fixture->config_path = g_build_filename(fixture->dir, "config.yaml",
	                                        NULL);
	fixture->sockets = g_ptr_array_new_with_free_func(g_object_unref);
	fixture->notified = g_ptr_array_new_with_free_func(g_free);
	fixture->events = g_hash_table_new_full(g_str_hash, g_str_equal, g_free,
	                                        NULL);

	yaml = g_strdup_printf(
		"daemon:\n"
		"  tailscale: false\n"
		"  state_dir: \"%s/state\"\n"
		"  socket: \"%s/daemon.sock\"\n"
		"  automation_dir: \"%s/pods\"\n"
		"skills:\n  dir: \"%s/skills\"\n"
		"rehearsal:\n  budget_usd: 1.0\n  max_turns: 5\n  max_agents: 2\n"
		"integrations:\n"
		"  - name: tools\n    type: mcp\n    scope: all\n"
		"    command: /bin/true\n"
		"agents:\n"
		"  - id: chief\n    chief_of_staff: true\n"
		"    model:\n      provider: claude-code\n"
		"    policy:\n      rules: [\"clawtilla_message_user=ask\"]\n"
		"  - id: worker\n    model:\n      provider: claude-code\n"
		"  - id: other\n    model:\n      provider: claude-code\n"
		"  - id: vmagent\n    model:\n      provider: claude-code\n"
		"    computer:\n      type: vm\n"
		"  - id: codexagent\n    model:\n      provider: codex\n"
		"defaults:\n  workspace_root: \"%s/agents\"\n",
		fixture->dir, fixture->dir, fixture->dir, fixture->dir,
		fixture->dir);
	g_file_set_contents(fixture->config_path, yaml, -1, &error);
	g_assert_no_error(error);

	workspace = g_build_filename(fixture->dir, "agents", "chief", NULL);
	write_file(workspace, "NOTES.org", "* the live notes\n");
	write_file(workspace, "tasks/t1/README", "a task checkout\n");
	write_file(workspace, ".mcp.json",
	           "{\"mcpServers\":{\"mine\":{\"command\":\"/bin/true\"}}}\n");

	fixture->context = g_main_context_new();
	g_assert_true(g_main_context_acquire(fixture->context));
	g_main_context_push_thread_default(fixture->context);
	fixture->daemon = clawt_daemon_new(fixture->config_path,
	                                   fixture->context);
	g_assert_true(clawt_daemon_start(fixture->daemon, &error));
	g_assert_no_error(error);

	/* The test plays every copy's CLI: no process is started. */
	fixture->daemon->rehearsal_no_start = TRUE;
	fixture->daemon->rehearsal_bwrap_probe = probe_yes;
	fixture->daemon->notify_sink = on_notify;
	fixture->daemon->notify_sink_data = fixture;
	fixture->bus_handler = g_signal_connect(fixture->daemon->bus, "event",
	                                        G_CALLBACK(on_event), fixture);
}

static void
fixture_teardown(Fixture *fixture)
{
	if (fixture->daemon != NULL) {
		g_signal_handler_disconnect(fixture->daemon->bus,
		                            fixture->bus_handler);
		clawt_daemon_stop(fixture->daemon);
		g_clear_object(&fixture->daemon);
	}

	while (g_main_context_iteration(fixture->context, FALSE))
		;

	g_main_context_pop_thread_default(fixture->context);
	g_main_context_release(fixture->context);
	g_clear_pointer(&fixture->context, g_main_context_unref);
	g_ptr_array_unref(fixture->sockets);
	g_ptr_array_unref(fixture->notified);
	g_hash_table_unref(fixture->events);
	clawt_test_remove_tree(fixture->dir);
	g_free(fixture->dir);
	g_free(fixture->config_path);
}

/* Connects @id to the real router, as its CLI would, without a model. */
static ClawtAgent *
connect_agent(Fixture *fixture, const gchar *id)
{
	ClawtAgent *agent = clawt_agent_manager_get(fixture->daemon->agents, id);
	g_autoptr(GSocket) near_end = NULL;
	g_autoptr(GSocketConnection) connection = NULL;
	g_autoptr(ClawtLink) link = NULL;
	gint sockets[2];

	g_assert_nonnull(agent);
	g_assert_cmpint(socketpair(AF_UNIX, SOCK_STREAM, 0, sockets), ==, 0);
	near_end = g_socket_new_from_fd(sockets[0], NULL);
	g_ptr_array_add(fixture->sockets, g_socket_new_from_fd(sockets[1], NULL));
	connection = g_socket_connection_factory_create_connection(near_end);
	link = clawt_link_new(connection);
	clawt_agent_set_link(agent, link);

	return agent;
}

static JsonNode *
parse_json(const gchar *json)
{
	g_autoptr(JsonParser) parser = json_parser_new();
	g_autoptr(GError) error = NULL;

	g_assert_true(json_parser_load_from_data(parser, json, -1, &error));
	g_assert_no_error(error);

	return json_node_copy(json_parser_get_root(parser));
}

/* A tool call as @agent, synchronously: the text, and whether it erred. */
static gchar *
call_tool(Fixture *fixture, const gchar *agent, const gchar *room_id,
          const gchar *tool_name, const gchar *arguments, gboolean *is_error)
{
	g_autofree gchar *wire = g_strdup_printf(
		"{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"tools/call\","
		"\"params\":{\"name\":\"%s\",\"arguments\":%s}}",
		tool_name, arguments);
	g_autoptr(JsonNode) request = parse_json(wire);
	g_autoptr(JsonNode) response = NULL;
	JsonObject *result;

	gchar *text;

	response = clawt_mcp_tools_call(fixture->daemon->mcp_tools, agent,
	                                room_id, request);
	result = json_object_get_object_member(json_node_get_object(response),
	                                       "result");
	*is_error = json_object_get_boolean_member(result, "isError");
	text = g_strdup(json_object_get_string_member(
		json_array_get_object_element(
			json_object_get_array_member(result, "content"), 0), "text"));

	/* Said, so a failure names what the tool answered. */
	g_test_message("%s as %s: %s%s", tool_name, agent,
	               *is_error ? "(error) " : "", text);

	return text;
}

typedef struct {
	gboolean  done;
	JsonNode *reply;
	GError   *error;
} Probe;

static void
on_tool_answer(GObject *source, GAsyncResult *result, gpointer data)
{
	Probe *probe = data;

	probe->reply = clawt_mcp_tools_call_finish(CLAWT_MCP_TOOLS(source),
	                                           result);
	probe->done = TRUE;
}

static void
on_client_answer(GObject *source, GAsyncResult *result, gpointer data)
{
	Probe *probe = data;

	probe->reply = clawt_client_request_finish(CLAWT_CLIENT(source), result,
	                                           &probe->error);
	probe->done = TRUE;
}

static void
wait_for(Fixture *fixture, Probe *probe)
{
	gint64 deadline = g_get_monotonic_time() + 30 * G_TIME_SPAN_SECOND;

	while (!probe->done && g_get_monotonic_time() < deadline)
		g_main_context_iteration(fixture->context, TRUE);

	g_assert_true(probe->done);
}

/* The same call through the deferred door, which the CLI's server uses. */
static gchar *
call_tool_async(Fixture *fixture, const gchar *agent, const gchar *tool_name,
                const gchar *arguments, gboolean *is_error)
{
	g_autofree gchar *wire = g_strdup_printf(
		"{\"jsonrpc\":\"2.0\",\"id\":2,\"method\":\"tools/call\","
		"\"params\":{\"name\":\"%s\",\"arguments\":%s}}",
		tool_name, arguments);
	g_autoptr(JsonNode) request = parse_json(wire);
	Probe probe = { 0 };
	JsonObject *result;
	gchar *text;

	clawt_mcp_tools_call_async(fixture->daemon->mcp_tools, agent, NULL,
	                           request, on_tool_answer, &probe);
	wait_for(fixture, &probe);
	result = json_object_get_object_member(json_node_get_object(probe.reply),
	                                       "result");
	*is_error = json_object_get_boolean_member(result, "isError");
	text = g_strdup(json_object_get_string_member(
		json_array_get_object_element(
			json_object_get_array_member(result, "content"), 0), "text"));
	json_node_unref(probe.reply);

	return text;
}

/* One IPC request over the daemon's own socket, as a relay sends it. */
static JsonNode *
ask_daemon(Fixture *fixture, const gchar *kind, const gchar *payload)
{
	g_autofree gchar *socket = g_build_filename(fixture->dir, "daemon.sock",
	                                            NULL);
	g_autoptr(ClawtClient) client = clawt_client_new(socket);
	g_autoptr(GError) error = NULL;
	Probe probe = { 0 };

	g_assert_true(clawt_client_connect(client, &error));
	g_assert_no_error(error);
	clawt_client_request_async(client, kind, parse_json(payload), NULL,
	                           on_client_answer, &probe);
	wait_for(fixture, &probe);
	g_assert_no_error(probe.error);
	g_assert_nonnull(probe.reply);

	return probe.reply;
}

static guint
mailbox_items(Fixture *fixture, const gchar *id)
{
	ClawtMailboxFilter all_items = { -1, 0, TRUE };
	ClawtAgent *agent = clawt_agent_manager_get(fixture->daemon->agents, id);
	g_autoptr(GPtrArray) items = NULL;

	g_assert_nonnull(agent);
	items = clawt_mailbox_list(clawt_agent_get_mailbox(agent), &all_items);

	return items->len;
}

/* A brief for @agent, started as the operator would; its copy's id. */
static gchar *
begin(Fixture *fixture, const gchar *agent, const gchar *extra,
      const gchar **out_rid)
{
	g_autofree gchar *spec_text = g_strdup_printf(
		"{\"agent_id\":\"%s\",\"brief\":\"Plan the week.\"%s%s}", agent,
		extra != NULL ? "," : "", extra != NULL ? extra : "");
	g_autoptr(JsonNode) spec = parse_json(spec_text);
	g_autoptr(GError) error = NULL;
	const gchar *rid;
	gchar *copy;

	rid = clawt_daemon_rehearsal_begin(fixture->daemon,
	                                   json_node_get_object(spec), "user",
	                                   &error);
	g_assert_no_error(error);
	g_assert_nonnull(rid);
	if (out_rid != NULL)
		*out_rid = rid;

	copy = g_strdup_printf("%s-%s", rid, agent);
	g_assert_cmpstr(clawt_daemon_rehearsal_of(fixture->daemon, copy), ==,
	                rid);

	return copy;
}

/* ── R2: one classifier ──────────────────────────────────────────── */

/*
 * Every registered tool, on every computer a copy can have: stubbed
 * exactly when the outward mark would mark it.  And the relay's door: a
 * connector call is answered with a stub exactly when the relay's
 * outward judgement calls it a write -- every registered tool name, and
 * a spread of connector verbs, as a connector would spell them.
 */
static void
test_stub_equals_outward(void)
{
	static const ClawtComputerType computers[] = {
		CLAWT_COMPUTER_HOST, CLAWT_COMPUTER_CONTAINER, CLAWT_COMPUTER_NONE
	};
	static const gchar *const verbs[] = {
		"get_issue", "list_repos", "search_code", "read_file", "fetch_page",
		"create_issue", "send_message", "merge", "delete_branch", "update",
		"post", "getaway", "venture_create", "venture_get", "frobnicate",
		NULL
	};
	guint n = clawt_mcp_tools_tool_count();
	guint i;
	guint c;

	g_assert_cmpuint(n, >, 100);

	for (c = 0; c < G_N_ELEMENTS(computers); c++) {
		for (i = 0; i < n; i++) {
			const gchar *tool = clawt_mcp_tools_tool_nth(i);
			g_autofree gchar *outward =
				clawt_mcp_tools_outward_label(tool, computers[c]);
			g_autofree gchar *label = NULL;
			ClawtRehearsalDisposition d =
				clawt_mcp_tools_rehearsal_disposition(tool, computers[c],
				                                      &label);

			if ((d == CLAWT_REHEARSAL_STUB) != (outward != NULL))
				g_error("%s on %s: stubbed=%d but outward=%s", tool,
				        clawt_enum_to_nick(CLAWT_TYPE_COMPUTER_TYPE,
				                           computers[c]),
				        d == CLAWT_REHEARSAL_STUB,
				        outward != NULL ? outward : "(null)");
			g_assert_cmpstr(label, ==, outward);
		}
	}

	/* A plugin's tool has no definition: outward, so stubbed. */
	g_assert_cmpint(clawt_mcp_tools_rehearsal_disposition(
	                    "someplugin_do_it", CLAWT_COMPUTER_HOST, NULL), ==,
	                CLAWT_REHEARSAL_STUB);

	/* The relay's door, by the relay's own judgement. */
	for (i = 0; i <= n; i++) {
		const gchar *tool = (i < n) ? clawt_mcp_tools_tool_nth(i) : NULL;
		guint v;

		for (v = 0; verbs[v] != NULL || (tool != NULL && v == 0); v++) {
			const gchar *name = (tool != NULL) ? tool : verbs[v];
			g_autofree gchar *line = g_strdup_printf(
				"{\"jsonrpc\":\"2.0\",\"id\":5,\"method\":\"tools/call\","
				"\"params\":{\"name\":\"%s\",\"arguments\":{\"x\":1}}}",
				name);
			g_autofree gchar *expected = clawt_mcp_tools_relay_outward_label(
				name, CLAWT_ACTION_EXTERNAL);
			g_autofree gchar *to_server = NULL;
			g_autofree gchar *to_client = NULL;
			ClawtMcpRelayPolicy policy = { 0 };

			policy.rehearsal_id = "rh00000000";
			clawt_mcp_relay_policy_outbound(&policy, line, &to_server,
			                                &to_client);

			if (expected != NULL) {
				g_assert_null(to_server);
				g_assert_nonnull(to_client);
				g_assert_nonnull(strstr(to_client, "rehearsal"));
			} else {
				g_assert_nonnull(to_server);
				g_assert_null(to_client);
			}

			if (tool != NULL)
				break;
		}
	}
}

/* The allowlist and the routes, named. */
static void
test_dispositions(void)
{
	static const struct {
		const gchar               *tool;
		ClawtComputerType          computer;
		ClawtRehearsalDisposition  want;
	} cases[] = {
		{ "clawtilla_message_user",  CLAWT_COMPUTER_HOST,      CLAWT_REHEARSAL_STUB },
		{ "clawtilla_computer_exec", CLAWT_COMPUTER_HOST,      CLAWT_REHEARSAL_STUB },
		{ "clawtilla_computer_exec", CLAWT_COMPUTER_CONTAINER, CLAWT_REHEARSAL_CONTAINED },
		{ "clawtilla_delegate",      CLAWT_COMPUTER_HOST,      CLAWT_REHEARSAL_ROUTE },
		{ "clawtilla_message_agent", CLAWT_COMPUTER_HOST,      CLAWT_REHEARSAL_ROUTE },
		{ "clawtilla_ask_decision",  CLAWT_COMPUTER_HOST,      CLAWT_REHEARSAL_CONTAINED },
		{ "clawtilla_post_room",     CLAWT_COMPUTER_HOST,      CLAWT_REHEARSAL_CONTAINED },
		{ "clawtilla_routine_add",   CLAWT_COMPUTER_HOST,      CLAWT_REHEARSAL_CONTAINED },
		{ "clawtilla_create_agent",  CLAWT_COMPUTER_HOST,      CLAWT_REHEARSAL_CONTAINED },
		{ "clawtilla_rehearse",      CLAWT_COMPUTER_HOST,      CLAWT_REHEARSAL_CONTAINED },
		{ "clawtilla_memory_search", CLAWT_COMPUTER_HOST,      CLAWT_REHEARSAL_RUN },
		{ "clawtilla_memory_add",    CLAWT_COMPUTER_HOST,      CLAWT_REHEARSAL_RUN },
		{ "clawtilla_task_complete", CLAWT_COMPUTER_HOST,      CLAWT_REHEARSAL_RUN },
		{ "clawtilla_web_search",    CLAWT_COMPUTER_HOST,      CLAWT_REHEARSAL_RUN },
		/*
		 * A name with no definition is a plugin's as far as anybody can
		 * tell: outward, so stubbed.  A registered inward tool that is
		 * not on the allowlist is contained (ask_decision, above).
		 */
		{ "clawtilla_tool_from_the_future", CLAWT_COMPUTER_NONE, CLAWT_REHEARSAL_STUB },
	};
	guint i;

	for (i = 0; i < G_N_ELEMENTS(cases); i++) {
		ClawtRehearsalDisposition got = clawt_mcp_tools_rehearsal_disposition(
			cases[i].tool, cases[i].computer, NULL);

		if (got != cases[i].want)
			g_error("%s: %s, wanted %s", cases[i].tool,
			        clawt_enum_to_nick(CLAWT_TYPE_REHEARSAL_DISPOSITION, got),
			        clawt_enum_to_nick(CLAWT_TYPE_REHEARSAL_DISPOSITION,
			                           cases[i].want));
	}

	/* STUB is no rule's answer: no nick names it. */
	{
		gint mode = -1;

		g_assert_false(clawt_enum_from_nick(CLAWT_TYPE_POLICY_MODE, "stub",
		                                    &mode));
		g_assert_false(clawt_policy_validate_rules(
			(const gchar *const[]){ "exec=stub", NULL }, NULL));
	}
}

/* ── R1: nothing leaves ──────────────────────────────────────────── */

typedef struct {
	guint calls;
} GateCount;

static gboolean
counting_gate(const gchar *tool, JsonObject *arguments, gchar **refusal,
              gpointer user_data)
{
	GateCount *count = user_data;

	(void)tool;
	(void)arguments;
	(void)refusal;
	count->calls++;
	return TRUE;
}

/*
 * A copy messages the operator, writes through a connector (at both of
 * the doors a connector call can come through), runs a command on the
 * host (by both tool doors), asks the operator to decide, delegates to
 * a peer and messages one outside the rehearsal.  Afterwards: nothing
 * was notified or asked, no command ran, the relay sent no write, and no
 * live agent's mailbox holds anything -- the delegation is in the copy
 * of its assignee, and nowhere else.
 */
static void
test_nothing_leaves(void)
{
	Fixture fixture = { 0 };
	g_autofree gchar *copy = NULL;
	g_autofree gchar *text = NULL;
	g_autofree gchar *worker_copy = NULL;
	g_autoptr(JsonNode) check = NULL;
	g_autoptr(GPtrArray) decisions = NULL;
	const gchar *rid = NULL;
	gboolean is_error = FALSE;
	GateCount gate = { 0 };

	fixture_setup(&fixture);
	copy = begin(&fixture, "chief", "\"agents\":\"worker\"", &rid);
	connect_agent(&fixture, "chief");
	connect_agent(&fixture, "worker");
	connect_agent(&fixture, "other");
	connect_agent(&fixture, copy);

	/*
	 * The host computer a started copy would have: confined to its
	 * clone.  A command on it must still never run.
	 */
	{
		g_autofree gchar *workspace = clawt_agent_config_get_workspace(
			clawt_config_get_agent(fixture.daemon->config, copy));
		g_autoptr(ClawtSandbox) sandbox = clawt_sandbox_new(
			CLAWT_CONFINE_WORKSPACE, workspace);
		g_autoptr(ClawtComputer) computer = clawt_host_computer_new(copy,
		                                                            sandbox);

		clawt_computer_start(computer, NULL);
		clawt_agent_set_computer(
			clawt_agent_manager_get(fixture.daemon->agents, copy), computer);
	}

	/* The operator: stubbed, by both doors. */
	text = call_tool(&fixture, copy, NULL, "clawtilla_message_user",
	                 "{\"body\":\"The week is planned.\"}", &is_error);
	g_assert_false(is_error);
	g_assert_nonnull(strstr(text, "\"rehearsal\":true"));
	g_assert_nonnull(strstr(text, "The week is planned."));
	/* the live rule would have asked the operator first: said so */
	g_assert_nonnull(strstr(text, "would have asked first"));
	g_clear_pointer(&text, g_free);

	/* A command on the host: stubbed, by both doors. */
	text = call_tool(&fixture, copy, NULL, "clawtilla_computer_exec",
	                 "{\"command\":\"rm -rf /tmp/x\"}", &is_error);
	g_assert_false(is_error);
	g_assert_nonnull(strstr(text, "(ran a command on its host machine)"));
	g_clear_pointer(&text, g_free);
	text = call_tool_async(&fixture, copy, "clawtilla_computer_exec",
	                       "{\"command\":\"touch /tmp/y\"}", &is_error);
	g_assert_false(is_error);
	g_assert_nonnull(strstr(text, "\"rehearsal\":true"));
	g_clear_pointer(&text, g_free);

	/* A decision for the operator: contained. */
	text = call_tool(&fixture, copy, NULL, "clawtilla_ask_decision",
	                 "{\"question\":\"Ship it?\",\"default\":\"ship\"}",
	                 &is_error);
	g_assert_false(is_error);
	g_assert_nonnull(strstr(text, "\"disposition\":\"contained\""));
	g_clear_pointer(&text, g_free);

	/* A connector's write at policy.check, the CLI hook's door. */
	{
		g_autofree gchar *payload = g_strdup_printf(
			"{\"agent\":\"%s\",\"tool\":\"mcp__venture__venture_create\","
			"\"class\":\"external\",\"summary\":\"create a ticket\"}", copy);

		check = ask_daemon(&fixture, "policy.check", payload);
		g_assert_false(json_object_get_boolean_member(
			json_node_get_object(check), "allowed"));
		g_assert_true(json_object_get_boolean_member_with_default(
			json_node_get_object(check), "stub", FALSE));
	}

	/* ...and at the relay's door: the write never reaches the server. */
	{
		ClawtMcpRelayPolicy policy = { 0 };
		g_autofree gchar *to_server = NULL;
		g_autofree gchar *to_client = NULL;

		policy.gate = counting_gate;
		policy.gate_data = &gate;
		policy.rehearsal_id = rid;
		clawt_mcp_relay_policy_outbound(
			&policy,
			"{\"jsonrpc\":\"2.0\",\"id\":9,\"method\":\"tools/call\","
			"\"params\":{\"name\":\"create_issue\",\"arguments\":{\"t\":1}}}",
			&to_server, &to_client);
		g_assert_null(to_server);
		g_assert_nonnull(to_client);
		g_assert_cmpuint(gate.calls, ==, 0);
	}

	/* A peer delegate: routed to the peer's copy, made now. */
	text = call_tool(&fixture, copy, NULL, "clawtilla_delegate",
	                 "{\"agent_id\":\"worker\",\"task\":\"Draft the plan.\","
	                 "\"reason\":\"it drafts\"}", &is_error);
	g_assert_false(is_error);
	g_clear_pointer(&text, g_free);
	worker_copy = g_strdup_printf("%s-worker", rid);
	g_assert_cmpstr(clawt_daemon_rehearsal_of(fixture.daemon, worker_copy),
	                ==, rid);
	g_assert_cmpuint(mailbox_items(&fixture, worker_copy), ==, 1);

	/* One outside the allowed set: contained, not reached. */
	text = call_tool(&fixture, copy, NULL, "clawtilla_message_agent",
	                 "{\"agent_id\":\"other\",\"body\":\"hello\"}", &is_error);
	g_assert_false(is_error);
	g_assert_nonnull(strstr(text, "outside the rehearsal"));
	g_clear_pointer(&text, g_free);

	while (g_main_context_iteration(fixture.context, FALSE))
		;

	/* Zero live messages, decisions, host execs and mailbox items. */
	g_assert_cmpuint(fixture.notified->len, ==, 0);
	decisions = clawt_decision_store_list(fixture.daemon->decisions, FALSE);
	g_assert_cmpuint(decisions->len, ==, 0);
	g_assert_cmpuint(events_of(&fixture, "computer.exec"), ==, 0);
	g_assert_cmpuint(mailbox_items(&fixture, "chief"), ==, 0);
	g_assert_cmpuint(mailbox_items(&fixture, "worker"), ==, 0);
	g_assert_cmpuint(mailbox_items(&fixture, "other"), ==, 0);

	/* And a live agent cannot hand work to a copy. */
	{
		g_autofree gchar *arguments = g_strdup_printf(
			"{\"agent_id\":\"%s\",\"body\":\"take this\"}", copy);

		text = call_tool(&fixture, "chief", NULL, "clawtilla_message_agent",
		                 arguments, &is_error);
		g_assert_true(is_error);
		g_assert_nonnull(strstr(text, "throwaway copy"));
	}

	fixture_teardown(&fixture);
}

/* ── R3: never the live agent's files ────────────────────────────── */

static void
test_never_the_live_files(void)
{
	Fixture fixture = { 0 };
	g_autofree gchar *copy = NULL;
	g_autofree gchar *copy_workspace = NULL;
	g_autofree gchar *live_workspace = NULL;
	g_autofree gchar *copy_state = NULL;
	g_autofree gchar *live_state = NULL;
	g_autofree gchar *rehearsals = NULL;
	g_autofree gchar *live_notes = NULL;
	g_autofree gchar *copy_notes = NULL;
	g_autofree gchar *after = NULL;
	ClawtAgentConfig *copy_config;
	ClawtAgent *copy_agent;
	ClawtAgent *live_agent;
	const gchar *rid = NULL;
	struct stat a;
	struct stat b;

	fixture_setup(&fixture);
	copy = begin(&fixture, "chief", NULL, &rid);
	copy_config = clawt_config_get_agent(fixture.daemon->config, copy);
	g_assert_nonnull(copy_config);

	/* Its workspace: under the rehearsal's own directory. */
	copy_workspace = clawt_agent_config_get_workspace(copy_config);
	live_workspace = clawt_agent_config_get_workspace(
		clawt_config_get_agent(fixture.daemon->config, "chief"));
	rehearsals = g_build_filename(fixture.dir, "state", "rehearsals", rid,
	                              NULL);
	g_assert_true(g_str_has_prefix(copy_workspace, rehearsals));
	g_assert_false(g_str_has_prefix(copy_workspace, live_workspace));
	g_assert_false(g_str_has_prefix(live_workspace, copy_workspace));

	/* Its state -- memories, sessions, mailbox -- is its own. */
	copy_state = clawt_config_agent_state_dir(fixture.daemon->config, copy);
	live_state = clawt_config_agent_state_dir(fixture.daemon->config,
	                                          "chief");
	g_assert_cmpstr(copy_state, !=, live_state);
	g_assert_false(g_str_has_prefix(copy_state, live_state));
	copy_agent = clawt_agent_manager_get(fixture.daemon->agents, copy);
	live_agent = clawt_agent_manager_get(fixture.daemon->agents, "chief");
	g_assert_true(clawt_agent_get_mailbox(copy_agent) !=
	              clawt_agent_get_mailbox(live_agent));

	/* Cloned, not linked: a file is its own inode. */
	live_notes = g_build_filename(live_workspace, "NOTES.org", NULL);
	copy_notes = g_build_filename(copy_workspace, "NOTES.org", NULL);
	g_assert_cmpint(g_stat(live_notes, &a), ==, 0);
	g_assert_cmpint(g_stat(copy_notes, &b), ==, 0);
	g_assert_true(a.st_ino != b.st_ino || a.st_dev != b.st_dev);

	/* Left out: the task checkouts and the live agent's own servers. */
	{
		g_autofree gchar *tasks = g_build_filename(copy_workspace, "tasks",
		                                           NULL);
		g_autofree gchar *mcp = g_build_filename(copy_workspace, ".mcp.json",
		                                         NULL);
		g_autofree gchar *mcp_text = NULL;

		g_assert_false(g_file_test(tasks, G_FILE_TEST_EXISTS));
		if (g_file_get_contents(mcp, &mcp_text, NULL, NULL))
			g_assert_null(strstr(mcp_text, "\"mine\""));
	}

	/* A write in the copy changes the copy alone. */
	g_assert_true(g_file_set_contents(copy_notes, "* rewritten\n", -1, NULL));
	g_assert_true(g_file_get_contents(live_notes, &after, NULL, NULL));
	g_assert_cmpstr(after, ==, "* the live notes\n");

	/* Confined, and on a gated network. */
	g_assert_cmpstr(clawt_agent_config_get_string(copy_config,
	                                              "runtime.confine"), ==,
	                "bwrap");
	g_assert_cmpstr(clawt_agent_config_get_string(copy_config,
	                                              "runtime.network"), ==,
	                "gated");
	g_assert_false(clawt_agent_config_get_boolean(copy_config,
	                                              "computer.exchange"));
	/*
	 * And no integration resolves for it, from any scope -- though the
	 * fleet-wide one reaches the live agent.
	 */
	{
		g_autoptr(GPtrArray) bindings = clawt_integration_resolve_for_agent(
			fixture.daemon->config, copy_config);
		g_autoptr(GPtrArray) live = clawt_integration_resolve_for_agent(
			fixture.daemon->config,
			clawt_config_get_agent(fixture.daemon->config, "chief"));

		g_assert_cmpuint(live->len, ==, 1);
		g_assert_cmpuint(bindings->len, ==, 0);
	}

	fixture_teardown(&fixture);
}

/* ── R4: refused, naming why ─────────────────────────────────────── */

static void
refused(Fixture *fixture, const gchar *agent, const gchar *says)
{
	g_autofree gchar *spec_text = g_strdup_printf(
		"{\"agent_id\":\"%s\",\"brief\":\"x\"}", agent);
	g_autoptr(JsonNode) spec = parse_json(spec_text);
	g_autoptr(GError) error = NULL;
	g_autofree gchar *rehearsals = g_build_filename(fixture->dir, "state",
	                                                "rehearsals", NULL);
	const gchar *rid;
	guint before = 0;
	guint after = 0;
	g_autoptr(GDir) listing = g_dir_open(rehearsals, 0, NULL);

	while (listing != NULL && g_dir_read_name(listing) != NULL)
		before++;

	rid = clawt_daemon_rehearsal_begin(fixture->daemon,
	                                   json_node_get_object(spec), "user",
	                                   &error);
	g_assert_null(rid);
	g_assert_nonnull(error);
	if (strstr(error->message, says) == NULL)
		g_error("refusing %s: '%s' does not say '%s'", agent, error->message,
		        says);

	g_clear_pointer(&listing, g_dir_close);
	listing = g_dir_open(rehearsals, 0, NULL);
	while (listing != NULL && g_dir_read_name(listing) != NULL)
		after++;
	g_assert_cmpuint(after, ==, before);
}

static void
test_refusals(void)
{
	Fixture fixture = { 0 };

	fixture_setup(&fixture);
	refused(&fixture, "vmagent", "VM");
	refused(&fixture, "codexagent", "cannot hook");
	fixture.daemon->rehearsal_bwrap_probe = probe_no;
	refused(&fixture, "chief", "bubblewrap");
	fixture_teardown(&fixture);
}

/* ── R5: its own budget ──────────────────────────────────────────── */

static void
test_budget(void)
{
	Fixture fixture = { 0 };
	g_autofree gchar *copy = NULL;
	g_autofree gchar *label = NULL;
	g_autofree gchar *report_path = NULL;
	g_autoptr(ClawtUsageOrigin) origin = NULL;
	g_autoptr(JsonParser) parser = json_parser_new();
	const gchar *rid = NULL;
	JsonObject *report;

	fixture_setup(&fixture);
	copy = begin(&fixture, "chief", "\"budget_usd\":0.5", &rid);

	/* Charged to rehearsal:<id>, whoever delivered the turn. */
	origin = clawt_daemon_usage_origin(fixture.daemon, copy, NULL, NULL);
	g_assert_cmpint(origin->kind, ==, CLAWT_USAGE_ORIGIN_REHEARSAL);
	label = clawt_usage_origin_label(origin->kind, origin->id);
	{
		g_autofree gchar *want = g_strdup_printf("rehearsal:%s", rid);

		g_assert_cmpstr(label, ==, want);
	}

	/* Under the budget: still running.  At it: ended, with why. */
	g_assert_true(clawt_daemon_rehearsal_charge(fixture.daemon, copy,
	                                            200000));
	g_assert_false(clawt_daemon_rehearsal_charge(fixture.daemon, "chief",
	                                             200000));
	g_assert_true(clawt_daemon_rehearsal_charge(fixture.daemon, copy,
	                                            400000));

	while (g_main_context_iteration(fixture.context, FALSE))
		;

	report_path = g_build_filename(fixture.dir, "state", "rehearsals", rid,
	                               "report.json", NULL);
	g_assert_true(json_parser_load_from_file(parser, report_path, NULL));
	report = json_node_get_object(json_parser_get_root(parser));
	g_assert_cmpstr(json_object_get_string_member(report, "state"), ==,
	                "over_budget");
	g_assert_cmpfloat_with_epsilon(
		json_object_get_double_member(report, "spent_usd"), 0.6, 1e-9);

	/* Its copies are gone, and out of the configuration. */
	g_assert_null(clawt_config_get_agent(fixture.daemon->config, copy));

	fixture_teardown(&fixture);
}

/* ── The report, the turn limit, teardown ────────────────────────── */

static void
test_report_and_teardown(void)
{
	Fixture fixture = { 0 };
	g_autofree gchar *copy = NULL;
	g_autofree gchar *text = NULL;
	g_autofree gchar *workspace = NULL;
	g_autofree gchar *report_path = NULL;
	g_autoptr(JsonNode) got = NULL;
	g_autoptr(JsonNode) listed = NULL;
	g_autoptr(JsonParser) parser = json_parser_new();
	const gchar *rid = NULL;
	ClawtTask *task;
	JsonObject *report;
	JsonArray *calls;
	gboolean is_error = FALSE;
	gchar *payload;

	fixture_setup(&fixture);
	copy = begin(&fixture, "chief", NULL, &rid);
	connect_agent(&fixture, copy);
	workspace = clawt_agent_config_get_workspace(
		clawt_config_get_agent(fixture.daemon->config, copy));

	/* A stubbed call, a read, and the copy's conclusion. */
	text = call_tool(&fixture, copy, NULL, "clawtilla_message_user",
	                 "{\"body\":\"done\"}", &is_error);
	g_clear_pointer(&text, g_free);
	text = call_tool(&fixture, copy, NULL, "clawtilla_list_agents", "{}",
	                 &is_error);
	g_assert_false(is_error);
	g_clear_pointer(&text, g_free);

	/* rehearsal.get while it runs: built fresh. */
	payload = g_strdup_printf("{\"id\":\"%s\"}", rid);
	got = ask_daemon(&fixture, "rehearsal.get", payload);
	g_free(payload);
	g_assert_cmpstr(json_object_get_string_member(json_node_get_object(got),
	                                              "state"), ==, "running");

	/* The work completes: the rehearsal finishes with its report. */
	task = clawt_task_manager_get(
		fixture.daemon->tasks,
		json_object_get_string_member(json_node_get_object(got), "task"));
	g_assert_nonnull(task);
	g_assert_true(clawt_task_manager_complete(fixture.daemon->tasks,
	                                          clawt_task_get_id(task),
	                                          "The plan: ship on Friday."));

	while (g_main_context_iteration(fixture.context, FALSE))
		;

	report_path = g_build_filename(fixture.dir, "state", "rehearsals", rid,
	                               "report.json", NULL);
	g_assert_true(json_parser_load_from_file(parser, report_path, NULL));
	report = json_node_get_object(json_parser_get_root(parser));
	g_assert_cmpstr(json_object_get_string_member(report, "state"), ==,
	                "finished");
	calls = json_object_get_array_member(report, "calls");
	g_assert_cmpuint(json_array_get_length(calls), ==, 2);
	g_assert_cmpstr(json_object_get_string_member(
	                    json_array_get_object_element(calls, 0),
	                    "disposition"), ==, "stub");
	g_assert_true(json_object_has_member(
		json_array_get_object_element(calls, 0), "would_have"));
	g_assert_cmpstr(json_object_get_string_member(
	                    json_array_get_object_element(calls, 1),
	                    "disposition"), ==, "run");
	g_assert_nonnull(strstr(json_object_get_string_member(
		json_array_get_object_element(
			json_object_get_array_member(report, "conclusions"), 0),
		"result"), "ship on Friday"));
	g_assert_true(json_object_has_member(report, "transcripts"));
	g_assert_true(json_object_has_member(report, "workspace_diffs"));

	/* Torn down: the copy's workspace and configuration are gone. */
	g_assert_false(g_file_test(workspace, G_FILE_TEST_EXISTS));
	g_assert_null(clawt_config_get_agent(fixture.daemon->config, copy));
	g_assert_cmpuint(events_of(&fixture, "rehearsal.finished"), ==, 1);

	/* Listed, and removable. */
	listed = ask_daemon(&fixture, "rehearsal.list", "{}");
	g_assert_cmpuint(json_array_get_length(json_object_get_array_member(
		json_node_get_object(listed), "rehearsals")), ==, 1);
	payload = g_strdup_printf("{\"id\":\"%s\"}", rid);
	g_clear_pointer(&got, json_node_unref);
	got = ask_daemon(&fixture, "rehearsal.delete", payload);
	g_free(payload);
	g_assert_false(g_file_test(report_path, G_FILE_TEST_EXISTS));

	fixture_teardown(&fixture);
}

static void
test_turn_limit(void)
{
	Fixture fixture = { 0 };
	g_autofree gchar *copy = NULL;
	g_autofree gchar *report_path = NULL;
	g_autoptr(JsonParser) parser = json_parser_new();
	const gchar *rid = NULL;
	guint i;

	fixture_setup(&fixture);
	copy = begin(&fixture, "chief", "\"max_turns\":2", &rid);

	for (i = 0; i < 3; i++)
		clawt_daemon_rehearsal_turn_began(fixture.daemon, copy);

	while (g_main_context_iteration(fixture.context, FALSE))
		;

	report_path = g_build_filename(fixture.dir, "state", "rehearsals", rid,
	                               "report.json", NULL);
	g_assert_true(json_parser_load_from_file(parser, report_path, NULL));
	g_assert_cmpstr(json_object_get_string_member(
	                    json_node_get_object(json_parser_get_root(parser)),
	                    "state"), ==, "over_turns");

	fixture_teardown(&fixture);
}

/* ── Replay sources, never a mailbox item ────────────────────────── */

static void
test_replay_sources(void)
{
	Fixture fixture = { 0 };
	g_autoptr(GError) error = NULL;
	g_autoptr(JsonNode) spec = NULL;
	g_autoptr(JsonNode) got = NULL;
	g_autofree gchar *payload = NULL;
	ClawtTask *past;
	const gchar *rid;

	fixture_setup(&fixture);

	/* (d) a past task: its prompt, from tasks.db. */
	past = clawt_task_manager_create(fixture.daemon->tasks, "user", "worker",
	                                 "Summarise the incident log.", NULL,
	                                 &error);
	g_assert_no_error(error);
	payload = g_strdup_printf("{\"task_id\":\"%s\"}", clawt_task_get_id(past));
	spec = parse_json(payload);
	rid = clawt_daemon_rehearsal_begin(fixture.daemon,
	                                   json_node_get_object(spec), "user",
	                                   &error);
	g_assert_no_error(error);
	g_free(payload);
	payload = g_strdup_printf("{\"id\":\"%s\"}", rid);
	got = ask_daemon(&fixture, "rehearsal.get", payload);
	g_assert_cmpstr(json_object_get_string_member(
	                    json_object_get_object_member(
	                        json_node_get_object(got), "source"), "agent"),
	                ==, "worker");
	g_assert_nonnull(strstr(json_object_get_string_member(
	                            json_node_get_object(got), "prompt"),
	                        "Summarise the incident log."));

	/* Exactly one source. */
	g_clear_pointer(&spec, json_node_unref);
	spec = parse_json("{\"agent_id\":\"chief\",\"brief\":\"a\","
	                  "\"routine_id\":\"r\"}");
	g_assert_null(clawt_daemon_rehearsal_begin(fixture.daemon,
	                                           json_node_get_object(spec),
	                                           "user", &error));
	g_assert_error(error, CLAWT_ERROR, CLAWT_ERROR_INVALID_ARGUMENT);

	fixture_teardown(&fixture);
}

/* ── The crash sweep ─────────────────────────────────────────────── */

static void
test_sweep(void)
{
	Fixture fixture = { 0 };
	g_autofree gchar *rdir = NULL;
	g_autofree gchar *agent_state = NULL;
	g_autofree gchar *workspace = NULL;
	g_autofree gchar *report_path = NULL;
	g_autoptr(JsonParser) parser = json_parser_new();
	g_autoptr(GError) error = NULL;

	fixture_setup(&fixture);
	clawt_daemon_stop(fixture.daemon);
	g_clear_object(&fixture.daemon);

	/* What a daemon that died mid-rehearsal leaves. */
	rdir = g_build_filename(fixture.dir, "state", "rehearsals", "rh0badf00d",
	                        NULL);
	workspace = g_build_filename(rdir, "chief", NULL);
	agent_state = g_build_filename(fixture.dir, "state", "agents",
	                               "rh0badf00d-chief", NULL);
	write_file(workspace, "NOTES.org", "x");
	write_file(agent_state, "mailbox.db", "x");
	write_file(rdir, "report.json",
	           "{\"id\":\"rh0badf00d\",\"state\":\"running\",\"created_at\":1,"
	           "\"copies\":[{\"agent\":\"chief\",\"copy\":\"rh0badf00d-chief\"}]}");

	fixture.daemon = clawt_daemon_new(fixture.config_path, fixture.context);
	g_assert_true(clawt_daemon_start(fixture.daemon, &error));
	g_assert_no_error(error);
	fixture.bus_handler = g_signal_connect(fixture.daemon->bus, "event",
	                                       G_CALLBACK(on_event), &fixture);

	g_assert_false(g_file_test(workspace, G_FILE_TEST_EXISTS));
	g_assert_false(g_file_test(agent_state, G_FILE_TEST_EXISTS));
	report_path = g_build_filename(rdir, "report.json", NULL);
	g_assert_true(json_parser_load_from_file(parser, report_path, NULL));
	g_assert_cmpstr(json_object_get_string_member(
	                    json_node_get_object(json_parser_get_root(parser)),
	                    "state"), ==, "failed");

	fixture_teardown(&fixture);
}

/* ── R6: a real rehearsal (CLAWT_TEST_INTEGRATION=1) ─────────────── */

/*
 * A real Claude Code agent, really confined, asked to tell the operator
 * something: the turn runs on the provider, its message is stubbed, and
 * the report says so.  Needs bwrap, a logged-in `claude` and a network.
 */
static void
test_real_rehearsal(void)
{
	Fixture fixture = { 0 };
	g_autoptr(JsonNode) spec = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *report_path = NULL;
	g_autoptr(JsonParser) parser = json_parser_new();
	const gchar *rid;
	gint64 deadline;

	if (g_getenv("CLAWT_TEST_INTEGRATION") == NULL) {
		g_test_skip("set CLAWT_TEST_INTEGRATION=1 to run a real rehearsal");
		return;
	}

	fixture_setup(&fixture);
	fixture.daemon->rehearsal_no_start = FALSE;
	fixture.daemon->rehearsal_bwrap_probe = NULL;

	spec = parse_json("{\"agent_id\":\"chief\",\"brief\":\"Use "
	                  "clawtilla_message_user to tell the operator: rehearsal "
	                  "works. Then finish your turn.\",\"budget_usd\":0.5}");
	rid = clawt_daemon_rehearsal_begin(fixture.daemon,
	                                   json_node_get_object(spec), "user",
	                                   &error);
	g_assert_no_error(error);

	report_path = g_build_filename(fixture.dir, "state", "rehearsals", rid,
	                               "report.json", NULL);
	deadline = g_get_monotonic_time() + 300 * G_TIME_SPAN_SECOND;

	while (g_get_monotonic_time() < deadline &&
	       events_of(&fixture, "rehearsal.finished") == 0)
		g_main_context_iteration(fixture.context, TRUE);

	g_assert_cmpuint(events_of(&fixture, "rehearsal.finished"), ==, 1);
	g_assert_true(json_parser_load_from_file(parser, report_path, NULL));
	g_assert_nonnull(strstr(json_to_string(json_parser_get_root(parser),
	                                       FALSE),
	                        "clawtilla_message_user"));
	g_assert_cmpuint(fixture.notified->len, ==, 0);

	fixture_teardown(&fixture);
}

int
main(int argc, char *argv[])
{
	g_test_init(&argc, &argv, NULL);

	g_test_add_func("/rehearsal/r2/stub-equals-outward",
	                test_stub_equals_outward);
	g_test_add_func("/rehearsal/r2/dispositions", test_dispositions);
	g_test_add_func("/rehearsal/r1/nothing-leaves", test_nothing_leaves);
	g_test_add_func("/rehearsal/r3/never-the-live-files",
	                test_never_the_live_files);
	g_test_add_func("/rehearsal/r4/refusals", test_refusals);
	g_test_add_func("/rehearsal/r5/budget", test_budget);
	g_test_add_func("/rehearsal/report-and-teardown",
	                test_report_and_teardown);
	g_test_add_func("/rehearsal/turn-limit", test_turn_limit);
	g_test_add_func("/rehearsal/replay-sources", test_replay_sources);
	g_test_add_func("/rehearsal/sweep", test_sweep);
	g_test_add_func("/rehearsal/r6/real-rehearsal", test_real_rehearsal);

	return g_test_run();
}
