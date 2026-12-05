/*
 * test-best-of.c - Best-of-N: one brief, N checkouts, one settle (#151)
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * R1 N branches from one pinned commit.  R2 the reviewer is never a
 * candidate, including the shared-scalar trap (two agents, three
 * attempts).  R3 one settle notice on a linked delegator whose turn is
 * running.  R4 a hard-stop project names the N x budget product.
 * R5 cancel cascades one way.  R6 a restart keeps running, ranking and
 * awaiting-pick, and a deadline that already passed is applied on the
 * way back up.
 */

#include <clawtilla.h>

#include <gio/gio.h>
#include <glib/gstdio.h>

#include <string.h>
#include <sys/socket.h>

#include "clawt-test-util.h"

typedef struct {
	gchar        *dir;
	gchar        *config_path;
	ClawtDaemon  *daemon;
	GMainContext *context;
} Daemon;

static void
git_ok(const gchar *cwd, gchar **argv)
{
	g_autoptr(GError) error = NULL;
	gint status = 1;

	g_assert_true(g_spawn_sync(cwd, argv, NULL, G_SPAWN_SEARCH_PATH,
	                           NULL, NULL, NULL, NULL, &status, &error));
	g_assert_no_error(error);
	g_assert_cmpint(status, ==, 0);
}

static gchar *
git_out(const gchar *cwd, gchar **argv)
{
	g_autoptr(GError) error = NULL;
	g_autofree gchar *out = NULL;
	gint status = 1;

	g_assert_true(g_spawn_sync(cwd, argv, NULL, G_SPAWN_SEARCH_PATH,
	                           NULL, NULL, &out, NULL, &status, &error));
	g_assert_no_error(error);
	g_assert_cmpint(status, ==, 0);
	g_strstrip(out);

	return g_steal_pointer(&out);
}

static void
seed_repo(const gchar *repo)
{
	gchar *init[] = { "git", "init", "-b", "master", NULL };
	gchar *add[] = { "git", "add", "README", NULL };
	gchar *commit[] = {
		"git", "-c", "user.name=leopard",
		"-c", "user.email=leopard@clawtilla.local",
		"commit", "-m", "seed", NULL
	};
	g_autofree gchar *readme = NULL;

	g_assert_cmpint(g_mkdir_with_parents(repo, 0700), ==, 0);
	readme = g_build_filename(repo, "README", NULL);
	g_assert_true(g_file_set_contents(readme, "seed\n", -1, NULL));
	git_ok(repo, init);
	git_ok(repo, add);
	git_ok(repo, commit);
}

static void
daemon_setup(Daemon *fixture)
{
	g_autofree gchar *yaml = NULL;
	g_autoptr(GError) error = NULL;

	/* The prefix must not contain "best-of": checkout guidance quotes
	 * the absolute repo path, and R1 asserts the attempt is not told
	 * that word. */
	fixture->dir = g_dir_make_tmp("clawt-bon-XXXXXX", NULL);
	fixture->config_path = g_build_filename(fixture->dir, "config.yaml",
	                                        NULL);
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
		"defaults:\n  workspace_root: \"%s/agents\"\n"
		"orchestration:\n  task_budget_usd: 5\n"
		"projects:\n"
		"  - id: tight\n"
		"    monthly_budget_usd: 1\n"
		"    budget_hard_stop: true\n",
		fixture->dir, fixture->dir, fixture->dir, fixture->dir,
		fixture->dir);
	g_file_set_contents(fixture->config_path, yaml, -1, &error);
	g_assert_no_error(error);

	fixture->context = g_main_context_new();
	fixture->daemon = clawt_daemon_new(fixture->config_path,
	                                   fixture->context);
	{
		g_autoptr(GError) start_error = NULL;

		clawt_daemon_start(fixture->daemon, &start_error);
		g_assert_no_error(start_error);
	}
}

static void
daemon_stop(Daemon *fixture)
{
	clawt_daemon_stop(fixture->daemon);
	g_clear_object(&fixture->daemon);

	while (g_main_context_iteration(fixture->context, FALSE))
		;

	g_clear_pointer(&fixture->context, g_main_context_unref);
}

static void
daemon_start(Daemon *fixture)
{
	g_autoptr(GError) error = NULL;

	fixture->context = g_main_context_new();
	fixture->daemon = clawt_daemon_new(fixture->config_path,
	                                   fixture->context);
	clawt_daemon_start(fixture->daemon, &error);
	g_assert_no_error(error);
}

