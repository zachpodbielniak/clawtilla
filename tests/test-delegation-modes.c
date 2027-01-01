/*
 * test-delegation-modes.c - Delegating into a thread of its own, asking
 * a question that cannot become work, and a delegated agent's questions
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * Five things, each the smallest test that reaches it:
 *
 *   - `thread: new` on clawtilla_delegate: the work gets a room (and so
 *     a libreclaw session) of its own, reported on the task;
 *   - consultations: `consult: true` on clawtilla_ask_agent and `mode:
 *     consult` on clawtilla_delegate withhold exactly the tools that act,
 *     through the tool list, the call and the CLI's own permission hook;
 *   - a decision raised in a delegated turn is put to the delegator
 *     first, who may answer it; the operator still sees it;
 *   - the progress guard: two idle continuations, or three identical
 *     errors, end the work as stalled;
 *   - results for a room whose turn is running are held, and handed over
 *     together when it ends.
 */

#include <clawtilla.h>

#include <gio/gio.h>
#include <glib/gstdio.h>

#include <sqlite3.h>
#include <string.h>
#include <sys/socket.h>

#include "clawt-test-util.h"
#include "core/clawt-daemon-private.h"

/* ── Helpers shared by every section ─────────────────────────────── */

static JsonNode *
call_tool_in(ClawtMcpTools *tools, const gchar *agent_id, const gchar *room,
	const gchar *name, const gchar *arguments_json)
{
	g_autoptr(JsonParser) parser = json_parser_new();
	g_autofree gchar *request = NULL;
	g_autoptr(GError) error = NULL;

	request = g_strdup_printf(
		"{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"tools/call\","
		"\"params\":{\"name\":\"%s\",\"arguments\":%s}}",
		name, arguments_json);
	g_assert_true(json_parser_load_from_data(parser, request, -1, &error));

	return clawt_mcp_tools_call(tools, agent_id, room,
		json_parser_get_root(parser));
}

static const gchar *
response_text(JsonNode *response, gboolean *out_is_error)
{
	JsonObject *result = json_object_get_object_member(
		json_node_get_object(response), "result");
	JsonArray *content = json_object_get_array_member(result, "content");

	*out_is_error = json_object_get_boolean_member(result, "isError");

	return json_object_get_string_member(
		json_array_get_object_element(content, 0), "text");
}

/* The names a tools/list offers, as a set. */
static GHashTable *
listed_names(ClawtMcpTools *tools, const gchar *agent_id, const gchar *room)
{
	g_autoptr(JsonNode) listing = clawt_mcp_tools_list_in_room(tools,
		agent_id, room);
	JsonArray *array = json_object_get_array_member(
		json_node_get_object(listing), "tools");
	GHashTable *names = g_hash_table_new_full(g_str_hash, g_str_equal,
		g_free, NULL);
	guint i;

	for (i = 0; i < json_array_get_length(array); i++)
		g_hash_table_add(names, g_strdup(json_object_get_string_member(
			json_array_get_object_element(array, i), "name")));

	return names;
}

/* A turn in @room on behalf of @item, begun the way the typing edge does. */
static void
begin_turn_on(ClawtAgent *agent, ClawtMailboxItem *item, const gchar *room)
{
	clawt_agent_deliver_item(agent, item, TRUE);
	clawt_agent_note_typing(agent, room, TRUE);
}

/* ── The message and the item ────────────────────────────────────── */

/*
 * The role copies with the message, the label is one per role, and only
 * a question is carried onto the item: an answer marked for the clients
 * must never make the asker's next turn a consultation.
 */
static void
test_consult_role_and_label(void)
{
	g_autoptr(ClawtMessage) message = clawt_message_new("r", "a", "q");
	g_autoptr(ClawtMessage) copy = NULL;

	g_assert_cmpint(clawt_message_get_consult(message), ==,
		CLAWT_CONSULT_NONE);
	clawt_message_set_consult(message, CLAWT_CONSULT_ASKED);
	copy = clawt_message_copy(message);
	g_assert_cmpint(clawt_message_get_consult(copy), ==, CLAWT_CONSULT_ASKED);

	g_assert_cmpstr(clawt_message_consult_label(CLAWT_CONSULT_ASKED), ==,
		"consultation");
	g_assert_nonnull(clawt_message_consult_label(CLAWT_CONSULT_ANSWERED));
	g_assert_null(clawt_message_consult_label(CLAWT_CONSULT_NONE));
	g_assert_null(clawt_message_consult_label(42));
	g_assert_nonnull(clawt_message_consult_tooltip());
}

/* Stored, so a consultation redelivered after a restart is still one. */
static void
test_consult_survives_a_restart_and_migrates(void)
{
	g_autofree gchar *dir = g_dir_make_tmp("clawt-modes-XXXXXX", NULL);
	g_autofree gchar *path = g_build_filename(dir, "mailbox.db", NULL);
	g_autofree gchar *old_path = g_build_filename(dir, "old.db", NULL);
	g_autofree gchar *id = NULL;

	{
		g_autoptr(ClawtMailbox) mailbox = NULL;
		g_autoptr(ClawtMailboxItem) item = NULL;
		g_autoptr(GError) error = NULL;

		mailbox = clawt_mailbox_new("beta", path, &error);
		g_assert_no_error(error);
		item = clawt_mailbox_item_new("alpha", "beta", "what do you think?");
		clawt_mailbox_item_set_consult(item, TRUE);
		id = clawt_mailbox_post(mailbox, item, &error);
		g_assert_no_error(error);
	}

	{
		g_autoptr(ClawtMailbox) mailbox = NULL;
		g_autoptr(ClawtMailboxItem) item = NULL;
		g_autoptr(GError) error = NULL;

		mailbox = clawt_mailbox_new("beta", path, &error);
		g_assert_no_error(error);
		item = clawt_mailbox_get(mailbox, id);
		g_assert_nonnull(item);
		g_assert_true(clawt_mailbox_item_get_consult(item));
	}

	{
		g_autoptr(ClawtMailbox) mailbox = NULL;
		g_autoptr(ClawtMailboxItem) item = NULL;
		g_autoptr(GError) error = NULL;
		sqlite3 *db = NULL;

		/*
		 * A store from before the consultation, 0.20.0's round columns
		 * and 0.22.0's replays: the migrations apply in that order.
		 */
		g_assert_cmpint(sqlite3_open(old_path, &db), ==, SQLITE_OK);
		g_assert_cmpint(sqlite3_exec(db,
			"CREATE TABLE items ("
			"  id TEXT PRIMARY KEY, sender TEXT, recipient TEXT,"
			"  body TEXT NOT NULL, room TEXT, task_id TEXT, reply_to TEXT,"
			"  request_room TEXT, request_origin TEXT, request_task TEXT,"
			"  model TEXT, subject TEXT, idempotency_key TEXT,"
			"  last_error TEXT, priority INTEGER NOT NULL DEFAULT 1,"
			"  state INTEGER NOT NULL DEFAULT 0,"
			"  depth INTEGER NOT NULL DEFAULT 0,"
			"  attempts INTEGER NOT NULL DEFAULT 0,"
			"  invites_reply INTEGER NOT NULL DEFAULT 1,"
			"  composed INTEGER NOT NULL DEFAULT 0,"
			"  one_way INTEGER NOT NULL DEFAULT 0,"
			"  created_at INTEGER NOT NULL,"
			"  not_before INTEGER NOT NULL DEFAULT 0,"
			"  expires_at INTEGER NOT NULL DEFAULT 0,"
			"  lease_expires_at INTEGER NOT NULL DEFAULT 0);"
			"INSERT INTO items (id, sender, recipient, body, state, created_at)"
			"  VALUES ('old-1', 'alpha', 'beta', 'from before', 0, 1);",
			NULL, NULL, NULL), ==, SQLITE_OK);
		sqlite3_close_v2(db);

		mailbox = clawt_mailbox_new("beta", old_path, &error);
		g_assert_no_error(error);
		item = clawt_mailbox_get(mailbox, "old-1");
		g_assert_nonnull(item);
		g_assert_false(clawt_mailbox_item_get_consult(item));
		g_assert_cmpuint(clawt_mailbox_item_get_round(item), ==, 0);
		g_assert_null(clawt_mailbox_item_get_chain(item));
		g_assert_cmpuint(clawt_mailbox_item_get_replays(item), ==, 0);

		/* And it takes new work carrying all three. */
		{
			g_autoptr(ClawtMailboxItem) fresh = clawt_mailbox_item_new(
				"alpha", "beta", "is it sound?");
			g_autoptr(ClawtMailboxItem) back = NULL;
			g_autofree gchar *fresh_id = NULL;

			clawt_mailbox_item_set_consult(fresh, TRUE);
			clawt_mailbox_item_set_round_chain(fresh, 3, "alpha");
			fresh_id = clawt_mailbox_post(mailbox, fresh, &error);
			g_assert_no_error(error);
			back = clawt_mailbox_get(mailbox, fresh_id);
			g_assert_true(clawt_mailbox_item_get_consult(back));
			g_assert_cmpuint(clawt_mailbox_item_get_round(back), ==, 3);
			g_assert_cmpstr(clawt_mailbox_item_get_chain(back), ==, "alpha");
		}
	}

	clawt_test_remove_tree(dir);
}

/* ── The gate ────────────────────────────────────────────────────── */

typedef struct {
	gchar              *dir;
	ClawtConfig        *config;
	ClawtAgentManager  *agents;
	ClawtRoomManager   *rooms;
	ClawtMailboxRouter *router;
	ClawtTaskManager   *tasks;
	ClawtMcpTools      *tools;
	GHashTable         *far_ends;   /* agent id -> GSocket */
} Fixture;

static void
fixture_setup(Fixture *fixture)
{
	g_autoptr(GError) error = NULL;
	g_autofree gchar *yaml = NULL;

	fixture->dir = g_dir_make_tmp("clawt-modes-XXXXXX", NULL);

	/*
	 * All three pinned, or a fixture scaffolds into the real fleet.
	 * The digest is off: these tests are about results waiting for a
	 * busy room, and a chief of staff would otherwise hold every
	 * notice for mailbox.digest_seconds (tests/test-context-bound.c).
	 */
	yaml = g_strdup_printf("daemon:\n"
		"  state_dir: \"%s\"\n"
		"  socket: \"%s/daemon.sock\"\n"
		"defaults:\n  workspace_root: \"%s/agents\"\n"
		"orchestration:\n  mailbox:\n    digest_seconds: 0\n"
		"agents:\n"
		"  - id: chief\n    chief_of_staff: true\n"
		"  - id: beta\n"
		"  - id: gamma\n",
		fixture->dir, fixture->dir, fixture->dir);

	fixture->config = clawt_config_load_from_string(yaml, &error);
	g_assert_no_error(error);

	fixture->agents = clawt_agent_manager_new(fixture->config);
	clawt_agent_manager_load(fixture->agents, NULL);
	fixture->rooms = clawt_room_manager_new(NULL);
	fixture->router = clawt_mailbox_router_new(fixture->agents,
		fixture->rooms, NULL);
	fixture->tasks = clawt_task_manager_new();
	fixture->tools = clawt_mcp_tools_new(fixture->agents, fixture->tasks,
		NULL);
	clawt_mcp_tools_set_room_manager(fixture->tools, fixture->rooms);
	fixture->far_ends = g_hash_table_new_full(g_str_hash, g_str_equal,
		g_free, g_object_unref);
}

static void
fixture_teardown(Fixture *fixture)
{
	g_clear_pointer(&fixture->far_ends, g_hash_table_unref);
	g_clear_object(&fixture->tools);
	g_clear_object(&fixture->tasks);
	g_clear_object(&fixture->router);
	g_clear_object(&fixture->rooms);
	g_clear_object(&fixture->agents);
	g_clear_object(&fixture->config);

	if (fixture->dir != NULL)
		clawt_test_remove_tree(fixture->dir);
	g_clear_pointer(&fixture->dir, g_free);
}

/*
 * A consultation withholds exactly the acting tools: what the ordinary
 * turn is offered, less every tool clawt_mcp_tools_consult_withholds()
 * names -- and nothing else.  The delegator's tools are the ones at
 * stake, so the turn is the chief's.  Two rooms, because the state is
 * per turn: the chief's ordinary turn in another room keeps everything.
 */
static void
test_consult_withholds_exactly_the_acting_tools(void)
{
	Fixture fixture = { 0 };
	ClawtAgent *chief;
	g_autoptr(ClawtMailboxItem) asked = NULL;
	g_autoptr(ClawtMailboxItem) ordinary = NULL;
	g_autoptr(GHashTable) before = NULL;
	g_autoptr(GHashTable) during = NULL;
	g_autoptr(GHashTable) elsewhere = NULL;
	g_autoptr(GHashTable) folded = NULL;
	GHashTableIter iter;
	gpointer name;
	guint withheld = 0;

	fixture_setup(&fixture);
	chief = clawt_agent_manager_get(fixture.agents, "chief");

	before = listed_names(fixture.tools, "chief", "consult-room");
	g_assert_true(g_hash_table_contains(before, "clawtilla_delegate"));

	asked = clawt_mailbox_item_new("beta", "chief", "what do you think?");
	clawt_mailbox_item_set_room(asked, "consult-room");
	clawt_mailbox_item_set_consult(asked, TRUE);
	begin_turn_on(chief, asked, "consult-room");

	ordinary = clawt_mailbox_item_new("user", "chief", "do the thing");
	clawt_mailbox_item_set_room(ordinary, "work-room");
	begin_turn_on(chief, ordinary, "work-room");

	g_assert_true(clawt_mcp_tools_turn_is_consult(fixture.tools, "chief",
		"consult-room"));
	g_assert_false(clawt_mcp_tools_turn_is_consult(fixture.tools, "chief",
		"work-room"));

	during = listed_names(fixture.tools, "chief", "consult-room");
	elsewhere = listed_names(fixture.tools, "chief", "work-room");
	folded = listed_names(fixture.tools, "chief", NULL);

	g_hash_table_iter_init(&iter, before);
	while (g_hash_table_iter_next(&iter, &name, NULL)) {
		ClawtActionClass action = CLAWT_ACTION_EXTERNAL;
		gboolean acts;

		g_assert_true(clawt_mcp_tools_action_class(name, &action));
		acts = clawt_mcp_tools_consult_withholds(name, action);

		g_assert_cmpint(g_hash_table_contains(during, name), ==, !acts);
		/* The other room's ordinary turn keeps everything... */
		g_assert_true(g_hash_table_contains(elsewhere, name));
		/* ...and a call that names no room folds towards withholding. */
		g_assert_cmpint(g_hash_table_contains(folded, name), ==, !acts);
		withheld += acts ? 1 : 0;
	}
	g_assert_cmpuint(g_hash_table_size(during), ==,
		g_hash_table_size(before) - withheld);

	/* The acting tools by name, and the ones an answer needs. */
	g_assert_false(g_hash_table_contains(during, "clawtilla_delegate"));
	g_assert_false(g_hash_table_contains(during, "clawtilla_message_agent"));
	g_assert_false(g_hash_table_contains(during, "clawtilla_ask_agent"));
	g_assert_false(g_hash_table_contains(during, "clawtilla_post_room"));
	g_assert_false(g_hash_table_contains(during, "clawtilla_message_user"));
	g_assert_true(g_hash_table_contains(during, "clawtilla_task_complete"));
	g_assert_true(g_hash_table_contains(during, "clawtilla_list_agents"));
	g_assert_true(g_hash_table_contains(during, "clawtilla_room_history"));

	/* Tools this fleet does not offer, and the CLI's and connectors' own. */
	g_assert_true(clawt_mcp_tools_consult_withholds("clawtilla_computer_exec",
		CLAWT_ACTION_READ));
	g_assert_true(clawt_mcp_tools_consult_withholds("Bash", CLAWT_ACTION_EXEC));
	g_assert_true(clawt_mcp_tools_consult_withholds("mcp__crm__update",
		CLAWT_ACTION_EXTERNAL));
	g_assert_false(clawt_mcp_tools_consult_withholds("Read", CLAWT_ACTION_READ));

	/* A call that names one anyway is refused, with the rule. */
	{
		g_autoptr(JsonNode) response = call_tool_in(fixture.tools, "chief",
			"consult-room", "clawtilla_message_agent",
			"{\"agent_id\":\"beta\",\"body\":\"go and do it\"}");
		gboolean is_error = FALSE;
		const gchar *text = response_text(response, &is_error);

		g_assert_true(is_error);
		g_assert_nonnull(strstr(text, "consultation"));
	}

	/*
	 * The turn ends: a finished consultation withholds nothing, so the
	 * tools written into TOOLS.org at a start do not depend on it.
	 */
	clawt_agent_note_typing(chief, "consult-room", FALSE);
	/* As the daemon does on the typing frame: no room typing, not busy. */
	clawt_agent_set_activity(chief, FALSE, NULL);
	clawt_agent_note_typing(chief, "work-room", FALSE);
	/* As the daemon does on the typing frame: no room typing, not busy. */
	clawt_agent_set_activity(chief, FALSE, NULL);
	g_assert_false(clawt_mcp_tools_turn_is_consult(fixture.tools, "chief",
		NULL));

	fixture_teardown(&fixture);
}

/*
 * A CLI asks for its tools before the typing frame that begins its turn
 * reaches the daemon; the waiting delivery answers for that turn.  And a
 * merged turn with one consulted part is a consultation.
 */
static void
test_consult_before_the_turn_and_when_merged(void)
{
	Fixture fixture = { 0 };
	ClawtAgent *beta;
	g_autoptr(ClawtMailboxItem) asked = NULL;
	g_autoptr(ClawtMailboxItem) merged = NULL;
	g_autoptr(ClawtMailboxItem) plain = NULL;
	g_autoptr(GPtrArray) parts = g_ptr_array_new();
	gboolean replies[2] = { FALSE, FALSE };
	gboolean peers[2] = { TRUE, TRUE };

	fixture_setup(&fixture);
	beta = clawt_agent_manager_get(fixture.agents, "beta");

	asked = clawt_mailbox_item_new("chief", "beta", "is this sound?");
	clawt_mailbox_item_set_room(asked, "r1");
	clawt_mailbox_item_set_consult(asked, TRUE);
	clawt_agent_deliver_item(beta, asked, TRUE);

	g_assert_true(clawt_agent_get_turn_consult_in(beta, "r1"));
	g_assert_false(clawt_agent_get_turn_consult_in(beta, "r2"));

	plain = clawt_mailbox_item_new("gamma", "beta", "fyi");
	clawt_mailbox_item_set_room(plain, "r2");
	g_ptr_array_add(parts, plain);
	g_ptr_array_add(parts, asked);
	merged = clawt_mailbox_item_new("gamma", "beta", "two parts");
	clawt_mailbox_item_set_room(merged, "r2");
	clawt_agent_deliver_merged(beta, merged, parts, replies, peers);
	clawt_agent_note_typing(beta, "r2", TRUE);
	g_assert_true(clawt_agent_get_turn_consult_in(beta, "r2"));

	fixture_teardown(&fixture);
}

typedef struct {
	gint   calls;
	guint  flags;
	gchar *target;
} Delivered;

static gboolean
record_deliver(const gchar *from_agent, const gchar *target, const gchar *body,
	const gchar *task_id, gint depth, ClawtPriority priority,
	const gchar *turn_room, guint flags, gpointer user_data, GError **error)
{
	Delivered *seen = user_data;

	(void)from_agent; (void)body; (void)task_id; (void)depth;
	(void)priority; (void)turn_room; (void)error;

	seen->calls++;
	seen->flags = flags;
	g_free(seen->target);
	seen->target = g_strdup(target);
	return TRUE;
}

