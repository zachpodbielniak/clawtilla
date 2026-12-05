/*
 * test-provenance-daemon.c - From a line to the request, through a daemon
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * VENTURE #149 end to end, the way it happens: the operator asks the
 * chief; the chief delegates with a repository; the worker's turn begins
 * (the task's journal names the turn, its checkout learns it), its steps
 * stream in, it commits; and `provenance.why` walks back from the line
 * to the operator's words.  Then the answers that must not be confident:
 * a line the operator wrote, and an agent's commit whose task cannot be
 * seen any more.  And the agent tool's view: a request made in a room
 * the asker is not in is named, not quoted.
 */

#include <clawtilla.h>

#include <gio/gio.h>
#include <glib/gstdio.h>
#include <string.h>
#include <sys/socket.h>

#include "clawt-test-util.h"

#include "core/clawt-daemon-private.h"

#define OPERATOR_WORDS \
	"the frame cap is checked after the read -- fix it where the buffer grows"

typedef struct {
	gchar        *dir;
	gchar        *config_path;
	gchar        *repo;
	ClawtDaemon  *daemon;
	GMainContext *context;
	GPtrArray    *sockets;
} Fixture;

/* A command run to completion in @directory; its stdout, stripped. */
static gchar *
run_in(const gchar *directory, const gchar *const *argv)
{
	g_autoptr(GSubprocessLauncher) launcher = g_subprocess_launcher_new(
		G_SUBPROCESS_FLAGS_STDOUT_PIPE | G_SUBPROCESS_FLAGS_STDERR_PIPE);
	g_autoptr(GSubprocess) process = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *out = NULL;
	g_autofree gchar *err = NULL;

	g_subprocess_launcher_set_cwd(launcher, directory);
	g_subprocess_launcher_setenv(launcher, "GIT_CONFIG_NOSYSTEM", "1", TRUE);
	g_subprocess_launcher_setenv(launcher, "LC_ALL", "C", TRUE);

	process = g_subprocess_launcher_spawnv(launcher, argv, &error);
	g_assert_no_error(error);
	g_assert_true(g_subprocess_communicate_utf8(process, NULL, NULL, &out,
	                                            &err, &error));
	if (!g_subprocess_get_successful(process))
		g_error("%s failed in %s: %s", argv[0], directory, err);

	return g_strstrip(g_steal_pointer(&out));
}

#define GIT(dir, ...) \
	g_free(run_in((dir), (const gchar *const[]){ "git", __VA_ARGS__, NULL }))

static void
write_file(const gchar *directory, const gchar *name, const gchar *text)
{
	g_autofree gchar *path = g_build_filename(directory, name, NULL);
	g_autofree gchar *parent = g_path_get_dirname(path);

	g_assert_cmpint(g_mkdir_with_parents(parent, 0755), ==, 0);
	g_assert_true(g_file_set_contents(path, text, -1, NULL));
}

static void
fixture_setup(Fixture *fixture)
{
	g_autofree gchar *yaml = NULL;
	g_autoptr(GError) error = NULL;

	fixture->dir = g_dir_make_tmp("clawt-prov-d-XXXXXX", NULL);
	fixture->config_path = g_build_filename(fixture->dir, "config.yaml",
	                                        NULL);
	fixture->sockets = g_ptr_array_new_with_free_func(g_object_unref);

	/* The operator's repository: their identity, one commit. */
	fixture->repo = g_build_filename(fixture->dir, "repo", NULL);
	g_assert_cmpint(g_mkdir_with_parents(fixture->repo, 0755), ==, 0);
	GIT(fixture->repo, "init", "-q", "-b", "master");
	GIT(fixture->repo, "config", "user.name", "Operator");
	GIT(fixture->repo, "config", "user.email", "op@example.org");
	write_file(fixture->repo, "src/foo.c", "one\ntwo\nthree\n");
	GIT(fixture->repo, "add", "-A");
	GIT(fixture->repo, "commit", "-q", "-m", "feat: the start");

	/* Every path a daemon writes for itself, pinned inside the fixture. */
	yaml = g_strdup_printf(
		"daemon:\n"
		"  tailscale: false\n"
		"  state_dir: \"%s/state\"\n"
		"  socket: \"%s/daemon.sock\"\n"
		"  automation_dir: \"%s/pods\"\n"
		"skills:\n  dir: \"%s/skills\"\n"
		"agents:\n"
		"  - id: chief\n    chief_of_staff: true\n"
		"  - id: worker\n  - id: other\n"
		"defaults:\n  workspace_root: \"%s/agents\"\n",
		fixture->dir, fixture->dir, fixture->dir, fixture->dir,
		fixture->dir);
	g_file_set_contents(fixture->config_path, yaml, -1, &error);
	g_assert_no_error(error);

	fixture->context = g_main_context_new();
	g_assert_true(g_main_context_acquire(fixture->context));
	g_main_context_push_thread_default(fixture->context);
	fixture->daemon = clawt_daemon_new(fixture->config_path,
	                                   fixture->context);
	g_assert_true(clawt_daemon_start(fixture->daemon, &error));
	g_assert_no_error(error);
	g_assert_nonnull(fixture->daemon->provenance);
}