static void
daemon_teardown(Daemon *fixture)
{
	if (fixture->daemon != NULL)
		daemon_stop(fixture);

	clawt_test_remove_tree(fixture->dir);
	g_free(fixture->dir);
	g_free(fixture->config_path);
}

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
	g_assert_no_error(error);

	return clawt_mcp_tools_call(tools, agent_id, room,
	                            json_parser_get_root(parser));
}

static gchar *
response_text(JsonNode *response, gboolean *out_is_error)
{
	JsonObject *result = json_object_get_object_member(
		json_node_get_object(response), "result");
	JsonArray *content = json_object_get_array_member(result, "content");
	const gchar *text;

	*out_is_error = json_object_get_boolean_member(result, "isError");
	text = json_object_get_string_member(
		json_array_get_object_element(content, 0), "text");

	return g_strdup(text);
}

static gchar *
delegate_best(Daemon *fixture, const gchar *room, const gchar *arguments,
              gboolean *is_error)
{
	g_autoptr(JsonNode) response = call_tool_in(
		clawt_daemon_get_mcp_tools(fixture->daemon), "chief", room,
		"clawtilla_delegate", arguments);

	return response_text(response, is_error);
}

static gchar *
group_id_from_reply(const gchar *text)
{
	const gchar *start;
	const gchar *end;

	start = strstr(text, "Best-of ");
	g_assert_nonnull(start);
	start += strlen("Best-of ");
	end = strchr(start, ' ');
	g_assert_nonnull(end);

	return g_strndup(start, (gsize)(end - start));
}

static GPtrArray *
children_of(Daemon *fixture, const gchar *group_id)
{
	return clawt_task_manager_list_children(
		clawt_daemon_get_tasks(fixture->daemon), group_id);
}

static guint
live_count(Daemon *fixture)
{
	g_autoptr(GPtrArray) tasks = clawt_task_manager_list(
		clawt_daemon_get_tasks(fixture->daemon), NULL, TRUE);

	return tasks != NULL ? tasks->len : 0;
}

static void
finish_children(Daemon *fixture, const gchar *group_id, const gchar *result)
{
	g_autoptr(GPtrArray) kids = children_of(fixture, group_id);
	guint i;

	g_assert_nonnull(kids);

	for (i = 0; i < kids->len; i++) {
		ClawtTask *child = g_ptr_array_index(kids, i);

		g_assert_true(clawt_task_manager_complete(
			clawt_daemon_get_tasks(fixture->daemon),
			clawt_task_get_id(child), result));
	}
}

static JsonNode *
frame(Daemon *fixture, const gchar *kind, JsonNode *payload)
{
	g_autoptr(JsonNode) request = clawt_ipc_request_new(kind, "1");

	if (payload != NULL)
		clawt_ipc_frame_set_payload(request, payload);

	return clawt_daemon_handle_request(fixture->daemon, request);
}

static GSocket *
link_agent(Daemon *fixture, const gchar *agent_id)
{
	ClawtAgent *agent = clawt_agent_manager_get(
		clawt_daemon_get_agents(fixture->daemon), agent_id);
	g_autoptr(GSocket) near_end = NULL;
	g_autoptr(GSocketConnection) connection = NULL;
	g_autoptr(ClawtLink) link = NULL;
	GSocket *far_end;
	gint sockets[2];

	g_assert_nonnull(agent);
	g_assert_cmpint(socketpair(AF_UNIX, SOCK_STREAM, 0, sockets), ==, 0);
	near_end = g_socket_new_from_fd(sockets[0], NULL);
	far_end = g_socket_new_from_fd(sockets[1], NULL);
	connection = g_socket_connection_factory_create_connection(near_end);
	link = clawt_link_new(connection);
	clawt_link_set_can_inject(link, TRUE);
	clawt_agent_set_link(agent, link);

	return far_end;
}

static gchar *
read_link(GSocket *far_end)
{
	g_autoptr(GString) all = g_string_new(NULL);
	gchar buffer[8192];
	gssize got;

	g_socket_set_blocking(far_end, FALSE);

	while ((got = g_socket_receive(far_end, buffer, sizeof buffer, NULL,
	                               NULL)) > 0)
		g_string_append_len(all, buffer, (gssize)got);

	return g_string_free(g_steal_pointer(&all), FALSE);
}