static gboolean
old_deliver(const gchar *from_agent, const gchar *target, const gchar *body,
	const gchar *task_id, gint depth, ClawtPriority priority,
	const gchar *turn_room, gpointer user_data, GError **error)
{
	Delivered *seen = user_data;

	(void)from_agent; (void)target; (void)body; (void)task_id;
	(void)depth; (void)priority; (void)turn_room; (void)error;

	seen->calls++;
	return TRUE;
}

/*
 * The arguments: `consult` reaches the hook as a flag, asking for an
 * answer and for none at once is refused, a value of `thread` or `mode`
 * nobody knows is refused before anything is made, and an older hook
 * that cannot carry a consultation refuses it rather than sending a
 * question whose turn could act.
 */
static void
test_the_arguments(void)
{
	Fixture fixture = { 0 };
	Delivered seen = { 0 };
	gboolean is_error = FALSE;
	const gchar *text;
	g_autoptr(GPtrArray) tasks = NULL;

	fixture_setup(&fixture);
	clawt_mcp_tools_set_deliver_reply_func(fixture.tools, record_deliver,
		&seen, NULL);

	{
		g_autoptr(JsonNode) response = call_tool_in(fixture.tools, "chief",
			NULL, "clawtilla_ask_agent",
			"{\"agent_id\":\"beta\",\"message\":\"is it sound?\","
			"\"consult\":true}");

		text = response_text(response, &is_error);
		g_assert_false(is_error);
		g_assert_nonnull(strstr(text, "consultation"));
		g_assert_cmpint(seen.calls, ==, 1);
		g_assert_cmpuint(seen.flags, ==, CLAWT_MCP_DELIVER_CONSULT);
	}

	{
		g_autoptr(JsonNode) response = call_tool_in(fixture.tools, "chief",
			NULL, "clawtilla_ask_agent",
			"{\"agent_id\":\"beta\",\"message\":\"q\",\"consult\":true,"
			"\"reply\":\"none\"}");

		response_text(response, &is_error);
		g_assert_true(is_error);
		g_assert_cmpint(seen.calls, ==, 1);
	}

	{
		g_autoptr(JsonNode) response = call_tool_in(fixture.tools, "chief",
			NULL, "clawtilla_delegate",
			"{\"agent_id\":\"beta\",\"task\":\"x\",\"thread\":\"fresh\"}");

		text = response_text(response, &is_error);
		g_assert_true(is_error);
		g_assert_nonnull(strstr(text, "standing or new"));
	}

	{
		g_autoptr(JsonNode) response = call_tool_in(fixture.tools, "chief",
			NULL, "clawtilla_delegate",
			"{\"agent_id\":\"beta\",\"task\":\"x\",\"mode\":\"advise\"}");

		text = response_text(response, &is_error);
		g_assert_true(is_error);
		g_assert_nonnull(strstr(text, "work or consult"));
	}

	tasks = clawt_task_manager_list(fixture.tasks, NULL, TRUE);
	g_assert_cmpuint(tasks->len, ==, 0);
	g_assert_cmpint(seen.calls, ==, 1);

	clawt_mcp_tools_set_deliver_turn_func(fixture.tools, old_deliver, &seen,
		NULL);
	{
		g_autoptr(JsonNode) response = call_tool_in(fixture.tools, "chief",
			NULL, "clawtilla_ask_agent",
			"{\"agent_id\":\"beta\",\"message\":\"q\",\"consult\":true}");

		response_text(response, &is_error);
		g_assert_true(is_error);
		g_assert_cmpint(seen.calls, ==, 1);
	}

	g_free(seen.target);
	fixture_teardown(&fixture);
}

/*
 * `thread: new` without a daemon: the tools make the room, record it on
 * the task, deliver into it, and say where it is.
 */
static void
test_thread_new_makes_and_reports_a_room(void)
{
	Fixture fixture = { 0 };
	Delivered seen = { 0 };
	gboolean is_error = TRUE;
	const gchar *text;
	g_autoptr(GPtrArray) tasks = NULL;
	ClawtTask *task;
	ClawtRoom *room;
	g_autofree gchar *expected = NULL;

	fixture_setup(&fixture);
	clawt_mcp_tools_set_deliver_reply_func(fixture.tools, record_deliver,
		&seen, NULL);

	{
		g_autoptr(JsonNode) response = call_tool_in(fixture.tools, "chief",
			NULL, "clawtilla_delegate",
			"{\"agent_id\":\"beta\",\"task\":\"audit the build\","
			"\"thread\":\"new\",\"mode\":\"consult\"}");

		text = response_text(response, &is_error);
		g_assert_false(is_error);

		tasks = clawt_task_manager_list(fixture.tasks, NULL, TRUE);
		g_assert_cmpuint(tasks->len, ==, 1);
		task = g_ptr_array_index(tasks, 0);
		expected = clawt_room_manager_task_room_id(clawt_task_get_id(task));

		g_assert_cmpstr(clawt_task_get_thread_room(task), ==, expected);
		g_assert_true(clawt_task_get_consult(task));
		g_assert_nonnull(strstr(text, expected));
		g_assert_cmpstr(seen.target, ==, expected);
	}

	room = clawt_room_manager_get(fixture.rooms, expected);
	g_assert_nonnull(room);
	g_assert_true(clawt_room_has_member(room, "chief"));
	g_assert_true(clawt_room_has_member(room, "beta"));
	g_assert_false(clawt_room_is_group(room));

	g_free(seen.target);
	fixture_teardown(&fixture);
}

/* ── Holding results for a busy room ─────────────────────────────── */

/* Connects @agent: what it is sent is read from the socket returned. */
static GSocket *
link_agent(ClawtAgent *agent)
{
	g_autoptr(GSocket) near_end = NULL;
	g_autoptr(GSocketConnection) connection = NULL;
	g_autoptr(ClawtLink) link = NULL;
	g_autoptr(GError) error = NULL;
	GSocket *far_end;
	int fds[2];

	g_assert_cmpint(socketpair(AF_UNIX, SOCK_STREAM, 0, fds), ==, 0);
	near_end = g_socket_new_from_fd(fds[0], &error);
	g_assert_no_error(error);
	far_end = g_socket_new_from_fd(fds[1], &error);
	g_assert_no_error(error);

	connection = g_socket_connection_factory_create_connection(near_end);
	link = clawt_link_new(connection);
	clawt_agent_set_link(agent, link);

	return far_end;
}

static void
give_agent_a_link(Fixture *fixture, const gchar *agent_id)
{
	g_hash_table_replace(fixture->far_ends, g_strdup(agent_id),
		link_agent(clawt_agent_manager_get(fixture->agents, agent_id)));
}

static gchar *
read_socket(GSocket *far_end)
{
	g_autoptr(GString) out = g_string_new(NULL);
	gchar buffer[16384];

	g_socket_set_blocking(far_end, FALSE);

	for (;;) {
		gssize got = g_socket_receive(far_end, buffer, sizeof(buffer),
			NULL, NULL);

		if (got <= 0)
			break;
		g_string_append_len(out, buffer, got);
	}

	return g_string_free(g_steal_pointer(&out), FALSE);
}

static gchar *
read_all(Fixture *fixture, const gchar *agent_id)
{
	return read_socket(g_hash_table_lookup(fixture->far_ends, agent_id));
}

static void
send_notice(Fixture *fixture, const gchar *room, const gchar *agent_id,
	const gchar *task_id, const gchar *body)
{
	g_autoptr(ClawtMessage) message =
		clawt_message_new(room, CLAWT_SYSTEM_SENDER, body);
	g_autoptr(GError) error = NULL;

	clawt_message_set_task_id(message, task_id);
	clawt_message_set_invites_reply(message, FALSE);
	clawt_message_set_only_for(message, agent_id);
	g_assert_cmpint(clawt_mailbox_router_send(fixture->router, message,
		&error), ==, 1);
	g_assert_no_error(error);
}

/*
 * A connected chief busy in its operator's room: two settle notices for
 * that room wait, a notice for another room and a person's message go
 * straight through, and the turn ending hands the two over as one.
 * Before, a connected agent took every result at the socket and
 * libreclaw queued a turn for each, so the merge could only ever see a
 * mailbox that was full because nobody was connected.
 */
static void
test_results_wait_for_the_busy_room(void)
{
	Fixture fixture = { 0 };
	ClawtAgent *chief;
	ClawtRoom *operator_room;
	ClawtRoom *other;
	g_autofree gchar *first = NULL;
	g_autofree gchar *second = NULL;

	fixture_setup(&fixture);
	chief = clawt_agent_manager_get(fixture.agents, "chief");
	/*
	 * Room mode, where another room is another session: what this test
	 * is about.  A chief defaults to agent mode, where a notice for
	 * another room waits for the turn too (VENTURE #216; tested in
	 * test-peer-reply.c).
	 */
	clawt_agent_config_set_from_string(clawt_agent_get_config(chief),
	                                   "session.routing_mode", "room");
	operator_room = clawt_room_manager_get_direct(fixture.rooms, "chief",
		"user");
	other = clawt_room_manager_get_direct(fixture.rooms, "chief", "beta");
	give_agent_a_link(&fixture, "chief");

	clawt_agent_note_typing(chief, clawt_room_get_id(operator_room), TRUE);

	send_notice(&fixture, clawt_room_get_id(operator_room), "chief", "t-1",
		"[clawtilla] Task t-1 is finished.");
	send_notice(&fixture, clawt_room_get_id(operator_room), "chief", "t-2",
		"[clawtilla] Task t-2 is finished.");
	send_notice(&fixture, clawt_room_get_id(other), "chief", "t-3",
		"[clawtilla] Task t-3 is finished.");

	first = read_all(&fixture, "chief");
	g_assert_nonnull(strstr(first, "Task t-3 is finished"));
	g_assert_null(strstr(first, "Task t-1 is finished"));
	g_assert_cmpuint(clawt_mailbox_depth(clawt_agent_get_mailbox(chief)), ==,
		2);

	/* A person's message into the busy room is not held. */
	{
		g_autoptr(ClawtMessage) message = clawt_message_new(
			clawt_room_get_id(operator_room), "user", "and another thing");
		g_autoptr(GError) error = NULL;

		g_assert_cmpint(clawt_mailbox_router_send(fixture.router, message,
			&error), ==, 1);
		g_assert_no_error(error);
	}
	g_free(first);
	first = read_all(&fixture, "chief");
	g_assert_nonnull(strstr(first, "and another thing"));
	g_assert_cmpuint(clawt_mailbox_depth(clawt_agent_get_mailbox(chief)), ==,
		2);

	/* The turn ends: one delivery, both results in it. */
	clawt_agent_note_typing(chief, clawt_room_get_id(operator_room), FALSE);
	/* As the daemon does on the typing frame: no room typing, not busy. */
	clawt_agent_set_activity(chief, FALSE, NULL);
	g_assert_cmpuint(clawt_mailbox_router_drain(fixture.router, "chief"), ==,
		2);
	second = read_all(&fixture, "chief");
	g_assert_cmpuint(clawt_test_count_substrings(second,
		"results for you arrived in room"), ==, 1);
	g_assert_nonnull(strstr(second, "Task t-1 is finished"));
	g_assert_nonnull(strstr(second, "Task t-2 is finished"));

	fixture_teardown(&fixture);
}

/* ── Turn records ────────────────────────────────────────────────── */

/* The newest open turn record of @agent_id's mailbox. */
static ClawtTurnRecord *
newest_record(Fixture *fixture, const gchar *agent_id, guint *out_open)
{
	ClawtAgent *agent = clawt_agent_manager_get(fixture->agents, agent_id);
	g_autoptr(GPtrArray) open = clawt_mailbox_turn_list_open(
		clawt_agent_get_mailbox(agent));
	ClawtTurnRecord *newest;

	*out_open = open->len;
	if (open->len == 0)
		return NULL;

	newest = g_ptr_array_steal_index(open, open->len - 1);
	return newest;
}

/*
 * Results held for a busy room and handed over together are one turn,
 * so they are one turn record naming every part: a restart that cuts
 * that turn reruns it once, as one, rather than once per result.
 */
static void
test_held_results_open_one_turn_record(void)
{
	Fixture fixture = { 0 };
	ClawtAgent *chief;
	ClawtRoom *operator_room;
	g_autoptr(ClawtTurnRecord) record = NULL;
	guint before = 0;
	guint after = 0;

	fixture_setup(&fixture);
	chief = clawt_agent_manager_get(fixture.agents, "chief");
	operator_room = clawt_room_manager_get_direct(fixture.rooms, "chief",
		"user");
	give_agent_a_link(&fixture, "chief");

	clawt_agent_note_typing(chief, clawt_room_get_id(operator_room), TRUE);
	send_notice(&fixture, clawt_room_get_id(operator_room), "chief", "t-1",
		"[clawtilla] Task t-1 is finished.");
	send_notice(&fixture, clawt_room_get_id(operator_room), "chief", "t-2",
		"[clawtilla] Task t-2 is finished.");
	record = newest_record(&fixture, "chief", &before);
	g_clear_pointer(&record, clawt_turn_record_free);

	clawt_agent_note_typing(chief, clawt_room_get_id(operator_room), FALSE);
	/* As the daemon does on the typing frame: no room typing, not busy. */
	clawt_agent_set_activity(chief, FALSE, NULL);
	g_assert_cmpuint(clawt_mailbox_router_drain(fixture.router, "chief"), ==,
		2);

	record = newest_record(&fixture, "chief", &after);
	g_assert_cmpuint(after, ==, before + 1);
	g_assert_nonnull(record);
	g_assert_cmpuint(g_strv_length(record->items), ==, 2);
	g_assert_cmpstr(record->room, ==, clawt_room_get_id(operator_room));

	fixture_teardown(&fixture);
}

/*
 * A consultation's turn is never marked as having acted outward: its
 * acting tools are withheld, so a mark reaching it can only be the
 * agent-wide fold on behalf of another turn.  The ordinary turn running
 * beside it is marked; the consultation is left to be rerun.
 */
static void
test_consultation_is_never_outward(void)
{
	Fixture fixture = { 0 };
	ClawtAgent *chief;
	g_autoptr(ClawtMailboxItem) asked = NULL;
	g_autoptr(ClawtMailboxItem) ordinary = NULL;
	g_autoptr(GPtrArray) open = NULL;
	guint i;
	gboolean saw_consult = FALSE;
	gboolean saw_work = FALSE;

	fixture_setup(&fixture);
	chief = clawt_agent_manager_get(fixture.agents, "chief");

	asked = clawt_mailbox_item_new("beta", "chief", "is it sound?");
	clawt_mailbox_item_set_room(asked, "consult-room");
	clawt_mailbox_item_set_consult(asked, TRUE);
	begin_turn_on(chief, asked, "consult-room");

	ordinary = clawt_mailbox_item_new("user", "chief", "send the report");
	clawt_mailbox_item_set_room(ordinary, "work-room");
	begin_turn_on(chief, ordinary, "work-room");

	/* Named: the consultation's own room is not marked. */
	g_assert_cmpuint(clawt_agent_mark_outward(chief, "consult-room",
		"sent the operator a message"), ==, 0);
	/* Unnamed: only the ordinary turn is. */
	g_assert_cmpuint(clawt_agent_mark_outward(chief, NULL,
		"sent the operator a message"), ==, 1);

	open = clawt_mailbox_turn_list_open(clawt_agent_get_mailbox(chief));
	for (i = 0; i < open->len; i++) {
		ClawtTurnRecord *record = g_ptr_array_index(open, i);

		if (g_strcmp0(record->room, "consult-room") == 0) {
			saw_consult = TRUE;
			g_assert_null(record->outward);
		} else if (g_strcmp0(record->room, "work-room") == 0) {
			saw_work = TRUE;
			g_assert_nonnull(record->outward);
		}
	}
	g_assert_true(saw_consult);
	g_assert_true(saw_work);

	fixture_teardown(&fixture);
}

/* ── With rounds in a group room ─────────────────────────────────── */

/* A three-member group; @mentions decides whether it is a mention room. */
static ClawtRoom *
make_group(Fixture *fixture, const gchar *room_id, gboolean mentions)
{
	g_autoptr(GError) error = NULL;
	ClawtRoom *room = clawt_room_manager_create(fixture->rooms, room_id,
		NULL, &error);

	g_assert_no_error(error);
	clawt_room_add_member(room, "chief");
	clawt_room_add_member(room, "beta");
	clawt_room_add_member(room, "gamma");
	clawt_room_set_require_mention(room, mentions);
	return room;
}

static void
person_says(Fixture *fixture, const gchar *room_id, const gchar *body)
{
	g_autoptr(GError) error = NULL;

	g_assert_cmpint(clawt_mailbox_router_send_to(fixture->router, "user",
		room_id, body, NULL, 0, &error), >=, 0);
	g_assert_no_error(error);
}

/*
 * A consultation asked inside a round of a mention room: the item
 * carries both the round's thread and the consultation, the member is
 * told both the round rule and that it is a consultation, and its turn
 * withholds the acting tools while an ordinary turn in another room
 * does not.  The two are independent fields on one item; a merge of
 * either onto the other would lose one of them.
 */
static void
test_consultation_inside_a_round(void)
{
	Fixture fixture = { 0 };
	ClawtAgent *chief;
	ClawtAgent *beta;
	g_autoptr(ClawtMessage) asked = NULL;
	g_autoptr(GError) error = NULL;
	g_autoptr(ClawtMailboxItem) item = NULL;
	g_autofree gchar *handed = NULL;

	fixture_setup(&fixture);
	chief = clawt_agent_manager_get(fixture.agents, "chief");
	beta = clawt_agent_manager_get(fixture.agents, "beta");
	make_group(&fixture, "standup", TRUE);
	give_agent_a_link(&fixture, "beta");

	/* A person opens round 1 by naming the chief, who takes its turn. */
	person_says(&fixture, "standup", "@chief what is the plan?");
	item = clawt_mailbox_lease(clawt_agent_get_mailbox(chief), 0);
	g_assert_nonnull(item);
	g_assert_cmpuint(clawt_mailbox_item_get_round(item), ==, 1);
	begin_turn_on(chief, item, "standup");

	/* The chief consults beta inside that round. */
	asked = clawt_message_new("standup", "chief",
		"@beta is the migration order safe?");
	clawt_message_set_consult(asked, CLAWT_CONSULT_ASKED);
	clawt_message_set_depth(asked, 1);
	g_assert_cmpint(clawt_mailbox_router_send(fixture.router, asked,
		&error), ==, 1);
	g_assert_no_error(error);

	handed = read_all(&fixture, "beta");
	g_assert_nonnull(strstr(handed, "This is a consultation"));
	g_assert_nonnull(strstr(handed, "round 1"));

	/* Delivered, so the turn state is beta's: both fields arrived. */
	clawt_agent_note_typing(beta, "standup", TRUE);
	g_assert_true(clawt_agent_get_turn_consult_in(beta, "standup"));
	{
		ClawtMailboxItem *input = clawt_agent_get_turn_input_in(beta,
			"standup");

		g_assert_nonnull(input);
		g_assert_true(clawt_mailbox_item_get_consult(input));
		g_assert_cmpuint(clawt_mailbox_item_get_round(input), ==, 1);
		g_assert_nonnull(strstr(clawt_mailbox_item_get_chain(input),
			"chief"));
	}

	{
		g_autoptr(GHashTable) offered = listed_names(fixture.tools, "beta",
			"standup");

		g_assert_false(g_hash_table_contains(offered,
			"clawtilla_post_room"));
		g_assert_true(g_hash_table_contains(offered,
			"clawtilla_room_history"));
	}

	/* The room's record says what it was, for the clients. */
	{
		g_autoptr(GPtrArray) history = clawt_room_get_history(
			clawt_room_manager_get(fixture.rooms, "standup"), 1);
		ClawtMessage *last = g_ptr_array_index(history, 0);

		g_assert_cmpint(clawt_message_get_consult(last), ==,
			CLAWT_CONSULT_ASKED);
		g_assert_cmpuint(clawt_message_get_round(last), ==, 1);
	}

	fixture_teardown(&fixture);
}