/* Stops the daemon, so its ledger is drained to disk. */
static void
fixture_stop(Fixture *fixture)
{
	if (fixture->daemon == NULL)
		return;

	clawt_daemon_stop(fixture->daemon);
	g_clear_object(&fixture->daemon);

	while (g_main_context_iteration(fixture->context, FALSE))
		;
}

static void
fixture_teardown(Fixture *fixture)
{
	fixture_stop(fixture);
	g_main_context_pop_thread_default(fixture->context);
	g_main_context_release(fixture->context);
	g_clear_pointer(&fixture->context, g_main_context_unref);
	g_ptr_array_unref(fixture->sockets);
	clawt_test_remove_tree(fixture->dir);
	g_free(fixture->dir);
	g_free(fixture->config_path);
	g_free(fixture->repo);
}

/* Connects @id to the real router without starting a model. */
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

static void
typing(Fixture *fixture, const gchar *agent, const gchar *room_id,
       gboolean on)
{
	g_signal_emit_by_name(fixture->daemon->link_server, "typing", agent,
	                      room_id, on);
}

/* The newest item in @id's mailbox that arrived in @room_id. */
static ClawtMailboxItem *
newest_in(Fixture *fixture, const gchar *id, const gchar *room_id)
{
	ClawtMailboxFilter all_items = { -1, 0, TRUE };
	ClawtAgent *agent = clawt_agent_manager_get(fixture->daemon->agents, id);
	g_autoptr(GPtrArray) items = clawt_mailbox_list(
		clawt_agent_get_mailbox(agent), &all_items);
	ClawtMailboxItem *found = NULL;
	guint i;

	for (i = 0; i < items->len; i++) {
		ClawtMailboxItem *item = g_ptr_array_index(items, i);

		if (room_id == NULL ||
		    g_strcmp0(clawt_mailbox_item_get_room(item), room_id) == 0)
			found = item;
	}

	g_assert_nonnull(found);
	return clawt_mailbox_item_copy(found);
}

/* Calls a tool as @agent from its turn in @room_id, synchronously. */
static gchar *
call_tool(Fixture *fixture, const gchar *agent, const gchar *room_id,
          const gchar *tool_name, const gchar *arguments, gboolean *is_error)
{
	g_autoptr(JsonParser) parser = json_parser_new();
	g_autoptr(JsonNode) response = NULL;
	g_autofree gchar *wire = NULL;
	JsonObject *result;
	JsonArray *content;

	wire = g_strdup_printf(
		"{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"tools/call\","
		"\"params\":{\"name\":\"%s\",\"arguments\":%s}}",
		tool_name, arguments);
	g_assert_true(json_parser_load_from_data(parser, wire, -1, NULL));
	response = clawt_mcp_tools_call(fixture->daemon->mcp_tools, agent,
	                                room_id, json_parser_get_root(parser));
	result = json_object_get_object_member(json_node_get_object(response),
	                                       "result");
	*is_error = json_object_get_boolean_member(result, "isError");
	content = json_object_get_array_member(result, "content");

	return g_strdup(json_object_get_string_member(
		json_array_get_object_element(content, 0), "text"));
}

/* ── The deferred doors: a real client, and the tool's async path ── */

typedef struct {
	gboolean  done;
	JsonNode *reply;
	GError   *error;
} Probe;