static guint
count_substr(const gchar *haystack, const gchar *needle)
{
	const gchar *at = haystack;
	guint count = 0;
	gsize len;

	if (haystack == NULL || needle == NULL)
		return 0;

	len = strlen(needle);

	while ((at = strstr(at, needle)) != NULL) {
		count++;
		at += len;
	}

	return count;
}

/* R1. N worktrees, one commit, no shared branch name. */
static void
test_r1_one_base_n_branches(void)
{
	Daemon fixture = { 0 };
	g_autofree gchar *repo = NULL;
	g_autofree gchar *arguments = NULL;
	g_autofree gchar *text = NULL;
	g_autofree gchar *group_id = NULL;
	g_autoptr(GPtrArray) kids = NULL;
	g_autoptr(GHashTable) branches = NULL;
	g_autoptr(JsonNode) shown = NULL;
	JsonObject *group_json;
	JsonArray *cands;
	const gchar *pinned = NULL;
	gboolean is_error = TRUE;
	guint i;

	daemon_setup(&fixture);
	repo = g_build_filename(fixture.dir, "repo", NULL);
	seed_repo(repo);
	arguments = g_strdup_printf(
		"{\"task\":\"try the parser\",\"n\":2,\"agent_id\":\"beta\","
		"\"repo\":\"%s\",\"base\":\"HEAD\"}",
		repo);
	text = delegate_best(&fixture, NULL, arguments, &is_error);
	g_assert_false(is_error);
	g_assert_nonnull(strstr(text, "thread was forced to new"));
	g_assert_nonnull(strstr(text, "not told they are one of N"));
	group_id = group_id_from_reply(text);

	kids = children_of(&fixture, group_id);
	g_assert_cmpuint(kids->len, ==, 2);
	branches = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);

	for (i = 0; i < kids->len; i++) {
		ClawtTask *child = g_ptr_array_index(kids, i);
		gchar *rev[] = { "git", "rev-parse", "HEAD", NULL };
		g_autofree gchar *head = NULL;
		g_autoptr(GPtrArray) waiting = NULL;
		const gchar *base;
		const gchar *path;
		const gchar *branch;
		guint m;

		base = clawt_task_get_checkout_base(child);
		path = clawt_task_get_checkout_path(child);
		branch = clawt_task_get_checkout_branch(child);
		g_assert_nonnull(base);
		g_assert_nonnull(path);
		g_assert_nonnull(branch);
		g_assert_true(g_str_has_prefix(branch, "clawtilla/"));

		if (pinned == NULL)
			pinned = base;
		else
			g_assert_cmpstr(base, ==, pinned);

		head = git_out(path, rev);
		g_assert_cmpstr(head, ==, base);
		g_assert_true(g_hash_table_add(branches, g_strdup(branch)));

		waiting = clawt_mailbox_list(
			clawt_agent_get_mailbox(clawt_agent_manager_get(
				clawt_daemon_get_agents(fixture.daemon), "beta")),
			NULL);

		for (m = 0; waiting != NULL && m < waiting->len; m++) {
			ClawtMailboxItem *item = g_ptr_array_index(waiting, m);

			if (g_strcmp0(clawt_mailbox_item_get_task_id(item),
			              clawt_task_get_id(child)) == 0) {
				g_assert_null(strstr(
					clawt_mailbox_item_get_body(item), "one of N"));
				g_assert_null(strstr(
					clawt_mailbox_item_get_body(item), "best-of"));
				g_assert_nonnull(strstr(
					clawt_mailbox_item_get_body(item), "clawtilla_task_complete"));
			}
		}
	}

	g_assert_cmpuint(g_hash_table_size(branches), ==, 2);
	g_assert_cmpstr(clawt_task_get_pinned_base(
		clawt_task_manager_get(clawt_daemon_get_tasks(fixture.daemon),
		                       group_id)), ==, pinned);

	shown = frame(&fixture, "task.show",
	              clawt_ipc_payload_new("task", group_id, NULL));
	g_assert_false(clawt_ipc_frame_is_error(shown));
	group_json = json_object_get_object_member(
		clawt_ipc_frame_get_payload(shown), "group");
	g_assert_nonnull(group_json);
	g_assert_true(json_object_get_boolean_member(group_json, "best_of"));
	cands = json_object_get_array_member(group_json, "candidates");
	g_assert_cmpuint(json_array_get_length(cands), ==, 2);

	daemon_teardown(&fixture);
}