/*
 * Results held for a busy group room keep their round: two answers in
 * round 1 of a room without the mention rule wait while the chief's
 * turn there runs, and the one delivery that follows describes round 1
 * with both answerers in its thread -- so the chief's own reply
 * continues that round rather than opening a thread of its own.
 */
static void
test_held_results_keep_their_round(void)
{
	Fixture fixture = { 0 };
	ClawtAgent *chief;
	g_autofree gchar *first = NULL;
	g_autofree gchar *second = NULL;
	const gchar *answerers[] = { "beta", "gamma" };
	guint i;

	fixture_setup(&fixture);
	chief = clawt_agent_manager_get(fixture.agents, "chief");
	make_group(&fixture, "huddle", FALSE);
	give_agent_a_link(&fixture, "chief");

	/* Round 1, opened by a person; the chief's turn is running in it. */
	person_says(&fixture, "huddle", "where are we on the release?");
	g_free(read_all(&fixture, "chief"));
	g_assert_cmpuint(clawt_room_get_round(
		clawt_room_manager_get(fixture.rooms, "huddle")), ==, 1);
	clawt_agent_note_typing(chief, "huddle", TRUE);

	/* Two answers in that round arrive while it runs. */
	for (i = 0; i < G_N_ELEMENTS(answerers); i++) {
		g_autoptr(ClawtMessage) answer = clawt_message_new("huddle",
			answerers[i], answerers[i][0] == 'b' ? "build is green"
			                                     : "docs are done");
		g_autoptr(ClawtMailboxItem) item = NULL;
		g_autoptr(GError) error = NULL;
		ClawtAgent *who = clawt_agent_manager_get(fixture.agents,
			answerers[i]);

		/*
		 * Each answers from the turn the round's opening delivered to
		 * it: unlinked, so the delivery is in its mailbox to take.
		 */
		item = clawt_mailbox_lease(clawt_agent_get_mailbox(who), 0);
		g_assert_nonnull(item);
		g_assert_cmpuint(clawt_mailbox_item_get_round(item), ==, 1);
		begin_turn_on(who, item, "huddle");

		clawt_message_set_invites_reply(answer, FALSE);
		clawt_message_set_depth(answer, 1);
		g_assert_cmpint(clawt_mailbox_router_send(fixture.router, answer,
			&error), >=, 0);
		g_assert_no_error(error);
	}

	first = read_all(&fixture, "chief");
	g_assert_null(strstr(first, "build is green"));
	g_assert_cmpuint(clawt_mailbox_depth(clawt_agent_get_mailbox(chief)), ==,
		2);

	/* The turn ends: one delivery, round 1, both answerers threaded. */
	clawt_agent_note_typing(chief, "huddle", FALSE);
	/* As the daemon does on the typing frame: no room typing, not busy. */
	clawt_agent_set_activity(chief, FALSE, NULL);
	g_assert_cmpuint(clawt_mailbox_router_drain(fixture.router, "chief"), ==,
		2);
	second = read_all(&fixture, "chief");
	g_assert_cmpuint(clawt_test_count_substrings(second,
		"results for you arrived in room"), ==, 1);

	clawt_agent_note_typing(chief, "huddle", TRUE);
	{
		ClawtMailboxItem *input = clawt_agent_get_turn_input_in(chief,
			"huddle");

		g_assert_nonnull(input);
		g_assert_cmpuint(clawt_mailbox_item_get_round(input), ==, 1);
		g_assert_nonnull(strstr(clawt_mailbox_item_get_chain(input),
			"beta"));
		g_assert_nonnull(strstr(clawt_mailbox_item_get_chain(input),
			"gamma"));
	}

	fixture_teardown(&fixture);
}

/* ── The progress guard ──────────────────────────────────────────── */

static ClawtTask *
running_task(ClawtTaskManager *tasks, const gchar *parent_id)
{
	g_autoptr(GError) error = NULL;
	ClawtTask *task = clawt_task_manager_create(tasks, "chief", "beta",
		"work", parent_id, &error);

	g_assert_no_error(error);
	clawt_task_manager_start(tasks, clawt_task_get_id(task));
	return task;
}

/*
 * Two continuations with no successful call stall the task; one with
 * work in between resets the count; an unobserved turn is neither; and
 * somebody else's turn in the thread does not count.
 */
static void
test_idle_continuations_stall(void)
{
	g_autoptr(ClawtTaskManager) tasks = clawt_task_manager_new();
	ClawtTask *task = running_task(tasks, NULL);
	const gchar *id = clawt_task_get_id(task);

	g_assert_false(clawt_task_manager_note_continuation(tasks, id, "beta",
		TRUE, 0, NULL));
	g_assert_false(clawt_task_manager_note_continuation(tasks, id, "beta",
		TRUE, 3, NULL));
	g_assert_false(clawt_task_manager_note_continuation(tasks, id, "beta",
		TRUE, 0, NULL));
	g_assert_false(clawt_task_manager_note_continuation(tasks, id, "beta",
		FALSE, 0, NULL));
	g_assert_false(clawt_task_manager_note_continuation(tasks, id, "chief",
		TRUE, 0, NULL));
	g_assert_cmpint(clawt_task_get_state(task), ==, CLAWT_TASK_RUNNING);

	g_assert_true(clawt_task_manager_note_continuation(tasks, id, "beta",
		TRUE, 0, NULL));
	g_assert_cmpint(clawt_task_get_state(task), ==, CLAWT_TASK_STALLED);
	g_assert_nonnull(strstr(clawt_task_get_reason(task),
		"2 continuations"));

	/* An ended task has nothing left to guard. */
	g_assert_false(clawt_task_manager_note_continuation(tasks, id, "beta",
		TRUE, 0, NULL));
}

/* Three identical errors in a row stall it, even with work between. */
static void
test_same_error_three_times_stalls(void)
{
	g_autoptr(ClawtTaskManager) tasks = clawt_task_manager_new();
	ClawtTask *task = running_task(tasks, NULL);
	const gchar *id = clawt_task_get_id(task);

	g_assert_false(clawt_task_manager_note_continuation(tasks, id, "beta",
		TRUE, 1, "Bash: permission denied"));
	g_assert_false(clawt_task_manager_note_continuation(tasks, id, "beta",
		TRUE, 1, "Bash: no such file"));
	g_assert_false(clawt_task_manager_note_continuation(tasks, id, "beta",
		TRUE, 1, "Bash: no such file"));
	g_assert_true(clawt_task_manager_note_continuation(tasks, id, "beta",
		TRUE, 1, "Bash: no such file"));
	g_assert_cmpint(clawt_task_get_state(task), ==, CLAWT_TASK_STALLED);
	g_assert_nonnull(strstr(clawt_task_get_reason(task), "no such file"));
}

/*
 * A parent woken by each child's settle notice is waiting, not idling:
 * it is never a strike, and it clears the record.
 */
static void
test_waiting_on_children_is_not_a_strike(void)
{
	g_autoptr(ClawtTaskManager) tasks = clawt_task_manager_new();
	ClawtTask *parent = running_task(tasks, NULL);
	const gchar *id = clawt_task_get_id(parent);
	ClawtTask *child;

	g_assert_false(clawt_task_manager_note_continuation(tasks, id, "beta",
		TRUE, 0, NULL));

	child = running_task(tasks, id);
	g_assert_false(clawt_task_manager_note_continuation(tasks, id, "beta",
		TRUE, 0, NULL));
	g_assert_false(clawt_task_manager_note_continuation(tasks, id, "beta",
		TRUE, 0, NULL));
	g_assert_cmpint(clawt_task_get_state(parent), ==, CLAWT_TASK_RUNNING);

	clawt_task_manager_complete(tasks, clawt_task_get_id(child), "done");

	/* The record was cleared while waiting: one idle turn is not two. */
	g_assert_false(clawt_task_manager_note_continuation(tasks, id, "beta",
		TRUE, 0, NULL));
	g_assert_cmpint(clawt_task_get_state(parent), ==, CLAWT_TASK_RUNNING);
}

/* The evidence a turn carries: a progress note is observed, not work. */
static void
test_turn_evidence(void)
{
	Fixture fixture = { 0 };
	ClawtAgent *beta;
	g_autoptr(ClawtMailboxItem) item = NULL;
	guint work = 99;
	const gchar *error = NULL;

	fixture_setup(&fixture);
	beta = clawt_agent_manager_get(fixture.agents, "beta");
	item = clawt_mailbox_item_new("chief", "beta", "go on");
	clawt_mailbox_item_set_room(item, "r");
	begin_turn_on(beta, item, "r");

	g_assert_false(clawt_agent_get_turn_evidence_in(beta, "r", &work, &error));

	clawt_agent_note_turn_work(beta, "r", FALSE, NULL);
	g_assert_true(clawt_agent_get_turn_evidence_in(beta, "r", &work, &error));
	g_assert_cmpuint(work, ==, 0);
	g_assert_null(error);

	clawt_agent_note_turn_work(beta, NULL, FALSE, "Bash: exit 1");
	clawt_agent_note_turn_work(beta, "r", TRUE, NULL);
	g_assert_true(clawt_agent_get_turn_evidence_in(beta, "r", &work, &error));
	g_assert_cmpuint(work, ==, 1);
	g_assert_cmpstr(error, ==, "Bash: exit 1");

	fixture_teardown(&fixture);
}

/* ── With a daemon: decisions, and the delivered consultation ────── */

typedef struct {
	gchar        *dir;
	gchar        *config_path;
	ClawtDaemon  *daemon;
	GMainContext *context;
} Daemon;

static void
daemon_setup(Daemon *fixture)
{
	g_autofree gchar *yaml = NULL;
	g_autoptr(GError) error = NULL;

	fixture->dir = g_dir_make_tmp("clawt-modes-XXXXXX", NULL);
	fixture->config_path = g_build_filename(fixture->dir, "config.yaml", NULL);

	/* Every path a daemon writes for itself, pinned inside the fixture. */
	yaml = g_strdup_printf(
		"daemon:\n"
		"  tailscale: false\n"
		"  state_dir: \"%s/state\"\n"
		"  socket: \"%s/daemon.sock\"\n"
		"  automation_dir: \"%s/pods\"\n"
		"skills:\n  dir: \"%s/skills\"\n"
		"teams:\n  - id: build\n"
		"agents:\n"
		"  - id: chief\n    chief_of_staff: true\n"
		"  - id: beta\n"
		"  - id: gamma\n    team: build\n    team_role: lead\n"
		"defaults:\n  workspace_root: \"%s/agents\"\n",
		fixture->dir, fixture->dir, fixture->dir, fixture->dir,
		fixture->dir);
	g_file_set_contents(fixture->config_path, yaml, -1, &error);
	g_assert_no_error(error);

	fixture->context = g_main_context_new();
	fixture->daemon = clawt_daemon_new(fixture->config_path, fixture->context);
	{
		g_autoptr(GError) start_error = NULL;

		clawt_daemon_start(fixture->daemon, &start_error);
		g_assert_no_error(start_error);
	}
}

static void
daemon_teardown(Daemon *fixture)
{
	clawt_daemon_stop(fixture->daemon);
	clawt_test_daemon_stopped();
	g_clear_object(&fixture->daemon);

	while (g_main_context_iteration(fixture->context, FALSE))
		;
	g_main_context_unref(fixture->context);

	clawt_test_remove_tree(fixture->dir);
	g_free(fixture->dir);
	g_free(fixture->config_path);
}

static ClawtAgent *
daemon_agent(Daemon *fixture, const gchar *id)
{
	return clawt_agent_manager_get(clawt_daemon_get_agents(fixture->daemon),
		id);
}

/* What is waiting in @agent_id's mailbox, oldest first. */
static GPtrArray *
waiting_for(Daemon *fixture, const gchar *agent_id)
{
	return clawt_mailbox_list(
		clawt_agent_get_mailbox(daemon_agent(fixture, agent_id)), NULL);
}

static JsonNode *
frame(Daemon *fixture, const gchar *kind, JsonNode *payload)
{
	g_autoptr(JsonNode) request = clawt_ipc_request_new(kind, "1");

	if (payload != NULL)
		clawt_ipc_frame_set_payload(request, payload);
	return clawt_daemon_handle_request(fixture->daemon, request);
}

/* chief delegates to beta; returns the task, which the daemon owns. */
static ClawtTask *
delegate(Daemon *fixture, const gchar *arguments)
{
	ClawtMcpTools *tools = clawt_daemon_get_mcp_tools(fixture->daemon);
	g_autoptr(JsonNode) response = call_tool_in(tools, "chief", NULL,
		"clawtilla_delegate", arguments);
	g_autoptr(GPtrArray) tasks = NULL;
	gboolean is_error = TRUE;

	response_text(response, &is_error);
	g_assert_false(is_error);

	tasks = clawt_task_manager_list(clawt_daemon_get_tasks(fixture->daemon),
		NULL, TRUE);
	g_assert_cmpuint(tasks->len, >, 0);
	return g_ptr_array_index(tasks, tasks->len - 1);
}

/*
 * beta takes the assignment waiting in its mailbox: leased the way the
 * drain takes it, and a turn begun on it the way the typing edge does.
 */
static ClawtMailboxItem *
beta_takes_its_work(Daemon *fixture)
{
	ClawtLinkServer *server = clawt_daemon_get_link_server(fixture->daemon);
	ClawtMailboxItem *item = clawt_mailbox_lease(
		clawt_agent_get_mailbox(daemon_agent(fixture, "beta")), 0);

	g_assert_nonnull(item);
	clawt_agent_deliver_item(daemon_agent(fixture, "beta"), item, TRUE);
	g_signal_emit_by_name(server, "typing", "beta",
		clawt_mailbox_item_get_room(item), TRUE);
	return item;
}

/*
 * `thread: new` through the daemon: the assignment lands in the task's
 * own room -- a session key of its own -- composed (the contract's own
 * lines survive the escape), and the task reports the room on the wire.
 * `mode: consult` marks that one delivery, and the turn it starts is a
 * consultation; a later note on the same task is not.
 */
static void
test_daemon_thread_and_consult_delegation(void)
{
	Daemon fixture = { 0 };
	ClawtTask *task;
	g_autoptr(GPtrArray) waiting = NULL;
	ClawtMailboxItem *item;
	g_autoptr(ClawtMailboxItem) taken = NULL;
	g_autofree gchar *shared = clawt_room_manager_direct_id("beta", "chief");
	g_autoptr(JsonNode) reply = NULL;
	JsonObject *shown;

	daemon_setup(&fixture);

	task = delegate(&fixture,
		"{\"agent_id\":\"beta\",\"task\":\"read the build log\","
		"\"thread\":\"new\",\"mode\":\"consult\"}");
	g_assert_nonnull(clawt_task_get_thread_room(task));
	g_assert_cmpstr(clawt_task_get_thread_room(task), !=, shared);

	waiting = waiting_for(&fixture, "beta");
	g_assert_cmpuint(waiting->len, ==, 1);
	item = g_ptr_array_index(waiting, 0);
	g_assert_cmpstr(clawt_mailbox_item_get_room(item), ==,
		clawt_task_get_thread_room(task));
	g_assert_cmpstr(clawt_mailbox_item_get_from(item), ==, "chief");
	g_assert_cmpstr(clawt_mailbox_item_get_task_id(item), ==,
		clawt_task_get_id(task));
	g_assert_true(clawt_mailbox_item_get_composed(item));
	g_assert_true(clawt_mailbox_item_get_consult(item));

	/* On the wire, for the clients. */
	{
		reply = frame(&fixture, "task.show", clawt_ipc_payload_new("task",
			clawt_task_get_id(task), NULL));
		g_assert_false(clawt_ipc_frame_is_error(reply));
		shown = json_object_get_object_member(
			clawt_ipc_frame_get_payload(reply), "task");
		g_assert_cmpstr(json_object_get_string_member(shown, "thread_room"),
			==, clawt_task_get_thread_room(task));
		g_assert_true(json_object_get_boolean_member(shown, "consult"));
	}

	/* The turn on it is a consultation, and its tools say so. */
	taken = beta_takes_its_work(&fixture);
	g_assert_true(clawt_mcp_tools_turn_is_consult(
		clawt_daemon_get_mcp_tools(fixture.daemon), "beta",
		clawt_task_get_thread_room(task)));

	/* The CLI's own Bash is refused through the permission hook too. */
	{
		g_autoptr(JsonNode) answer = NULL;
		JsonObject *answered;

		answer = frame(&fixture, "policy.check", clawt_ipc_payload_new(
			"agent", "beta", "tool", "Bash", "class", "exec",
			"room", clawt_task_get_thread_room(task), NULL));
		g_assert_false(clawt_ipc_frame_is_error(answer));
		answered = clawt_ipc_frame_get_payload(answer);
		g_assert_false(json_object_get_boolean_member(answered, "allowed"));
		g_assert_nonnull(strstr(json_object_get_string_member(answered,
			"reason"), "consultation"));
	}

	/* A later note on the same task is an ordinary message. */
	{
		ClawtMcpTools *tools = clawt_daemon_get_mcp_tools(fixture.daemon);
		g_autofree gchar *arguments = g_strdup_printf(
			"{\"agent_id\":\"beta\",\"body\":\"also check the tests\"}");
		g_autoptr(JsonNode) response = call_tool_in(tools, "chief", NULL,
			"clawtilla_message_agent", arguments);
		g_autoptr(GPtrArray) later = waiting_for(&fixture, "beta");
		gboolean is_error = TRUE;
		guint i;

		response_text(response, &is_error);
		g_assert_false(is_error);
		g_assert_cmpuint(later->len, >=, 1);
		for (i = 0; i < later->len; i++)
			g_assert_false(clawt_mailbox_item_get_consult(
				g_ptr_array_index(later, i)));
	}

	daemon_teardown(&fixture);
}

/*
 * VENTURE #217: a delegator's note to its assignee reaches the session
 * doing the work.  With one open task between them the note goes into
 * the task's room carrying its id; with two and none named it goes to
 * their direct conversation and the reply lists both; naming one sends
 * it there; and a third agent's message is routed as before.
 */
static ClawtMailboxItem *
newest_for(Daemon *fixture, const gchar *agent_id)
{
	g_autoptr(GPtrArray) items = waiting_for(fixture, agent_id);
	ClawtMailboxItem *newest = NULL;
	guint i;

	for (i = 0; items != NULL && i < items->len; i++) {
		ClawtMailboxItem *item = g_ptr_array_index(items, i);

		if (newest == NULL || clawt_mailbox_item_get_created_at(item) >=
		    clawt_mailbox_item_get_created_at(newest))
			newest = item;
	}

	return newest != NULL ? clawt_mailbox_item_copy(newest) : NULL;
}