static void
on_client_answer(GObject *source, GAsyncResult *result, gpointer data)
{
	Probe *probe = data;

	probe->reply = clawt_client_request_finish(CLAWT_CLIENT(source), result,
	                                           &probe->error);
	probe->done = TRUE;
}

static void
on_tool_answer(GObject *source, GAsyncResult *result, gpointer data)
{
	Probe *probe = data;

	probe->reply = clawt_mcp_tools_call_finish(CLAWT_MCP_TOOLS(source),
	                                           result);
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

static JsonNode *
parse_json(const gchar *json)
{
	g_autoptr(JsonParser) parser = json_parser_new();
	g_autoptr(GError) error = NULL;

	g_assert_true(json_parser_load_from_data(parser, json, -1, &error));
	g_assert_no_error(error);

	return json_node_copy(json_parser_get_root(parser));
}

/* provenance.why with @payload, over the daemon's own socket. */
static JsonNode *
ask_why(Fixture *fixture, const gchar *payload)
{
	g_autofree gchar *socket = g_build_filename(fixture->dir, "daemon.sock",
	                                            NULL);
	g_autoptr(ClawtClient) client = clawt_client_new(socket);
	g_autoptr(GError) error = NULL;
	Probe probe = { 0 };

	g_assert_true(clawt_client_connect(client, &error));
	g_assert_no_error(error);
	clawt_client_request_async(client, "provenance.why", parse_json(payload),
	                           NULL, on_client_answer, &probe);
	wait_for(fixture, &probe);
	g_assert_no_error(probe.error);
	g_assert_nonnull(probe.reply);

	return probe.reply;
}

/* clawtilla_why as @agent, through the tools' deferred path. */
static gchar *
ask_why_tool(Fixture *fixture, const gchar *agent, const gchar *arguments)
{
	g_autofree gchar *wire = g_strdup_printf(
		"{\"jsonrpc\":\"2.0\",\"id\":7,\"method\":\"tools/call\","
		"\"params\":{\"name\":\"clawtilla_why\",\"arguments\":%s}}",
		arguments);
	g_autoptr(JsonNode) request = parse_json(wire);
	Probe probe = { 0 };
	JsonObject *result;
	gchar *text;

	g_assert_true(clawt_mcp_tools_call_defers(fixture->daemon->mcp_tools,
	                                          agent, request));
	clawt_mcp_tools_call_async(fixture->daemon->mcp_tools, agent, NULL,
	                           request, on_tool_answer, &probe);
	wait_for(fixture, &probe);
	g_assert_no_error(probe.error);
	result = json_object_get_object_member(json_node_get_object(probe.reply),
	                                       "result");
	g_assert_false(json_object_get_boolean_member(result, "isError"));
	text = g_strdup(json_object_get_string_member(
		json_array_get_object_element(
			json_object_get_array_member(result, "content"), 0), "text"));
	json_node_unref(probe.reply);

	return text;
}

/* The hops of @answer's first answer, by kind. */
static JsonObject *
hop(JsonObject *answer, const gchar *kind, guint nth)
{
	JsonArray *hops = json_object_get_array_member(answer, "hops");
	guint i;

	for (i = 0; i < json_array_get_length(hops); i++) {
		JsonObject *one = json_array_get_object_element(hops, i);

		if (g_strcmp0(json_object_get_string_member(one, "kind"), kind) == 0 &&
		    nth-- == 0)
			return one;
	}

	return NULL;
}

static JsonObject *
first_answer(JsonNode *reply)
{
	JsonArray *answers = json_object_get_array_member(
		json_node_get_object(reply), "answers");

	g_assert_cmpuint(json_array_get_length(answers), >=, 1);
	return json_array_get_object_element(answers, 0);
}

/* Whether the database file (or its log) holds @needle anywhere. */
static gboolean
ledger_contains(const gchar *state_dir, const gchar *needle)
{
	static const gchar *const names[] = { "provenance.db",
	                                      "provenance.db-wal", NULL };
	guint n;

	for (n = 0; names[n] != NULL; n++) {
		g_autofree gchar *path = g_build_filename(state_dir, names[n], NULL);
		g_autofree gchar *contents = NULL;
		gsize length = 0;
		gsize i;

		if (!g_file_get_contents(path, &contents, &length, NULL))
			continue;

		for (i = 0; i + strlen(needle) <= length; i++)
			if (memcmp(contents + i, needle, strlen(needle)) == 0)
				return TRUE;
	}

	return FALSE;
}

/*
 * The whole walk.  R1 through the daemon (the hook it installed, the turn
 * file it wrote), R4's steps arriving as the link server's, the request
 * and the turn recorded where the spec puts them, and R7's member names
 * in the reply every client reads.
 */
static void
test_from_the_line_to_the_request(void)
{
	Fixture fixture = { 0 };
	g_autoptr(ClawtMailboxItem) asked = NULL;
	g_autoptr(ClawtMailboxItem) handed = NULL;
	g_autoptr(JsonNode) reply = NULL;
	g_autoptr(JsonNode) journal = NULL;
	g_autoptr(JsonNode) human = NULL;
	g_autoptr(JsonNode) ghost = NULL;
	g_autoptr(GPtrArray) worker_tasks = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *text = NULL;
	g_autofree gchar *payload = NULL;
	g_autofree gchar *trailers = NULL;
	g_autofree gchar *state_dir = NULL;
	g_autofree gchar *for_chief = NULL;
	g_autofree gchar *for_other = NULL;
	g_autofree gchar *edited = NULL;
	ClawtAgent *chief;
	ClawtAgent *worker;
	ClawtTask *task;
	const gchar *chat;
	const gchar *turn;
	const gchar *checkout;
	JsonObject *answer;
	JsonObject *one;
	gboolean is_error = TRUE;
	gboolean found = FALSE;
	guint i;

	fixture_setup(&fixture);
	state_dir = g_strdup(fixture.daemon->state_dir);
	chief = connect_agent(&fixture, "chief");
	worker = connect_agent(&fixture, "worker");
	connect_agent(&fixture, "other");
	chat = clawt_room_get_id(clawt_room_manager_get_direct(
		fixture.daemon->rooms, "chief", "user"));

	/* 1. The operator asks the chief; the chief's turn starts on it. */
	g_assert_cmpint(clawt_mailbox_router_send_to(fixture.daemon->router,
	                                             "user", "chief",
	                                             OPERATOR_WORDS, NULL, 0,
	                                             &error), >=, 0);
	g_assert_no_error(error);
	asked = newest_in(&fixture, "chief", chat);
	g_assert_nonnull(clawt_mailbox_item_get_message_id(asked));
	clawt_agent_deliver_item(chief, asked, TRUE);
	typing(&fixture, "chief", chat, TRUE);
	g_assert_nonnull(clawt_agent_get_turn_id_in(chief, chat));
	g_assert_true(g_str_has_prefix(clawt_agent_get_turn_id_in(chief, chat),
	                               "turn-"));

	/* 2. It delegates, with the repository: the task records the request. */
	payload = g_strdup_printf("{\"agent_id\":\"worker\",\"task\":\"Bound "
	                          "the IPC frame read\",\"repo\":\"%s\"}",
	                          fixture.repo);
	text = call_tool(&fixture, "chief", chat, "clawtilla_delegate", payload,
	                 &is_error);
	g_assert_false(is_error);

	worker_tasks = clawt_task_manager_list_involving(fixture.daemon->tasks,
	                                                 "worker", TRUE);
	g_assert_cmpuint(worker_tasks->len, ==, 1);
	task = g_ptr_array_index(worker_tasks, 0);
	g_assert_cmpstr(clawt_task_get_request_message(task), ==,
	                clawt_mailbox_item_get_message_id(asked));
	g_assert_cmpstr(clawt_task_get_room(task), ==, chat);
	checkout = clawt_task_get_checkout_path(task);
	g_assert_nonnull(checkout);

	/* And the field survives the store's round trip. */
	{
		g_autoptr(ClawtTask) stored = clawt_task_store_get(
			fixture.daemon->task_store, clawt_task_get_id(task));

		g_assert_cmpstr(clawt_task_get_request_message(stored), ==,
		                clawt_mailbox_item_get_message_id(asked));
	}

	/* 3. The worker's turn begins on the delegation. */
	handed = newest_in(&fixture, "worker", NULL);
	clawt_agent_deliver_item(worker, handed, TRUE);
	typing(&fixture, "worker", clawt_mailbox_item_get_room(handed), TRUE);
	turn = clawt_agent_get_turn_id_in(worker,
	                                  clawt_mailbox_item_get_room(handed));
	g_assert_nonnull(turn);
	g_assert_cmpstr(clawt_agent_get_turn_task_id_in(
		worker, clawt_mailbox_item_get_room(handed)), ==,
		clawt_task_get_id(task));
	g_assert_cmpint(clawt_task_get_state(task), ==, CLAWT_TASK_RUNNING);

	/* The journal entry that moved it to running names the turn. */
	journal = clawt_task_store_journal(fixture.daemon->task_store,
	                                   clawt_task_get_id(task), &error);
	g_assert_no_error(error);
	for (i = 0; i < json_array_get_length(json_node_get_array(journal)); i++) {
		JsonObject *row = json_array_get_object_element(
			json_node_get_array(journal), i);
		g_autofree gchar *want = g_strdup_printf("running in turn %s", turn);

		if (g_strcmp0(json_object_get_string_member(row, "state"),
		              "running") == 0 &&
		    g_strcmp0(json_object_get_string_member_with_default(row, "what",
		                                                         ""),
		              want) == 0)
			found = TRUE;
	}
	g_assert_true(found);

	/* 4. Its steps stream in; and a secret-handling tool is called. */
	edited = g_build_filename(checkout, "src", "foo.c", NULL);
	{
		g_autoptr(ClawtTurnStep) read = clawt_turn_step_new(
			CLAWT_STEP_TOOL, "worker", clawt_mailbox_item_get_room(handed),
			NULL, "Read", edited, FALSE);
		g_autoptr(ClawtTurnStep) edit = clawt_turn_step_new(
			CLAWT_STEP_TOOL, "worker", clawt_mailbox_item_get_room(handed),
			NULL, "Edit", edited, FALSE);
		g_autoptr(ClawtTurnStep) bash = clawt_turn_step_new(
			CLAWT_STEP_TOOL, "worker", clawt_mailbox_item_get_room(handed),
			NULL, "Bash", "make test", FALSE);

		g_signal_emit_by_name(fixture.daemon->link_server, "step", read);
		g_signal_emit_by_name(fixture.daemon->link_server, "step", edit);
		g_signal_emit_by_name(fixture.daemon->link_server, "step", bash);
	}
	g_free(text);
	text = call_tool(&fixture, "worker", clawt_mailbox_item_get_room(handed),
	                 "clawtilla_browser_fill_secret",
	                 "{\"secret\":\"secret-ref:4c3b2a19\",\"selector\":\"#pw\"}",
	                 &is_error);
	g_free(text);
	text = call_tool(&fixture, "worker", clawt_mailbox_item_get_room(handed),
	                 "clawtilla_secret_ref", "{\"name\":\"vault-entry-77\"}",
	                 &is_error);

	/* 5. It commits in its checkout, under its own name. */
	write_file(checkout, "src/foo.c", "one\nTWO\nthree\n");
	GIT(checkout, "commit", "-q", "-am", "fix(foo): bound the read");
	trailers = run_in(checkout, (const gchar *const[]){
		"git", "log", "-1", "--format=%an|%(trailers:only,unfold)", NULL });
	g_assert_nonnull(strstr(trailers, "worker|"));
	g_assert_nonnull(strstr(trailers, clawt_task_get_id(task)));
	g_assert_nonnull(strstr(trailers, turn));
	g_assert_nonnull(strstr(trailers, clawt_mailbox_item_get_message_id(
		asked)));

	/* 6. why, as every client asks it. */
	g_free(payload);
	payload = g_strdup_printf("{\"task\":\"%s\",\"path\":\"src/foo.c\","
	                          "\"line\":2}", clawt_task_get_id(task));
	reply = ask_why(&fixture, payload);

	/* R7: the top's members, and each hop's. */
	g_assert_cmpstr(json_object_get_string_member(json_node_get_object(reply),
	                                              "path"), ==, "src/foo.c");
	g_assert_cmpint(json_object_get_int_member(json_node_get_object(reply),
	                                           "line"), ==, 2);
	g_assert_true(json_object_has_member(json_node_get_object(reply), "repo"));
	g_assert_true(json_object_has_member(json_node_get_object(reply),
	                                     "line_end"));
	answer = first_answer(reply);
	g_assert_cmpstr(json_object_get_string_member(answer, "verdict"), ==,
	                "agent");
	g_assert_cmpstr(json_object_get_string_member(answer, "source"), ==,
	                "trailers");
	g_assert_cmpstr(json_object_get_string_member(
		json_object_get_object_member(answer, "commit"), "summary"), ==,
		"fix(foo): bound the read");
	g_assert_cmpstr(json_object_get_string_member(
		json_object_get_object_member(answer, "trailers"), "turn"), ==, turn);
	g_assert_true(json_object_has_member(answer, "checks"));
	g_assert_true(json_object_has_member(answer, "lines"));

	one = hop(answer, "task", 0);
	g_assert_nonnull(one);
	g_assert_cmpstr(json_object_get_string_member(one, "task"), ==,
	                clawt_task_get_id(task));
	g_assert_cmpstr(json_object_get_string_member(one, "state"), ==,
	                "running");
	g_assert_true(json_object_has_member(one, "label"));
	g_assert_true(json_object_has_member(one, "text"));

	one = hop(answer, "agent", 0);
	g_assert_cmpstr(json_object_get_string_member(one, "agent"), ==,
	                "worker");
	g_assert_cmpstr(json_object_get_string_member(one, "turn"), ==, turn);

	one = hop(answer, "step", 0);
	g_assert_nonnull(one);
	g_assert_cmpstr(json_object_get_string_member(one, "tool"), ==, "Edit");
	g_assert_cmpstr(json_object_get_string_member(one, "path"), ==, edited);
	g_assert_cmpint(json_object_get_int_member(one, "index"), ==, 1);
	g_assert_cmpint(json_object_get_int_member(one, "count"), >=, 2);

	one = hop(answer, "asked_by", 0);
	g_assert_cmpstr(json_object_get_string_member(one, "agent"), ==, "chief");
	g_assert_cmpstr(json_object_get_string_member(one, "room"), ==, chat);
	g_assert_cmpint(json_object_get_int_member(one, "depth"), ==, 1);

	one = hop(answer, "request", 0);
	g_assert_cmpstr(json_object_get_string_member(one, "sender"), ==, "user");
	g_assert_cmpstr(json_object_get_string_member(one, "room"), ==, chat);
	g_assert_cmpstr(json_object_get_string_member(one, "message"), ==,
	                clawt_mailbox_item_get_message_id(asked));
	g_assert_cmpstr(json_object_get_string_member(one, "body"), ==,
	                OPERATOR_WORDS);

	one = hop(answer, "cost", 0);
	g_assert_nonnull(one);
	g_assert_true(json_object_has_member(one, "task_usd"));
	g_assert_true(json_object_has_member(one, "tree_usd"));
	g_clear_pointer(&reply, json_node_unref);

	/* provenance.steps for the turn: the Edit and the Bash, not the Read. */
	{
		g_autoptr(JsonNode) frame = clawt_ipc_request_new("provenance.steps",
		                                                  "s1");
		g_autoptr(JsonNode) steps = NULL;
		JsonArray *rows;
		guint edits = 0;
		guint shells = 0;
		guint reads = 0;

		clawt_ipc_frame_set_payload(frame, clawt_ipc_payload_new(
			"turn", turn, NULL));
		steps = clawt_daemon_handle_request(fixture.daemon, frame);
		g_assert_false(clawt_ipc_frame_is_error(steps));
		rows = json_object_get_array_member(clawt_ipc_frame_get_payload(steps),
		                                    "steps");

		for (i = 0; i < json_array_get_length(rows); i++) {
			JsonObject *row = json_array_get_object_element(rows, i);
			const gchar *tool = json_object_get_string_member_with_default(
				row, "tool", "");

			edits += g_strcmp0(tool, "Edit") == 0;
			shells += g_strcmp0(tool, "Bash") == 0;
			reads += g_strcmp0(tool, "Read") == 0;
			g_assert_cmpstr(json_object_get_string_member(row, "turn"), ==,
			                turn);
		}
		g_assert_cmpuint(edits, ==, 1);
		g_assert_cmpuint(shells, ==, 1);
		g_assert_cmpuint(reads, ==, 0);
	}

	/* The agent tool: the chief was in the room; another agent was not. */
	g_free(payload);
	payload = g_strdup_printf("{\"task\":\"%s\",\"path\":\"src/foo.c\","
	                          "\"line\":2}", clawt_task_get_id(task));
	for_chief = ask_why_tool(&fixture, "chief", payload);
	for_other = ask_why_tool(&fixture, "other", payload);
	g_assert_nonnull(strstr(for_chief, OPERATOR_WORDS));
	g_assert_null(strstr(for_other, OPERATOR_WORDS));
	g_assert_nonnull(strstr(for_other, "withheld"));
	g_assert_nonnull(strstr(for_other, clawt_task_get_id(task)));

	/* R3: the operator's own line is said to be nobody's agent's. */
	g_free(payload);
	payload = g_strdup_printf("{\"repo\":\"%s\",\"path\":\"src/foo.c\","
	                          "\"line\":1}", fixture.repo);
	human = ask_why(&fixture, payload);
	answer = first_answer(human);
	g_assert_cmpstr(json_object_get_string_member(answer, "verdict"), ==,
	                "not_agent");
	g_assert_nonnull(strstr(json_object_get_string_member(answer, "said"),
	                        "Not written in a clawtilla checkout"));
	g_assert_cmpuint(json_array_get_length(
		json_object_get_array_member(answer, "hops")), ==, 0);

	/*
	 * R3: an agent's commit with no trailers and no branch left -- what a
	 * task whose branch was deleted leaves -- says what it cannot see.
	 */
	write_file(fixture.repo, "src/foo.c", "one\ntwo\nthree\nghost\n");
	GIT(fixture.repo, "-c", "user.name=ghost",
	    "-c", "user.email=ghost@clawtilla.invalid",
	    "commit", "-q", "-am", "an agent's, from a deleted branch");
	g_free(payload);
	payload = g_strdup_printf("{\"repo\":\"%s\",\"path\":\"src/foo.c\","
	                          "\"line\":4}", fixture.repo);
	ghost = ask_why(&fixture, payload);
	answer = first_answer(ghost);
	g_assert_cmpstr(json_object_get_string_member(answer, "verdict"), ==,
	                "unknown");
	g_assert_nonnull(strstr(json_object_get_string_member(answer, "said"),
	                        "cannot be seen"));
	g_assert_null(hop(answer, "task", 0));

	/* A path outside any repository is refused, not answered. */
	{
		g_autofree gchar *loose = g_build_filename(fixture.dir, "loose.txt",
		                                           NULL);
		g_autofree gchar *socket = g_build_filename(fixture.dir,
		                                            "daemon.sock", NULL);
		g_autoptr(ClawtClient) client = clawt_client_new(socket);
		Probe probe = { 0 };

		g_assert_true(g_file_set_contents(loose, "x\n", -1, NULL));
		g_free(payload);
		payload = g_strdup_printf("{\"path\":\"%s\",\"line\":1}", loose);
		g_assert_true(clawt_client_connect(client, NULL));
		clawt_client_request_async(client, "provenance.why",
		                           parse_json(payload), NULL,
		                           on_client_answer, &probe);
		wait_for(&fixture, &probe);
		g_assert_null(probe.reply);
		g_assert_error(probe.error, CLAWT_ERROR,
		               CLAWT_ERROR_INVALID_ARGUMENT);
		g_clear_error(&probe.error);
	}

	/* R6 through the daemon: the call is on record, its reference is not. */
	fixture_stop(&fixture);
	g_assert_true(ledger_contains(state_dir, "clawtilla_browser_fill_secret"));
	g_assert_false(ledger_contains(state_dir, "secret-ref:"));
	g_assert_false(ledger_contains(state_dir, "4c3b2a19"));
	g_assert_true(ledger_contains(state_dir, "clawtilla_secret_ref"));
	g_assert_false(ledger_contains(state_dir, "vault-entry-77"));

	fixture_teardown(&fixture);
}

int
main(int argc, char *argv[])
{
	g_test_init(&argc, &argv, NULL);

	g_test_add_func("/provenance/daemon/from-the-line-to-the-request",
	                test_from_the_line_to_the_request);

	return g_test_run();
}