/*
 * R2. Two agents, three attempts.  resolve_reviewer("delegator") with
 * the group assignee (who is the delegator) returns NULL; the fan-out
 * must still record the delegator, and a named candidate is refused
 * before any task exists.
 */
static void
test_r2_reviewer_is_never_a_candidate(void)
{
	Daemon fixture = { 0 };
	ClawtConfig *config;
	g_autofree gchar *trapped = NULL;
	g_autofree gchar *opened = NULL;
	g_autofree gchar *text = NULL;
	g_autofree gchar *group_id = NULL;
	g_autofree gchar *refused = NULL;
	g_autoptr(GPtrArray) kids = NULL;
	g_autoptr(GHashTable) rooms = NULL;
	ClawtTask *group;
	gboolean is_error = TRUE;
	guint before;
	guint i;
	guint betas = 0;

	daemon_setup(&fixture);
	config = clawt_agent_manager_get_config(
		clawt_daemon_get_agents(fixture.daemon));
	trapped = clawt_task_resolve_reviewer(config, "delegator", "chief",
	                                      "chief", NULL);
	opened = clawt_task_resolve_reviewer(config, "delegator", "chief",
	                                     NULL, NULL);
	g_assert_null(trapped);
	g_assert_cmpstr(opened, ==, "chief");

	text = delegate_best(
		&fixture, NULL,
		"{\"task\":\"compare the parsers\",\"review\":\"delegator\","
		"\"candidates\":["
		"{\"agent_id\":\"beta\",\"model\":\"a\"},"
		"{\"agent_id\":\"gamma\",\"model\":\"b\"},"
		"{\"agent_id\":\"beta\",\"model\":\"c\"}]}",
		&is_error);
	g_assert_false(is_error);
	group_id = group_id_from_reply(text);
	group = clawt_task_manager_get(clawt_daemon_get_tasks(fixture.daemon),
	                               group_id);
	g_assert_cmpstr(clawt_task_get_reviewer(group), ==, "chief");
	g_assert_cmpstr(clawt_task_get_assignee(group), ==, "chief");

	kids = children_of(&fixture, group_id);
	g_assert_cmpuint(kids->len, ==, 3);
	rooms = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);

	for (i = 0; i < kids->len; i++) {
		ClawtTask *child = g_ptr_array_index(kids, i);
		const gchar *who = clawt_task_get_assignee(child);

		g_assert_null(clawt_task_get_reviewer(child));
		g_assert_cmpstr(who, !=, "chief");
		g_assert_cmpstr(clawt_task_get_reviewer(group), !=, who);
		g_assert_nonnull(clawt_task_get_thread_room(child));
		g_assert_true(g_hash_table_add(
			rooms, g_strdup(clawt_task_get_thread_room(child))));

		if (g_strcmp0(who, "beta") == 0)
			betas++;
	}

	g_assert_cmpuint(betas, ==, 2);
	g_assert_cmpuint(g_hash_table_size(rooms), ==, 3);

	before = live_count(&fixture);
	refused = delegate_best(
		&fixture, NULL,
		"{\"task\":\"no\",\"review\":\"beta\",\"candidates\":["
		"{\"agent_id\":\"beta\"},{\"agent_id\":\"gamma\"},"
		"{\"agent_id\":\"beta\"}]}",
		&is_error);
	g_assert_true(is_error);
	g_assert_nonnull(strstr(refused, "beta"));
	g_assert_nonnull(strstr(refused, "cannot rank"));
	g_assert_nonnull(strstr(refused, "Nothing was delegated"));
	g_assert_cmpuint(live_count(&fixture), ==, before);

	daemon_teardown(&fixture);
}