static gchar *
message_as(Daemon *fixture, const gchar *from, const gchar *arguments,
           gboolean *is_error)
{
	ClawtMcpTools *tools = clawt_daemon_get_mcp_tools(fixture->daemon);
	g_autoptr(JsonNode) response = call_tool_in(tools, from, NULL,
		"clawtilla_message_agent", arguments);

	return g_strdup(response_text(response, is_error));
}

static void
test_daemon_a_note_reaches_the_task(void)
{
	Daemon fixture = { 0 };
	ClawtTask *first;
	ClawtTask *second;
	g_autoptr(ClawtMailboxItem) taken = NULL;
	g_autoptr(ClawtMailboxItem) note = NULL;
	g_autoptr(ClawtMailboxItem) plain = NULL;
	g_autoptr(ClawtMailboxItem) named = NULL;
	g_autoptr(ClawtMailboxItem) other = NULL;
	g_autofree gchar *reply = NULL;
	g_autofree gchar *shared = clawt_room_manager_direct_id("beta", "chief");
	gboolean is_error = TRUE;

	daemon_setup(&fixture);

	first = delegate(&fixture,
		"{\"agent_id\":\"beta\",\"task\":\"migrate the guests\","
		"\"thread\":\"new\"}");
	taken = beta_takes_its_work(&fixture);
	g_assert_cmpint(clawt_task_get_state(first), ==, CLAWT_TASK_RUNNING);

	/* One open task: the note goes to the session working on it. */
	reply = message_as(&fixture, "chief",
		"{\"agent_id\":\"beta\",\"body\":\"stop: the window moved\"}",
		&is_error);
	g_assert_false(is_error);
	g_assert_nonnull(strstr(reply, "session working on task"));
	note = newest_for(&fixture, "beta");
	g_assert_nonnull(note);
	g_assert_cmpstr(clawt_mailbox_item_get_room(note), ==,
		clawt_task_get_thread_room(first));
	g_assert_cmpstr(clawt_mailbox_item_get_task_id(note), ==,
		clawt_task_get_id(first));
	g_clear_pointer(&reply, g_free);

	/* Two open tasks and none named: the direct room, and the reply says. */
	second = delegate(&fixture,
		"{\"agent_id\":\"beta\",\"task\":\"check the backups\"}");
	g_assert_nonnull(second);
	reply = message_as(&fixture, "chief",
		"{\"agent_id\":\"beta\",\"body\":\"which first?\"}", &is_error);
	g_assert_false(is_error);
	g_assert_nonnull(strstr(reply, clawt_task_get_id(first)));
	g_assert_nonnull(strstr(reply, clawt_task_get_id(second)));
	g_assert_nonnull(strstr(reply, "task_id"));
	plain = newest_for(&fixture, "beta");
	g_assert_cmpstr(clawt_mailbox_item_get_room(plain), ==, shared);
	g_assert_null(clawt_mailbox_item_get_task_id(plain));
	g_clear_pointer(&reply, g_free);

	/* Naming one sends it there. */
	{
		g_autofree gchar *arguments = g_strdup_printf(
			"{\"agent_id\":\"beta\",\"body\":\"this one\","
			"\"task_id\":\"%s\"}", clawt_task_get_id(first));

		reply = message_as(&fixture, "chief", arguments, &is_error);
		g_assert_false(is_error);
	}
	named = newest_for(&fixture, "beta");
	g_assert_cmpstr(clawt_mailbox_item_get_task_id(named), ==,
		clawt_task_get_id(first));
	g_clear_pointer(&reply, g_free);

	/* Somebody else's message to beta is routed as before. */
	reply = message_as(&fixture, "gamma",
		"{\"agent_id\":\"beta\",\"body\":\"lunch?\"}", &is_error);
	g_assert_false(is_error);
	g_assert_null(strstr(reply, "session working on task"));
	other = newest_for(&fixture, "beta");
	g_assert_null(clawt_mailbox_item_get_task_id(other));

	daemon_teardown(&fixture);
}

/*
 * A second turn of beta that carries @task but runs in the pair's direct
 * room, beside the one in the task's own room.
 */
static void
beta_turn_in_direct_room(Daemon *fixture, ClawtTask *task)
{
	ClawtLinkServer *server = clawt_daemon_get_link_server(fixture->daemon);
	const gchar *room = clawt_room_get_id(clawt_room_manager_get_direct(
		clawt_daemon_get_rooms(fixture->daemon), "beta", "chief"));
	g_autoptr(ClawtMailboxItem) item = clawt_mailbox_item_new("chief", "beta",
		"carry on with it");

	clawt_mailbox_item_set_room(item, room);
	clawt_mailbox_item_set_task_id(item, clawt_task_get_id(task));
	clawt_agent_deliver_item(daemon_agent(fixture, "beta"), item, TRUE);
	g_signal_emit_by_name(server, "typing", "beta", room, TRUE);
}

/*
 * A turn that carries a task but is not the one working on it -- beta's
 * turn in the direct room, while its turn in the task's room is still
 * running -- ending does not settle the task.
 */
static void
test_daemon_another_turn_ending_keeps_the_task(void)
{
	Daemon fixture = { 0 };
	ClawtLinkServer *server;
	ClawtTask *task;
	g_autoptr(ClawtMailboxItem) taken = NULL;
	g_autofree gchar *direct = clawt_room_manager_direct_id("beta", "chief");

	daemon_setup(&fixture);
	server = clawt_daemon_get_link_server(fixture.daemon);

	task = delegate(&fixture,
		"{\"agent_id\":\"beta\",\"task\":\"migrate the guests\","
		"\"thread\":\"new\"}");
	taken = beta_takes_its_work(&fixture);
	g_assert_cmpstr(clawt_mailbox_item_get_room(taken), ==,
		clawt_task_get_thread_room(task));
	g_assert_cmpint(clawt_task_get_state(task), ==, CLAWT_TASK_RUNNING);

	beta_turn_in_direct_room(&fixture, task);
	g_signal_emit_by_name(server, "typing", "beta", direct, FALSE);
	g_signal_emit_by_name(server, "message", "beta", direct,
		"Noted, the task session has it.", clawt_task_get_id(task));

	g_assert_cmpint(clawt_task_get_state(task), ==, CLAWT_TASK_RUNNING);

	daemon_teardown(&fixture);
}

/* beta's turn in @room ends with @said, about @task. */
static void
beta_ends_a_turn(Daemon *fixture, const gchar *room, ClawtTask *task,
                 const gchar *said)
{
	ClawtLinkServer *server = clawt_daemon_get_link_server(fixture->daemon);

	g_signal_emit_by_name(server, "typing", "beta", room, FALSE);
	g_signal_emit_by_name(server, "message", "beta", room, said,
		clawt_task_get_id(task));
}

/*
 * The task's own room is where its work is even while no turn runs
 * there: a remark elsewhere, however often, neither settles the task nor
 * counts as a turn that got nowhere.  The end of the turn in the task's
 * room then settles it, with that turn's words.
 */
static void
test_daemon_only_the_tasks_room_settles_it(void)
{
	Daemon fixture = { 0 };
	ClawtTask *task;
	g_autoptr(ClawtMailboxItem) taken = NULL;
	g_autofree gchar *direct = clawt_room_manager_direct_id("beta", "chief");
	/* Different words: the loop guard ends an exchange that repeats. */
	static const gchar *const remarks[] = {
		"Noted.", "The task session has that.", "Nothing to add here."
	};
	guint i;

	daemon_setup(&fixture);
	task = delegate(&fixture,
		"{\"agent_id\":\"beta\",\"task\":\"migrate the guests\","
		"\"thread\":\"new\"}");
	taken = beta_takes_its_work(&fixture);

	/* A turn elsewhere that ends in a CLI error fails nothing either. */
	beta_turn_in_direct_room(&fixture, task);
	clawt_daemon_note_reply_failure(fixture.daemon, "beta", direct,
		"API Error: 529");
	beta_ends_a_turn(&fixture, direct, task, "API Error: 529");
	g_assert_cmpint(clawt_task_get_state(task), ==, CLAWT_TASK_RUNNING);

	/* The working turn says there is more to come, and ends. */
	g_assert_true(clawt_task_manager_note_progress(
		clawt_daemon_get_tasks(fixture.daemon), clawt_task_get_id(task),
		"half of them done"));
	beta_ends_a_turn(&fixture, clawt_task_get_thread_room(task), task,
		"back shortly");
	g_assert_cmpint(clawt_task_get_state(task), ==, CLAWT_TASK_RUNNING);

	for (i = 0; i < G_N_ELEMENTS(remarks); i++) {
		beta_turn_in_direct_room(&fixture, task);
		beta_ends_a_turn(&fixture, direct, task, remarks[i]);
		g_assert_cmpint(clawt_task_get_state(task), ==, CLAWT_TASK_RUNNING);
	}

	g_signal_emit_by_name(clawt_daemon_get_link_server(fixture.daemon),
		"typing", "beta", clawt_task_get_thread_room(task), TRUE);
	beta_ends_a_turn(&fixture, clawt_task_get_thread_room(task), task,
		"all guests migrated");
	g_assert_cmpint(clawt_task_get_state(task), ==, CLAWT_TASK_REVIEW);
	g_assert_cmpstr(clawt_task_get_result(task), ==, "all guests migrated");

	daemon_teardown(&fixture);
}

/*
 * A task with no room of its own: while one of its turns still runs, the
 * end of another leaves it open, and the last one settles it.
 */
static void
test_daemon_the_last_turn_of_a_task_settles_it(void)
{
	Daemon fixture = { 0 };
	ClawtLinkServer *server;
	ClawtTask *task;
	g_autoptr(ClawtMailboxItem) taken = NULL;
	g_autoptr(ClawtMailboxItem) beside = NULL;
	g_autofree gchar *direct = clawt_room_manager_direct_id("beta", "chief");
	const gchar *operators;

	daemon_setup(&fixture);
	server = clawt_daemon_get_link_server(fixture.daemon);
	task = delegate(&fixture,
		"{\"agent_id\":\"beta\",\"task\":\"migrate the guests\"}");
	g_assert_null(clawt_task_get_thread_room(task));
	taken = beta_takes_its_work(&fixture);

	operators = clawt_room_get_id(clawt_room_manager_get_direct(
		clawt_daemon_get_rooms(fixture.daemon), "beta", "user"));
	beside = clawt_mailbox_item_new("user", "beta", "how is it going?");
	clawt_mailbox_item_set_room(beside, operators);
	clawt_mailbox_item_set_task_id(beside, clawt_task_get_id(task));
	clawt_agent_deliver_item(daemon_agent(&fixture, "beta"), beside, TRUE);
	g_signal_emit_by_name(server, "typing", "beta", operators, TRUE);

	beta_ends_a_turn(&fixture, operators, task, "Going well.");
	g_assert_cmpint(clawt_task_get_state(task), ==, CLAWT_TASK_RUNNING);

	beta_ends_a_turn(&fixture, direct, task, "all guests migrated");
	g_assert_cmpint(clawt_task_get_state(task), ==, CLAWT_TASK_REVIEW);
	g_assert_cmpstr(clawt_task_get_result(task), ==, "all guests migrated");

	daemon_teardown(&fixture);
}

/*
 * The end of a wait is told in the task's own room, where the work is,
 * and not in the room the task was delegated from.
 */
static void
test_daemon_a_resumed_task_is_told_in_its_room(void)
{
	Daemon fixture = { 0 };
	ClawtTask *task;
	ClawtTaskManager *tasks;
	g_autoptr(ClawtMailboxItem) taken = NULL;
	g_autoptr(ClawtMailboxItem) told = NULL;
	g_autoptr(GError) error = NULL;

	daemon_setup(&fixture);
	tasks = clawt_daemon_get_tasks(fixture.daemon);
	task = delegate(&fixture,
		"{\"agent_id\":\"beta\",\"task\":\"migrate the guests\","
		"\"thread\":\"new\"}");
	taken = beta_takes_its_work(&fixture);
	g_assert_true(clawt_mailbox_ack(clawt_agent_get_mailbox(
		daemon_agent(&fixture, "beta")), clawt_mailbox_item_get_id(taken),
		&error));
	g_assert_no_error(error);

	g_assert_true(clawt_task_manager_wait_on(tasks, clawt_task_get_id(task),
		"external:venture", NULL, "waiting on VENTURE", 0, &error));
	g_assert_no_error(error);
	g_assert_cmpuint(clawt_task_manager_resume(tasks,
		clawt_task_get_id(task), NULL, "operator"), ==, 1);

	told = clawt_mailbox_lease(clawt_agent_get_mailbox(
		daemon_agent(&fixture, "beta")), 0);
	g_assert_nonnull(told);
	g_assert_nonnull(strstr(clawt_mailbox_item_get_body(told),
		"no longer waits on"));
	g_assert_true(clawt_mailbox_item_is_work(told));
	g_assert_cmpstr(clawt_mailbox_item_get_room(told), ==,
		clawt_task_get_thread_room(task));

	daemon_teardown(&fixture);
}

static void
run_what_the_daemon_queued(Daemon *fixture)
{
	while (g_main_context_iteration(fixture->context, FALSE))
		;
}

/* Everything @agent_id was sent, delivered or not, oldest first. */
static GPtrArray *
ever_sent_to(Daemon *fixture, const gchar *agent_id)
{
	ClawtMailboxFilter every_item = { -1, 0, TRUE };

	return clawt_mailbox_list(
		clawt_agent_get_mailbox(daemon_agent(fixture, agent_id)),
		&every_item);
}

/* The one item beta was sent whose body holds @text. */
static ClawtMailboxItem *
only_item_saying(GPtrArray *items, const gchar *text)
{
	ClawtMailboxItem *found = NULL;
	guint i;

	for (i = 0; i < items->len; i++) {
		ClawtMailboxItem *item = g_ptr_array_index(items, i);

		if (strstr(clawt_mailbox_item_get_body(item), text) == NULL)
			continue;
		g_assert_null(found);
		found = item;
	}

	g_assert_nonnull(found);
	return found;
}

static void
beta_asks_chief_and_ends_its_turn(Daemon *fixture, ClawtTask *task)
{
	g_autofree gchar *arguments = g_strdup_printf(
		"{\"task_id\":\"%s\",\"note\":\"half of them done\","
		"\"waiting_on\":\"chief\",\"question\":\"Which host first?\"}",
		clawt_task_get_id(task));
	g_autoptr(JsonNode) response = call_tool_in(
		clawt_daemon_get_mcp_tools(fixture->daemon), "beta",
		clawt_task_get_thread_room(task), "clawtilla_task_progress",
		arguments);
	gboolean is_error = TRUE;

	response_text(response, &is_error);
	g_assert_false(is_error);
	beta_ends_a_turn(fixture, clawt_task_get_thread_room(task), task,
		"Asked, and waiting for the answer.");
	run_what_the_daemon_queued(fixture);
}

static void
chief_answers_in_the_tasks_room(Daemon *fixture, ClawtTask *task,
                                const gchar *turn_room, const gchar *answer)
{
	g_autofree gchar *arguments = g_strdup_printf(
		"{\"agent_id\":\"beta\",\"task_id\":\"%s\",\"body\":\"%s\"}",
		clawt_task_get_id(task), answer);
	g_autoptr(JsonNode) response = call_tool_in(
		clawt_daemon_get_mcp_tools(fixture->daemon), "chief", turn_room,
		"clawtilla_message_agent", arguments);
	gboolean is_error = TRUE;

	response_text(response, &is_error);
	g_assert_false(is_error);
	run_what_the_daemon_queued(fixture);
}

/*
 * The delegator's answer ends the wait in the task's own room too, where
 * its words go when it names the task.  Nothing is said in the pair's
 * direct room here: the delegator is in its operator's conversation.
 */
static void
test_daemon_an_answer_in_the_tasks_room_ends_the_wait(void)
{
	Daemon fixture = { 0 };
	ClawtLinkServer *server;
	ClawtTask *task;
	g_autoptr(GSocket) chief_end = NULL;
	g_autoptr(GSocket) beta_end = NULL;
	g_autoptr(GPtrArray) sent = NULL;
	const gchar *operators;
	const gchar *thread;

	daemon_setup(&fixture);
	server = clawt_daemon_get_link_server(fixture.daemon);
	chief_end = link_agent(daemon_agent(&fixture, "chief"));
	beta_end = link_agent(daemon_agent(&fixture, "beta"));
	operators = clawt_room_get_id(clawt_room_manager_get_direct(
		clawt_daemon_get_rooms(fixture.daemon), "chief", "user"));

	task = delegate(&fixture,
		"{\"agent_id\":\"beta\",\"task\":\"migrate the guests\","
		"\"thread\":\"new\"}");
	thread = clawt_task_get_thread_room(task);
	run_what_the_daemon_queued(&fixture);
	g_signal_emit_by_name(server, "typing", "beta", thread, TRUE);
	beta_asks_chief_and_ends_its_turn(&fixture, task);
	g_assert_cmpint(clawt_task_get_state(task), ==, CLAWT_TASK_BLOCKED);

	g_signal_emit_by_name(server, "typing", "chief", operators, TRUE);
	chief_answers_in_the_tasks_room(&fixture, task, operators,
		"The north host first.");
	sent = ever_sent_to(&fixture, "beta");
	g_assert_cmpstr(clawt_mailbox_item_get_room(
		only_item_saying(sent, "The north host first.")), ==, thread);

	g_signal_emit_by_name(server, "typing", "beta", thread, TRUE);
	g_assert_cmpstr(clawt_agent_get_running_task_id_in(
		daemon_agent(&fixture, "beta"), thread), ==,
		clawt_task_get_id(task));
	g_assert_cmpint(clawt_task_get_state(task), ==, CLAWT_TASK_RUNNING);

	beta_ends_a_turn(&fixture, thread, task, "all guests migrated");
	g_assert_cmpint(clawt_task_get_state(task), ==, CLAWT_TASK_REVIEW);
	g_assert_cmpstr(clawt_task_get_result(task), ==, "all guests migrated");

	daemon_teardown(&fixture);
}

/*
 * One tool call as libreclaw sends it: a step with the call's name and
 * detail when it starts, and a second, failed one only if it fails.
 */
typedef struct {
	const gchar *tool;
	const gchar *detail;
	const gchar *failed_tool;
	const gchar *failed_detail;
	const gchar *next_tool;     /* a call after it that works, or NULL */
	const gchar *next_detail;
} FailingCall;

static void
beta_sends_a_tool_step(Daemon *fixture, const gchar *room, const gchar *tool,
                       const gchar *detail, gboolean failed)
{
	g_autoptr(ClawtTurnStep) step = clawt_turn_step_new(CLAWT_STEP_TOOL,
		"beta", room, NULL, tool, detail, failed);

	g_signal_emit_by_name(clawt_daemon_get_link_server(fixture->daemon),
		"step", step);
}

static void
beta_starts_a_turn_on(Daemon *fixture, ClawtTask *task)
{
	const gchar *room = clawt_task_get_thread_room(task);
	g_autoptr(ClawtMailboxItem) item = clawt_mailbox_item_new("chief", "beta",
		"carry on with it");

	clawt_mailbox_item_set_room(item, room);
	clawt_mailbox_item_set_task_id(item, clawt_task_get_id(task));
	clawt_agent_deliver_item(daemon_agent(fixture, "beta"), item, TRUE);
	g_signal_emit_by_name(clawt_daemon_get_link_server(fixture->daemon),
		"typing", "beta", room, TRUE);
}