/* R3. The linked delegator, mid-turn, gets the folded notice once. */
static void
test_r3_one_settle_on_a_running_turn(void)
{
	Daemon fixture = { 0 };
	ClawtRoom *room;
	ClawtAgent *chief;
	g_autoptr(GSocket) far_end = NULL;
	g_autoptr(ClawtMessage) hello = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *text = NULL;
	g_autofree gchar *group_id = NULL;
	g_autofree gchar *drained = NULL;
	g_autofree gchar *frames = NULL;
	g_autoptr(GPtrArray) kids = NULL;
	ClawtTask *winner;
	const gchar *room_id;
	const gchar *origin = NULL;
	gboolean is_error = TRUE;
	gboolean consult = FALSE;

	daemon_setup(&fixture);
	room = clawt_room_manager_get_direct(
		clawt_daemon_get_rooms(fixture.daemon), "user", "chief");
	g_assert_nonnull(room);
	room_id = clawt_room_get_id(room);
	far_end = link_agent(&fixture, "chief");
	hello = clawt_message_new(room_id, "user", "hold this turn open");
	g_assert_cmpint(clawt_mailbox_router_send(
		clawt_daemon_get_router(fixture.daemon), hello, &error), >=, 0);
	g_assert_no_error(error);
	g_signal_emit_by_name(clawt_daemon_get_link_server(fixture.daemon),
	                      "typing", "chief", room_id, TRUE);
	chief = clawt_agent_manager_get(
		clawt_daemon_get_agents(fixture.daemon), "chief");
	g_assert_true(clawt_agent_get_turn_steer_facts(chief, room_id, &origin,
	                                               NULL, &consult));
	drained = read_link(far_end);
	g_assert_cmpuint(count_substr(drained, "one result"), ==, 0);

	text = delegate_best(
		&fixture, room_id,
		"{\"task\":\"pick a parser\",\"n\":2,\"agent_id\":\"beta\","
		"\"review\":\"none\"}",
		&is_error);
	g_assert_false(is_error);
	group_id = group_id_from_reply(text);
	finish_children(&fixture, group_id, "parser a");
	g_assert_cmpint(clawt_task_get_state(clawt_task_manager_get(
		clawt_daemon_get_tasks(fixture.daemon), group_id)),
		==, CLAWT_TASK_AWAITING_PICK);

	kids = children_of(&fixture, group_id);
	g_assert_cmpuint(kids->len, ==, 2);
	winner = g_ptr_array_index(kids, 0);
	{
		g_autoptr(JsonNode) ranked = frame(
			&fixture, "task.rank",
			clawt_ipc_payload_new("task", group_id, "pick",
			                      clawt_task_get_id(winner), NULL));
		JsonObject *payload;

		g_assert_false(clawt_ipc_frame_is_error(ranked));
		payload = clawt_ipc_frame_get_payload(ranked);
		g_assert_nonnull(strstr(json_object_get_string_member(payload,
		                                                       "said"),
		                        "chose"));
	}

	g_assert_cmpint(clawt_task_get_state(clawt_task_manager_get(
		clawt_daemon_get_tasks(fixture.daemon), group_id)),
		==, CLAWT_TASK_COMPLETED);
	g_assert_true(clawt_agent_get_turn_steer_facts(chief, room_id, NULL,
	                                               NULL, NULL));

	/*
	 * A result for a room whose turn is running is held, the same as
	 * any other settle.  While the turn is up it is in the mailbox
	 * once and not on the socket; the falling edge hands that one
	 * item over.  Counting the socket of a stopped agent would not
	 * be this.
	 */
	{
		g_autofree gchar *early = read_link(far_end);
		g_autoptr(GPtrArray) waiting = NULL;
		guint n = 0;
		guint m;

		g_assert_cmpuint(count_substr(early, "attempts, one result"),
		                 ==, 0);
		waiting = clawt_mailbox_list(clawt_agent_get_mailbox(chief), NULL);

		for (m = 0; waiting != NULL && m < waiting->len; m++) {
			ClawtMailboxItem *item = g_ptr_array_index(waiting, m);

			n += count_substr(clawt_mailbox_item_get_body(item),
			                  "attempts, one result");
			g_assert_null(strstr(clawt_mailbox_item_get_body(item),
			                     "was not chosen"));
		}

		g_assert_cmpuint(n, ==, 1);
	}

	clawt_agent_note_typing(chief, room_id, FALSE);
	g_assert_cmpuint(clawt_mailbox_router_drain(
		clawt_daemon_get_router(fixture.daemon), "chief"), >=, 1);
	frames = read_link(far_end);
	g_assert_cmpuint(count_substr(frames, "attempts, one result"), ==, 1);
	g_assert_nonnull(strstr(frames, group_id));
	g_assert_null(strstr(frames, "was not chosen"));

	daemon_teardown(&fixture);
}

/* R4. N x task_budget_usd against a hard stop, with the figures named. */
static void
test_r4_hard_stop_names_the_product(void)
{
	Daemon fixture = { 0 };
	g_autofree gchar *text = NULL;
	g_autoptr(GPtrArray) tasks = NULL;
	gboolean is_error = FALSE;
	guint i;
	guint candidates = 0;

	daemon_setup(&fixture);
	text = delegate_best(
		&fixture, NULL,
		"{\"task\":\"three tries\",\"n\":3,\"agent_id\":\"beta\","
		"\"project\":\"tight\"}",
		&is_error);
	g_assert_true(is_error);
	g_assert_nonnull(strstr(text, "best-of of 3 attempts at $5.00 each is $15.00"));
	g_assert_nonnull(strstr(text, "project tight"));
	g_assert_nonnull(strstr(text, "$1.00"));
	g_assert_nonnull(strstr(text, "Not delegated"));

	tasks = clawt_task_manager_list(
		clawt_daemon_get_tasks(fixture.daemon), NULL, TRUE);

	for (i = 0; tasks != NULL && i < tasks->len; i++) {
		ClawtTask *task = g_ptr_array_index(tasks, i);

		if (clawt_task_get_candidate_index(task) >= 0)
			candidates++;

		if (clawt_task_is_best_of_group(task)) {
			g_assert_cmpint(clawt_task_get_state(task),
			                ==, CLAWT_TASK_CANCELLED);
		}
	}

	g_assert_cmpuint(candidates, ==, 0);
	daemon_teardown(&fixture);
}

/* R5. The group takes its attempts with it. One attempt does not. */
static void
test_r5_cancel_cascades_one_way(void)
{
	Daemon fixture = { 0 };
	g_autofree gchar *text = NULL;
	g_autofree gchar *group_id = NULL;
	g_autofree gchar *second = NULL;
	g_autofree gchar *second_id = NULL;
	g_autoptr(GPtrArray) kids = NULL;
	ClawtTask *one;
	gboolean is_error = TRUE;
	guint i;
	guint still = 0;

	daemon_setup(&fixture);
	text = delegate_best(
		&fixture, NULL,
		"{\"task\":\"three\",\"n\":3,\"agent_id\":\"beta\","
		"\"review\":\"none\"}",
		&is_error);
	g_assert_false(is_error);
	group_id = group_id_from_reply(text);
	kids = children_of(&fixture, group_id);
	g_assert_cmpuint(kids->len, ==, 3);
	one = g_ptr_array_index(kids, 0);
	g_assert_cmpuint(clawt_task_manager_cancel(
		clawt_daemon_get_tasks(fixture.daemon),
		clawt_task_get_id(one), "drop this attempt", "user"), ==, 1);
	g_assert_cmpint(clawt_task_get_state(one), ==, CLAWT_TASK_CANCELLED);
	g_assert_cmpint(clawt_task_get_state(clawt_task_manager_get(
		clawt_daemon_get_tasks(fixture.daemon), group_id)),
		==, CLAWT_TASK_RUNNING);

	for (i = 1; i < kids->len; i++) {
		ClawtTask *child = g_ptr_array_index(kids, i);

		if (clawt_task_get_state(child) == CLAWT_TASK_PENDING)
			still++;
	}

	g_assert_cmpuint(still, ==, 2);

	second = delegate_best(
		&fixture, NULL,
		"{\"task\":\"the other three\",\"n\":3,\"agent_id\":\"beta\","
		"\"review\":\"none\"}",
		&is_error);
	g_assert_false(is_error);
	second_id = group_id_from_reply(second);
	g_assert_cmpuint(clawt_task_manager_cancel(
		clawt_daemon_get_tasks(fixture.daemon), second_id,
		"drop the group", "user"), >=, 4);
	g_assert_cmpint(clawt_task_get_state(clawt_task_manager_get(
		clawt_daemon_get_tasks(fixture.daemon), second_id)),
		==, CLAWT_TASK_CANCELLED);
	{
		g_autoptr(GPtrArray) gone = children_of(&fixture, second_id);
		guint c;

		g_assert_cmpuint(gone->len, ==, 3);

		for (c = 0; c < gone->len; c++)
			g_assert_cmpint(clawt_task_get_state(
				g_ptr_array_index(gone, c)),
				==, CLAWT_TASK_CANCELLED);
	}

	/* The first group was not taken down with the second. */
	g_assert_cmpint(clawt_task_get_state(clawt_task_manager_get(
		clawt_daemon_get_tasks(fixture.daemon), group_id)),
		==, CLAWT_TASK_RUNNING);

	daemon_teardown(&fixture);
}