static void
beta_reports_progress_and_ends_its_turn(Daemon *fixture, ClawtTask *task,
                                        const gchar *said)
{
	g_autofree gchar *arguments = g_strdup_printf(
		"{\"task_id\":\"%s\",\"note\":\"more to come\"}",
		clawt_task_get_id(task));
	g_autoptr(JsonNode) response = call_tool_in(
		clawt_daemon_get_mcp_tools(fixture->daemon), "beta",
		clawt_task_get_thread_room(task), "clawtilla_task_progress",
		arguments);
	gboolean is_error = TRUE;

	response_text(response, &is_error);
	g_assert_false(is_error);
	beta_ends_a_turn(fixture, clawt_task_get_thread_room(task), task, said);
}

static ClawtTask *
task_in_a_room_of_its_own(Daemon *fixture)
{
	return delegate(fixture,
		"{\"agent_id\":\"beta\",\"task\":\"migrate the guests\","
		"\"thread\":\"new\"}");
}

static ClawtTask *
task_left_open_by_work_and_a_progress_note(Daemon *fixture)
{
	ClawtTask *task = task_in_a_room_of_its_own(fixture);

	run_what_the_daemon_queued(fixture);
	g_signal_emit_by_name(clawt_daemon_get_link_server(fixture->daemon),
		"typing", "beta", clawt_task_get_thread_room(task), TRUE);
	beta_sends_a_tool_step(fixture, clawt_task_get_thread_room(task),
		"Read", "guests.txt", FALSE);
	beta_reports_progress_and_ends_its_turn(fixture, task, "Back shortly.");

	g_assert_cmpint(clawt_task_get_state(task), ==, CLAWT_TASK_RUNNING);
	g_assert_null(clawt_task_get_result(task));
	g_assert_cmpstr(clawt_task_get_progress_note(task), ==, "more to come");
	return task;
}

static void
chief_messages_beta_about(Daemon *fixture, ClawtTask *task,
                          const gchar *text, const gchar *reply_mode)
{
	g_autofree gchar *arguments = g_strdup_printf(
		"{\"agent_id\":\"beta\",\"task_id\":\"%s\",\"body\":\"%s\","
		"\"reply\":\"%s\"}", clawt_task_get_id(task), text, reply_mode);
	g_autofree gchar *said = NULL;
	g_autoptr(GPtrArray) sent = NULL;
	ClawtMailboxItem *item;
	gboolean is_error = TRUE;

	said = message_as(fixture, "chief", arguments, &is_error);
	g_assert_false(is_error);
	run_what_the_daemon_queued(fixture);

	sent = ever_sent_to(fixture, "beta");
	item = only_item_saying(sent, text);
	g_assert_cmpstr(clawt_mailbox_item_get_room(item), ==,
		clawt_task_get_thread_room(task));
	g_assert_cmpstr(clawt_mailbox_item_get_task_id(item), ==,
		clawt_task_get_id(task));
	g_assert_cmpint(clawt_mailbox_item_get_one_way(item), ==,
		g_str_equal(reply_mode, "none"));
	g_assert_cmpint(clawt_mailbox_item_get_state(item), !=,
		CLAWT_MAILBOX_PENDING);
}

static void
beta_starts_the_turn_it_was_sent(Daemon *fixture, ClawtTask *task)
{
	const gchar *thread = clawt_task_get_thread_room(task);

	g_signal_emit_by_name(clawt_daemon_get_link_server(fixture->daemon),
		"typing", "beta", thread, TRUE);
	g_assert_cmpstr(clawt_agent_get_running_task_id_in(
		daemon_agent(fixture, "beta"), thread), ==,
		clawt_task_get_id(task));
}

static void
test_daemon_a_one_way_notice_keeps_the_task_open(void)
{
	Daemon fixture = { 0 };
	ClawtTask *task;
	g_autoptr(GSocket) beta_end = NULL;

	daemon_setup(&fixture);
	beta_end = link_agent(daemon_agent(&fixture, "beta"));
	task = task_left_open_by_work_and_a_progress_note(&fixture);

	chief_messages_beta_about(&fixture, task,
		"The window moved to Friday.", "none");
	beta_starts_the_turn_it_was_sent(&fixture, task);
	beta_ends_a_turn(&fixture, clawt_task_get_thread_room(task), task,
		"Noted.");

	g_assert_cmpint(clawt_task_get_state(task), ==, CLAWT_TASK_RUNNING);
	g_assert_null(clawt_task_get_result(task));
	g_assert_cmpstr(clawt_task_get_progress_note(task), ==, "more to come");

	daemon_teardown(&fixture);
}

static void
test_daemon_the_answer_to_a_message_goes_to_review(void)
{
	Daemon fixture = { 0 };
	ClawtTask *task;
	g_autoptr(GSocket) beta_end = NULL;

	daemon_setup(&fixture);
	beta_end = link_agent(daemon_agent(&fixture, "beta"));
	task = task_left_open_by_work_and_a_progress_note(&fixture);

	chief_messages_beta_about(&fixture, task,
		"The window moved to Friday.", "answer");
	beta_starts_the_turn_it_was_sent(&fixture, task);
	beta_ends_a_turn(&fixture, clawt_task_get_thread_room(task), task,
		"Friday works.");

	g_assert_cmpint(clawt_task_get_state(task), ==, CLAWT_TASK_REVIEW);
	g_assert_true(clawt_task_get_result_inferred(task));
	g_assert_cmpstr(clawt_task_get_result(task), ==, "Friday works.");

	daemon_teardown(&fixture);
}

static void
test_daemon_progress_after_a_one_way_notice_keeps_the_task_open(void)
{
	Daemon fixture = { 0 };
	ClawtTask *task;
	g_autoptr(GSocket) beta_end = NULL;

	daemon_setup(&fixture);
	beta_end = link_agent(daemon_agent(&fixture, "beta"));
	task = task_left_open_by_work_and_a_progress_note(&fixture);

	chief_messages_beta_about(&fixture, task,
		"The window moved to Friday.", "none");
	beta_starts_the_turn_it_was_sent(&fixture, task);
	beta_reports_progress_and_ends_its_turn(&fixture, task, "Noted.");

	g_assert_cmpint(clawt_task_get_state(task), ==, CLAWT_TASK_RUNNING);
	g_assert_null(clawt_task_get_result(task));

	daemon_teardown(&fixture);
}

static void
test_daemon_a_first_turn_without_progress_goes_to_review(void)
{
	Daemon fixture = { 0 };
	ClawtTask *task;
	g_autoptr(GSocket) beta_end = NULL;

	daemon_setup(&fixture);
	beta_end = link_agent(daemon_agent(&fixture, "beta"));
	task = task_in_a_room_of_its_own(&fixture);
	run_what_the_daemon_queued(&fixture);
	beta_starts_the_turn_it_was_sent(&fixture, task);
	beta_ends_a_turn(&fixture, clawt_task_get_thread_room(task), task,
		"all guests migrated");

	g_assert_cmpint(clawt_task_get_state(task), ==, CLAWT_TASK_REVIEW);
	g_assert_cmpstr(clawt_task_get_result(task), ==, "all guests migrated");

	daemon_teardown(&fixture);
}

/*
 * Folds @one_way (or not) into the turn already running in the task's
 * room.  The test link does not advertise steer, so a second real
 * message would be its own turn; this is the fold the router does when
 * libreclaw steers.
 */
static void
steer_work_for_the_task(Daemon *fixture, ClawtTask *task, gboolean one_way,
                        const gchar *task_id)
{
	ClawtAgent *beta = daemon_agent(fixture, "beta");
	const gchar *room = clawt_task_get_thread_room(task);
	g_autoptr(ClawtMailboxItem) item = clawt_mailbox_item_new("chief",
		"beta", one_way ? "another notice" : "please answer this");

	clawt_mailbox_item_set_room(item, room);
	clawt_mailbox_item_set_task_id(item, task_id);
	clawt_mailbox_item_set_one_way(item, one_way);
	clawt_mailbox_item_set_invites_reply(item, !one_way);
	clawt_agent_deliver_item(beta, item, !one_way);
	g_assert_true(clawt_agent_await_steer(beta,
		clawt_mailbox_item_get_id(item)));
	g_assert_cmpint(clawt_agent_settle_steer(beta, room,
		clawt_mailbox_item_get_id(item), "delivered", TRUE), ==,
		CLAWT_STEER_SETTLE_JOINED);
}

/* A merged delivery the agent takes as this turn, task id on the input. */
static void
beta_takes_a_merged_turn(Daemon *fixture, ClawtTask *task,
                         gboolean second_one_way)
{
	ClawtAgent *beta = daemon_agent(fixture, "beta");
	const gchar *room = clawt_task_get_thread_room(task);
	const gchar *task_id = clawt_task_get_id(task);
	g_autoptr(ClawtMailboxItem) first = clawt_mailbox_item_new("chief",
		"beta", "window moved");
	g_autoptr(ClawtMailboxItem) second = clawt_mailbox_item_new("chief",
		"beta", second_one_way ? "and the room" : "which day works");
	g_autoptr(ClawtMailboxItem) merged = clawt_mailbox_item_new("chief",
		"beta", "two notices");
	g_autoptr(GPtrArray) parts = g_ptr_array_new();
	gboolean replies[2];
	gboolean peers[2] = { TRUE, TRUE };

	clawt_mailbox_item_set_room(first, room);
	clawt_mailbox_item_set_task_id(first, task_id);
	clawt_mailbox_item_set_one_way(first, TRUE);
	clawt_mailbox_item_set_room(second, room);
	clawt_mailbox_item_set_task_id(second, task_id);
	clawt_mailbox_item_set_one_way(second, second_one_way);
	clawt_mailbox_item_set_room(merged, room);
	clawt_mailbox_item_set_task_id(merged, task_id);
	g_ptr_array_add(parts, first);
	g_ptr_array_add(parts, second);
	replies[0] = FALSE;
	replies[1] = !second_one_way;
	clawt_agent_deliver_merged(beta, merged, parts, replies, peers);
	g_signal_emit_by_name(clawt_daemon_get_link_server(fixture->daemon),
		"typing", "beta", room, TRUE);
}

static void
test_daemon_task_complete_in_a_one_way_turn_finishes_it(void)
{
	Daemon fixture = { 0 };
	ClawtTask *task;
	g_autoptr(GSocket) beta_end = NULL;
	g_autofree gchar *arguments = NULL;
	g_autoptr(JsonNode) response = NULL;
	gboolean is_error = TRUE;

	daemon_setup(&fixture);
	beta_end = link_agent(daemon_agent(&fixture, "beta"));
	task = task_left_open_by_work_and_a_progress_note(&fixture);
	arguments = g_strdup_printf(
		"{\"task_id\":\"%s\",\"result\":\"guests migrated\"}",
		clawt_task_get_id(task));

	chief_messages_beta_about(&fixture, task,
		"The window moved to Friday.", "none");
	beta_starts_the_turn_it_was_sent(&fixture, task);
	response = call_tool_in(clawt_daemon_get_mcp_tools(fixture.daemon),
		"beta", clawt_task_get_thread_room(task),
		"clawtilla_task_complete", arguments);
	response_text(response, &is_error);
	g_assert_false(is_error);
	g_assert_cmpstr(clawt_task_get_result(task), ==, "guests migrated");

	beta_ends_a_turn(&fixture, clawt_task_get_thread_room(task), task,
		"Noted.");
	g_assert_cmpstr(clawt_task_get_result(task), ==, "guests migrated");
	g_assert_true(clawt_task_get_state(task) == CLAWT_TASK_COMPLETED ||
		clawt_task_get_state(task) == CLAWT_TASK_REVIEW);
	g_assert_cmpint(clawt_task_get_state(task), !=, CLAWT_TASK_RUNNING);

	daemon_teardown(&fixture);
}

static void
test_daemon_other_work_steered_into_a_one_way_turn_settles_it(void)
{
	Daemon fixture = { 0 };
	ClawtTask *task;
	g_autoptr(GSocket) beta_end = NULL;

	daemon_setup(&fixture);
	beta_end = link_agent(daemon_agent(&fixture, "beta"));
	task = task_left_open_by_work_and_a_progress_note(&fixture);

	chief_messages_beta_about(&fixture, task,
		"The window moved to Friday.", "none");
	beta_starts_the_turn_it_was_sent(&fixture, task);
	steer_work_for_the_task(&fixture, task, FALSE, clawt_task_get_id(task));
	beta_ends_a_turn(&fixture, clawt_task_get_thread_room(task), task,
		"Friday works.");

	g_assert_cmpint(clawt_task_get_state(task), ==, CLAWT_TASK_REVIEW);
	g_assert_cmpstr(clawt_task_get_result(task), ==, "Friday works.");

	daemon_teardown(&fixture);
}

static void
test_daemon_another_one_way_steered_in_keeps_the_task_open(void)
{
	Daemon fixture = { 0 };
	ClawtTask *task;
	g_autoptr(GSocket) beta_end = NULL;

	daemon_setup(&fixture);
	beta_end = link_agent(daemon_agent(&fixture, "beta"));
	task = task_left_open_by_work_and_a_progress_note(&fixture);

	chief_messages_beta_about(&fixture, task,
		"The window moved to Friday.", "none");
	beta_starts_the_turn_it_was_sent(&fixture, task);
	steer_work_for_the_task(&fixture, task, TRUE, clawt_task_get_id(task));
	beta_ends_a_turn(&fixture, clawt_task_get_thread_room(task), task,
		"Noted.");

	g_assert_cmpint(clawt_task_get_state(task), ==, CLAWT_TASK_RUNNING);
	g_assert_null(clawt_task_get_result(task));
	g_assert_cmpstr(clawt_task_get_progress_note(task), ==, "more to come");

	daemon_teardown(&fixture);
}

/* A steer about a different task is not other work for this one. */
static void
test_daemon_a_steer_about_another_task_does_not_settle_it(void)
{
	Daemon fixture = { 0 };
	ClawtTask *task;
	g_autoptr(GSocket) beta_end = NULL;

	daemon_setup(&fixture);
	beta_end = link_agent(daemon_agent(&fixture, "beta"));
	task = task_left_open_by_work_and_a_progress_note(&fixture);

	chief_messages_beta_about(&fixture, task,
		"The window moved to Friday.", "none");
	beta_starts_the_turn_it_was_sent(&fixture, task);
	steer_work_for_the_task(&fixture, task, FALSE, "task-some-other");
	beta_ends_a_turn(&fixture, clawt_task_get_thread_room(task), task,
		"Noted.");

	g_assert_cmpint(clawt_task_get_state(task), ==, CLAWT_TASK_RUNNING);
	g_assert_null(clawt_task_get_result(task));
	g_assert_cmpstr(clawt_task_get_progress_note(task), ==, "more to come");

	daemon_teardown(&fixture);
}

static void
test_daemon_a_merged_answer_settles_the_task(void)
{
	Daemon fixture = { 0 };
	ClawtTask *task;
	g_autoptr(GSocket) beta_end = NULL;

	daemon_setup(&fixture);
	beta_end = link_agent(daemon_agent(&fixture, "beta"));
	task = task_left_open_by_work_and_a_progress_note(&fixture);

	beta_takes_a_merged_turn(&fixture, task, FALSE);
	beta_ends_a_turn(&fixture, clawt_task_get_thread_room(task), task,
		"Friday works.");

	g_assert_cmpint(clawt_task_get_state(task), ==, CLAWT_TASK_REVIEW);
	g_assert_cmpstr(clawt_task_get_result(task), ==, "Friday works.");

	daemon_teardown(&fixture);
}

static void
test_daemon_a_merged_one_way_keeps_the_task_open(void)
{
	Daemon fixture = { 0 };
	ClawtTask *task;
	g_autoptr(GSocket) beta_end = NULL;

	daemon_setup(&fixture);
	beta_end = link_agent(daemon_agent(&fixture, "beta"));
	task = task_left_open_by_work_and_a_progress_note(&fixture);

	beta_takes_a_merged_turn(&fixture, task, TRUE);
	beta_ends_a_turn(&fixture, clawt_task_get_thread_room(task), task,
		"Noted.");

	g_assert_cmpint(clawt_task_get_state(task), ==, CLAWT_TASK_RUNNING);
	g_assert_null(clawt_task_get_result(task));
	g_assert_cmpstr(clawt_task_get_progress_note(task), ==, "more to come");

	daemon_teardown(&fixture);
}

static void
test_daemon_the_one_way_preamble_names_the_task(void)
{
	Daemon fixture = { 0 };
	ClawtTask *task;
	g_autoptr(GSocket) beta_end = NULL;
	g_autofree gchar *handed = NULL;

	daemon_setup(&fixture);
	beta_end = link_agent(daemon_agent(&fixture, "beta"));
	task = task_left_open_by_work_and_a_progress_note(&fixture);
	g_free(read_socket(beta_end));

	chief_messages_beta_about(&fixture, task,
		"The window moved to Friday.", "none");
	handed = read_socket(beta_end);
	g_assert_nonnull(strstr(handed, "leaves the task running"));

	daemon_teardown(&fixture);
}

/*
 * Progress during the one-way turn consumes the hold.  The next ordinary
 * turn settles.  If the one-way veto ran first and left the hold armed,
 * this second turn would stay running.
 */
static void
test_daemon_progress_in_a_one_way_turn_spends_the_hold(void)
{
	Daemon fixture = { 0 };
	ClawtTask *task;
	g_autoptr(GSocket) beta_end = NULL;

	daemon_setup(&fixture);
	beta_end = link_agent(daemon_agent(&fixture, "beta"));
	task = task_left_open_by_work_and_a_progress_note(&fixture);

	chief_messages_beta_about(&fixture, task,
		"The window moved to Friday.", "none");
	beta_starts_the_turn_it_was_sent(&fixture, task);
	beta_reports_progress_and_ends_its_turn(&fixture, task, "Noted.");
	g_assert_cmpint(clawt_task_get_state(task), ==, CLAWT_TASK_RUNNING);
	g_assert_cmpstr(clawt_task_get_progress_note(task), ==, "more to come");

	beta_starts_a_turn_on(&fixture, task);
	beta_ends_a_turn(&fixture, clawt_task_get_thread_room(task), task,
		"all guests migrated");
	g_assert_cmpint(clawt_task_get_state(task), ==, CLAWT_TASK_REVIEW);
	g_assert_cmpstr(clawt_task_get_result(task), ==, "all guests migrated");

	daemon_teardown(&fixture);
}

/*
 * Two one-way turns that each record a failed step are not two idle
 * continuations.  Counting them would stall the task: the notice tells
 * the assignee to end the turn.
 */
static void
test_daemon_one_way_turns_are_not_continuations(void)
{
	Daemon fixture = { 0 };
	ClawtTask *task;
	g_autoptr(GSocket) beta_end = NULL;
	guint i;
	const gchar *texts[] = { "Window moved.", "Room moved." };

	daemon_setup(&fixture);
	beta_end = link_agent(daemon_agent(&fixture, "beta"));
	task = task_left_open_by_work_and_a_progress_note(&fixture);

	for (i = 0; i < G_N_ELEMENTS(texts); i++) {
		const gchar *room = clawt_task_get_thread_room(task);

		chief_messages_beta_about(&fixture, task, texts[i], "none");
		beta_starts_the_turn_it_was_sent(&fixture, task);
		beta_sends_a_tool_step(&fixture, room, "Bash", "make test", TRUE);
		beta_ends_a_turn(&fixture, room, task, "Noted.");
		g_assert_cmpint(clawt_task_get_state(task), ==, CLAWT_TASK_RUNNING);
		g_assert_null(clawt_task_get_result(task));
	}

	daemon_teardown(&fixture);
}

static void
beta_continues_after_a_failure(Daemon *fixture, ClawtTask *task,
                               const FailingCall *call, const gchar *said)
{
	const gchar *room = clawt_task_get_thread_room(task);

	beta_starts_a_turn_on(fixture, task);
	beta_sends_a_tool_step(fixture, room, call->tool, call->detail, FALSE);
	beta_sends_a_tool_step(fixture, room, call->failed_tool,
		call->failed_detail, TRUE);
	if (call->next_tool != NULL)
		beta_sends_a_tool_step(fixture, room, call->next_tool,
			call->next_detail, FALSE);
	beta_reports_progress_and_ends_its_turn(fixture, task, said);
}

/* Different words: the loop guard ends an exchange that repeats. */
static const gchar *const turn_endings[] = {
	"Back shortly.", "The north host is next.", "One host is left."
};

/* NULL unless @task is stalled, so that a failed assertion prints why. */
static const gchar *
why_stalled(ClawtTask *task)
{
	return clawt_task_get_state(task) == CLAWT_TASK_STALLED
		? clawt_task_get_reason(task) : NULL;
}

/*
 * Three different calls fail in three turns, and the failed step of each
 * carries neither a tool name nor a detail: nothing says that the errors
 * are the same, so the task goes on.
 */
static void
test_daemon_nameless_failures_are_not_the_same_error(void)
{
	static const FailingCall calls[] = {
		{ "Bash", "make test", NULL, NULL, NULL, NULL },
		{ "Read", "/src/proj/notes.org", NULL, NULL, NULL, NULL },
		{ "WebFetch", "https://example.org/", NULL, NULL, NULL, NULL },
	};
	Daemon fixture = { 0 };
	ClawtTask *task;
	guint i;

	daemon_setup(&fixture);
	task = task_in_a_room_of_its_own(&fixture);

	for (i = 0; i < G_N_ELEMENTS(calls); i++) {
		beta_continues_after_a_failure(&fixture, task, &calls[i],
			turn_endings[i]);
		g_assert_cmpstr(why_stalled(task), ==, NULL);
		g_assert_cmpint(clawt_task_get_state(task), ==, CLAWT_TASK_RUNNING);
	}

	daemon_teardown(&fixture);
}

/* The same tool failing with the same detail in three turns does stall it. */
static void
test_daemon_the_same_failure_three_times_stalls(void)
{
	static const FailingCall call = {
		"Bash", "make test", "Bash", "no rule to make target 'test'",
		NULL, NULL
	};
	Daemon fixture = { 0 };
	ClawtTask *task;
	guint i;

	daemon_setup(&fixture);
	task = task_in_a_room_of_its_own(&fixture);

	for (i = 0; i < 2; i++) {
		beta_continues_after_a_failure(&fixture, task, &call,
			turn_endings[i]);
		g_assert_cmpstr(why_stalled(task), ==, NULL);
		g_assert_cmpint(clawt_task_get_state(task), ==, CLAWT_TASK_RUNNING);
	}

	beta_continues_after_a_failure(&fixture, task, &call, turn_endings[i]);
	g_assert_cmpstr(why_stalled(task), ==,
		"Stopped after 3 identical errors in a row: "
		"Bash: no rule to make target 'test'");

	daemon_teardown(&fixture);
}

/* The same, and each turn goes on to a call that works. */
static void
test_daemon_nameless_failures_followed_by_work(void)
{
	static const FailingCall calls[] = {
		{ "Bash", "make test", NULL, NULL, "Edit", "/src/proj/rules.mk" },
		{ "Read", "/src/proj/notes.org", NULL, NULL, "Bash", "ls /src/proj" },
		{ "WebFetch", "https://example.org/", NULL, NULL, "Bash", "make" },
	};
	Daemon fixture = { 0 };
	ClawtTask *task;
	guint i;

	daemon_setup(&fixture);
	task = task_in_a_room_of_its_own(&fixture);

	for (i = 0; i < G_N_ELEMENTS(calls); i++) {
		beta_continues_after_a_failure(&fixture, task, &calls[i],
			turn_endings[i]);
		g_assert_cmpstr(why_stalled(task), ==, NULL);
		g_assert_cmpint(clawt_task_get_state(task), ==, CLAWT_TASK_RUNNING);
	}

	daemon_teardown(&fixture);
}

/* Three different calls of one tool, whose failed steps name only the tool. */
static void
test_daemon_failures_of_one_tool_without_detail(void)
{
	static const FailingCall calls[] = {
		{ "Bash", "make test", "Bash", NULL, NULL, NULL },
		{ "Bash", "git fetch", "Bash", NULL, NULL, NULL },
		{ "Bash", "ls /src/other", "Bash", NULL, NULL, NULL },
	};
	Daemon fixture = { 0 };
	ClawtTask *task;
	guint i;

	daemon_setup(&fixture);
	task = task_in_a_room_of_its_own(&fixture);

	for (i = 0; i < G_N_ELEMENTS(calls); i++) {
		beta_continues_after_a_failure(&fixture, task, &calls[i],
			turn_endings[i]);
		g_assert_cmpstr(why_stalled(task), ==, NULL);
		g_assert_cmpint(clawt_task_get_state(task), ==, CLAWT_TASK_RUNNING);
	}

	daemon_teardown(&fixture);
}

/* The answer as the prompt asks for it: the last words of chief's turn. */
static void
chief_answers_in_the_direct_room(Daemon *fixture, const gchar *answer)
{
	ClawtLinkServer *server = clawt_daemon_get_link_server(fixture->daemon);
	const gchar *direct = clawt_room_get_id(clawt_room_manager_get_direct(
		clawt_daemon_get_rooms(fixture->daemon), "beta", "chief"));

	g_signal_emit_by_name(server, "typing", "chief", direct, TRUE);
	g_signal_emit_by_name(server, "typing", "chief", direct, FALSE);
	g_signal_emit_by_name(server, "message", "chief", direct, answer, NULL);
	run_what_the_daemon_queued(fixture);
}

/*
 * One answer to one question is one turn: in the task's own room, with
 * the answer in it.  Two messages in two rooms are two sessions of beta
 * at once, and the one that has the task lacks the answer.
 */
static void
test_daemon_an_answer_wakes_the_assignee_once(void)
{
	Daemon fixture = { 0 };
	ClawtTask *task;
	g_autoptr(GSocket) chief_end = NULL;
	g_autoptr(GSocket) beta_end = NULL;
	g_autoptr(GPtrArray) before = NULL;
	g_autoptr(GPtrArray) after = NULL;
	const gchar *thread;
	guint woken = 0;
	gboolean the_task_has_the_answer = FALSE;
	guint i;

	daemon_setup(&fixture);
	chief_end = link_agent(daemon_agent(&fixture, "chief"));
	beta_end = link_agent(daemon_agent(&fixture, "beta"));

	task = delegate(&fixture,
		"{\"agent_id\":\"beta\",\"task\":\"migrate the guests\","
		"\"thread\":\"new\"}");
	thread = clawt_task_get_thread_room(task);
	run_what_the_daemon_queued(&fixture);
	g_signal_emit_by_name(clawt_daemon_get_link_server(fixture.daemon),
		"typing", "beta", thread, TRUE);
	beta_asks_chief_and_ends_its_turn(&fixture, task);
	g_assert_cmpint(clawt_task_get_state(task), ==, CLAWT_TASK_BLOCKED);
	before = ever_sent_to(&fixture, "beta");

	chief_answers_in_the_direct_room(&fixture, "The north host first.");
	g_assert_cmpint(clawt_task_get_state(task), ==, CLAWT_TASK_RUNNING);

	after = ever_sent_to(&fixture, "beta");
	for (i = before->len; i < after->len; i++) {
		ClawtMailboxItem *item = g_ptr_array_index(after, i);
		const gchar *body = clawt_mailbox_item_get_body(item);

		g_test_message("%s, %s: %s", clawt_mailbox_item_get_room(item),
			clawt_mailbox_item_get_state(item) ==
				CLAWT_MAILBOX_PENDING ? "pending" : "handed over",
			body);
		woken++;
		if (g_strcmp0(clawt_mailbox_item_get_room(item), thread) == 0 &&
		    strstr(body, "The north host first.") != NULL)
			the_task_has_the_answer = TRUE;
	}
	g_assert_true(the_task_has_the_answer);
	g_assert_cmpuint(woken, ==, 1);

	daemon_teardown(&fixture);
}

/*
 * chief is asked in its direct room with beta and answers with the tool,
 * naming the task.  That is the one answer the question earned: it wakes
 * beta once, invites nothing back, and what chief's CLI writes as its turn
 * ends is not sent as a second one (#1029).
 */
static void
test_daemon_an_answer_by_tool_is_the_answer(void)
{
	Daemon fixture = { 0 };
	ClawtLinkServer *server;
	ClawtMailboxItem *answer;
	ClawtTask *task;
	g_autoptr(GSocket) chief_end = NULL;
	g_autoptr(GSocket) beta_end = NULL;
	g_autoptr(GPtrArray) before = NULL;
	g_autoptr(GPtrArray) after = NULL;
	const gchar *direct;

	daemon_setup(&fixture);
	server = clawt_daemon_get_link_server(fixture.daemon);
	chief_end = link_agent(daemon_agent(&fixture, "chief"));
	beta_end = link_agent(daemon_agent(&fixture, "beta"));
	direct = clawt_room_get_id(clawt_room_manager_get_direct(
		clawt_daemon_get_rooms(fixture.daemon), "beta", "chief"));

	task = delegate(&fixture,
		"{\"agent_id\":\"beta\",\"task\":\"migrate the guests\","
		"\"thread\":\"new\"}");
	run_what_the_daemon_queued(&fixture);
	g_signal_emit_by_name(server, "typing", "beta",
		clawt_task_get_thread_room(task), TRUE);
	beta_asks_chief_and_ends_its_turn(&fixture, task);
	g_assert_cmpint(clawt_task_get_state(task), ==, CLAWT_TASK_BLOCKED);
	before = ever_sent_to(&fixture, "beta");

	g_signal_emit_by_name(server, "typing", "chief", direct, TRUE);
	chief_answers_in_the_tasks_room(&fixture, task, direct,
		"The north host first.");
	g_assert_cmpint(clawt_task_get_state(task), ==, CLAWT_TASK_RUNNING);
	g_signal_emit_by_name(server, "typing", "chief", direct, FALSE);
	g_signal_emit_by_name(server, "message", "chief", direct,
		"I have answered beta.", NULL);
	run_what_the_daemon_queued(&fixture);

	after = ever_sent_to(&fixture, "beta");
	g_assert_cmpuint(after->len, ==, before->len + 1);
	answer = only_item_saying(after, "The north host first.");
	g_assert_cmpstr(clawt_mailbox_item_get_room(answer), ==,
		clawt_task_get_thread_room(task));
	g_assert_false(clawt_mailbox_item_get_invites_reply(answer));

	daemon_teardown(&fixture);
}

/*
 * A note naming a task reaches the turn working on it, or
 * is refused.  beta's turn on the task can run outside the task's own
 * room -- a notice about the task, delivered to the pair's direct room,
 * starts one there -- and the note has to land in that turn's room.
 */
static void
test_daemon_a_note_reaches_the_live_turn(void)
{
	Daemon fixture = { 0 };
	ClawtTask *task;
	g_autoptr(ClawtMailboxItem) note = NULL;
	g_autofree gchar *reply = NULL;
	g_autofree gchar *arguments = NULL;
	g_autofree gchar *direct = clawt_room_manager_direct_id("beta", "chief");
	gboolean is_error = TRUE;

	daemon_setup(&fixture);

	task = delegate(&fixture,
		"{\"agent_id\":\"beta\",\"task\":\"migrate the guests\","
		"\"thread\":\"new\"}");
	g_assert_nonnull(clawt_task_get_thread_room(task));
	beta_turn_in_direct_room(&fixture, task);

	arguments = g_strdup_printf(
		"{\"agent_id\":\"beta\",\"body\":\"stop: the window moved\","
		"\"task_id\":\"%s\"}", clawt_task_get_id(task));
	reply = message_as(&fixture, "chief", arguments, &is_error);
	g_assert_false(is_error);

	note = newest_for(&fixture, "beta");
	g_assert_nonnull(note);
	g_assert_cmpstr(clawt_mailbox_item_get_body(note), ==,
		"stop: the window moved");
	g_assert_cmpstr(clawt_mailbox_item_get_room(note), ==, direct);
	g_assert_cmpstr(clawt_mailbox_item_get_task_id(note), ==,
		clawt_task_get_id(task));

	daemon_teardown(&fixture);
}

/*
 * Two open tasks and none named: the message goes to the session of the
 * one with a checkout, and the reply says which, rather than claiming
 * the direct conversation.  And one open task with no session to reach,
 * not named, is an ordinary message, not a refusal.
 */
static void
test_daemon_an_unnamed_note_says_where_it_goes(void)
{
	Daemon fixture = { 0 };
	ClawtTask *first;
	ClawtTask *second;
	g_autoptr(ClawtMailboxItem) taken = NULL;
	g_autoptr(ClawtMailboxItem) plain = NULL;
	g_autoptr(GPtrArray) open = NULL;
	g_autofree gchar *ordinary = NULL;
	g_autofree gchar *reply = NULL;
	g_autofree gchar *expected = NULL;
	gboolean is_error = TRUE;

	daemon_setup(&fixture);

	second = delegate(&fixture,
		"{\"agent_id\":\"beta\",\"task\":\"check the backups\"}");
	ordinary = message_as(&fixture, "chief",
		"{\"agent_id\":\"beta\",\"body\":\"hello\"}", &is_error);
	g_assert_false(is_error);
	g_assert_null(strstr(ordinary, clawt_task_get_id(second)));
	plain = newest_for(&fixture, "beta");
	g_assert_cmpstr(clawt_mailbox_item_get_body(plain), ==, "hello");
	g_assert_null(clawt_mailbox_item_get_task_id(plain));

	delegate(&fixture,
		"{\"agent_id\":\"beta\",\"task\":\"migrate the guests\","
		"\"thread\":\"new\"}");
	open = clawt_task_manager_list(clawt_daemon_get_tasks(fixture.daemon),
	                               "beta", FALSE);
	g_assert_cmpuint(open->len, ==, 2);
	first = g_ptr_array_index(open, 0);   /* newest first */
	g_assert_nonnull(clawt_task_get_thread_room(first));
	clawt_task_set_checkout(first, "/src/proj", fixture.dir, "guests", "main",
	                        CLAWT_CHECKOUT_WORKTREE);
	clawt_task_manager_start(clawt_daemon_get_tasks(fixture.daemon),
	                         clawt_task_get_id(first));

	reply = message_as(&fixture, "chief",
		"{\"agent_id\":\"beta\",\"body\":\"the second option\"}",
		&is_error);
	g_assert_false(is_error);
	expected = g_strdup_printf("goes to the session doing %s",
	                           clawt_task_get_id(first));
	g_assert_nonnull(strstr(reply, expected));
	g_assert_nonnull(strstr(reply, clawt_task_get_id(second)));

	daemon_teardown(&fixture);
}

/*
 * No turn is working on a task without a room of its own: a note naming
 * it has no session to reach, so it is refused rather than queued into
 * the direct conversation under a reply that says otherwise.
 */
static void
test_daemon_a_note_with_no_task_session_is_refused(void)
{
	Daemon fixture = { 0 };
	ClawtTask *task;
	g_autoptr(GPtrArray) before = NULL;
	g_autoptr(GPtrArray) after = NULL;
	g_autofree gchar *reply = NULL;
	g_autofree gchar *arguments = NULL;
	gboolean is_error = FALSE;

	daemon_setup(&fixture);

	task = delegate(&fixture,
		"{\"agent_id\":\"beta\",\"task\":\"check the backups\"}");
	g_assert_null(clawt_task_get_thread_room(task));
	before = waiting_for(&fixture, "beta");

	arguments = g_strdup_printf(
		"{\"agent_id\":\"beta\",\"body\":\"use the new bucket\","
		"\"task_id\":\"%s\"}", clawt_task_get_id(task));
	reply = message_as(&fixture, "chief", arguments, &is_error);
	g_assert_true(is_error);
	g_assert_null(strstr(reply, "session working on task"));
	g_assert_nonnull(strstr(reply, clawt_task_get_id(task)));

	after = waiting_for(&fixture, "beta");
	g_assert_cmpuint(after->len, ==, before->len);

	daemon_teardown(&fixture);
}

/* A task @from gave @to, with @from its reviewer, started. */
static ClawtTask *
reviewed_task(Daemon *fixture, const gchar *from, const gchar *to,
              const gchar *prompt)
{
	ClawtTaskManager *tasks = clawt_daemon_get_tasks(fixture->daemon);
	g_autoptr(GError) error = NULL;
	ClawtTask *task = clawt_task_manager_create(tasks, from, to, prompt, NULL,
	                                            &error);

	g_assert_no_error(error);
	clawt_task_set_reviewer(task, from);
	clawt_task_manager_start(tasks, clawt_task_get_id(task));

	return task;
}

static void
verdict_on(Daemon *fixture, ClawtTask *task, const gchar *verdict)
{
	g_autoptr(JsonNode) reply = frame(fixture, "task.review",
		clawt_ipc_payload_new("task", clawt_task_get_id(task), "verdict",
		                      verdict, "notes", "say it plainly", NULL));

	g_assert_false(clawt_ipc_frame_is_error(reply));
}

/*
 * VENTURE #943: nobody works on a task in review, or on one just sent
 * back, until the person told of it acts.  Both notices reach an idle
 * coordinator (600 s of digest by default) at once; an ordinary notice
 * beside them is still held for the window.
 */
static void
test_daemon_a_review_is_asked_at_once(void)
{
	Daemon fixture = { 0 };
	g_autoptr(GSocket) chief = NULL;
	g_autoptr(GSocket) gamma = NULL;
	g_autoptr(ClawtMessage) plain = NULL;
	g_autoptr(GPtrArray) held = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *asked = NULL;
	g_autofree gchar *changes = NULL;
	g_autofree gchar *nothing = NULL;
	ClawtRoom *room;
	ClawtTask *task;

	daemon_setup(&fixture);
	g_assert_cmpint(clawt_agent_config_get_int(clawt_config_get_agent(
		clawt_daemon_get_config(fixture.daemon), "chief"),
		"mailbox.digest_seconds"), ==, 600);
	/* gamma has not had this task's brief, which is not what is tested. */
	g_assert_true(clawt_agent_config_set_from_string(clawt_config_get_agent(
		clawt_daemon_get_config(fixture.daemon), "gamma"),
		"session.fresh_on_task", "false"));
	task = reviewed_task(&fixture, "chief", "gamma", "write the notes");
	chief = link_agent(daemon_agent(&fixture, "chief"));
	gamma = link_agent(daemon_agent(&fixture, "gamma"));

	clawt_task_manager_complete(clawt_daemon_get_tasks(fixture.daemon),
	                            clawt_task_get_id(task), "written");
	asked = read_socket(chief);
	g_assert_nonnull(strstr(asked, "waiting for your review"));

	verdict_on(&fixture, task, "changes");
	changes = read_socket(gamma);
	g_assert_nonnull(strstr(changes, "asked for changes to task"));
	{
		g_autoptr(GPtrArray) chiefs = ever_sent_to(&fixture, "chief");
		g_autoptr(GPtrArray) gammas = ever_sent_to(&fixture, "gamma");

		/* Work on the task for who does it, and not for who judges it. */
		g_assert_true(clawt_mailbox_item_is_work(only_item_saying(gammas,
			"asked for changes to task")));
		g_assert_false(clawt_mailbox_item_is_work(only_item_saying(chiefs,
			"waiting for your review")));
	}

	room = clawt_room_manager_get_direct(
		clawt_daemon_get_rooms(fixture.daemon), "chief", "beta");
	plain = clawt_message_new(clawt_room_get_id(room), CLAWT_SYSTEM_SENDER,
	                          "[clawtilla] For your information.");
	clawt_message_set_invites_reply(plain, FALSE);
	clawt_message_set_only_for(plain, "chief");
	g_assert_cmpint(clawt_mailbox_router_send(
		clawt_daemon_get_router(fixture.daemon), plain, &error), ==, 1);
	g_assert_no_error(error);
	nothing = read_socket(chief);
	g_assert_cmpstr(nothing, ==, "");
	held = waiting_for(&fixture, "chief");
	g_assert_cmpuint(held->len, ==, 1);

	daemon_teardown(&fixture);
}