/* R6. Restart in each phase, and a deadline that is already past. */
static void
test_r6_restart_keeps_every_phase(void)
{
	Daemon fixture = { 0 };
	g_autofree gchar *running_text = NULL;
	g_autofree gchar *running_id = NULL;
	g_autofree gchar *ranking_text = NULL;
	g_autofree gchar *ranking_id = NULL;
	g_autofree gchar *pick_text = NULL;
	g_autofree gchar *pick_id = NULL;
	g_autofree gchar *decision_id = NULL;
	g_autoptr(ClawtDecision) card = NULL;
	ClawtTask *group;
	gboolean is_error = TRUE;

	daemon_setup(&fixture);

	running_text = delegate_best(
		&fixture, NULL,
		"{\"task\":\"still going\",\"n\":2,\"agent_id\":\"beta\","
		"\"review\":\"none\"}",
		&is_error);
	g_assert_false(is_error);
	running_id = group_id_from_reply(running_text);
	daemon_stop(&fixture);
	daemon_start(&fixture);
	group = clawt_task_manager_get(
		clawt_daemon_get_tasks(fixture.daemon), running_id);
	g_assert_nonnull(group);
	g_assert_cmpint(clawt_task_get_state(group), ==, CLAWT_TASK_RUNNING);
	g_assert_true(clawt_task_get_best_of(group));
	{
		g_autoptr(GPtrArray) kids = children_of(&fixture, running_id);
		guint i;

		g_assert_cmpuint(kids->len, ==, 2);

		for (i = 0; i < kids->len; i++)
			g_assert_false(clawt_task_is_finished(
				g_ptr_array_index(kids, i)));
	}

	ranking_text = delegate_best(
		&fixture, NULL,
		"{\"task\":\"rank these\",\"n\":2,\"agent_id\":\"beta\","
		"\"review\":\"gamma\"}",
		&is_error);
	g_assert_false(is_error);
	ranking_id = group_id_from_reply(ranking_text);
	finish_children(&fixture, ranking_id, "gamma ranks this");
	group = clawt_task_manager_get(
		clawt_daemon_get_tasks(fixture.daemon), ranking_id);
	g_assert_cmpint(clawt_task_get_state(group), ==, CLAWT_TASK_RANKING);
	g_assert_true(clawt_task_get_rank_sent(group));
	g_assert_cmpstr(clawt_task_get_reviewer(group), ==, "gamma");
	daemon_stop(&fixture);
	daemon_start(&fixture);
	group = clawt_task_manager_get(
		clawt_daemon_get_tasks(fixture.daemon), ranking_id);
	g_assert_cmpint(clawt_task_get_state(group), ==, CLAWT_TASK_RANKING);
	g_assert_true(clawt_task_get_rank_sent(group));
	g_assert_cmpstr(clawt_task_get_reviewer(group), ==, "gamma");

	pick_text = delegate_best(
		&fixture, NULL,
		"{\"task\":\"await a pick\",\"n\":2,\"agent_id\":\"beta\","
		"\"review\":\"none\"}",
		&is_error);
	g_assert_false(is_error);
	pick_id = group_id_from_reply(pick_text);
	finish_children(&fixture, pick_id, "either is fine");
	group = clawt_task_manager_get(
		clawt_daemon_get_tasks(fixture.daemon), pick_id);
	g_assert_cmpint(clawt_task_get_state(group), ==, CLAWT_TASK_AWAITING_PICK);
	decision_id = g_strconcat("best-of-", pick_id, NULL);
	{
		g_autoptr(ClawtDecision) before = clawt_decision_store_get(
			clawt_daemon_get_decisions(fixture.daemon), decision_id);

		g_assert_nonnull(before);
	}
	daemon_stop(&fixture);
	daemon_start(&fixture);
	group = clawt_task_manager_get(
		clawt_daemon_get_tasks(fixture.daemon), pick_id);
	g_assert_cmpint(clawt_task_get_state(group), ==, CLAWT_TASK_AWAITING_PICK);
	card = clawt_decision_store_get(
		clawt_daemon_get_decisions(fixture.daemon), decision_id);
	g_assert_nonnull(card);
	{
		g_autoptr(JsonNode) shown = frame(
			&fixture, "task.show",
			clawt_ipc_payload_new("task", pick_id, NULL));
		JsonObject *payload;

		g_assert_false(clawt_ipc_frame_is_error(shown));
		payload = clawt_ipc_frame_get_payload(shown);
		g_assert_nonnull(json_object_get_object_member(payload, "group"));
		g_assert_cmpuint(json_array_get_length(json_object_get_array_member(
			json_object_get_object_member(payload, "group"),
			"candidates")), ==, 2);
	}

	/* A deadline already in the past is applied on resume, not by a timer. */
	{
		g_autofree gchar *late_text = NULL;
		g_autofree gchar *late_id = NULL;
		ClawtTask *late;

		late_text = delegate_best(
			&fixture, NULL,
			"{\"task\":\"too slow\",\"n\":2,\"agent_id\":\"beta\","
			"\"review\":\"none\",\"deadline_seconds\":60}",
			&is_error);
		g_assert_false(is_error);
		late_id = group_id_from_reply(late_text);
		late = clawt_task_manager_get(
			clawt_daemon_get_tasks(fixture.daemon), late_id);
		clawt_task_set_deadline_at(late, 1);
		clawt_task_manager_save(clawt_daemon_get_tasks(fixture.daemon),
		                        late, "deadline already past");
		daemon_stop(&fixture);
		daemon_start(&fixture);
		late = clawt_task_manager_get(
			clawt_daemon_get_tasks(fixture.daemon), late_id);
		g_assert_cmpint(clawt_task_get_state(late),
		                ==, CLAWT_TASK_AWAITING_PICK);
		{
			g_autoptr(GPtrArray) kids = children_of(&fixture, late_id);
			guint i;

			g_assert_cmpuint(kids->len, ==, 2);

			for (i = 0; i < kids->len; i++) {
				ClawtTask *child = g_ptr_array_index(kids, i);

				g_assert_cmpint(clawt_task_get_state(child),
				                ==, CLAWT_TASK_CANCELLED);
				g_assert_nonnull(strstr(clawt_task_get_reason(child),
				                        "deadline"));
			}
		}
	}

	daemon_teardown(&fixture);
}