/*
 * VENTURE #943: a review request still queued when the review has been
 * given is not delivered.  Accepted, there is nothing to judge; sent back
 * and finished again, only the request for the new result is.
 */
static void
test_daemon_a_given_review_is_not_asked_for(void)
{
	Daemon fixture = { 0 };
	ClawtTaskManager *tasks;
	ClawtMailbox *mailbox;
	g_autoptr(GSocket) chief = NULL;
	g_autoptr(GPtrArray) queued = NULL;
	g_autoptr(GPtrArray) dead = NULL;
	g_autoptr(GPtrArray) left = NULL;
	g_autofree gchar *delivered = NULL;
	ClawtTask *accepted;
	ClawtTask *again;

	daemon_setup(&fixture);
	tasks = clawt_daemon_get_tasks(fixture.daemon);
	mailbox = clawt_agent_get_mailbox(daemon_agent(&fixture, "chief"));

	accepted = reviewed_task(&fixture, "chief", "beta", "count the boxes");
	clawt_task_manager_complete(tasks, clawt_task_get_id(accepted),
	                            "forty boxes");
	verdict_on(&fixture, accepted, "accept");

	again = reviewed_task(&fixture, "chief", "beta", "name the boxes");
	clawt_task_manager_complete(tasks, clawt_task_get_id(again),
	                            "first draft");
	verdict_on(&fixture, again, "changes");
	clawt_task_manager_start(tasks, clawt_task_get_id(again));
	clawt_task_manager_complete(tasks, clawt_task_get_id(again),
	                            "second draft");
	g_assert_cmpint(clawt_task_get_state(again), ==, CLAWT_TASK_REVIEW);

	/* The condition is in the row, so a restart keeps it. */
	queued = waiting_for(&fixture, "chief");
	g_assert_cmpuint(queued->len, >=, 3);

	chief = link_agent(daemon_agent(&fixture, "chief"));
	clawt_mailbox_router_drain(clawt_daemon_get_router(fixture.daemon),
	                           "chief");
	delivered = read_socket(chief);
	g_assert_null(strstr(delivered, "count the boxes) is finished by beta "
	                                "and waiting"));
	g_assert_null(strstr(delivered, "first draft"));
	g_assert_nonnull(strstr(delivered, "second draft"));

	/* The operator accepted it in the chief's place, which it is told. */
	g_assert_nonnull(strstr(delivered, "The operator accepted it, so there "
	                                   "is nothing left to review."));

	/*
	 * The first request is out of the queue.  The first draft's was
	 * passed over when the others were joined, and is still a notice, so
	 * it is dropped when the digest window it waits for is over.
	 */
	dead = clawt_mailbox_dead_letters(mailbox);
	g_assert_cmpuint(dead->len, ==, 1);
	left = waiting_for(&fixture, "chief");
	g_assert_cmpuint(left->len, ==, 1);
	g_assert_cmpstr(clawt_mailbox_item_get_task_id(
		g_ptr_array_index(left, 0)), ==, clawt_task_get_id(again));
	g_assert_cmpuint(clawt_mailbox_item_get_review_of(
		g_ptr_array_index(left, 0)), ==, 1);

	daemon_teardown(&fixture);
}

/*
 * VENTURE #224: a delegation is filed under the calling turn's task only
 * when the turn has one, or when asked.  The chief runs a task turn in
 * room-a and a plain conversation in room-b at once:
 *
 *  - the agent-wide fold no longer says "task T" when a live turn has no
 *    task, so a call naming no room files nothing under T;
 *  - from room-a the implicit parent is T, and parent: "this" says so;
 *  - from room-b, parent: "this" is refused, there being no task there;
 *  - parent naming a task the chief has nothing to do with is refused.
 */
static ClawtTask *
delegated_from(Daemon *fixture, const gchar *room, const gchar *arguments,
               gboolean *is_error)
{
	ClawtMcpTools *tools = clawt_daemon_get_mcp_tools(fixture->daemon);
	g_autoptr(JsonNode) response = call_tool_in(tools, "chief", room,
		"clawtilla_delegate", arguments);
	const gchar *text = response_text(response, is_error);
	g_autoptr(GPtrArray) all = NULL;
	guint i;

	if (*is_error)
		return NULL;
	/* The task this call made: the one whose id the reply names. */
	all = clawt_task_manager_list(clawt_daemon_get_tasks(fixture->daemon),
	                              NULL, TRUE);
	for (i = 0; i < all->len; i++) {
		ClawtTask *task = g_ptr_array_index(all, i);

		if (strstr(text, clawt_task_get_id(task)) != NULL &&
		    g_strcmp0(clawt_task_get_origin(task), "chief") == 0)
			return task;
	}
	g_error("no task named in: %s", text);
	return NULL;
}

static void
test_daemon_delegation_parent_follows_the_turn(void)
{
	Daemon fixture = { 0 };
	ClawtAgent *chief;
	ClawtTaskManager *tasks;
	ClawtTask *job;
	ClawtTask *unrelated;
	ClawtTask *made;
	gboolean is_error = TRUE;

	daemon_setup(&fixture);
	chief = daemon_agent(&fixture, "chief");
	tasks = clawt_daemon_get_tasks(fixture.daemon);
	job = clawt_task_manager_create(tasks, "user", "chief", "the big job",
	                                NULL, NULL);
	g_assert_true(clawt_task_manager_start(tasks, clawt_task_get_id(job)));
	unrelated = clawt_task_manager_create(tasks, "gamma", "beta", "theirs",
	                                      NULL, NULL);

	clawt_agent_deliver_turn(chief, "room-a", 0, TRUE, "user",
	                         clawt_task_get_id(job));
	clawt_agent_deliver_turn(chief, "room-b", 0, TRUE, "user", NULL);
	clawt_agent_note_typing(chief, "room-a", TRUE);
	clawt_agent_note_typing(chief, "room-b", TRUE);

	/* Two live turns, one with no task: the fold names none. */
	g_assert_null(clawt_agent_get_turn_task_id(chief));
	made = delegated_from(&fixture, NULL,
		"{\"agent_id\":\"beta\",\"task\":\"unrelated chores\"}", &is_error);
	g_assert_false(is_error);
	g_assert_null(clawt_task_get_parent_id(made));

	/* From the task's own turn: under it, implicitly or asked. */
	made = delegated_from(&fixture, "room-a",
		"{\"agent_id\":\"beta\",\"task\":\"part one\"}", &is_error);
	g_assert_false(is_error);
	g_assert_cmpstr(clawt_task_get_parent_id(made), ==,
	                clawt_task_get_id(job));
	made = delegated_from(&fixture, "room-a",
		"{\"agent_id\":\"beta\",\"task\":\"part two\",\"parent\":\"this\"}",
		&is_error);
	g_assert_false(is_error);
	g_assert_cmpstr(clawt_task_get_parent_id(made), ==,
	                clawt_task_get_id(job));
	made = delegated_from(&fixture, "room-a",
		"{\"agent_id\":\"beta\",\"task\":\"side work\",\"parent\":\"none\"}",
		&is_error);
	g_assert_false(is_error);
	g_assert_null(clawt_task_get_parent_id(made));

	/* From the plain conversation, "this" has nothing to name. */
	is_error = FALSE;
	made = delegated_from(&fixture, "room-b",
		"{\"agent_id\":\"beta\",\"task\":\"part three\",\"parent\":\"this\"}",
		&is_error);
	g_assert_true(is_error);

	/* And somebody else's task is not a parent the chief may name. */
	{
		g_autofree gchar *arguments = g_strdup_printf(
			"{\"agent_id\":\"beta\",\"task\":\"x\",\"parent\":\"%s\"}",
			clawt_task_get_id(unrelated));

		is_error = FALSE;
		made = delegated_from(&fixture, "room-b", arguments, &is_error);
		g_assert_true(is_error);
	}

	daemon_teardown(&fixture);
}

/*
 * VENTURE #459: a delegation from a turn that carries no task has no
 * parent, whatever else the agent has queued or ran last.
 *
 * The chief delegated P to beta.  A notice tagged with P (a stuck or
 * settle notice) waits for the chief in room-a.  The chief then talks in
 * a Matrix room, whose turn libreclaw never reports here (its typing
 * indicator goes to Matrix), and delegates unrelated work with no
 * parent.  The fold behind clawt_agent_get_turn_task_id_in() found no
 * turn for the Matrix room and answered from the head of the queue --
 * P -- and, once a turn tagged P had run in room-a, from that last turn.
 * Neither is the caller's conversation, and P is not the chief's to
 * work on: it only delegated it.
 */
static void
test_daemon_delegation_parent_is_never_borrowed(void)
{
	static const gchar *const matrix = "!talk:example.org";
	Daemon fixture = { 0 };
	ClawtAgent *chief;
	ClawtTaskManager *tasks;
	ClawtTask *theirs;
	ClawtTask *mine;
	ClawtTask *made;
	gboolean is_error = TRUE;
	const gchar *p;

	daemon_setup(&fixture);
	chief = daemon_agent(&fixture, "chief");
	tasks = clawt_daemon_get_tasks(fixture.daemon);
	theirs = clawt_task_manager_create(tasks, "chief", "beta", "their job",
	                                   NULL, NULL);
	g_assert_true(clawt_task_manager_start(tasks, clawt_task_get_id(theirs)));
	p = clawt_task_get_id(theirs);

	/* A notice about P, queued for room-a and not yet started. */
	clawt_agent_deliver_turn(chief, "room-a", 0, FALSE, CLAWT_SYSTEM_SENDER,
	                         p);

	/* From the Matrix conversation, named and not: no parent. */
	made = delegated_from(&fixture, matrix,
		"{\"agent_id\":\"beta\",\"task\":\"unrelated chores\"}", &is_error);
	g_assert_false(is_error);
	g_assert_null(clawt_task_get_parent_id(made));
	made = delegated_from(&fixture, NULL,
		"{\"agent_id\":\"beta\",\"task\":\"more chores\"}", &is_error);
	g_assert_false(is_error);
	g_assert_null(clawt_task_get_parent_id(made));

	/* And "this" has nothing to name there. */
	is_error = FALSE;
	made = delegated_from(&fixture, matrix,
		"{\"agent_id\":\"beta\",\"task\":\"x\",\"parent\":\"this\"}",
		&is_error);
	g_assert_true(is_error);

	/* A running taskless turn in room-b, the queued notice still there. */
	clawt_agent_deliver_turn(chief, "room-b", 0, TRUE, "user", NULL);
	clawt_agent_note_typing(chief, "room-b", TRUE);
	made = delegated_from(&fixture, "room-b",
		"{\"agent_id\":\"beta\",\"task\":\"chat work\"}", &is_error);
	g_assert_false(is_error);
	g_assert_null(clawt_task_get_parent_id(made));
	made = delegated_from(&fixture, NULL,
		"{\"agent_id\":\"beta\",\"task\":\"chat work 2\"}", &is_error);
	g_assert_false(is_error);
	g_assert_null(clawt_task_get_parent_id(made));
	clawt_agent_note_typing(chief, "room-b", FALSE);

	/*
	 * The notice's turn runs in room-a: the chief is reading about P,
	 * not doing it.  Left out, no parent, even from room-a itself; asked
	 * for with "this" or by id, P, since the chief delegated it.
	 */
	clawt_agent_note_typing(chief, "room-a", TRUE);
	made = delegated_from(&fixture, "room-a",
		"{\"agent_id\":\"gamma\",\"task\":\"a side job\"}", &is_error);
	g_assert_false(is_error);
	g_assert_null(clawt_task_get_parent_id(made));
	made = delegated_from(&fixture, "room-a",
		"{\"agent_id\":\"gamma\",\"task\":\"a part of P\","
		"\"parent\":\"this\"}", &is_error);
	g_assert_false(is_error);
	g_assert_cmpstr(clawt_task_get_parent_id(made), ==, p);

	/* Ended, it is the last turn that ran: still not the Matrix room's. */
	clawt_agent_note_typing(chief, "room-a", FALSE);
	made = delegated_from(&fixture, matrix,
		"{\"agent_id\":\"beta\",\"task\":\"later chores\"}", &is_error);
	g_assert_false(is_error);
	g_assert_null(clawt_task_get_parent_id(made));

	/*
	 * #24 still holds: a turn running a task the chief was given files
	 * under it by default, from its room and from a call naming none.
	 */
	mine = clawt_task_manager_create(tasks, "user", "chief", "my job",
	                                 NULL, NULL);
	g_assert_true(clawt_task_manager_start(tasks, clawt_task_get_id(mine)));
	clawt_agent_deliver_turn(chief, "room-c", 0, TRUE, "user",
	                         clawt_task_get_id(mine));
	clawt_agent_note_typing(chief, "room-c", TRUE);
	made = delegated_from(&fixture, "room-c",
		"{\"agent_id\":\"beta\",\"task\":\"part one\"}", &is_error);
	g_assert_false(is_error);
	g_assert_cmpstr(clawt_task_get_parent_id(made), ==,
	                clawt_task_get_id(mine));
	made = delegated_from(&fixture, NULL,
		"{\"agent_id\":\"beta\",\"task\":\"part two\"}", &is_error);
	g_assert_false(is_error);
	g_assert_cmpstr(clawt_task_get_parent_id(made), ==,
	                clawt_task_get_id(mine));
	clawt_agent_note_typing(chief, "room-c", FALSE);

	daemon_teardown(&fixture);
}

/*
 * A consultation's answer is marked in the room for the clients, and
 * the asker's own delivery of it is not a consultation.
 */
static void
test_daemon_consult_answer_is_marked(void)
{
	Daemon fixture = { 0 };
	ClawtMcpTools *tools;
	ClawtLinkServer *server;
	g_autoptr(ClawtMailboxItem) taken = NULL;
	g_autoptr(GPtrArray) waiting = NULL;
	g_autoptr(GPtrArray) history = NULL;
	g_autofree gchar *room = clawt_room_manager_direct_id("beta", "chief");
	gboolean is_error = TRUE;
	guint i;
	gboolean asked = FALSE;
	gboolean answered = FALSE;

	daemon_setup(&fixture);
	tools = clawt_daemon_get_mcp_tools(fixture.daemon);
	server = clawt_daemon_get_link_server(fixture.daemon);

	{
		g_autoptr(JsonNode) response = call_tool_in(tools, "chief", NULL,
			"clawtilla_ask_agent",
			"{\"agent_id\":\"beta\",\"message\":\"is the plan sound?\","
			"\"consult\":true}");

		response_text(response, &is_error);
		g_assert_false(is_error);
	}

	taken = beta_takes_its_work(&fixture);
	g_assert_true(clawt_mailbox_item_get_consult(taken));
	g_assert_cmpstr(clawt_mailbox_item_get_room(taken), ==, room);

	g_signal_emit_by_name(server, "typing", "beta", room, FALSE);
	g_signal_emit_by_name(server, "message", "beta", room,
		"It is sound, apart from the migration order.", NULL);

	history = clawt_room_get_history(clawt_room_manager_get(
		clawt_daemon_get_rooms(fixture.daemon), room), 0);
	for (i = 0; i < history->len; i++) {
		ClawtMessage *message = g_ptr_array_index(history, i);

		if (clawt_message_get_consult(message) == CLAWT_CONSULT_ASKED)
			asked = TRUE;
		if (clawt_message_get_consult(message) == CLAWT_CONSULT_ANSWERED)
			answered = TRUE;
	}
	g_assert_true(asked);
	g_assert_true(answered);

	waiting = waiting_for(&fixture, "chief");
	g_assert_cmpuint(waiting->len, ==, 1);
	g_assert_false(clawt_mailbox_item_get_consult(
		g_ptr_array_index(waiting, 0)));

	daemon_teardown(&fixture);
}

static ClawtDecision *
only_open_decision(Daemon *fixture)
{
	g_autoptr(GPtrArray) open = clawt_decision_store_list(
		clawt_daemon_get_decisions(fixture->daemon), TRUE);

	g_assert_cmpuint(open->len, ==, 1);
	return clawt_decision_copy(g_ptr_array_index(open, 0));
}

static gboolean
mail_mentions(Daemon *fixture, const gchar *agent_id, const gchar *needle)
{
	g_autoptr(GPtrArray) waiting = waiting_for(fixture, agent_id);
	guint i;

	for (i = 0; i < waiting->len; i++)
		if (strstr(clawt_mailbox_item_get_body(
				g_ptr_array_index(waiting, i)), needle) != NULL)
			return TRUE;
	return FALSE;
}

/*
 * reversible_hours as a model writes it: 24.0 and 1.5 are hours, and
 * something that is not a number is refused rather than left out -- a
 * decision without a deadline never takes its default.
 */
static void
test_daemon_decision_hours_are_numbers(void)
{
	static const struct {
		const gchar *hours;
		gint64       seconds;   /* or 0: refused */
	} rows[] = {
		{ "2",         2 * 3600 },
		{ "24.0",      24 * 3600 },
		{ "1.5",       5400 },
		{ "\"a day\"", 0 }
	};
	guint i;

	for (i = 0; i < G_N_ELEMENTS(rows); i++) {
		Daemon fixture = { 0 };
		g_autoptr(ClawtMailboxItem) taken = NULL;
		g_autoptr(ClawtDecision) decision = NULL;
		g_autoptr(JsonNode) response = NULL;
		g_autofree gchar *arguments = g_strdup_printf(
			"{\"question\":\"Which?\",\"options\":\"a\\nb\","
			"\"default\":\"a\",\"reversible_hours\":%s}",
			rows[i].hours);
		gint64 now = g_get_real_time() / G_USEC_PER_SEC;
		gboolean is_error = FALSE;

		daemon_setup(&fixture);
		(void)delegate(&fixture,
			"{\"agent_id\":\"beta\",\"task\":\"pick\"}");
		taken = beta_takes_its_work(&fixture);
		response = call_tool_in(clawt_daemon_get_mcp_tools(fixture.daemon),
			"beta", NULL, "clawtilla_ask_decision", arguments);
		(void)response_text(response, &is_error);

		if (rows[i].seconds == 0) {
			g_assert_true(is_error);
		} else {
			g_assert_false(is_error);
			decision = only_open_decision(&fixture);
			g_assert_false(clawt_decision_default_has_taken_effect(
				decision, now + rows[i].seconds - 60));
			g_assert_true(clawt_decision_default_has_taken_effect(
				decision, now + rows[i].seconds + 60));
		}

		daemon_teardown(&fixture);
	}
}