/* Consult cannot fan out, and the two shapes are not combined. */
static void
test_best_of_refuses_before_creating(void)
{
	Daemon fixture = { 0 };
	g_autofree gchar *consult = NULL;
	g_autofree gchar *both = NULL;
	gboolean is_error = FALSE;

	daemon_setup(&fixture);
	consult = delegate_best(
		&fixture, NULL,
		"{\"task\":\"ask\",\"n\":2,\"agent_id\":\"beta\","
		"\"mode\":\"consult\"}",
		&is_error);
	g_assert_true(is_error);
	g_assert_nonnull(strstr(consult, "consult"));
	g_assert_nonnull(strstr(consult, "Nothing was delegated"));
	both = delegate_best(
		&fixture, NULL,
		"{\"task\":\"ask\",\"n\":2,\"agent_id\":\"beta\","
		"\"candidates\":[{\"agent_id\":\"gamma\"}]}",
		&is_error);
	g_assert_true(is_error);
	g_assert_nonnull(strstr(both, "not both"));
	g_assert_cmpuint(live_count(&fixture), ==, 0);

	daemon_teardown(&fixture);
}

int
main(int argc, char *argv[])
{
	g_test_init(&argc, &argv, NULL);

	g_test_add_func("/best-of/r1/one-base-n-branches",
	                test_r1_one_base_n_branches);
	g_test_add_func("/best-of/r2/reviewer-is-never-a-candidate",
	                test_r2_reviewer_is_never_a_candidate);
	g_test_add_func("/best-of/r3/one-settle-on-a-running-turn",
	                test_r3_one_settle_on_a_running_turn);
	g_test_add_func("/best-of/r4/hard-stop-names-the-product",
	                test_r4_hard_stop_names_the_product);
	g_test_add_func("/best-of/r5/cancel-cascades-one-way",
	                test_r5_cancel_cascades_one_way);
	g_test_add_func("/best-of/r6/restart-keeps-every-phase",
	                test_r6_restart_keeps_every_phase);
	g_test_add_func("/best-of/refuses-before-creating",
	                test_best_of_refuses_before_creating);

	return g_test_run();
}