/*
 * A decision raised in a delegated turn: put to the delegator first in
 * the room it delegated from, shown to the operator with who it went
 * to, answerable by the delegator alone among agents, and the answer
 * reaches the asker attributed to the delegator.  Unanswered, the
 * default stands exactly as for any decision.
 */
static void
test_daemon_decision_routes_to_the_delegator(void)
{
	Daemon fixture = { 0 };
	ClawtMcpTools *tools;
	ClawtTask *task;
	g_autoptr(ClawtMailboxItem) taken = NULL;
	g_autoptr(ClawtDecision) decision = NULL;
	g_autoptr(ClawtDecision) settled = NULL;
	g_autofree gchar *arguments = NULL;
	gboolean is_error = TRUE;
	const gchar *text;

	daemon_setup(&fixture);
	tools = clawt_daemon_get_mcp_tools(fixture.daemon);

	/* Only a delegator is offered the answering tool. */
	{
		g_autoptr(GHashTable) chief_has = listed_names(tools, "chief", NULL);
		g_autoptr(GHashTable) beta_has = listed_names(tools, "beta", NULL);

		g_assert_true(g_hash_table_contains(chief_has,
			"clawtilla_decision_answer"));
		g_assert_false(g_hash_table_contains(beta_has,
			"clawtilla_decision_answer"));
	}

	task = delegate(&fixture,
		"{\"agent_id\":\"beta\",\"task\":\"pick a base image\"}");
	taken = beta_takes_its_work(&fixture);

	{
		g_autoptr(JsonNode) response = call_tool_in(tools, "beta", NULL,
			"clawtilla_ask_decision",
			"{\"question\":\"Fedora or Debian?\",\"options\":\"Fedora\\nDebian\","
			"\"default\":\"Fedora\",\"reversible_hours\":1}");

		text = response_text(response, &is_error);
		g_assert_false(is_error);
		g_assert_nonnull(strstr(text, "put to chief"));
	}

	decision = only_open_decision(&fixture);
	g_assert_cmpstr(clawt_decision_get_routed_to(decision), ==, "chief");
	g_assert_cmpstr(clawt_decision_get_task(decision), ==,
		clawt_task_get_id(task));
	g_assert_true(mail_mentions(&fixture, "chief",
		clawt_decision_get_id(decision)));
	g_assert_true(mail_mentions(&fixture, "chief",
		"clawtilla_decision_answer"));

	/* Nobody answers: the default stands once its time is up. */
	g_assert_true(clawt_decision_default_has_taken_effect(decision,
		g_get_real_time() / G_USEC_PER_SEC + 7200));

	/* The operator sees it, and who it went to. */
	{
		g_autoptr(JsonNode) reply = frame(&fixture, "decision.list", NULL);
		JsonArray *items = json_object_get_array_member(
			clawt_ipc_frame_get_payload(reply), "decisions");
		JsonObject *first = json_array_get_object_element(items, 0);
		g_autofree gchar *label = clawt_decision_routed_label(
			json_object_get_string_member(first, "routed_to"), NULL, TRUE);

		g_assert_cmpstr(json_object_get_string_member(first, "routed_to"),
			==, "chief");
		g_assert_nonnull(strstr(label, "chief"));

		/* The inline card reads the same line off the same object. */
		{
			g_autoptr(ClawtDecision) inline_card =
				clawt_decision_new_from_object(first);
			g_autofree gchar *line = clawt_decision_routed_text(inline_card);

			g_assert_cmpstr(line, ==, label);
		}
	}

	/* Another agent may not answer it. */
	arguments = g_strdup_printf(
		"{\"decision_id\":\"%s\",\"answer\":\"Debian\"}",
		clawt_decision_get_id(decision));
	{
		g_autoptr(JsonNode) response = NULL;

		/* gamma leads a team, so it is offered the tool... */
		response = call_tool_in(tools, "gamma", NULL,
			"clawtilla_decision_answer", arguments);
		text = response_text(response, &is_error);
		/* ...and refused this one, which is not its to answer. */
		g_assert_true(is_error);
		g_assert_nonnull(strstr(text, "not a decision put to you"));
	}

	/* The delegator answers; the asker is told, by name. */
	{
		g_autoptr(JsonNode) response = call_tool_in(tools, "chief", NULL,
			"clawtilla_decision_answer", arguments);

		text = response_text(response, &is_error);
		g_assert_false(is_error);
	}

	settled = clawt_decision_store_get(
		clawt_daemon_get_decisions(fixture.daemon),
		clawt_decision_get_id(decision));
	g_assert_cmpint(clawt_decision_get_state(settled), ==,
		CLAWT_DECISION_ANSWERED);
	g_assert_cmpstr(clawt_decision_get_answered_by(settled), ==, "chief");
	g_assert_cmpstr(clawt_decision_get_answer(settled), ==, "Debian");
	g_assert_true(mail_mentions(&fixture, "beta", "answered by 'chief'"));

	daemon_teardown(&fixture);
}

/*
 * The task names a room its delegator is not in (VENTURE #87): the
 * decision is put to the delegator in the room the two share.
 */
static void
test_daemon_decision_notice_membership(void)
{
	Daemon fixture = { 0 };
	ClawtTask *task;
	ClawtRoom *strangers;
	g_autoptr(ClawtMailboxItem) taken = NULL;
	g_autoptr(ClawtDecision) decision = NULL;
	g_autoptr(GPtrArray) waiting = NULL;
	g_autofree gchar *shared = clawt_room_manager_direct_id("chief", "beta");
	gboolean is_error = TRUE;
	gboolean told = FALSE;
	guint i;

	daemon_setup(&fixture);
	task = delegate(&fixture,
		"{\"agent_id\":\"beta\",\"task\":\"pick a base image\"}");
	taken = beta_takes_its_work(&fixture);

	strangers = clawt_room_manager_get_direct(
		clawt_daemon_get_rooms(fixture.daemon), "gamma", "user");
	clawt_task_set_room(task, clawt_room_get_id(strangers));

	{
		g_autoptr(JsonNode) response = call_tool_in(
			clawt_daemon_get_mcp_tools(fixture.daemon), "beta", NULL,
			"clawtilla_ask_decision",
			"{\"question\":\"Fedora or Debian?\",\"default\":\"Fedora\"}");

		response_text(response, &is_error);
		g_assert_false(is_error);
	}

	g_assert_cmpuint(clawt_room_get_message_count(strangers), ==, 0);

	decision = only_open_decision(&fixture);
	waiting = waiting_for(&fixture, "chief");
	for (i = 0; i < waiting->len; i++) {
		ClawtMailboxItem *item = g_ptr_array_index(waiting, i);

		if (strstr(clawt_mailbox_item_get_body(item),
		           clawt_decision_get_id(decision)) != NULL) {
			g_assert_cmpstr(clawt_mailbox_item_get_room(item), ==, shared);
			told = TRUE;
		}
	}
	g_assert_true(told);

	daemon_teardown(&fixture);
}

/*
 * The delegator's answer goes to the task's own room only while the
 * asker is still in it (VENTURE #87).
 */
static void
test_daemon_decision_answer_membership(void)
{
	Daemon fixture = { 0 };
	ClawtMcpTools *tools;
	ClawtTask *task;
	ClawtRoom *thread;
	g_autoptr(ClawtMailboxItem) taken = NULL;
	g_autoptr(ClawtDecision) decision = NULL;
	g_autofree gchar *arguments = NULL;
	gboolean is_error = TRUE;
	guint before;

	daemon_setup(&fixture);
	tools = clawt_daemon_get_mcp_tools(fixture.daemon);
	task = delegate(&fixture,
		"{\"agent_id\":\"beta\",\"task\":\"pick one\","
		"\"thread\":\"new\"}");
	taken = beta_takes_its_work(&fixture);

	{
		g_autoptr(JsonNode) response = call_tool_in(tools, "beta", NULL,
			"clawtilla_ask_decision",
			"{\"question\":\"A or B?\",\"default\":\"A\"}");

		response_text(response, &is_error);
		g_assert_false(is_error);
	}
	decision = only_open_decision(&fixture);

	thread = clawt_room_manager_get(clawt_daemon_get_rooms(fixture.daemon),
		clawt_task_get_thread_room(task));
	g_assert_nonnull(thread);
	g_assert_true(clawt_room_remove_member(thread, "beta"));
	before = clawt_room_get_message_count(thread);

	arguments = g_strdup_printf(
		"{\"decision_id\":\"%s\",\"answer\":\"B\"}",
		clawt_decision_get_id(decision));
	{
		g_autoptr(JsonNode) response = call_tool_in(tools, "chief", NULL,
			"clawtilla_decision_answer", arguments);

		response_text(response, &is_error);
		g_assert_false(is_error);
	}

	g_assert_cmpuint(clawt_room_get_message_count(thread), ==, before);
	g_assert_true(mail_mentions(&fixture, "beta", "answered by 'chief'"));

	daemon_teardown(&fixture);
}

/*
 * The operator answering first wins, and the delegator is refused with
 * the reason; a decision raised outside delegated work goes to the
 * operator alone.
 */
static void
test_daemon_decision_operator_first_and_unrouted(void)
{
	Daemon fixture = { 0 };
	ClawtMcpTools *tools;
	g_autoptr(ClawtMailboxItem) taken = NULL;
	g_autoptr(ClawtDecision) decision = NULL;
	g_autofree gchar *arguments = NULL;
	gboolean is_error = FALSE;
	const gchar *text;

	daemon_setup(&fixture);
	tools = clawt_daemon_get_mcp_tools(fixture.daemon);

	/* Outside any delegated turn: the operator's alone. */
	{
		g_autoptr(JsonNode) response = call_tool_in(tools, "gamma", NULL,
			"clawtilla_ask_decision",
			"{\"question\":\"Rename it?\",\"default\":\"leave it\"}");
		g_autoptr(ClawtDecision) unrouted = NULL;

		response_text(response, &is_error);
		g_assert_false(is_error);
		unrouted = only_open_decision(&fixture);
		g_assert_null(clawt_decision_get_routed_to(unrouted));
		g_assert_null(clawt_decision_routed_label(NULL, NULL, TRUE));
		clawt_decision_store_dismiss(clawt_daemon_get_decisions(
			fixture.daemon), clawt_decision_get_id(unrouted), NULL);
	}

	delegate(&fixture, "{\"agent_id\":\"beta\",\"task\":\"ship it\"}");
	taken = beta_takes_its_work(&fixture);
	{
		g_autoptr(JsonNode) response = call_tool_in(tools, "beta", NULL,
			"clawtilla_ask_decision",
			"{\"question\":\"Today or Monday?\",\"default\":\"Monday\"}");

		response_text(response, &is_error);
		g_assert_false(is_error);
	}
	decision = only_open_decision(&fixture);
	g_assert_cmpstr(clawt_decision_get_routed_to(decision), ==, "chief");

	{
		g_autoptr(JsonNode) reply = NULL;

		reply = frame(&fixture, "decision.answer", clawt_ipc_payload_new(
			"decision", clawt_decision_get_id(decision),
			"answer", "Today", NULL));
		g_assert_false(clawt_ipc_frame_is_error(reply));
	}

	arguments = g_strdup_printf(
		"{\"decision_id\":\"%s\",\"answer\":\"Monday\"}",
		clawt_decision_get_id(decision));
	{
		g_autoptr(JsonNode) response = call_tool_in(tools, "chief", NULL,
			"clawtilla_decision_answer", arguments);

		text = response_text(response, &is_error);
		g_assert_true(is_error);
		g_assert_nonnull(strstr(text, "Already settled"));
	}

	daemon_teardown(&fixture);
}

int
main(int argc, char **argv)
{
	clawt_test_init(&argc, &argv);

	g_test_add_func("/delegation-modes/consult-role-and-label",
		test_consult_role_and_label);
	g_test_add_func("/delegation-modes/consult-survives-and-migrates",
		test_consult_survives_a_restart_and_migrates);
	g_test_add_func("/delegation-modes/consult-withholds-acting-tools",
		test_consult_withholds_exactly_the_acting_tools);
	g_test_add_func("/delegation-modes/consult-before-turn-and-merged",
		test_consult_before_the_turn_and_when_merged);
	g_test_add_func("/delegation-modes/the-arguments", test_the_arguments);
	g_test_add_func("/delegation-modes/thread-new-room",
		test_thread_new_makes_and_reports_a_room);
	g_test_add_func("/delegation-modes/results-wait-for-busy-room",
		test_results_wait_for_the_busy_room);
	g_test_add_func("/delegation-modes/held-results-one-turn-record",
		test_held_results_open_one_turn_record);
	g_test_add_func("/delegation-modes/consultation-never-outward",
		test_consultation_is_never_outward);
	g_test_add_func("/delegation-modes/consultation-inside-a-round",
		test_consultation_inside_a_round);
	g_test_add_func("/delegation-modes/held-results-keep-their-round",
		test_held_results_keep_their_round);
	g_test_add_func("/delegation-modes/guard-idle-continuations",
		test_idle_continuations_stall);
	g_test_add_func("/delegation-modes/guard-same-error",
		test_same_error_three_times_stalls);
	g_test_add_func("/delegation-modes/guard-children",
		test_waiting_on_children_is_not_a_strike);
	g_test_add_func("/delegation-modes/turn-evidence", test_turn_evidence);
	g_test_add_func("/delegation-modes/daemon-thread-and-consult",
		test_daemon_thread_and_consult_delegation);
	g_test_add_func("/delegation-modes/daemon/a-note-reaches-the-task",
	                test_daemon_a_note_reaches_the_task);
	g_test_add_func("/delegation-modes/daemon/a-note-reaches-the-live-turn",
	                test_daemon_a_note_reaches_the_live_turn);
	g_test_add_func("/delegation-modes/daemon/a-note-with-no-session-is-refused",
	                test_daemon_a_note_with_no_task_session_is_refused);
	g_test_add_func("/delegation-modes/daemon/an-unnamed-note-says-where-it-goes",
	                test_daemon_an_unnamed_note_says_where_it_goes);
	g_test_add_func("/delegation-modes/daemon/a-review-is-asked-at-once",
	                test_daemon_a_review_is_asked_at_once);
	g_test_add_func("/delegation-modes/daemon/a-given-review-is-not-asked-for",
	                test_daemon_a_given_review_is_not_asked_for);
	g_test_add_func("/delegation-modes/daemon/another-turn-keeps-the-task",
	                test_daemon_another_turn_ending_keeps_the_task);
	g_test_add_func("/delegation-modes/daemon/only-the-tasks-room-settles-it",
	                test_daemon_only_the_tasks_room_settles_it);
	g_test_add_func("/delegation-modes/daemon/a-one-way-notice-keeps-the-task-open",
	                test_daemon_a_one_way_notice_keeps_the_task_open);
	g_test_add_func("/delegation-modes/daemon/the-answer-to-a-message-goes-to-review",
	                test_daemon_the_answer_to_a_message_goes_to_review);
	g_test_add_func("/delegation-modes/daemon/progress-after-a-one-way-notice",
	                test_daemon_progress_after_a_one_way_notice_keeps_the_task_open);
	g_test_add_func("/delegation-modes/daemon/a-first-turn-without-progress-goes-to-review",
	                test_daemon_a_first_turn_without_progress_goes_to_review);
	g_test_add_func("/delegation-modes/daemon/task-complete-in-a-one-way-turn",
	                test_daemon_task_complete_in_a_one_way_turn_finishes_it);
	g_test_add_func("/delegation-modes/daemon/other-work-steered-in-settles-it",
	                test_daemon_other_work_steered_into_a_one_way_turn_settles_it);
	g_test_add_func("/delegation-modes/daemon/another-one-way-steered-in",
	                test_daemon_another_one_way_steered_in_keeps_the_task_open);
	g_test_add_func("/delegation-modes/daemon/a-steer-about-another-task",
	                test_daemon_a_steer_about_another_task_does_not_settle_it);
	g_test_add_func("/delegation-modes/daemon/a-merged-answer-settles-it",
	                test_daemon_a_merged_answer_settles_the_task);
	g_test_add_func("/delegation-modes/daemon/a-merged-one-way-keeps-it-open",
	                test_daemon_a_merged_one_way_keeps_the_task_open);
	g_test_add_func("/delegation-modes/daemon/the-one-way-preamble-names-the-task",
	                test_daemon_the_one_way_preamble_names_the_task);
	g_test_add_func("/delegation-modes/daemon/progress-in-a-one-way-turn-spends-the-hold",
	                test_daemon_progress_in_a_one_way_turn_spends_the_hold);
	g_test_add_func("/delegation-modes/daemon/one-way-turns-are-not-continuations",
	                test_daemon_one_way_turns_are_not_continuations);
	g_test_add_func("/delegation-modes/daemon/the-last-turn-settles-it",
	                test_daemon_the_last_turn_of_a_task_settles_it);
	g_test_add_func("/delegation-modes/daemon/resumed-in-the-tasks-room",
	                test_daemon_a_resumed_task_is_told_in_its_room);
	g_test_add_func("/delegation-modes/daemon/an-answer-wakes-the-assignee-once",
	                test_daemon_an_answer_wakes_the_assignee_once);
	g_test_add_func("/delegation-modes/daemon/an-answer-by-tool-is-the-answer",
	                test_daemon_an_answer_by_tool_is_the_answer);
	g_test_add_func("/delegation-modes/daemon/nameless-failures-are-not-the-same",
	                test_daemon_nameless_failures_are_not_the_same_error);
	g_test_add_func("/delegation-modes/daemon/the-same-failure-stalls",
	                test_daemon_the_same_failure_three_times_stalls);
	g_test_add_func("/delegation-modes/daemon/nameless-failures-then-work",
	                test_daemon_nameless_failures_followed_by_work);
	g_test_add_func("/delegation-modes/daemon/one-tool-failing-without-detail",
	                test_daemon_failures_of_one_tool_without_detail);
	g_test_add_func("/delegation-modes/daemon/answer-in-the-tasks-room-ends-the-wait",
	                test_daemon_an_answer_in_the_tasks_room_ends_the_wait);
	g_test_add_func("/delegation-modes/daemon/parent-follows-the-turn",
	                test_daemon_delegation_parent_follows_the_turn);
	g_test_add_func("/delegation-modes/daemon/parent-is-never-borrowed",
	                test_daemon_delegation_parent_is_never_borrowed);
	g_test_add_func("/delegation-modes/daemon-consult-answer-marked",
		test_daemon_consult_answer_is_marked);
	g_test_add_func("/delegation-modes/daemon-decision-hours-are-numbers",
	                test_daemon_decision_hours_are_numbers);
	g_test_add_func("/delegation-modes/daemon-decision-routed",
		test_daemon_decision_routes_to_the_delegator);
	g_test_add_func("/delegation-modes/daemon-decision-notice-membership",
		test_daemon_decision_notice_membership);
	g_test_add_func("/delegation-modes/daemon-decision-answer-membership",
		test_daemon_decision_answer_membership);
	g_test_add_func("/delegation-modes/daemon-decision-operator-first",
		test_daemon_decision_operator_first_and_unrouted);

	return g_test_run();
}
