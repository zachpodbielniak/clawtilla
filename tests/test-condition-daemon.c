/*
 * test-condition-daemon.c - The service leaves through a real daemon
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * test-condition-leaves.c judges each leaf against facts it injects.
 * This file asks a started daemon instead, through the routine runner's
 * routine.test path (clawt_routine_runner_test()), so the facts come
 * from daemon-condition-services.c: a real usage database, a cached
 * project spend, the config's connectors and their token files, the
 * agent's computer, and a fake VENTURE on a local port that records
 * which token it was sent.
 */

#include <clawtilla.h>

#include <glib/gstdio.h>
#include <libsoup/soup.h>
#include <errno.h>
#include <linux/filter.h>
#include <linux/seccomp.h>
#include <sched.h>
#include <signal.h>
#include <stddef.h>
#include <string.h>
#include <sys/prctl.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

#include "clawt-test-util.h"
#include "core/clawt-daemon-private.h"
#include "wait/clawt-condition-private.h"

/* Is NAME on PATH?  The bare g_find_program_in_path() == NULL test leaked
 * the path it found, once per probe, which LeakSanitizer reports. */
static gboolean
have_program(const gchar *name)
{
	g_autofree gchar *path = g_find_program_in_path(name);

	return path != NULL;
}

/* ── A fake VENTURE, on a thread of its own ──────────────────────── */

typedef struct {
	GMainContext *context;
	GMainLoop    *loop;
	SoupServer   *server;
	GThread      *thread;
	gchar        *base;
	GMutex        lock;
	gchar        *authorization;
	gchar        *path;
} Books;

static void
books_handler(
	SoupServer        *server,
	SoupServerMessage *message,
	const char        *path,
	GHashTable        *query,
	gpointer           user_data
){
	Books *books = user_data;
	static const gchar body[] = "{\"total\": 4, \"count\": 1, "
	                            "\"records\": [{}]}";

	(void)server;
	(void)query;

	g_mutex_lock(&books->lock);
	g_free(books->authorization);
	books->authorization = g_strdup(soup_message_headers_get_one(
		soup_server_message_get_request_headers(message), "Authorization"));
	g_free(books->path);
	books->path = g_strdup(path);
	g_mutex_unlock(&books->lock);

	soup_server_message_set_status(message, 200, NULL);
	soup_server_message_set_response(message, "application/json",
	                                 SOUP_MEMORY_STATIC, body,
	                                 strlen(body));
}

static gpointer
books_thread(
	gpointer data
){
	Books *books = data;

	g_main_context_push_thread_default(books->context);
	g_main_loop_run(books->loop);
	g_main_context_pop_thread_default(books->context);

	return NULL;
}

static void
books_start(
	Books *books
){
	g_autoptr(GError) error = NULL;
	GSList *uris;

	memset(books, 0, sizeof(*books));
	g_mutex_init(&books->lock);
	books->context = g_main_context_new();
	books->loop = g_main_loop_new(books->context, FALSE);

	/* the server's sources attach to the thread-default when it listens */
	g_main_context_push_thread_default(books->context);
	books->server = soup_server_new(NULL, NULL);
	soup_server_add_handler(books->server, NULL, books_handler, books, NULL);
	g_assert_true(soup_server_listen_local(books->server, 0,
	                                       SOUP_SERVER_LISTEN_IPV4_ONLY,
	                                       &error));
	g_main_context_pop_thread_default(books->context);
	g_assert_no_error(error);

	uris = soup_server_get_uris(books->server);
	books->base = g_uri_to_string(uris->data);
	g_slist_free_full(uris, (GDestroyNotify)g_uri_unref);

	books->thread = g_thread_new("books", books_thread, books);
}

static void
books_stop(
	Books *books
){
	g_main_loop_quit(books->loop);
	g_main_context_wakeup(books->context);
	g_thread_join(books->thread);
	g_clear_object(&books->server);
	g_main_loop_unref(books->loop);
	g_main_context_unref(books->context);
	g_free(books->base);
	g_free(books->authorization);
	g_free(books->path);
	g_mutex_clear(&books->lock);
}

/* ── The daemon ──────────────────────────────────────────────────── */

typedef struct {
	gchar        *dir;
	gchar        *config_path;
	GMainContext *context;
	ClawtDaemon  *daemon;
	Books         books;
} Fixture;

static gchar *
write_token(
	const gchar *dir,
	const gchar *name,
	const gchar *json
){
	gchar *path = g_build_filename(dir, name, NULL);

	g_assert_true(g_file_set_contents(path, json, -1, NULL));
	g_chmod(path, 0600);

	return path;
}

static void
fixture_setup(
	Fixture *fixture
){
	g_autofree gchar *secrets = NULL;
	g_autofree gchar *mine = NULL;
	g_autofree gchar *operator_token = NULL;
	g_autofree gchar *expiring = NULL;
	g_autofree gchar *yaml = NULL;
	g_autoptr(GError) error = NULL;

	books_start(&fixture->books);

	fixture->dir = g_dir_make_tmp("clawt-cond-d-XXXXXX", NULL);
	fixture->config_path = g_build_filename(fixture->dir, "config.yaml",
	                                        NULL);
	secrets = g_build_filename(fixture->dir, "secrets", NULL);
	g_assert_cmpint(g_mkdir_with_parents(secrets, 0700), ==, 0);
	mine = write_token(secrets, "books-chief.json",
	                   "{\"access_token\": \"vt_chief_own\"}");
	operator_token = write_token(secrets, "operator.json",
	                             "{\"access_token\": \"vt_operator\"}");
	expiring = write_token(secrets, "calendar.json",
	                       "{\"access_token\": \"cal\", "
	                       "\"expires_at\": 4102444800}");

	yaml = g_strdup_printf(
		"daemon:\n"
		"  tailscale: false\n"
		"  state_dir: \"%s/state\"\n"
		"  socket: \"%s/daemon.sock\"\n"
		"  automation_dir: \"%s/pods\"\n"
		"secrets:\n  dir: \"%s\"\n"
		"connectors:\n  dir: \"%s/connectors.d\"\n"
		"defaults:\n  workspace_root: \"%s/agents\"\n"
		"orchestration:\n  chief_of_staff: chief\n"
		"projects:\n"
		"  - id: site\n"
		"    monthly_budget_usd: 10\n"
		"integrations:\n"
		"  - name: books\n"
		"    type: connector\n"
		"    provider: venture\n"
		"    scope: selected\n"
		"    agents: [chief]\n"
		"    instance: \"%s\"\n"
		"    token_file: \"%s\"\n"
		"    service_token_file: \"%s\"\n"
		"  - name: calendar\n"
		"    type: connector\n"
		"    provider: venture\n"
		"    scope: selected\n"
		"    agents: [worker]\n"
		"    instance: \"%s\"\n"
		"    token_file: \"%s\"\n"
		"agents:\n"
		"  - id: chief\n"
		"  - id: worker\n"
		"    tools:\n"
		"      condition_exec_limit: 2\n"
		"  - id: free\n"
		"    tools:\n"
		"      condition_exec_limit: -1\n"
		"  - id: spare-a\n"
		"  - id: spare-b\n",
		fixture->dir, fixture->dir, fixture->dir, secrets, fixture->dir,
		fixture->dir, fixture->books.base, mine, operator_token,
		fixture->books.base, expiring);

	g_assert_true(g_file_set_contents(fixture->config_path, yaml, -1,
	                                  &error));
	g_assert_no_error(error);

	fixture->context = g_main_context_new();
	fixture->daemon = clawt_daemon_new(fixture->config_path,
	                                   fixture->context);
	g_assert_true(clawt_daemon_start(fixture->daemon, &error));
	g_assert_no_error(error);
	g_assert_nonnull(fixture->daemon->routines);

	/*
	 * A command condition runs in its agent's workspace, which the start's
	 * render makes on a worker.  Before it had, on a loaded machine, the
	 * command could not start and its answer was "error" (VENTURE #1133).
	 */
	clawt_daemon_render_flush(fixture->daemon);

	/*
	 * test_tree() calls the synchronous clawt_routine_runner_test() on
	 * this thread.  Owning the daemon's context here is what lets the
	 * services read main-loop state in place, rather than handing it to
	 * a loop nobody runs.  The IPC verb and the MCP tool evaluate on a
	 * worker instead; the cases that use them run this context's loop.
	 */
	g_assert_true(g_main_context_acquire(fixture->context));
	g_main_context_push_thread_default(fixture->context);
}

static void
fixture_teardown(
	Fixture *fixture
){
	g_main_context_pop_thread_default(fixture->context);
	g_main_context_release(fixture->context);

	/* the shutdown case stops and drops the daemon itself */
	if (fixture->daemon != NULL)
		clawt_daemon_stop(fixture->daemon);
	clawt_test_daemon_stopped();

	g_clear_object(&fixture->daemon);

	while (g_main_context_iteration(fixture->context, FALSE))
		;

	g_clear_pointer(&fixture->context, g_main_context_unref);
	books_stop(&fixture->books);
	clawt_test_remove_tree(fixture->dir);
	g_free(fixture->dir);
	g_free(fixture->config_path);
}

/* routine.test with @json as the tree, as @agent. */
static JsonNode *
test_tree(
	Fixture     *fixture,
	const gchar *agent,
	const gchar *json
){
	g_autoptr(JsonParser) parser = json_parser_new();
	g_autoptr(GError) error = NULL;
	JsonNode *node;

	g_assert_true(json_parser_load_from_data(parser, json, -1, &error));
	node = clawt_routine_runner_test(fixture->daemon->routines, NULL,
	                                 json_parser_get_root(parser), agent,
	                                 &error);
	g_assert_no_error(error);
	g_assert_nonnull(node);

	return node;
}

static const gchar *
result_of(
	JsonNode *node
){
	return json_object_get_string_member(json_node_get_object(node),
	                                     "result");
}

static JsonObject *
first_leaf(
	JsonNode *node
){
	return json_array_get_object_element(
		json_object_get_array_member(json_node_get_object(node), "leaves"),
		0);
}

static const gchar *
leaf_error(
	JsonNode *node
){
	JsonObject *leaf = first_leaf(node);

	return json_object_has_member(leaf, "error")
	       ? json_object_get_string_member(leaf, "error") : "";
}

/* A real usage database row, as test-daily-budgets.c writes one. */
static void
add_cost(
	ClawtDaemon *daemon,
	const gchar *agent,
	gint64       cost
){
	g_autofree gchar *state = clawt_config_agent_state_dir(daemon->config,
	                                                       agent);
	g_autofree gchar *path = clawt_usage_database_path(state);
	g_autofree gchar *dir = g_path_get_dirname(path);
	g_autoptr(LcDatabase) db = LC_DATABASE(lc_sqlite_database_new());
	g_autoptr(GError) error = NULL;

	g_assert_cmpint(g_mkdir_with_parents(dir, 0700), ==, 0);
	g_assert_true(lc_database_open(db, path, &error));
	g_assert_true(lc_database_add_token_usage(
		db, "s", "clawtilla", "r", "test", "test", 1, 1, cost,
		g_get_real_time() / G_USEC_PER_SEC, &error));
	g_assert_no_error(error);
	lc_database_close(db);
}

/* ── Cases ───────────────────────────────────────────────────────── */

/*
 * The venture leaf reads as the routine agent's own connector, with its
 * own token: not the operator's service_token_file on the same
 * connector, and not a connector bound to somebody else.
 */
static void
test_venture_through_the_daemon(void)
{
	Fixture fixture;
	JsonNode *node;

	fixture_setup(&fixture);

	node = test_tree(&fixture, "chief",
	                 "{\"kind\": \"venture\", \"type\": \"ticket\", "
	                 "\"filter\": {\"status\": \"todo\"}, \"count\": 1}");
	g_assert_cmpstr(result_of(node), ==, "true");
	g_assert_cmpint(json_object_get_int_member(
		json_object_get_object_member(first_leaf(node), "value"),
		"count"), ==, 4);
	g_mutex_lock(&fixture.books.lock);
	g_assert_cmpstr(fixture.books.authorization, ==, "Bearer vt_chief_own");
	g_assert_cmpstr(fixture.books.path, ==, "/api/v1/ticket");
	g_mutex_unlock(&fixture.books.lock);
	json_node_unref(node);

	/* chief has no connector called calendar: that one is worker's */
	node = test_tree(&fixture, "chief",
	                 "{\"kind\": \"venture\", \"type\": \"ticket\", "
	                 "\"connector\": \"calendar\", \"count\": 1}");
	g_assert_cmpstr(result_of(node), ==, "error");
	g_assert_nonnull(strstr(leaf_error(node), "calendar"));
	json_node_unref(node);

	fixture_teardown(&fixture);
}

/*
 * The day's spend from the usage databases, a project's month from the
 * spend cache, both fleet reads: the chief of staff may, worker may not.
 */
static void
test_usage_through_the_daemon(void)
{
	Fixture fixture;
	JsonNode *node;

	fixture_setup(&fixture);
	add_cost(fixture.daemon, "chief", 2000000);
	add_cost(fixture.daemon, "worker", 1500000);
	clawt_daemon_project_remember_spend(fixture.daemon, "site", 9000000,
	                                    g_get_real_time() / G_USEC_PER_SEC);

	node = test_tree(&fixture, "chief",
	                 "{\"kind\": \"usage\", \"measure\": \"cost\", "
	                 "\"usd_above\": 3}");
	g_assert_cmpstr(result_of(node), ==, "true");
	g_assert_cmpint(json_object_get_int_member(
		json_object_get_object_member(first_leaf(node), "value"),
		"micros"), ==, 3500000);
	json_node_unref(node);

	node = test_tree(&fixture, "chief",
	                 "{\"kind\": \"usage\", \"measure\": \"cost\", "
	                 "\"agent\": \"worker\", \"usd_above\": 1.5}");
	g_assert_cmpstr(result_of(node), ==, "false");
	json_node_unref(node);

	node = test_tree(&fixture, "chief",
	                 "{\"kind\": \"usage\", \"measure\": \"project\", "
	                 "\"project\": \"site\", \"spent_above\": 80}");
	g_assert_cmpstr(result_of(node), ==, "true");
	json_node_unref(node);

	node = test_tree(&fixture, "chief",
	                 "{\"kind\": \"usage\", \"measure\": \"project\", "
	                 "\"project\": \"nope\", \"spent_above\": 80}");
	g_assert_cmpstr(result_of(node), ==, "error");
	json_node_unref(node);

	node = test_tree(&fixture, "worker",
	                 "{\"kind\": \"usage\", \"measure\": \"cost\", "
	                 "\"usd_above\": 3}");
	g_assert_cmpstr(result_of(node), ==, "error");
	g_assert_nonnull(strstr(leaf_error(node), "condition.fleet=allow"));
	json_node_unref(node);

	fixture_teardown(&fixture);
}

/* Integrations and connectors from the config and the token files. */
static void
test_integration_through_the_daemon(void)
{
	Fixture fixture;
	JsonNode *node;

	fixture_setup(&fixture);

	node = test_tree(&fixture, "chief",
	                 "{\"kind\": \"integration\", \"integration\": \"books\", "
	                 "\"state\": \"active\"}");
	g_assert_cmpstr(result_of(node), ==, "true");
	json_node_unref(node);

	/* chief may look at worker's (chief of staff); books does not reach it */
	node = test_tree(&fixture, "chief",
	                 "{\"kind\": \"integration\", \"integration\": \"books\", "
	                 "\"agent\": \"worker\", \"state\": \"inactive\"}");
	g_assert_cmpstr(result_of(node), ==, "true");
	json_node_unref(node);

	node = test_tree(&fixture, "worker",
	                 "{\"kind\": \"integration\", \"integration\": \"books\", "
	                 "\"agent\": \"chief\", \"state\": \"active\"}");
	g_assert_cmpstr(result_of(node), ==, "error");
	json_node_unref(node);

	node = test_tree(&fixture, "chief",
	                 "{\"kind\": \"integration\", \"integration\": \"bokos\", "
	                 "\"state\": \"inactive\"}");
	g_assert_cmpstr(result_of(node), ==, "error");
	json_node_unref(node);

	node = test_tree(&fixture, "chief",
	                 "{\"kind\": \"connector\", \"connector\": \"books\", "
	                 "\"state\": \"connected\"}");
	g_assert_cmpstr(result_of(node), ==, "true");
	json_node_unref(node);

	/* worker's token expires in 2100, so it is not expiring this week */
	node = test_tree(&fixture, "worker",
	                 "{\"kind\": \"connector\", \"connector\": \"calendar\", "
	                 "\"expires_within\": \"7d\"}");
	g_assert_cmpstr(result_of(node), ==, "false");
	g_assert_cmpint(json_object_get_int_member(
		json_object_get_object_member(first_leaf(node), "value"),
		"expires_at"), ==, 4102444800);
	json_node_unref(node);

	fixture_teardown(&fixture);
}

/* crispy refuses a computer that is not there. */
static void
test_crispy_through_the_daemon(void)
{
	Fixture fixture;
	JsonNode *node;

	fixture_setup(&fixture);

	node = test_tree(&fixture, "chief",
	                 "{\"kind\": \"crispy\", "
	                 "\"code\": \"g_print(\\\"true\\\\n\\\"); return 0;\"}");
	g_assert_cmpstr(result_of(node), ==, "error");
	g_assert_nonnull(strstr(leaf_error(node), "has none"));
	json_node_unref(node);

	fixture_teardown(&fixture);
}

/* A routine.add/update payload. */
static JsonObject *
payload_of(
	const gchar *json
){
	g_autoptr(JsonParser) parser = json_parser_new();
	g_autoptr(GError) error = NULL;

	g_assert_true(json_parser_load_from_data(parser, json, -1, &error));
	g_assert_no_error(error);

	return json_object_ref(json_node_get_object(
		json_parser_get_root(parser)));
}

static gboolean
save(
	Fixture      *fixture,
	const gchar  *id,
	const gchar  *json,
	gboolean      adding,
	GError      **error
){
	g_autoptr(JsonObject) payload = payload_of(json);

	return clawt_daemon_routine_save(fixture->daemon, id, payload, adding,
	                                 error);
}

#define TWO_COMMANDS \
	"{\"agent\": \"worker\", \"instructions\": \"look\", " \
	"\"kind\": \"conditional\", \"every\": \"1h\", \"when\": {\"all\": [" \
	"{\"kind\": \"command\", \"command\": \"true\"}, " \
	"{\"kind\": \"script_file\", \"path\": \"check.sh\"}]}}"

#define ONE_CRISPY \
	"{\"agent\": \"worker\", \"instructions\": \"look\", " \
	"\"kind\": \"conditional\", \"every\": \"1h\", \"when\": " \
	"{\"kind\": \"crispy\", \"code\": \"return 0;\"}}"

/*
 * tools.condition_exec_limit counts every command, script_file, git and
 * crispy leaf on the agent, at add and at a change of when or agent, and
 * the refusal names the key.  Anything else still saves.
 */
static void
test_exec_leaves_are_capped(void)
{
	Fixture fixture;
	GError *error = NULL;

	fixture_setup(&fixture);

	g_assert_true(save(&fixture, "two", TWO_COMMANDS, TRUE, &error));
	g_assert_no_error(error);

	/* a third, on the same agent */
	g_assert_false(save(&fixture, "third", ONE_CRISPY, TRUE, &error));
	g_assert_error(error, CLAWT_ERROR, CLAWT_ERROR_INVALID_ARGUMENT);
	g_assert_nonnull(strstr(error->message, "tools.condition_exec_limit"));
	g_assert_nonnull(strstr(error->message, "3 command, script_file, git and "
	                                        "crispy leaves (1 here, 2 in its "
	                                        "other routines and pending "
	                                        "condition waits)"));
	g_clear_error(&error);
	g_assert_null(clawt_config_get_routine(fixture.daemon->config, "third"));

	/* a git leaf is the same budget: the two commands already fill it */
	g_assert_false(save(&fixture, "gitter",
	                   "{\"agent\": \"worker\", \"instructions\": \"look\", "
	                   "\"kind\": \"conditional\", \"every\": \"1h\", "
	                   "\"when\": {\"kind\": \"git\", \"repo\": \"src\", "
	                   "\"moved\": true}}",
	                   TRUE, &error));
	g_assert_error(error, CLAWT_ERROR, CLAWT_ERROR_INVALID_ARGUMENT);
	g_assert_nonnull(strstr(error->message, "git"));
	g_clear_error(&error);
	g_assert_null(clawt_config_get_routine(fixture.daemon->config, "gitter"));

	/* not a process: no cap */
	g_assert_true(save(&fixture, "quiet",
	                   "{\"agent\": \"worker\", \"instructions\": \"look\", "
	                   "\"kind\": \"conditional\", \"every\": \"1h\", "
	                   "\"when\": {\"kind\": \"mailbox\", \"depth\": 1}}",
	                   TRUE, &error));
	g_assert_no_error(error);

	/* moving a process leaf onto the full agent is refused too */
	g_assert_false(save(&fixture, "quiet",
	                    "{\"when\": {\"kind\": \"command\", "
	                    "\"command\": \"true\"}}",
	                    FALSE, &error));
	g_assert_error(error, CLAWT_ERROR, CLAWT_ERROR_INVALID_ARGUMENT);
	g_clear_error(&error);

	/* a change that is not when or agent is never refused for it */
	g_assert_true(save(&fixture, "two", "{\"cooldown\": \"2h\"}", FALSE,
	                   &error));
	g_assert_no_error(error);

	/* shrink the first, and the crispy fits */
	g_assert_true(save(&fixture, "two",
	                   "{\"when\": {\"kind\": \"command\", "
	                   "\"command\": \"true\"}}",
	                   FALSE, &error));
	g_assert_no_error(error);
	g_assert_true(save(&fixture, "third", ONE_CRISPY, TRUE, &error));
	g_assert_no_error(error);

	/* -1 is no limit */
	g_assert_true(save(&fixture, "free-a",
	                   "{\"agent\": \"free\", \"instructions\": \"look\", "
	                   "\"kind\": \"conditional\", \"every\": \"1h\", "
	                   "\"when\": {\"all\": ["
	                   "{\"kind\": \"command\", \"command\": \"true\"}, "
	                   "{\"kind\": \"command\", \"command\": \"true\"}, "
	                   "{\"kind\": \"command\", \"command\": \"true\"}]}}",
	                   TRUE, &error));
	g_assert_no_error(error);

	/* and moving a routine to the full agent counts there */
	g_assert_false(save(&fixture, "free-a", "{\"agent\": \"worker\"}", FALSE,
	                    &error));
	g_assert_error(error, CLAWT_ERROR, CLAWT_ERROR_INVALID_ARGUMENT);
	g_clear_error(&error);

	fixture_teardown(&fixture);
}

/* ── A computer for an agent, and tool calls as that agent ────────── */

/*
 * The daemon in this fixture starts no agent, so nobody has a computer.
 * A host computer confined to the fixture's directory is enough to run
 * `true` and `sleep`.
 */
static void
give_computer(
	Fixture     *fixture,
	const gchar *agent_id
){
	g_autoptr(ClawtSandbox) sandbox = NULL;
	g_autoptr(ClawtComputer) computer = NULL;
	ClawtAgent *agent;

	agent = clawt_agent_manager_get(fixture->daemon->agents, agent_id);
	g_assert_nonnull(agent);

	sandbox = clawt_sandbox_new(CLAWT_CONFINE_WORKSPACE, fixture->dir);
	computer = clawt_host_computer_new(agent_id, sandbox);
	g_assert_true(clawt_computer_start(computer, NULL));
	clawt_agent_set_computer(agent, computer);
}

/* A tools/call request for @tool with @arguments (JSON text). */
static JsonNode *
tool_request(
	const gchar *tool,
	const gchar *arguments
){
	g_autoptr(JsonParser) parser = json_parser_new();
	g_autofree gchar *text = NULL;
	g_autoptr(GError) error = NULL;

	text = g_strdup_printf(
		"{\"jsonrpc\":\"2.0\",\"id\":7,\"method\":\"tools/call\","
		"\"params\":{\"name\":\"%s\",\"arguments\":%s}}",
		tool, arguments);
	g_assert_true(json_parser_load_from_data(parser, text, -1, &error));
	g_assert_no_error(error);

	return json_node_ref(json_parser_get_root(parser));
}

/* The text of a tools/call answer, and whether it is an error. */
static gchar *
tool_text(
	JsonNode *response,
	gboolean *is_error
){
	JsonObject *result;
	JsonArray *content;

	result = json_object_get_object_member(json_node_get_object(response),
	                                       "result");
	g_assert_nonnull(result);
	*is_error = json_object_get_boolean_member(result, "isError");
	content = json_object_get_array_member(result, "content");

	return g_strdup(json_object_get_string_member(
		json_array_get_object_element(content, 0), "text"));
}

/* clawtilla_routine_add as @agent, answered synchronously. */
static gchar *
add_through_the_tool(
	Fixture     *fixture,
	const gchar *agent,
	const gchar *arguments,
	gboolean    *is_error
){
	g_autoptr(JsonNode) request = tool_request("clawtilla_routine_add",
	                                           arguments);
	g_autoptr(JsonNode) response = NULL;

	response = clawt_mcp_tools_call(fixture->daemon->mcp_tools, agent, NULL,
	                                request);
	g_assert_nonnull(response);

	return tool_text(response, is_error);
}

/* clawtilla_routine_update as @agent, answered synchronously. */
static gchar *
update_through_the_tool(
	Fixture     *fixture,
	const gchar *agent,
	const gchar *arguments,
	gboolean    *is_error
){
	g_autoptr(JsonNode) request = tool_request("clawtilla_routine_update",
	                                           arguments);
	g_autoptr(JsonNode) response = NULL;

	response = clawt_mcp_tools_call(fixture->daemon->mcp_tools, agent, NULL,
	                                request);
	g_assert_nonnull(response);

	return tool_text(response, is_error);
}

/*
 * Withhold clawtilla_computer_exec on the live agent config. A later
 * save reloads that config from the file, which does not have this
 * deny, so the caller applies it again after any save that succeeds.
 */
static void
deny_computer_exec(
	Fixture     *fixture,
	const gchar *agent_id
){
	ClawtAgent *agent;
	static const gchar *const deny[] = {
		"clawtilla_computer_exec",
		NULL
	};

	agent = clawt_agent_manager_get(fixture->daemon->agents, agent_id);
	g_assert_nonnull(agent);
	g_assert_true(clawt_agent_config_set_string_list(
		clawt_agent_get_config(agent), "tools.deny", deny));
}

/*
 * VENTURE #46 G2: a command leaf whose text is a YAML boolean word.
 *
 * clawtilla_routine_add saves the routine to the YAML config and the
 * daemon reloads it.  Written as a bare `command: true`, the reload read
 * a boolean where the leaf wants text, and eval_command handed
 * json_object_get_string_member()'s NULL to g_shell_parse_argv().  The
 * text has to come back as the text it went in as, and the check has to
 * run it.
 */
static void
test_a_boolean_word_command_survives_a_reload(void)
{
	Fixture fixture;
	g_autofree gchar *text = NULL;
	g_autofree gchar *saved = NULL;
	g_autoptr(GError) error = NULL;
	g_autoptr(JsonNode) when = NULL;
	g_autoptr(JsonNode) node = NULL;
	gboolean is_error = TRUE;
	JsonNode *command;

	fixture_setup(&fixture);
	give_computer(&fixture, "worker");

	text = add_through_the_tool(&fixture, "worker",
		"{\"id\": \"gate\", \"instructions\": \"look\", "
		"\"kind\": \"conditional\", \"every\": \"1h\", "
		"\"when\": {\"kind\": \"command\", \"command\": \"true\"}}",
		&is_error);
	g_assert_false(is_error);
	/* told how it is checked, not the default schedule nobody wrote */
	g_assert_nonnull(strstr(text, "checked every 1h"));

	/* the file says it is text */
	g_assert_true(g_file_get_contents(fixture.config_path, &saved, NULL,
	                                  NULL));
	g_assert_null(strstr(saved, "command: true\n"));

	/* a second reload, as a daemon restart would make */
	g_assert_true(clawt_daemon_reload(fixture.daemon, &error));
	g_assert_no_error(error);

	when = clawt_routine_get_json(
		clawt_config_get_routine(fixture.daemon->config, "gate"), "when");
	g_assert_nonnull(when);
	command = json_object_get_member(json_node_get_object(when), "command");
	g_assert_nonnull(command);
	g_assert_true(JSON_NODE_HOLDS_VALUE(command));
	g_assert_cmpint(json_node_get_value_type(command), ==, G_TYPE_STRING);
	g_assert_cmpstr(json_node_get_string(command), ==, "true");

	node = clawt_routine_runner_test(fixture.daemon->routines, "gate", NULL,
	                                 NULL, &error);
	g_assert_no_error(error);
	g_assert_nonnull(node);
	g_assert_cmpstr(result_of(node), ==, "true");

	fixture_teardown(&fixture);
}

/*
 * VENTURE #1119: `not` over a command with no expect_exit.  The leaf
 * reads true or ERROR, never false, so the tree could never read true:
 * every check until the line appeared was ERROR.  routine add refuses
 * it and says what to write instead.  That fix, a grep with
 * expect_exit: 1, reads true while the line is missing.
 */
static void
test_a_negated_command_needs_expect_exit(void)
{
	Fixture fixture;
	g_autofree gchar *text = NULL;
	g_autofree gchar *out = NULL;
	g_autofree gchar *tree = NULL;
	g_autoptr(JsonNode) node = NULL;
	gboolean is_error = FALSE;

	fixture_setup(&fixture);
	give_computer(&fixture, "worker");

	text = add_through_the_tool(&fixture, "worker",
		"{\"id\": \"land\", \"instructions\": \"look\", "
		"\"kind\": \"conditional\", \"every\": \"1h\", "
		"\"when\": {\"not\": {\"kind\": \"command\", "
		"\"command\": \"grep -q ^EXIT: out\"}}}",
		&is_error);
	g_assert_true(is_error);
	g_assert_nonnull(strstr(text, "when.not: "));
	g_assert_nonnull(strstr(text, "expect_exit: 1"));
	g_assert_null(clawt_config_get_routine(fixture.daemon->config, "land"));

	out = g_build_filename(fixture.dir, "out", NULL);
	g_assert_true(g_file_set_contents(out, "still running\n", -1, NULL));
	tree = g_strdup_printf("{\"kind\": \"command\", "
	                       "\"command\": \"grep -q ^EXIT: %s\", "
	                       "\"expect_exit\": 1}", out);
	node = test_tree(&fixture, "worker", tree);
	g_assert_cmpstr(result_of(node), ==, "true");

	fixture_teardown(&fixture);
}

static JsonNode *parse_json(const gchar *json);

/*
 * Every string a leaf holds, written as something YAML would otherwise
 * read as a boolean, a number or a float, through the save and a reload
 * from the file: what comes back is what went in, types and all.  The
 * numbers and booleans that are meant (expect_exit, count, exists,
 * status, timeout, for) stay numbers and booleans.
 */
#define ROUND_TRIP_TREE \
	"{\"all\": [" \
	"{\"kind\": \"command\", \"command\": \"yes\", " \
	" \"stdout_matches\": \"42\", \"expect_exit\": 0}, " \
	"{\"kind\": \"command\", \"command\": \"no\", " \
	" \"stdout_json\": {\"path\": \"ok\", \"op\": \"eq\", \"value\": \"true\"}}, " \
	"{\"kind\": \"script_file\", \"path\": \"1.5\", \"args\": " \
	" [\"true\", \"no\", \"007\", \"-3\", \"1e3\", \"0x10\", \"nan\", " \
	"  \"on\", \"Off\", \"TRUE\", \"inf\"]}, " \
	"{\"kind\": \"url\", \"url\": \"https://example.com/42\", " \
	" \"contains\": \"YES\", \"status\": 200, \"timeout\": \"30s\"}, " \
	"{\"kind\": \"time_window\", \"days\": [\"mon\"], \"start\": \"09:00\", " \
	" \"end\": \"17:00\", \"timezone\": \"UTC\"}, " \
	"{\"kind\": \"git\", \"repo\": \"2026\", \"ref\": \"1234\", " \
	" \"tag\": \"1.0\"}, " \
	"{\"kind\": \"task\", \"assignee\": \"true\", \"state\": \"no\", " \
	" \"project\": \"42\", \"count\": 1}, " \
	"{\"kind\": \"file\", \"path\": \"true\", \"exists\": true}, " \
	"{\"kind\": \"crispy\", \"code\": \"true\", \"args\": [\"false\"], " \
	" \"timeout\": 20}, " \
	"{\"kind\": \"venture\", \"type\": \"ticket\", " \
	" \"filter\": {\"status\": \"yes\", \"priority\": \"3\"}, " \
	" \"q\": \"true\", \"count\": 1}, " \
	"{\"kind\": \"mailbox\", \"depth\": 2, \"for\": 2}" \
	"]}"

static void
test_every_string_field_survives_a_reload(void)
{
	Fixture fixture;
	g_autofree gchar *payload = NULL;
	g_autoptr(JsonNode) sent = NULL;
	g_autoptr(JsonNode) back = NULL;
	g_autoptr(GError) error = NULL;

	fixture_setup(&fixture);

	payload = g_strdup("{\"agent\": \"free\", \"instructions\": \"look\", "
	                   "\"kind\": \"conditional\", \"every\": \"1h\", "
	                   "\"when\": " ROUND_TRIP_TREE "}");
	g_assert_true(save(&fixture, "trip", payload, TRUE, &error));
	g_assert_no_error(error);
	g_assert_true(clawt_daemon_reload(fixture.daemon, &error));
	g_assert_no_error(error);

	sent = parse_json(ROUND_TRIP_TREE);
	back = clawt_routine_get_json(
		clawt_config_get_routine(fixture.daemon->config, "trip"), "when");
	g_assert_nonnull(back);

	if (!json_node_equal(sent, back)) {
		g_autofree gchar *a = json_to_string(sent, FALSE);
		g_autofree gchar *b = json_to_string(back, FALSE);

		g_test_message("sent %s\nback %s", a, b);
	}

	g_assert_true(json_node_equal(sent, back));

	fixture_teardown(&fixture);
}

/*
 * The three strings YAML would otherwise read as null -- empty, ~ and
 * null -- are kept, quoted, through the save and a reload (VENTURE #906
 * item 13).  They used to be refused, on the claim that the parser read
 * them as null however they were quoted; since yaml-glib made a quoted
 * scalar the string it spells that was no longer true, and the refusal
 * blocked a `contains: "null"` or an empty argument for nothing.
 */
#define NULLISH_TREE \
	"{\"any\": [{\"kind\": \"mailbox\", \"depth\": 1}, " \
	"{\"kind\": \"url\", \"url\": \"https://example.com\", " \
	" \"contains\": \"null\"}, " \
	"{\"kind\": \"script_file\", \"path\": \"no\", " \
	" \"args\": [\"\", \"NULL\", \"~\"]}]}"

static void
test_a_nullish_string_survives_a_reload(void)
{
	Fixture fixture;
	g_autoptr(GError) error = NULL;
	g_autoptr(JsonNode) sent = NULL;
	g_autoptr(JsonNode) back = NULL;

	fixture_setup(&fixture);

	save(&fixture, "kept",
	     "{\"agent\": \"free\", \"instructions\": \"look\", "
	     "\"kind\": \"conditional\", \"every\": \"1h\", "
	     "\"when\": " NULLISH_TREE "}", TRUE, &error);
	g_assert_no_error(error);
	g_assert_true(clawt_daemon_reload(fixture.daemon, &error));
	g_assert_no_error(error);

	sent = parse_json(NULLISH_TREE);
	back = clawt_routine_get_json(
		clawt_config_get_routine(fixture.daemon->config, "kept"), "when");
	g_assert_nonnull(back);

	if (!json_node_equal(sent, back)) {
		g_autofree gchar *a = json_to_string(sent, FALSE);
		g_autofree gchar *b = json_to_string(back, FALSE);

		g_test_message("sent %s\nback %s", a, b);
	}

	g_assert_true(json_node_equal(sent, back));

	fixture_teardown(&fixture);
}

/*
 * A config written by hand.  `command: 'true'` is text in YAML and is
 * run.  `command: true` is a boolean in YAML: the load keeps it as one,
 * and the check is ERROR naming the field -- not a NULL handed to
 * g_shell_parse_argv(), which on 5ebf9df0 was a GLib critical in the
 * daemon and in this suite a crash.
 */
static void
test_a_hand_written_when_is_read_as_yaml_says(void)
{
	Fixture fixture;
	g_autofree gchar *text = NULL;
	g_autofree gchar *more = NULL;
	g_autoptr(GError) error = NULL;
	g_autoptr(JsonNode) quoted = NULL;
	g_autoptr(JsonNode) plain = NULL;
	g_autoptr(ClawtCondition) tree = NULL;
	g_autoptr(JsonNode) tree_json = NULL;
	JsonObject *leaf;

	fixture_setup(&fixture);
	give_computer(&fixture, "worker");

	g_assert_true(g_file_get_contents(fixture.config_path, &text, NULL,
	                                  NULL));
	more = g_strconcat(text,
		"routines:\n"
		"  - id: quoted\n"
		"    agent: worker\n"
		"    instructions: look\n"
		"    kind: conditional\n"
		"    every: 1h\n"
		"    when:\n"
		"      kind: command\n"
		"      command: 'true'\n"
		"  - id: plain\n"
		"    agent: worker\n"
		"    instructions: look\n"
		"    kind: conditional\n"
		"    every: 1h\n"
		"    when:\n"
		"      kind: command\n"
		"      command: true\n", NULL);
	g_assert_true(g_file_set_contents(fixture.config_path, more, -1, NULL));
	g_assert_true(clawt_daemon_reload(fixture.daemon, &error));
	g_assert_no_error(error);

	quoted = clawt_routine_runner_test(fixture.daemon->routines, "quoted",
	                                   NULL, NULL, &error);
	g_assert_no_error(error);
	g_assert_cmpstr(result_of(quoted), ==, "true");

	plain = clawt_routine_runner_test(fixture.daemon->routines, "plain",
	                                  NULL, NULL, &error);
	g_assert_no_error(error);
	g_assert_cmpstr(result_of(plain), ==, "error");
	g_assert_cmpstr(leaf_error(plain), ==, "when.command: must be a string");

	/* clawt_condition_parse_yaml() keeps quoted text as text too */
	tree = clawt_condition_parse_yaml("kind: command\ncommand: 'no'\n",
	                                  &error);
	g_assert_no_error(error);
	tree_json = clawt_condition_to_json(tree);
	leaf = json_node_get_object(tree_json);
	g_assert_cmpstr(json_object_get_string_member(leaf, "command"), ==, "no");

	fixture_teardown(&fixture);
}

/*
 * A task condition counts every task, past one page and past a page that
 * ends partway through a second: it paged by the last task's created_at,
 * and the rest of that second was never counted (VENTURE #922).
 */
static void
test_a_task_condition_counts_every_task(void)
{
	Fixture fixture;
	g_autoptr(JsonNode) all = NULL;
	g_autoptr(JsonNode) more = NULL;
	guint i;

	fixture_setup(&fixture);

	for (i = 0; i < 150; i++) {
		g_autoptr(ClawtTask) task = clawt_task_new("chief", "free", "work");
		g_autoptr(ClawtTask) dated = NULL;
		g_autoptr(JsonNode) node = clawt_task_to_json(task);

		json_object_set_int_member(json_node_get_object(node), "created_at",
		                           1700000000);
		dated = clawt_task_new_from_json(node, NULL);
		g_assert_true(clawt_task_store_save(fixture.daemon->task_store,
		                                    dated, NULL, NULL));
	}

	all = test_tree(&fixture, "free", "{\"kind\": \"task\", "
	                "\"assignee\": \"free\", \"count\": 150}");
	g_assert_cmpstr(result_of(all), ==, "true");
	more = test_tree(&fixture, "free", "{\"kind\": \"task\", "
	                 "\"assignee\": \"free\", \"count\": 151}");
	g_assert_cmpstr(result_of(more), ==, "false");

	fixture_teardown(&fixture);
}

/* ── routine.test off the main loop (VENTURE #46 G1) ─────────────── */

/* The agent's token, as the daemon checks it for tool.rpc. */
static gchar *
write_agent_token(
	Fixture     *fixture,
	const gchar *agent_id
){
	g_autofree gchar *dir = clawt_config_agent_state_dir(
		fixture->daemon->config, agent_id);
	g_autofree gchar *path = g_build_filename(dir, "token", NULL);
	gchar *token = g_strdup_printf("tok-%s", agent_id);

	g_assert_cmpint(g_mkdir_with_parents(dir, 0700), ==, 0);
	g_assert_true(g_file_set_contents(path, token, -1, NULL));
	g_chmod(path, 0600);
	/*
	 * The daemon checks its own copy, not the file (VENTURE #421):
	 * after the start's render has landed, so it cannot replace this.
	 */
	clawt_daemon_render_flush(fixture->daemon);
	clawt_daemon_note_agent_token(fixture->daemon, agent_id, token);

	return token;
}

static ClawtClient *
connect_client(
	Fixture *fixture
){
	g_autofree gchar *socket = g_build_filename(fixture->dir, "daemon.sock",
	                                            NULL);
	g_autoptr(GError) error = NULL;
	ClawtClient *client = clawt_client_new(socket);

	g_assert_true(clawt_client_connect(client, &error));
	g_assert_no_error(error);

	return client;
}

static JsonNode *
parse_json(
	const gchar *json
){
	g_autoptr(JsonParser) parser = json_parser_new();
	g_autoptr(GError) error = NULL;

	g_assert_true(json_parser_load_from_data(parser, json, -1, &error));
	g_assert_no_error(error);

	return json_node_copy(json_parser_get_root(parser));
}

/*
 * One answer being waited for, and a clock beside it: `ticks` counts a
 * 100 ms timer on the daemon's own context, and `ticks_at_answer` is
 * where it stood when the answer came.  A main loop held by the
 * evaluation does not tick.
 */
typedef struct {
	gboolean  done;
	guint     ticks;
	guint     ticks_at_answer;
	JsonNode *reply;
	GError   *error;
} Probe;

static void
probe_clear(
	Probe *probe
){
	g_clear_pointer(&probe->reply, json_node_unref);
	g_clear_error(&probe->error);
	memset(probe, 0, sizeof(*probe));
}

static gboolean
on_probe_tick(
	gpointer data
){
	Probe *probe = data;

	probe->ticks++;

	return G_SOURCE_CONTINUE;
}

static void
on_client_answer(
	GObject      *source,
	GAsyncResult *result,
	gpointer      data
){
	Probe *probe = data;

	probe->reply = clawt_client_request_finish(CLAWT_CLIENT(source), result,
	                                           &probe->error);
	probe->ticks_at_answer = probe->ticks;
	probe->done = TRUE;
}

static void
on_runner_answer(
	GObject      *source,
	GAsyncResult *result,
	gpointer      data
){
	Probe *probe = data;

	probe->reply = clawt_routine_runner_test_finish(
		CLAWT_ROUTINE_RUNNER(source), result, &probe->error);
	probe->ticks_at_answer = probe->ticks;
	probe->done = TRUE;
}

/* Runs the daemon's context until @probe is answered, or fails. */
static void
wait_for(
	Fixture *fixture,
	Probe   *probe,
	gint     seconds
){
	gint64 deadline = g_get_monotonic_time() + seconds * G_TIME_SPAN_SECOND;

	while (!probe->done && g_get_monotonic_time() < deadline)
		g_main_context_iteration(fixture->context, TRUE);

	g_assert_true(probe->done);
}

static GSource *
start_ticking(
	Fixture *fixture,
	Probe   *probe
){
	GSource *tick = g_timeout_source_new(100);

	g_source_set_callback(tick, on_probe_tick, probe, NULL);
	g_source_attach(tick, fixture->context);

	return tick;
}

/* clawtilla_routine_test as @agent over tool.rpc, as clawtilla-mcp-server sends it. */
static JsonNode *
tool_rpc_payload(
	const gchar *agent,
	const gchar *token,
	const gchar *arguments
){
	g_autofree gchar *text = g_strdup_printf(
		"{\"agent\": \"%s\", \"token\": \"%s\", \"request\": "
		"{\"jsonrpc\": \"2.0\", \"id\": 3, \"method\": \"tools/call\", "
		"\"params\": {\"name\": \"clawtilla_routine_test\", "
		"\"arguments\": %s}}}",
		agent, token, arguments);

	return parse_json(text);
}

/* The text of a tool.rpc answer. */
static gchar *
tool_rpc_text(
	JsonNode *reply,
	gboolean *is_error
){
	JsonNode *response = json_object_get_member(json_node_get_object(reply),
	                                            "response");

	g_assert_nonnull(response);

	return tool_text(response, is_error);
}

#define SLEEP_TWO \
	"{\"kind\": \"command\", \"command\": \"sleep 2\", \"timeout\": 30}"

/*
 * routine.test and clawtilla_routine_test evaluate on a worker: a
 * command leaf that sleeps two seconds is answered after two seconds,
 * and the daemon's loop goes on ticking the whole time.  On 5ebf9df0
 * both evaluated in the handler, on the loop, and the timer stood still
 * until the answer had been sent.
 */
static void
test_routine_test_leaves_the_loop_running(void)
{
	Fixture fixture;
	g_autoptr(ClawtClient) client = NULL;
	g_autofree gchar *token = NULL;
	g_autofree gchar *text = NULL;
	Probe probe = { 0 };
	GSource *tick;
	gboolean is_error = TRUE;

	fixture_setup(&fixture);
	give_computer(&fixture, "worker");
	token = write_agent_token(&fixture, "worker");
	client = connect_client(&fixture);
	tick = start_ticking(&fixture, &probe);

	/* the operator's verb */
	clawt_client_request_async(
		client, "routine.test",
		parse_json("{\"agent\": \"worker\", \"when\": " SLEEP_TWO "}"),
		NULL, on_client_answer, &probe);
	wait_for(&fixture, &probe, 30);
	g_assert_no_error(probe.error);
	g_assert_nonnull(probe.reply);
	g_assert_cmpstr(result_of(probe.reply), ==, "true");
	g_assert_false(json_object_get_boolean_member(
		json_node_get_object(probe.reply), "fired"));
	g_assert_cmpuint(probe.ticks_at_answer, >=, 8);

	/* the agent's tool, the way clawtilla-mcp-server reaches it */
	probe_clear(&probe);
	clawt_client_request_async(
		client, "tool.rpc",
		tool_rpc_payload("worker", token, "{\"when\": " SLEEP_TWO "}"),
		NULL, on_client_answer, &probe);
	wait_for(&fixture, &probe, 30);
	g_assert_no_error(probe.error);
	text = tool_rpc_text(probe.reply, &is_error);
	g_assert_false(is_error);
	g_assert_nonnull(strstr(text, "result: true"));
	g_assert_nonnull(strstr(text, "woke nobody"));
	g_assert_cmpuint(probe.ticks_at_answer, >=, 8);

	g_source_destroy(tick);
	g_source_unref(tick);
	probe_clear(&probe);
	clawt_client_disconnect(client);
	fixture_teardown(&fixture);
}

#define SLEEP_THREE \
	"{\"kind\": \"command\", \"command\": \"sleep 3\", \"timeout\": 30}"

static void
start_runner_test(
	Fixture     *fixture,
	const gchar *agent,
	const gchar *when,
	Probe       *probe
){
	g_autoptr(JsonNode) tree = parse_json(when);

	clawt_routine_runner_test_async(fixture->daemon->routines, NULL, tree,
	                                agent, NULL, on_runner_answer, probe);
}

/*
 * One test at a time per agent, CLAWT_ROUTINE_TEST_MAX in all, and over
 * either limit a plain refusal at once -- never a queue.  The refusal
 * reaches an IPC client as the error frame.
 */
static void
test_routine_tests_are_capped(void)
{
	Fixture fixture;
	g_autoptr(ClawtClient) client = NULL;
	static const gchar *const agents[] = {
		"worker", "chief", "free", "spare-a", "spare-b"
	};
	Probe running[4];
	Probe refused = { 0 };
	guint i;

	G_STATIC_ASSERT(CLAWT_ROUTINE_TEST_MAX == 4);

	fixture_setup(&fixture);

	for (i = 0; i < G_N_ELEMENTS(agents); i++)
		give_computer(&fixture, agents[i]);

	client = connect_client(&fixture);
	memset(running, 0, sizeof(running));

	/* the first as worker is running; a second as worker is refused */
	start_runner_test(&fixture, "worker", SLEEP_THREE, &running[0]);
	g_assert_cmpuint(clawt_routine_runner_tests_running(
		fixture.daemon->routines), ==, 1);

	start_runner_test(&fixture, "worker", SLEEP_THREE, &refused);
	wait_for(&fixture, &refused, 5);
	g_assert_null(refused.reply);
	g_assert_error(refused.error, CLAWT_ERROR, CLAWT_ERROR_LOOP_LIMIT);
	g_assert_nonnull(strstr(refused.error->message,
	                        "one at a time per agent"));
	g_assert_false(running[0].done);

	/* and over IPC, as the error frame */
	probe_clear(&refused);
	clawt_client_request_async(
		client, "routine.test",
		parse_json("{\"agent\": \"worker\", \"when\": " SLEEP_THREE "}"),
		NULL, on_client_answer, &refused);
	wait_for(&fixture, &refused, 5);
	g_assert_null(refused.reply);
	g_assert_nonnull(refused.error);
	g_assert_nonnull(strstr(refused.error->message,
	                        "one at a time per agent"));
	g_assert_false(running[0].done);

	/* three more agents fill the daemon; a fifth is refused */
	for (i = 1; i < 4; i++)
		start_runner_test(&fixture, agents[i], SLEEP_THREE, &running[i]);

	g_assert_cmpuint(clawt_routine_runner_tests_running(
		fixture.daemon->routines), ==, CLAWT_ROUTINE_TEST_MAX);

	probe_clear(&refused);
	start_runner_test(&fixture, "spare-b", SLEEP_THREE, &refused);
	wait_for(&fixture, &refused, 5);
	g_assert_error(refused.error, CLAWT_ERROR, CLAWT_ERROR_LOOP_LIMIT);
	g_assert_nonnull(strstr(refused.error->message,
	                        "4 routine tests are already running"));

	/* every one that ran answers; then there is room again */
	for (i = 0; i < 4; i++) {
		wait_for(&fixture, &running[i], 30);
		g_assert_no_error(running[i].error);
		g_assert_cmpstr(result_of(running[i].reply), ==, "true");
		probe_clear(&running[i]);
	}

	g_assert_cmpuint(clawt_routine_runner_tests_running(
		fixture.daemon->routines), ==, 0);

	probe_clear(&refused);
	start_runner_test(&fixture, "spare-b",
	                  "{\"kind\": \"command\", \"command\": \"true\"}",
	                  &refused);
	wait_for(&fixture, &refused, 30);
	g_assert_no_error(refused.error);
	g_assert_cmpstr(result_of(refused.reply), ==, "true");

	probe_clear(&refused);
	clawt_client_disconnect(client);
	fixture_teardown(&fixture);
}

/* Whether any process here has @marker in its command line. */
static gboolean
process_with(
	const gchar *marker
){
	g_autoptr(GDir) proc = g_dir_open("/proc", 0, NULL);
	const gchar *name;

	if (proc == NULL)
		return FALSE;

	while ((name = g_dir_read_name(proc)) != NULL) {
		g_autofree gchar *path = NULL;
		g_autofree gchar *cmdline = NULL;
		gsize length = 0;
		gsize i;

		if (!g_ascii_isdigit(name[0]))
			continue;

		path = g_build_filename("/proc", name, "cmdline", NULL);

		if (!g_file_get_contents(path, &cmdline, &length, NULL))
			continue;

		for (i = 0; i + 1 < length; i++) {
			if (cmdline[i] == '\0')
				cmdline[i] = ' ';
		}

		if (strstr(cmdline, marker) != NULL)
			return TRUE;
	}

	return FALSE;
}

/* SIGKILL anything whose command line still carries @marker.  A failed
 * assertion must not leave the background sleep this test starts. */
static void
kill_marked(
	const gchar *marker
){
	g_autoptr(GDir) proc = g_dir_open("/proc", 0, NULL);
	const gchar *name;

	if (proc == NULL)
		return;

	while ((name = g_dir_read_name(proc)) != NULL) {
		g_autofree gchar *path = NULL;
		g_autofree gchar *cmdline = NULL;
		gsize length = 0;
		gsize i;

		if (!g_ascii_isdigit(name[0]))
			continue;

		path = g_build_filename("/proc", name, "cmdline", NULL);

		if (!g_file_get_contents(path, &cmdline, &length, NULL))
			continue;

		for (i = 0; i + 1 < length; i++) {
			if (cmdline[i] == '\0')
				cmdline[i] = ' ';
		}

		if (strstr(cmdline, marker) != NULL)
			kill((pid_t)g_ascii_strtoll(name, NULL, 10), SIGKILL);
	}
}

/* Runs the daemon's context until @marker is (or is not) running. */
static gboolean
wait_for_process(
	Fixture     *fixture,
	const gchar *marker,
	gboolean     running,
	gint         seconds
){
	gint64 deadline = g_get_monotonic_time() + seconds * G_TIME_SPAN_SECOND;

	while (process_with(marker) != running) {
		if (g_get_monotonic_time() >= deadline)
			return FALSE;

		g_main_context_iteration(fixture->context, FALSE);
		g_usleep(20 * 1000);
	}

	return TRUE;
}

/*
 * The daemon stops with a routine.test in flight.  The stop cancels the
 * check and waits for its worker, well inside the drain's five seconds
 * (past them the drain warns, and a warning fails this suite).  The
 * test's answer is handed back after the daemon has been freed and
 * touches only the runner, which its task holds, and the reply it
 * holds.
 *
 * Its bounds are wall-clock -- the stop under four seconds, the drain's
 * five before it warns, the sleep seen within ten -- and a loaded
 * machine breaks them: it aborted in the parallel suite and passed
 * alone every time (VENTURE #497).  So it runs alone after the rest.
 *
 * clawt-test: serial /condition-daemon/test-shutdown
 */
static void
test_routine_test_survives_shutdown(void)
{
	Fixture fixture;
	g_autoptr(ClawtClient) client = NULL;
	g_autofree gchar *marker = NULL;
	g_autofree gchar *payload = NULL;
	g_autoptr(ClawtRoutineRunner) runner = NULL;
	Probe probe = { 0 };
	gint64 started;
	gint64 elapsed_ms;

	fixture_setup(&fixture);
	give_computer(&fixture, "worker");
	client = connect_client(&fixture);

	/* a number of seconds nothing else here is sleeping for */
	marker = g_strdup_printf("41.%06u", (guint)g_random_int_range(0, 999999));
	payload = g_strdup_printf(
		"{\"agent\": \"worker\", \"when\": {\"kind\": \"command\", "
		"\"command\": \"sleep %s\", \"timeout\": 60}}", marker);
	clawt_client_request_async(client, "routine.test", parse_json(payload),
	                           NULL, on_client_answer, &probe);
	g_assert_true(wait_for_process(&fixture, marker, TRUE, 10));
	g_assert_false(probe.done);

	/* kept past the daemon, as the test's own task would keep it */
	runner = g_object_ref(fixture.daemon->routines);

	started = g_get_monotonic_time();
	clawt_daemon_stop(fixture.daemon);
	clawt_test_daemon_stopped();
	elapsed_ms = (g_get_monotonic_time() - started) / 1000;
	g_assert_cmpint(elapsed_ms, <, 4000);
	g_assert_cmpuint(clawt_routine_runner_tests_running(runner), <=, 1);

	/*
	 * Not asserted: that the sleep is gone.  A host computer's exec
	 * stops *waiting* at a cancel and leaves its child to finish
	 * (clawt-host-computer.c, on_caller_cancelled()); that is the
	 * computer's behaviour for every caller, not this check's.
	 */

	/* the daemon goes; whatever was still queued for it runs after */
	g_clear_object(&fixture.daemon);

	{
		gint64 deadline = g_get_monotonic_time() + 5 * G_TIME_SPAN_SECOND;

		while (g_get_monotonic_time() < deadline &&
		       clawt_routine_runner_tests_running(runner) > 0)
			g_main_context_iteration(fixture.context, FALSE);
	}

	g_assert_cmpuint(clawt_routine_runner_tests_running(runner), ==, 0);

	clawt_client_disconnect(client);
	probe_clear(&probe);
	fixture_teardown(&fixture);
}

/* ── command and script_file on a pod computer (G3a) ─────────────── */

/*
 * The sniff used to see argv[0] == timeout and skip the outer wrap.
 * A command leaf whose command is itself `timeout --kill-after=86400`
 * must still get the outer timeout.  Crispy is the one caller that
 * says it is already wrapped, and that case is the next test.
 */
static void
test_a_timeout_command_still_gets_the_outer_wrap(void)
{
	static const gchar *const argv[] = {
		"timeout", "--kill-after=86400", "86400", "sleep", "86400", NULL
	};
	g_autoptr(ClawtComputer) pod = NULL;
	g_autoptr(GPtrArray) wrapped = NULL;
	guint deadline = 0;
	gboolean added = FALSE;

	pod = clawt_distrobox_computer_new("scribe", NULL, NULL);
	wrapped = clawt_daemon_condition_exec_argv(pod, argv, FALSE, 30,
	                                           &deadline, &added);
	g_assert_true(added);
	g_assert_cmpstr(g_ptr_array_index(wrapped, 0), ==, "timeout");
	g_assert_cmpstr(g_ptr_array_index(wrapped, 1), ==, "--kill-after=2");
	g_assert_cmpstr(g_ptr_array_index(wrapped, 3), ==, "bash");
	g_assert_cmpstr(g_ptr_array_index(wrapped, 4), ==, "-c");
	g_assert_cmpstr(g_ptr_array_index(wrapped, 6), ==, "bash");
	g_assert_cmpstr(g_ptr_array_index(wrapped, 7), ==, "timeout");
	g_assert_cmpstr(g_ptr_array_index(wrapped, 8), ==, "--kill-after=86400");
	g_assert_cmpuint(deadline, ==, 30 + 2 + 10);
}

/*
 * A container's or a distrobox's exec runs to completion; the daemon's
 * deadline only stops waiting.  So on those two the argv is wrapped in
 * timeout --kill-after=2 N bash -c SUPERVISOR bash, and the daemon
 * waits N + 12 seconds.  SUPERVISOR SIGKILLs every descendant when
 * the command returns, and again if the deadline's TERM arrives
 * first.  A host computer kills its
 * own child and runs the argv as
 * it stands.  Crispy passes already-wrapped and is not wrapped twice.
 */
static void
test_pod_commands_are_killed_on_the_computer(void)
{
	static const gchar *const argv[] = { "sleep", "5", NULL };
	static const gchar *const crispy[] = {
		"timeout", "--kill-after=2", "20", "crispy", "--no-config", NULL
	};
	g_autoptr(ClawtComputer) pod = NULL;
	g_autoptr(ClawtComputer) host = NULL;
	g_autoptr(ClawtSandbox) sandbox = NULL;
	g_autoptr(GPtrArray) wrapped = NULL;
	g_autofree gchar *dir = NULL;
	guint deadline = 0;
	gboolean added = FALSE;

	pod = clawt_distrobox_computer_new("scribe", NULL, NULL);
	wrapped = clawt_daemon_condition_exec_argv(pod, argv, FALSE, 30,
	                                           &deadline, &added);
	g_assert_true(added);
	g_assert_cmpuint(deadline, ==, 30 + 2 + 10);
	g_assert_cmpuint(wrapped->len, ==, 10);
	g_assert_cmpstr(g_ptr_array_index(wrapped, 0), ==, "timeout");
	g_assert_cmpstr(g_ptr_array_index(wrapped, 1), ==, "--kill-after=2");
	g_assert_cmpstr(g_ptr_array_index(wrapped, 2), ==, "30");
	g_assert_cmpstr(g_ptr_array_index(wrapped, 3), ==, "bash");
	g_assert_cmpstr(g_ptr_array_index(wrapped, 7), ==, "sleep");
	g_assert_cmpstr(g_ptr_array_index(wrapped, 8), ==, "5");
	g_assert_null(g_ptr_array_index(wrapped, 9));
	g_clear_pointer(&wrapped, g_ptr_array_unref);

	wrapped = clawt_daemon_condition_exec_argv(pod, crispy, TRUE, 32,
	                                           &deadline, &added);
	g_assert_false(added);
	g_assert_cmpuint(deadline, ==, 32);
	g_assert_cmpstr(g_ptr_array_index(wrapped, 0), ==, "timeout");
	g_assert_cmpstr(g_ptr_array_index(wrapped, 3), ==, "crispy");
	g_clear_pointer(&wrapped, g_ptr_array_unref);

	dir = g_dir_make_tmp("clawt-cond-pod-XXXXXX", NULL);
	sandbox = clawt_sandbox_new(CLAWT_CONFINE_WORKSPACE, dir);
	host = clawt_host_computer_new("scribe", sandbox);
	wrapped = clawt_daemon_condition_exec_argv(host, argv, FALSE, 30,
	                                           &deadline, &added);
	g_assert_false(added);
	g_assert_cmpuint(deadline, ==, 30);
	g_assert_cmpuint(wrapped->len, ==, 3);
	g_assert_cmpstr(g_ptr_array_index(wrapped, 0), ==, "sleep");
	g_clear_pointer(&wrapped, g_ptr_array_unref);

	clawt_test_remove_tree(dir);
}

/*
 * The wrapped argv, really run: a command that would sleep for a minute
 * is gone at the two-second timeout, with timeout's own 124, long before
 * the daemon's 14-second backstop.  Run on a host computer, because
 * that is the computer this machine has; the argv is the one a
 * distrobox is given.
 */
static void
test_the_wrapped_command_is_really_gone(void)
{
	g_autofree gchar *timeout_bin = g_find_program_in_path("timeout");
	g_autofree gchar *marker = NULL;
	g_autofree gchar *dir = NULL;
	g_autoptr(ClawtComputer) pod = NULL;
	g_autoptr(ClawtComputer) host = NULL;
	g_autoptr(ClawtSandbox) sandbox = NULL;
	g_autoptr(GPtrArray) wrapped = NULL;
	g_autoptr(ClawtExecResult) result = NULL;
	g_autoptr(GError) error = NULL;
	const gchar *argv[3];
	guint deadline = 0;
	gboolean added = FALSE;
	gint64 started;
	gint64 elapsed_ms;

	if (timeout_bin == NULL) {
		g_test_skip("timeout is not installed here");
		return;
	}

	marker = g_strdup_printf("57.%06u", (guint)g_random_int_range(0, 999999));
	argv[0] = "sleep";
	argv[1] = marker;
	argv[2] = NULL;

	pod = clawt_distrobox_computer_new("scribe", NULL, NULL);
	wrapped = clawt_daemon_condition_exec_argv(pod, argv, FALSE, 2,
	                                           &deadline, &added);
	g_assert_true(added);

	/*
	 * No confinement.  The wrap reads /proc to find timeout's process
	 * group, and a workspace sandbox refuses that path in an argument.
	 * The argv is still the one a distrobox is given; this host only
	 * runs it.
	 */
	dir = g_dir_make_tmp("clawt-cond-kill-XXXXXX", NULL);
	sandbox = clawt_sandbox_new(CLAWT_CONFINE_NONE, dir);
	host = clawt_host_computer_new("scribe", sandbox);
	g_assert_true(clawt_computer_start(host, NULL));

	started = g_get_monotonic_time();
	result = clawt_computer_exec(host, (const gchar *const *)wrapped->pdata,
	                             dir, deadline, NULL, &error);
	elapsed_ms = (g_get_monotonic_time() - started) / 1000;
	g_assert_no_error(error);
	g_assert_nonnull(result);
	g_assert_cmpint(clawt_exec_result_get_exit_status(result), ==, 124);
	g_assert_cmpint(elapsed_ms, >=, 1900);
	g_assert_cmpint(elapsed_ms, <, 12000);
	g_assert_false(process_with(marker));

	clawt_test_remove_tree(dir);
}

/*
 * timeout signals the group only when its own deadline fires.  A
 * command that returns at once after backgrounding a child
 * (`bash -c 'sleep 42 &'`) used to leave that child running, because
 * the outer timeout returned success and never signalled.  The wrapped
 * argv has to end the group when the command returns.  Run on a host
 * computer: that is the one this machine has, and the argv is the one
 * a distrobox is given.
 */
static void
test_a_background_child_dies_when_the_wrap_returns(void)
{
	g_autofree gchar *timeout_bin = g_find_program_in_path("timeout");
	g_autofree gchar *bash_bin = g_find_program_in_path("bash");
	g_autofree gchar *marker = NULL;
	g_autofree gchar *script = NULL;
	g_autofree gchar *dir = NULL;
	g_autoptr(ClawtComputer) pod = NULL;
	g_autoptr(ClawtComputer) host = NULL;
	g_autoptr(ClawtSandbox) sandbox = NULL;
	g_autoptr(GPtrArray) wrapped = NULL;
	g_autoptr(ClawtExecResult) result = NULL;
	g_autoptr(GError) error = NULL;
	const gchar *argv[4];
	guint deadline = 0;
	gboolean added = FALSE;
	gboolean alive;
	gint64 until;

	if (timeout_bin == NULL || bash_bin == NULL) {
		g_test_skip("timeout or bash is not installed here");
		return;
	}

	/*
	 * The redirect is the sleep's own, and it is a relative name: the
	 * host computer refuses an argument that names a path outside the
	 * workspace, and /dev/null is one.  Without a redirect the orphan
	 * keeps the exec pipes open and the call hits its deadline instead
	 * of returning the command's status.
	 */
	marker = g_strdup_printf("84.%06u",
	                         (guint)g_random_int_range(0, 999999));
	script = g_strdup_printf("sleep %s >out 2>&1 &", marker);
	argv[0] = "bash";
	argv[1] = "-c";
	argv[2] = script;
	argv[3] = NULL;

	pod = clawt_distrobox_computer_new("scribe", NULL, NULL);
	wrapped = clawt_daemon_condition_exec_argv(pod, argv, FALSE, 30,
	                                           &deadline, &added);
	g_assert_true(added);

	/*
	 * No confinement.  REAP reads /proc, and a workspace sandbox
	 * refuses that path in an argument.  The argv is still the one a
	 * distrobox is given; this host only runs it.
	 */
	dir = g_dir_make_tmp("clawt-cond-reap-XXXXXX", NULL);
	sandbox = clawt_sandbox_new(CLAWT_CONFINE_NONE, dir);
	host = clawt_host_computer_new("scribe", sandbox);
	g_assert_true(clawt_computer_start(host, NULL));

	result = clawt_computer_exec(host, (const gchar *const *)wrapped->pdata,
	                             dir, deadline, NULL, &error);

	until = g_get_monotonic_time() + 500 * G_TIME_SPAN_MILLISECOND;

	while (process_with(marker) && g_get_monotonic_time() < until)
		g_usleep(20 * 1000);

	alive = process_with(marker);

	if (alive)
		kill_marked(marker);

	g_assert_no_error(error);
	g_assert_nonnull(result);
	g_assert_cmpint(clawt_exec_result_get_exit_status(result), ==, 0);
	g_assert_false(alive);
	clawt_test_remove_tree(dir);
}

/*
 * Run the argv a distrobox is given, on this host with no confinement,
 * and say whether @marker is still in any command line once that
 * returns.  A survivor is killed before the assertion, so a failure
 * does not leave the sleep behind.
 */
static void
assert_wrap_reaps(const gchar *const *argv, guint timeout_seconds,
                  gint expect_exit, const gchar *marker)
{
	g_autofree gchar *dir = NULL;
	g_autoptr(ClawtComputer) pod = NULL;
	g_autoptr(ClawtComputer) host = NULL;
	g_autoptr(ClawtSandbox) sandbox = NULL;
	g_autoptr(GPtrArray) wrapped = NULL;
	g_autoptr(ClawtExecResult) result = NULL;
	g_autoptr(GError) error = NULL;
	guint deadline = 0;
	gboolean added = FALSE;
	gboolean alive;
	gint64 until;

	pod = clawt_distrobox_computer_new("scribe", NULL, NULL);
	wrapped = clawt_daemon_condition_exec_argv(pod, argv, FALSE,
	                                           timeout_seconds, &deadline,
	                                           &added);
	g_assert_true(added);

	dir = g_dir_make_tmp("clawt-cond-reap4-XXXXXX", NULL);
	sandbox = clawt_sandbox_new(CLAWT_CONFINE_NONE, dir);
	host = clawt_host_computer_new("scribe", sandbox);
	g_assert_true(clawt_computer_start(host, NULL));

	result = clawt_computer_exec(host, (const gchar *const *)wrapped->pdata,
	                             dir, deadline, NULL, &error);
	g_assert_no_error(error);
	g_assert_nonnull(result);
	g_assert_cmpint(clawt_exec_result_get_exit_status(result), ==,
	                expect_exit);

	until = g_get_monotonic_time() + 1500 * G_TIME_SPAN_MILLISECOND;

	while (process_with(marker) && g_get_monotonic_time() < until)
		g_usleep(20 * 1000);

	alive = process_with(marker);

	if (alive)
		kill_marked(marker);

	clawt_test_remove_tree(dir);

	if (alive)
		g_error("SURVIVED marker %s", marker);
}

/* setsid changes the group. A same-pgid TERM does not reach it. */
static void
test_a_setsid_child_dies_when_the_wrap_returns(void)
{
	g_autofree gchar *marker = NULL;
	g_autofree gchar *script = NULL;
	const gchar *argv[4];

	if (!have_program("setsid") ||
	    !have_program("python3")) {
		g_test_skip("setsid or python3 is not installed here");
		return;
	}

	marker = g_strdup_printf("91.%06u",
	                         (guint)g_random_int_range(0, 999999));
	script = g_strdup_printf("setsid sleep %s >out 2>&1 &", marker);
	argv[0] = "bash";
	argv[1] = "-c";
	argv[2] = script;
	argv[3] = NULL;

	assert_wrap_reaps(argv, 30, 0, marker);
}

/* SIG_IGN survives the TERM. Only SIGKILL reaches it. */
static void
test_a_term_ignoring_child_dies_when_the_wrap_returns(void)
{
	g_autofree gchar *marker = NULL;
	g_autofree gchar *code = NULL;
	const gchar *argv[4];

	if (!have_program("python3")) {
		g_test_skip("python3 is not installed here");
		return;
	}

	marker = g_strdup_printf("92.%06u",
	                         (guint)g_random_int_range(0, 999999));
	code = g_strdup_printf(
		"import os, signal\n"
		"signal.signal(signal.SIGTERM, signal.SIG_IGN)\n"
		"pid = os.fork()\n"
		"if pid == 0:\n"
		"    signal.signal(signal.SIGTERM, signal.SIG_IGN)\n"
		"    os.execvp('sleep', ['sleep', '%s'])\n"
		"os._exit(0)\n",
		marker);
	argv[0] = "python3";
	argv[1] = "-c";
	argv[2] = code;
	argv[3] = NULL;

	assert_wrap_reaps(argv, 30, 0, marker);
}

/*
 * The leaf argv is itself timeout.  GNU timeout 9.x calls setpgid on
 * itself before the fork, and the sleep stays in that group.  The
 * inner timeout does not move the sleep.  The sleep is not in the
 * outer group, so the outer deadline's group kill misses it and the
 * supervisor has to kill descendants when that TERM arrives.
 */
static void
test_an_inner_timeout_dies_at_the_outer_deadline(void)
{
	g_autofree gchar *marker = NULL;
	const gchar *argv[6];
	gint64 started;
	gint64 elapsed_ms;

	marker = g_strdup_printf("93.%06u",
	                         (guint)g_random_int_range(0, 999999));
	argv[0] = "timeout";
	argv[1] = "--kill-after=30";
	argv[2] = "30";
	argv[3] = "sleep";
	argv[4] = marker;
	argv[5] = NULL;

	started = g_get_monotonic_time();
	assert_wrap_reaps(argv, 2, 124, marker);
	elapsed_ms = (g_get_monotonic_time() - started) / 1000;
	g_assert_cmpint(elapsed_ms, <, 12000);
}

/*
 * Crispy builds its own timeout and says it is already wrapped, so the
 * daemon must not wrap it again -- and that argv still has to reap.
 * Before the supervisor, index 3 is crispy and nothing walks descendants.
 */
static void
test_crispy_reaps_a_setsid_child(void)
{
	g_autoptr(JsonObject) fields = json_object_new();
	g_autoptr(GPtrArray) argv = NULL;
	g_autofree gchar *marker = NULL;
	g_autofree gchar *script = NULL;
	g_autofree gchar *dir = NULL;
	g_autoptr(ClawtComputer) host = NULL;
	g_autoptr(ClawtSandbox) sandbox = NULL;
	g_autoptr(ClawtExecResult) result = NULL;
	g_autoptr(GError) error = NULL;
	const gchar *reap;
	gboolean alive;
	gint64 until;
	guint deadline;

	json_object_set_string_member(fields, "code", "return 0;");
	argv = clawt_condition_crispy_argv(fields, 5);
	g_assert_cmpstr(g_ptr_array_index(argv, 0), ==, "timeout");
	g_assert_cmpstr(g_ptr_array_index(argv, 1), ==, "--kill-after=2");
	g_assert_cmpstr(g_ptr_array_index(argv, 3), ==, "bash");
	g_assert_cmpstr(g_ptr_array_index(argv, 4), ==, "-c");
	reap = g_ptr_array_index(argv, 5);
	g_assert_nonnull(reap);
	g_assert_nonnull(strstr(reap, "prctl"));
	g_assert_nonnull(strstr(reap, "KILL"));

	if (!have_program("setsid") ||
	    !have_program("python3")) {
		g_test_skip("setsid or python3 is not installed here");
		return;
	}

	marker = g_strdup_printf("94.%06u",
	                         (guint)g_random_int_range(0, 999999));
	script = g_strdup_printf("setsid sleep %s >out 2>&1 &", marker);
	/* timeout N bash -c REAP bash bash -c 'setsid ...' */
	{
		const gchar *full[] = {
			"timeout", "--kill-after=2", "30", "bash", "-c", reap,
			"bash", "bash", "-c", script, NULL
		};

		dir = g_dir_make_tmp("clawt-cond-crispy-reap-XXXXXX", NULL);
		sandbox = clawt_sandbox_new(CLAWT_CONFINE_NONE, dir);
		host = clawt_host_computer_new("scribe", sandbox);
		g_assert_true(clawt_computer_start(host, NULL));
		deadline = 30 + 2 + 10;
		result = clawt_computer_exec(host, full, dir, deadline, NULL,
		                             &error);
		g_assert_no_error(error);
		g_assert_nonnull(result);
		g_assert_cmpint(clawt_exec_result_get_exit_status(result), ==, 0);

		until = g_get_monotonic_time() + 1500 * G_TIME_SPAN_MILLISECOND;

		while (process_with(marker) && g_get_monotonic_time() < until)
			g_usleep(20 * 1000);

		alive = process_with(marker);

		if (alive)
			kill_marked(marker);
	}

	clawt_test_remove_tree(dir);

	if (alive)
		g_error("SURVIVED crispy marker %s", marker);
}


/*
 * A loop that ignores TERM and forks a setsid sleep every 10 ms.  The
 * sleeper's argv0 is the marker and its argument is 60, so a survivor
 * is still alive two seconds after the deadline.  The supervisor has
 * to exit 124: the command never returns, and a successful status
 * after killing survivors is the bug.  One quiet run does not show
 * the old one-shot race; that race needs a slow /proc walk, measured
 * outside this suite.
 */
static void
test_a_forking_setsid_loop_is_gone_after_the_deadline(void)
{
	g_autofree gchar *marker = NULL;
	g_autofree gchar *code = NULL;
	g_autofree gchar *dir = NULL;
	g_autoptr(ClawtComputer) pod = NULL;
	g_autoptr(ClawtComputer) host = NULL;
	g_autoptr(ClawtSandbox) sandbox = NULL;
	g_autoptr(GPtrArray) wrapped = NULL;
	g_autoptr(ClawtExecResult) result = NULL;
	g_autoptr(GError) error = NULL;
	const gchar *argv[4];
	guint deadline = 0;
	gboolean added = FALSE;
	gboolean alive;
	gint64 started;
	gint64 until;

	if (!have_program("python3")) {
		g_test_skip("python3 is not installed here");
		return;
	}

	marker = g_strdup_printf("clawt83f%06u",
	                         (guint)g_random_int_range(0, 999999));
	code = g_strdup_printf(
		"import os, signal, time\n"
		"signal.signal(signal.SIGTERM, signal.SIG_IGN)\n"
		"while True:\n"
		"    pid = os.fork()\n"
		"    if pid == 0:\n"
		"        os.setsid()\n"
		"        os.execvp(\"sleep\", [\"%s\", \"60\"])\n"
		"    time.sleep(0.01)\n",
		marker);
	argv[0] = "python3";
	argv[1] = "-c";
	argv[2] = code;
	argv[3] = NULL;

	pod = clawt_distrobox_computer_new("scribe", NULL, NULL);
	wrapped = clawt_daemon_condition_exec_argv(pod, argv, FALSE, 1,
	                                           &deadline, &added);
	g_assert_true(added);

	dir = g_dir_make_tmp("clawt-cond-fork-XXXXXX", NULL);
	sandbox = clawt_sandbox_new(CLAWT_CONFINE_NONE, dir);
	host = clawt_host_computer_new("scribe", sandbox);
	g_assert_true(clawt_computer_start(host, NULL));

	started = g_get_monotonic_time();
	result = clawt_computer_exec(host,
	                             (const gchar *const *)wrapped->pdata,
	                             dir, deadline, NULL, &error);

	until = started + (1 + 2) * G_TIME_SPAN_SECOND;

	while (g_get_monotonic_time() < until)
		g_usleep(50 * 1000);

	alive = process_with(marker);

	if (alive)
		kill_marked(marker);

	g_assert_no_error(error);
	g_assert_nonnull(result);
	g_assert_cmpint(clawt_exec_result_get_exit_status(result), ==, 124);
	clawt_test_remove_tree(dir);

	if (alive)
		g_error("SURVIVED fork marker %s", marker);
}

/*
 * No python3 on PATH: the supervisor refuses before it runs the
 * command.  run_on_computer() maps this exact sentence to ERROR.  A
 * shell fallback used to exec the command and leave every setsid child.
 */
static void
test_missing_python3_is_refused(void)
{
	const gchar *script = clawt_condition_reap_script();
	const gchar *argv[] = {
		"/usr/bin/bash", "-c", script,
		"bash", "true", NULL
	};
	const gchar *env[] = {
		"PATH=/no-such-python3",
		"HOME=/tmp",
		NULL
	};
	gchar *stdout_text = NULL;
	gchar *stderr_text = NULL;
	gint status = 0;
	GError *error = NULL;

	g_assert_nonnull(strstr(script, "CLONE_NEWPID"));
	g_assert_null(strstr(script, "set +e"));
	g_assert_true(g_file_test("/usr/bin/bash", G_FILE_TEST_IS_EXECUTABLE));
	g_assert_true(g_spawn_sync(NULL, (gchar **)argv, (gchar **)env,
	                           0, NULL, NULL,
	                           &stdout_text, &stderr_text, &status,
	                           &error));
	g_assert_no_error(error);
	g_assert_true(WIFEXITED(status));
	g_assert_cmpint(WEXITSTATUS(status), ==, 127);
	g_assert_nonnull(stdout_text);
	g_assert_nonnull(strstr(stdout_text,
	                        "python3 is not installed on this computer"));
	g_free(stdout_text);
	g_free(stderr_text);
}

/*
 * The user namespace maps this uid and this gid onto themselves.  A
 * root map ("0 <outside uid> 1") would make a distrobox leaf euid 0
 * while this container, already uid 0, would still print 0.  The map
 * text is what fails that regression here.  id -u and id -g must still
 * equal the values this process has, which is what the daemon passes
 * through on a non-zero uid.
 */
static void
test_the_leaf_keeps_the_daemon_uid_and_gid(void)
{
	g_autofree gchar *dir = NULL;
	g_autofree gchar *want_uid = NULL;
	g_autofree gchar *want_gid = NULL;
	g_autofree gchar *got_uid = NULL;
	g_autofree gchar *got_gid = NULL;
	g_autoptr(ClawtComputer) pod = NULL;
	g_autoptr(ClawtComputer) host = NULL;
	g_autoptr(ClawtSandbox) sandbox = NULL;
	g_autoptr(GPtrArray) uid_wrapped = NULL;
	g_autoptr(GPtrArray) gid_wrapped = NULL;
	g_autoptr(ClawtExecResult) uid_result = NULL;
	g_autoptr(ClawtExecResult) gid_result = NULL;
	g_autoptr(GError) error = NULL;
	const gchar *script;
	const gchar *argv_uid[3];
	const gchar *argv_gid[3];
	guint deadline = 0;
	gboolean added = FALSE;

	if (!have_program("python3") || !have_program("id")) {
		g_test_skip("python3 or id is not installed here");
		return;
	}

	script = clawt_condition_reap_script();
	g_assert_nonnull(strstr(script,
	                        "\"%d %d 1\\n\" % (outside_uid, outside_uid)"));
	g_assert_nonnull(strstr(script,
	                        "\"%d %d 1\\n\" % (outside_gid, outside_gid)"));
	g_assert_null(strstr(script, "\"0 %d 1\\n\" % outside_uid"));
	g_assert_null(strstr(script, "os.geteuid() != 0"));
	g_assert_nonnull(strstr(script, "os.geteuid() != outside_uid"));

	want_uid = g_strdup_printf("%u", (guint)getuid());
	want_gid = g_strdup_printf("%u", (guint)getgid());
	argv_uid[0] = "id";
	argv_uid[1] = "-u";
	argv_uid[2] = NULL;
	argv_gid[0] = "id";
	argv_gid[1] = "-g";
	argv_gid[2] = NULL;

	pod = clawt_distrobox_computer_new("scribe", NULL, NULL);
	uid_wrapped = clawt_daemon_condition_exec_argv(pod, argv_uid, FALSE, 30,
	                                               &deadline, &added);
	g_assert_true(added);
	added = FALSE;
	gid_wrapped = clawt_daemon_condition_exec_argv(pod, argv_gid, FALSE, 30,
	                                               &deadline, &added);
	g_assert_true(added);

	/*
	 * No confinement.  The supervisor reads /proc, and a workspace
	 * sandbox refuses that path in an argument.  The argv is still the
	 * one a distrobox is given; this host only runs it.
	 */
	dir = g_dir_make_tmp("clawt-cond-id-XXXXXX", NULL);
	sandbox = clawt_sandbox_new(CLAWT_CONFINE_NONE, dir);
	host = clawt_host_computer_new("scribe", sandbox);
	g_assert_true(clawt_computer_start(host, NULL));

	uid_result = clawt_computer_exec(host,
	                                 (const gchar *const *)uid_wrapped->pdata,
	                                 dir, deadline, NULL, &error);
	g_assert_no_error(error);
	g_assert_nonnull(uid_result);
	g_assert_cmpint(clawt_exec_result_get_exit_status(uid_result), ==, 0);
	g_assert_nonnull(clawt_exec_result_get_stdout(uid_result));
	got_uid = g_strdup(clawt_exec_result_get_stdout(uid_result));
	g_strchomp(got_uid);
	g_assert_cmpstr(got_uid, ==, want_uid);

	gid_result = clawt_computer_exec(host,
	                                 (const gchar *const *)gid_wrapped->pdata,
	                                 dir, deadline, NULL, &error);
	g_assert_no_error(error);
	g_assert_nonnull(gid_result);
	g_assert_cmpint(clawt_exec_result_get_exit_status(gid_result), ==, 0);
	g_assert_nonnull(clawt_exec_result_get_stdout(gid_result));
	got_gid = g_strdup(clawt_exec_result_get_stdout(gid_result));
	g_strchomp(got_gid);
	g_assert_cmpstr(got_gid, ==, want_gid);

	clawt_test_remove_tree(dir);
}

/*
 * The supervisor, the way the daemon starts it: bash -c SCRIPT bash
 * COMMAND...  @setup runs in the child before exec.  @extra_env is
 * NAME=VALUE entries added to this process environment.  Status is the
 * raw wait status.  The caller frees the two output strings.
 */
static gboolean
run_supervisor(
	const gchar *const    *command,
	const gchar *const    *extra_env,
	GSpawnChildSetupFunc   setup,
	gint                  *out_status,
	gchar                **out_stdout,
	gchar                **out_stderr,
	GError               **error
){
	const gchar *script;
	g_autoptr(GPtrArray) argv = NULL;
	gchar **env = NULL;
	gint status = 0;
	guint i;
	gboolean ok;

	if (out_status != NULL)
		*out_status = -1;

	if (out_stdout != NULL)
		*out_stdout = NULL;

	if (out_stderr != NULL)
		*out_stderr = NULL;

	script = clawt_condition_reap_script();
	argv = g_ptr_array_new();
	g_ptr_array_add(argv, (gpointer)"/usr/bin/bash");
	g_ptr_array_add(argv, (gpointer)"-c");
	g_ptr_array_add(argv, (gpointer)script);
	g_ptr_array_add(argv, (gpointer)"bash");

	for (i = 0; command != NULL && command[i] != NULL; i++)
		g_ptr_array_add(argv, (gpointer)command[i]);

	g_ptr_array_add(argv, NULL);

	env = g_get_environ();

	for (i = 0; extra_env != NULL && extra_env[i] != NULL; i++) {
		gchar *equals = strchr(extra_env[i], '=');
		g_autofree gchar *name = NULL;

		if (equals == NULL)
			continue;

		name = g_strndup(extra_env[i], (gsize)(equals - extra_env[i]));
		env = g_environ_setenv(env, name, equals + 1, TRUE);
	}

	ok = g_spawn_sync(NULL, (gchar **)argv->pdata, env, 0, setup, NULL,
	                  out_stdout, out_stderr, &status, error);
	g_strfreev(env);

	if (!ok)
		return FALSE;

	if (out_status != NULL)
		*out_status = status;

	return TRUE;
}

/* Refuse unshare(2).  The pid namespace path stays closed. */
static void
supervisor_block_unshare(
	gpointer user_data
){
	struct sock_filter filter[4];
	struct sock_fprog prog;

	(void)user_data;

	filter[0].code = BPF_LD | BPF_W | BPF_ABS;
	filter[0].jt = 0;
	filter[0].jf = 0;
	filter[0].k = 0;
	filter[1].code = BPF_JMP | BPF_JEQ | BPF_K;
	filter[1].jt = 0;
	filter[1].jf = 1;
	filter[1].k = SYS_unshare;
	filter[2].code = BPF_RET | BPF_K;
	filter[2].jt = 0;
	filter[2].jf = 0;
	filter[2].k = SECCOMP_RET_ERRNO | EPERM;
	filter[3].code = BPF_RET | BPF_K;
	filter[3].jt = 0;
	filter[3].jf = 0;
	filter[3].k = SECCOMP_RET_ALLOW;
	prog.len = 4;
	prog.filter = filter;

	if (prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0) != 0)
		_exit(96);

	if (prctl(PR_SET_SECCOMP, SECCOMP_MODE_FILTER, &prog) != 0)
		_exit(96);
}

/*
 * The fallback, not the pid namespace.  unshare is refused, so a
 * backgrounded helper is reparented to the subreaper.  One that has
 * already exited is a zombie with this process as its parent.  The
 * leaf status has to come back unchanged, and a helper that is still
 * running has to be gone.
 */
static void
test_fallback_keeps_a_background_helper_status(void)
{
	const gchar *exited[] = {
		"bash", "-c", "(true &); exit 3", NULL
	};
	g_autofree gchar *marker = NULL;
	g_autofree gchar *live = NULL;
	const gchar *live_argv[4];
	gchar *stdout_text = NULL;
	gchar *stderr_text = NULL;
	gint status = 0;
	GError *error = NULL;
	gboolean alive;
	gint64 until;

	if (!have_program("python3")) {
		g_test_skip("python3 is not installed here");
		return;
	}

	g_assert_true(run_supervisor(exited, NULL, supervisor_block_unshare,
	                             &status, &stdout_text, &stderr_text,
	                             &error));
	g_assert_no_error(error);
	g_assert_true(WIFEXITED(status));

	if (WEXITSTATUS(status) == 96) {
		g_test_skip("seccomp filter could not be installed");
		g_free(stdout_text);
		g_free(stderr_text);
		return;
	}

	g_assert_cmpint(WEXITSTATUS(status), ==, 3);
	g_free(stdout_text);
	g_free(stderr_text);
	stdout_text = NULL;
	stderr_text = NULL;

	marker = g_strdup_printf("clawt83z%06u",
	                         (guint)g_random_int_range(0, 999999));
	live = g_strdup_printf("sleep %s >/dev/null 2>&1 & exit 0", marker);
	live_argv[0] = "bash";
	live_argv[1] = "-c";
	live_argv[2] = live;
	live_argv[3] = NULL;
	status = 0;
	g_assert_true(run_supervisor(live_argv, NULL, supervisor_block_unshare,
	                             &status, &stdout_text, &stderr_text,
	                             &error));
	g_assert_no_error(error);
	g_assert_true(WIFEXITED(status));
	g_assert_cmpint(WEXITSTATUS(status), ==, 0);

	until = g_get_monotonic_time() + 500 * G_TIME_SPAN_MILLISECOND;

	while (process_with(marker) && g_get_monotonic_time() < until)
		g_usleep(20 * 1000);

	alive = process_with(marker);

	if (alive)
		kill_marked(marker);

	g_free(stdout_text);
	g_free(stderr_text);

	if (alive)
		g_error("SURVIVED fallback marker %s", marker);
}

/*
 * Python put into the supervisor's own program after its imports, so a
 * test meets on purpose what a busy machine meets by chance.  No quote
 * character of the shell's may appear in either.
 *
 * No child cgroup: with one, cgroup.kill has taken every helper before
 * the scan of /proc looks, and which of the two runs depends on where
 * the suite was started.
 */
static const gchar *const NO_CGROUP_PRELUDE =
	"def refuse_mkdir(path, *args):\n"
	"    raise PermissionError(1, \"refused by the test\", path)\n"
	"os.mkdir = refuse_mkdir\n";

/*
 * The first open() of a /proc/PID/status is answered with the file of a
 * process that was open when it was killed and reaped, so the read that
 * follows is the kernel's own ESRCH (VENTURE #928).  Every later open()
 * is the real one.
 */
static const gchar *const VANISH_PRELUDE =
	"import builtins, re\n"
	"real_open = builtins.open\n"
	"vanished = []\n"
	"def open(path, *args, **named):\n"
	"    if vanished or not re.match(\"/proc/[0-9]+/status$\", str(path)):\n"
	"        return real_open(path, *args, **named)\n"
	"    victim = os.fork()\n"
	"    if victim == 0:\n"
	"        signal.pause()\n"
	"        os._exit(0)\n"
	"    vanished.append(victim)\n"
	"    handle = real_open(\"/proc/%d/status\" % victim, *args, **named)\n"
	"    os.kill(victim, signal.SIGKILL)\n"
	"    os.waitpid(victim, 0)\n"
	"    return handle\n";

/*
 * Runs @command (a bash command line) under the supervisor's /proc scan
 * with @prelude in its program.  FALSE when the test was skipped.
 */
static gboolean
run_patched_scan(
	const gchar  *prelude,
	const gchar  *command,
	gint         *exit_status,
	gchar       **stderr_text
){
	static const gchar *const IMPORTS =
		"import ctypes, os, signal, sys, time\n";
	const gchar *script = clawt_condition_reap_script();
	const gchar *after = strstr(script, IMPORTS);
	g_autofree gchar *patched = NULL;
	g_autoptr(GError) error = NULL;
	g_auto(GStrv) env = NULL;
	const gchar *argv[8];
	gint status = 0;

	if (!have_program("python3")) {
		g_test_skip("python3 is not installed here");
		return FALSE;
	}

	g_assert_nonnull(after);
	after += strlen(IMPORTS);
	patched = g_strdup_printf("%.*s%s%s%s", (gint)(after - script), script,
	                          NO_CGROUP_PRELUDE, prelude, after);

	argv[0] = "/usr/bin/bash";
	argv[1] = "-c";
	argv[2] = patched;
	argv[3] = "bash";
	argv[4] = "bash";
	argv[5] = "-c";
	argv[6] = command;
	argv[7] = NULL;

	/* A strict locale, as a computer's own usually is. */
	env = g_environ_setenv(g_get_environ(), "LC_ALL", "C.UTF-8", TRUE);

	g_assert_true(g_spawn_sync(NULL, (gchar **)argv, env, 0,
	                           supervisor_block_unshare, NULL, NULL,
	                           stderr_text, &status, &error));
	g_assert_no_error(error);
	g_assert_true(WIFEXITED(status));

	if (WEXITSTATUS(status) == 96) {
		g_test_skip("seccomp filter could not be installed");
		return FALSE;
	}

	*exit_status = WEXITSTATUS(status);
	return TRUE;
}

/*
 * A process that exits between the scan's open and its read is skipped:
 * the command's own status comes back, and the helper it left running is
 * still found and killed.  The traceback this used to end in exited 1
 * and left the helper.
 */
static void
test_fallback_skips_a_process_that_vanishes(void)
{
	g_autofree gchar *marker = NULL;
	g_autofree gchar *command = NULL;
	g_autofree gchar *stderr_text = NULL;
	gint status = -1;
	gboolean alive;

	marker = g_strdup_printf("clawt28z%06u",
	                         (guint)g_random_int_range(0, 999999));
	command = g_strdup_printf(
		"bash -c \"sleep 60; : %s\" >/dev/null 2>&1 & exit 3", marker);

	if (!run_patched_scan(VANISH_PRELUDE, command, &status, &stderr_text))
		return;

	alive = process_with(marker);

	if (alive)
		kill_marked(marker);

	g_assert_cmpstr(stderr_text, ==, "");
	g_assert_cmpint(status, ==, 3);
	g_assert_false(alive);
}

/*
 * A process may put any bytes in its own name, and the name is the first
 * line of the file the scan reads.  One that is not UTF-8 is not a
 * reason to lose the command's status either.
 */
static void
test_fallback_reads_a_name_that_is_not_utf8(void)
{
	g_autofree gchar *marker = NULL;
	g_autofree gchar *command = NULL;
	g_autofree gchar *stderr_text = NULL;
	gint status = -1;
	gboolean alive;

	marker = g_strdup_printf("clawt29z%06u",
	                         (guint)g_random_int_range(0, 999999));

	/* The helper has renamed itself before the command exits. */
	command = g_strdup_printf(
		"exec 3< <(printf \"\\377\\376\" > /proc/$BASHPID/comm; echo ok; "
		"bash -c \"sleep 60; : %s\" & wait); read -r -u 3 line; exit 3",
		marker);

	if (!run_patched_scan("", command, &status, &stderr_text))
		return;

	alive = process_with(marker);

	if (alive)
		kill_marked(marker);

	g_assert_cmpstr(stderr_text, ==, "");
	g_assert_cmpint(status, ==, 3);
	g_assert_false(alive);
}

/*
 * unshare refused, and prctl(PR_SET_CHILD_SUBREAPER) refused.  The
 * option is the first argument, at seccomp_data.args[0].
 */
static void
supervisor_block_unshare_and_subreaper(
	gpointer user_data
){
	struct sock_filter filter[9];
	struct sock_fprog prog;

	(void)user_data;

	filter[0].code = BPF_LD | BPF_W | BPF_ABS;
	filter[0].jt = 0;
	filter[0].jf = 0;
	filter[0].k = 0;
	filter[1].code = BPF_JMP | BPF_JEQ | BPF_K;
	filter[1].jt = 0;
	filter[1].jf = 1;
	filter[1].k = SYS_unshare;
	filter[2].code = BPF_RET | BPF_K;
	filter[2].jt = 0;
	filter[2].jf = 0;
	filter[2].k = SECCOMP_RET_ERRNO | EPERM;
	filter[3].code = BPF_LD | BPF_W | BPF_ABS;
	filter[3].jt = 0;
	filter[3].jf = 0;
	filter[3].k = 0;
	filter[4].code = BPF_JMP | BPF_JEQ | BPF_K;
	filter[4].jt = 0;
	filter[4].jf = 3;
	filter[4].k = SYS_prctl;
	/* args[0] is the prctl option. */
	filter[5].code = BPF_LD | BPF_W | BPF_ABS;
	filter[5].jt = 0;
	filter[5].jf = 0;
	filter[5].k = 16;
	filter[6].code = BPF_JMP | BPF_JEQ | BPF_K;
	filter[6].jt = 0;
	filter[6].jf = 1;
	filter[6].k = 36;
	filter[7].code = BPF_RET | BPF_K;
	filter[7].jt = 0;
	filter[7].jf = 0;
	filter[7].k = SECCOMP_RET_ERRNO | EPERM;
	filter[8].code = BPF_RET | BPF_K;
	filter[8].jt = 0;
	filter[8].jf = 0;
	filter[8].k = SECCOMP_RET_ALLOW;
	prog.len = 9;
	prog.filter = filter;

	if (prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0) != 0)
		_exit(96);

	if (prctl(PR_SET_SECCOMP, SECCOMP_MODE_FILTER, &prog) != 0)
		_exit(96);
}

static void
assert_supervise_refusal(
	gint          status,
	const gchar  *stdout_text,
	const gchar  *stderr_text,
	gboolean      command_ran
){
	g_assert_true(WIFEXITED(status));
	g_assert_cmpint(WEXITSTATUS(status), ==, 126);
	g_assert_true(clawt_daemon_condition_exec_is_supervise_refusal(
		126, stdout_text, stderr_text));
	g_assert_nonnull(stderr_text);
	g_assert_true(g_str_has_suffix(
		stderr_text,
		"condition exec cannot supervise this command\n"));

	if (command_ran)
		g_assert_nonnull(strstr(stdout_text, "RAN"));
	else
		g_assert_null(strstr(stdout_text != NULL ? stdout_text : "",
		                     "RAN"));
}

/*
 * prctl did not stick.  A setsid orphan would reparent to init and the
 * scan would look clear.  The command must not start, and the status
 * is the supervise refusal, not 0 and not 124.
 */
static void
test_fallback_prctl_failure_is_refused(void)
{
	const gchar *command[] = {
		"bash", "-c", "echo RAN", NULL
	};
	gchar *stdout_text = NULL;
	gchar *stderr_text = NULL;
	gint status = 0;
	GError *error = NULL;

	if (!have_program("python3")) {
		g_test_skip("python3 is not installed here");
		return;
	}

	/*
	 * unshare is refused so this is the fallback, and prctl option 36
	 * is refused so the subreaper does not stick.  CLAWT_REAP_PRCTL_FAIL
	 * is the same injection when seccomp is not available.
	 */
	g_assert_true(run_supervisor(command, NULL,
	                             supervisor_block_unshare_and_subreaper,
	                             &status, &stdout_text, &stderr_text,
	                             &error));
	g_assert_no_error(error);
	g_assert_true(WIFEXITED(status));

	if (WEXITSTATUS(status) == 96) {
		g_test_skip("seccomp filter could not be installed");
		g_free(stdout_text);
		g_free(stderr_text);
		return;
	}

	assert_supervise_refusal(status, stdout_text, stderr_text, FALSE);
	g_free(stdout_text);
	g_free(stderr_text);
}

/*
 * prctl(PR_SET_CHILD_SUBREAPER) can return 0 and leave the attribute
 * unset, which is what a seccomp filter that returns ERRNO(0) does.
 * The get has to read 1.  The hook forces that readback to 0.  unshare
 * is refused so this is the fallback, and the command must not start.
 */
static void
test_fallback_subreaper_lie_is_refused(void)
{
	const gchar *command[] = {
		"bash", "-c", "echo RAN", NULL
	};
	const gchar *env[] = {
		"CLAWT_REAP_TEST=1",
		"CLAWT_REAP_SUBREAPER_LIE=1",
		NULL
	};
	const gchar *script;
	gchar *stdout_text = NULL;
	gchar *stderr_text = NULL;
	gint status = 0;
	GError *error = NULL;

	script = clawt_condition_reap_script();
	g_assert_nonnull(strstr(script, "PR_GET_CHILD_SUBREAPER"));
	g_assert_nonnull(strstr(script, "CLAWT_REAP_SUBREAPER_LIE"));

	if (!have_program("python3")) {
		g_test_skip("python3 is not installed here");
		return;
	}

	g_assert_true(run_supervisor(command, env, supervisor_block_unshare,
	                             &status, &stdout_text, &stderr_text,
	                             &error));
	g_assert_no_error(error);
	g_assert_true(WIFEXITED(status));

	if (WEXITSTATUS(status) == 96) {
		g_test_skip("seccomp filter could not be installed");
		g_free(stdout_text);
		g_free(stderr_text);
		return;
	}

	assert_supervise_refusal(status, stdout_text, stderr_text, FALSE);
	g_free(stdout_text);
	g_free(stderr_text);
}

/* A /proc that is not procfs is not an empty scan. */
static void
test_fallback_fake_proc_is_refused(void)
{
	const gchar *command[] = {
		"bash", "-c", "echo RAN", NULL
	};
	const gchar *env[] = {
		"CLAWT_REAP_TEST=1",
		"CLAWT_REAP_FAKE_PROC=1",
		NULL
	};
	gchar *stdout_text = NULL;
	gchar *stderr_text = NULL;
	gint status = 0;
	GError *error = NULL;

	if (!have_program("python3")) {
		g_test_skip("python3 is not installed here");
		return;
	}

	g_assert_true(run_supervisor(command, env, supervisor_block_unshare,
	                             &status, &stdout_text, &stderr_text,
	                             &error));
	g_assert_no_error(error);
	g_assert_true(WIFEXITED(status));

	if (WEXITSTATUS(status) == 96) {
		g_test_skip("seccomp filter could not be installed");
		g_free(stdout_text);
		g_free(stderr_text);
		return;
	}

	assert_supervise_refusal(status, stdout_text, stderr_text, FALSE);
	g_free(stdout_text);
	g_free(stderr_text);
}

/* listdir failing is not a clear subtree, even after the command ran. */
static void
test_fallback_listdir_failure_is_refused(void)
{
	const gchar *command[] = {
		"bash", "-c", "echo RAN", NULL
	};
	const gchar *env[] = {
		"CLAWT_REAP_TEST=1",
		"CLAWT_REAP_LISTDIR_FAIL=1",
		NULL
	};
	gchar *stdout_text = NULL;
	gchar *stderr_text = NULL;
	gint status = 0;
	GError *error = NULL;

	if (!have_program("python3")) {
		g_test_skip("python3 is not installed here");
		return;
	}

	g_assert_true(run_supervisor(command, env, supervisor_block_unshare,
	                             &status, &stdout_text, &stderr_text,
	                             &error));
	g_assert_no_error(error);
	g_assert_true(WIFEXITED(status));

	if (WEXITSTATUS(status) == 96) {
		g_test_skip("seccomp filter could not be installed");
		g_free(stdout_text);
		g_free(stderr_text);
		return;
	}

	assert_supervise_refusal(status, stdout_text, stderr_text, TRUE);
	g_free(stdout_text);
	g_free(stderr_text);
}

/*
 * A pid namespace without a private proc makes $$ read as 2 and
 * /proc/$$ the outer pid 2.  Same-process reads of /proc/<pid>/comm
 * and /proc/self/comm must both be this interpreter, and the pid must
 * be 2, which is the command under the namespace pid 1.  Skip when
 * this host cannot mount that proc: the supervisor then stays on the
 * subreaper path, and this check is about the mounted proc.
 */
static void
test_pidns_proc_names_the_leaf(void)
{
	const gchar *command[] = {
		"python3", "-c",
		"import os\n"
		"pid = os.getpid()\n"
		"own = open('/proc/%d/comm' % pid).read().strip()\n"
		"self_comm = open('/proc/self/comm').read().strip()\n"
		"ok = own == self_comm and own.startswith('python')\n"
		"print('%d %s %s' % (pid, own, self_comm))\n"
		"raise SystemExit(0 if ok else 3)\n",
		NULL
	};
	const gchar *probe[] = {
		"unshare", "-Urpf", "--mount-proc", "true", NULL
	};
	const gchar *script;
	gchar *stdout_text = NULL;
	gchar *stderr_text = NULL;
	gint status = 0;
	GError *error = NULL;
	gboolean ok;

	script = clawt_condition_reap_script();
	g_assert_nonnull(strstr(script, "CLONE_NEWNS"));
	g_assert_nonnull(strstr(script, "b\"/proc\""));
	g_assert_nonnull(strstr(script, "def mount_fresh_proc"));

	if (!have_program("python3") || !have_program("unshare")) {
		g_test_skip("python3 or unshare is not installed here");
		return;
	}

	ok = g_spawn_sync(NULL, (gchar **)probe, NULL, G_SPAWN_SEARCH_PATH,
	                  NULL, NULL, NULL, NULL, &status, &error);

	if (!ok || !WIFEXITED(status) || WEXITSTATUS(status) != 0) {
		g_test_skip("a private proc mount is not available here");
		g_clear_error(&error);
		return;
	}

	g_assert_true(run_supervisor(command, NULL, NULL,
	                             &status, &stdout_text, &stderr_text,
	                             &error));
	g_assert_no_error(error);
	g_assert_true(WIFEXITED(status));
	g_assert_cmpint(WEXITSTATUS(status), ==, 0);
	g_assert_nonnull(stdout_text);
	g_assert_true(g_str_has_prefix(stdout_text, "2 "));
	g_assert_nonnull(strstr(stdout_text, "python"));
	g_free(stdout_text);
	g_free(stderr_text);
}

/*
 * The direct probe can succeed while this process's own unshare
 * fails.  That used to return without trying the user namespace, so
 * the leaf ran on the fallback.  The seam skips the parent unshare.
 * When a fresh proc can be mounted the command is pid 2 of the
 * user-namespace pid namespace.  When it cannot, the leaf stays on
 * the supervised path and the pid /proc names is its own.
 */
static void
test_direct_unshare_failure_tries_user_namespace(void)
{
	const gchar *command[] = {
		"python3", "-c",
		"import os\n"
		"pid = os.getpid()\n"
		"stat_pid = int(open('/proc/self/stat').read(64).split(' ', 1)[0])\n"
		"comm = open('/proc/%d/comm' % pid).read().strip()\n"
		"self_comm = open('/proc/self/comm').read().strip()\n"
		"ok = stat_pid == pid and comm == self_comm and comm.startswith('python')\n"
		"print('%d %d %s' % (pid, stat_pid, comm))\n"
		"raise SystemExit(0 if ok else 3)\n",
		NULL
	};
	const gchar *probe[] = {
		"unshare", "-Urpf", "--mount-proc", "true", NULL
	};
	const gchar *env[] = {
		"CLAWT_REAP_TEST=1",
		"CLAWT_REAP_SKIP_DIRECT_UNSHARE=1",
		NULL
	};
	const gchar *script;
	gchar *stdout_text = NULL;
	gchar *stderr_text = NULL;
	gint status = 0;
	gint probe_status = 0;
	GError *error = NULL;
	gboolean mounted;

	script = clawt_condition_reap_script();
	g_assert_nonnull(strstr(script, "CLAWT_REAP_SKIP_DIRECT_UNSHARE"));
	g_assert_nonnull(strstr(script, "def probe_fresh_proc_user"));

	if (!have_program("python3")) {
		g_test_skip("python3 is not installed here");
		return;
	}

	mounted = have_program("unshare") &&
	          g_spawn_sync(NULL, (gchar **)probe, NULL, G_SPAWN_SEARCH_PATH,
	                       NULL, NULL, NULL, NULL, &probe_status, NULL) &&
	          WIFEXITED(probe_status) && WEXITSTATUS(probe_status) == 0;

	g_assert_true(run_supervisor(command, env, NULL,
	                             &status, &stdout_text, &stderr_text,
	                             &error));
	g_assert_no_error(error);
	g_assert_true(WIFEXITED(status));
	g_assert_cmpint(WEXITSTATUS(status), ==, 0);
	g_assert_nonnull(stdout_text);

	/*
	 * A fresh proc is the user-namespace pid namespace, and the
	 * command is pid 2.  Without that mount the leaf stays on the
	 * supervised path, and its pid is the one /proc names.
	 */
	if (mounted)
		g_assert_true(g_str_has_prefix(stdout_text, "2 "));
	else
		g_assert_false(g_str_has_prefix(stdout_text, "2 "));

	g_free(stdout_text);
	g_free(stderr_text);
}

/*
 * A fresh proc that cannot be mounted must not put the leaf in a pid
 * namespace.  $$ would be 2 and /proc/2 would be some other process.
 * The hook forces the probe to fail.  The leaf runs on the supervised
 * path, and the pid it prints is the one /proc names.
 */
static void
test_proc_mount_failure_stays_supervised(void)
{
	const gchar *command[] = {
		"python3", "-c",
		"import os\n"
		"pid = os.getpid()\n"
		"stat_pid = int(open('/proc/self/stat').read(64).split(' ', 1)[0])\n"
		"comm = open('/proc/%d/comm' % pid).read().strip()\n"
		"self_comm = open('/proc/self/comm').read().strip()\n"
		"ok = (stat_pid == pid and comm == self_comm and\n"
		"      comm.startswith('python') and pid != 2)\n"
		"print('%d %d %s' % (pid, stat_pid, comm))\n"
		"raise SystemExit(0 if ok else 3)\n",
		NULL
	};
	const gchar *env[] = {
		"CLAWT_REAP_TEST=1",
		"CLAWT_REAP_PROC_MOUNT_FAIL=1",
		NULL
	};
	const gchar *script;
	gchar *stdout_text = NULL;
	gchar *stderr_text = NULL;
	gint status = 0;
	GError *error = NULL;

	script = clawt_condition_reap_script();
	g_assert_nonnull(strstr(script, "CLAWT_REAP_PROC_MOUNT_FAIL"));
	g_assert_nonnull(strstr(script, "def probe_fresh_proc"));

	if (!have_program("python3")) {
		g_test_skip("python3 is not installed here");
		return;
	}

	g_assert_true(run_supervisor(command, env, NULL,
	                             &status, &stdout_text, &stderr_text,
	                             &error));
	g_assert_no_error(error);
	g_assert_true(WIFEXITED(status));
	g_assert_cmpint(WEXITSTATUS(status), ==, 0);
	g_assert_nonnull(stdout_text);
	g_assert_false(g_str_has_prefix(stdout_text, "2 "));
	g_free(stdout_text);
	g_free(stderr_text);
}

/*
 * os._exit(126) after the user namespace was entered used to come
 * back as the command status, with an empty stdout, so a check that
 * never ran looked like status 126.  The sentence is ERROR.  A bare
 * 126 inside refuse() is the only remaining one.
 */
static void
test_pidns_setup_failure_is_refused(void)
{
	const gchar *command[] = {
		"bash", "-c", "echo RAN", NULL
	};
	const gchar *env[] = {
		"CLAWT_REAP_TEST=1",
		"CLAWT_REAP_PIDNS_SETUP_FAIL=1",
		NULL
	};
	const gchar *script;
	const gchar *p;
	gchar *stdout_text = NULL;
	gchar *stderr_text = NULL;
	gint status = 0;
	gint exits = 0;
	GError *error = NULL;

	script = clawt_condition_reap_script();
	g_assert_nonnull(strstr(script,
	                        "condition exec cannot enter a pid namespace"));
	g_assert_nonnull(strstr(script, "CLAWT_REAP_PIDNS_SETUP_FAIL"));
	p = script;

	while ((p = strstr(p, "os._exit(126)")) != NULL) {
		exits++;
		p += strlen("os._exit(126)");
	}

	g_assert_cmpint(exits, ==, 1);

	if (!have_program("python3")) {
		g_test_skip("python3 is not installed here");
		return;
	}

	g_assert_true(run_supervisor(command, env, NULL,
	                             &status, &stdout_text, &stderr_text,
	                             &error));
	g_assert_no_error(error);
	g_assert_true(WIFEXITED(status));
	g_assert_cmpint(WEXITSTATUS(status), ==, 126);
	g_assert_true(clawt_daemon_condition_exec_is_supervise_refusal(
		126, stdout_text, stderr_text));
	g_assert_nonnull(stderr_text);
	g_assert_true(g_str_has_suffix(
		stderr_text,
		"condition exec cannot enter a pid namespace\n"));
	g_assert_null(strstr(stdout_text != NULL ? stdout_text : "", "RAN"));
	g_free(stdout_text);
	g_free(stderr_text);
}

/*
 * enter_private_mount_ns() runs only after NEWPID has succeeded.  A
 * private mount that cannot be made is the pid-namespace refusal.
 */
static void
test_private_mount_failure_uses_pidns_sentence(void)
{
	const gchar *script;
	const gchar *fn;
	const gchar *end;
	const gchar *refuse_at;

	script = clawt_condition_reap_script();
	fn = strstr(script, "def enter_private_mount_ns():");
	g_assert_nonnull(fn);
	end = strstr(fn, "\ndef ");
	g_assert_nonnull(end);
	refuse_at = g_strstr_len(fn, (gssize)(end - fn), "refuse(");
	g_assert_nonnull(refuse_at);
	g_assert_true(g_str_has_prefix(refuse_at, "refuse(PIDNS_SENTENCE)"));
	g_assert_null(g_strstr_len(fn, (gssize)(end - fn),
	                           "SUPERVISE_SENTENCE"));
}

/*
 * 126 is the supervisor only when the sentence is the last line of
 * stderr.  stdout is ignored, including a sentence that is the whole
 * of it or sitting in the middle of it.
 */
static void
test_supervise_sentence_is_stderr_last_line(void)
{
	const gchar *supervise =
		"condition exec cannot supervise this command";
	const gchar *pidns =
		"condition exec cannot enter a pid namespace";
	gchar *middle;
	gchar *last;
	gchar *more;
	gchar *prefixed;

	middle = g_strdup_printf("before\n%s\nafter\n", supervise);
	last = g_strdup_printf("before\n%s\n", supervise);
	more = g_strdup_printf("%s\nmore\n", supervise);
	prefixed = g_strdup_printf("note %s\n", supervise);

	g_assert_true(clawt_daemon_condition_exec_is_supervise_refusal(
		126, middle, last));
	g_assert_false(clawt_daemon_condition_exec_is_supervise_refusal(
		126, supervise, ""));
	g_assert_false(clawt_daemon_condition_exec_is_supervise_refusal(
		126, last, ""));
	g_assert_false(clawt_daemon_condition_exec_is_supervise_refusal(
		126, "", more));
	g_assert_false(clawt_daemon_condition_exec_is_supervise_refusal(
		126, "", prefixed));
	g_assert_true(clawt_daemon_condition_exec_is_supervise_refusal(
		126, middle, pidns));
	g_assert_true(clawt_daemon_condition_exec_is_supervise_refusal(
		126, "", supervise));
	g_assert_false(clawt_daemon_condition_exec_is_supervise_refusal(
		0, "", supervise));
	g_assert_false(clawt_daemon_condition_exec_is_supervise_refusal(
		126, supervise, NULL));

	g_free(middle);
	g_free(last);
	g_free(more);
	g_free(prefixed);
}

/*
 * A command that prints the sentence and then exits 126 is a plain
 * 126.  The sentence is in the middle of stdout, and stderr does not
 * end with it, because the supervisor did not refuse.
 */
static void
test_command_126_quoting_the_sentence_stays_126(void)
{
	const gchar *command[] = {
		"bash", "-c",
		"echo 'condition exec cannot supervise this command'; "
		"echo tail; exit 126",
		NULL
	};
	gchar *stdout_text = NULL;
	gchar *stderr_text = NULL;
	gint status = 0;
	GError *error = NULL;

	if (!have_program("python3") || !have_program("bash")) {
		g_test_skip("python3 or bash is not installed here");
		return;
	}

	g_assert_true(run_supervisor(command, NULL, NULL,
	                             &status, &stdout_text, &stderr_text,
	                             &error));
	g_assert_no_error(error);
	g_assert_true(WIFEXITED(status));
	g_assert_cmpint(WEXITSTATUS(status), ==, 126);
	g_assert_nonnull(stdout_text);
	g_assert_nonnull(strstr(stdout_text,
	                        "condition exec cannot supervise this command"));
	g_assert_true(g_str_has_suffix(stdout_text, "tail\n"));
	g_assert_false(clawt_daemon_condition_exec_is_supervise_refusal(
		126, stdout_text, stderr_text));
	g_free(stdout_text);
	g_free(stderr_text);
}

/*
 * The child cgroup used to be /sys/fs/cgroup/clawt-reap-PID, which is
 * the host cgroup root when the cgroup namespace is the host one, and
 * rmdir ran immediately after cgroup.kill.  EBUSY then leaked the
 * directory.  This cgroup2 mount is read-only, so the lock is the
 * script: the directory comes from /proc/self/cgroup, and rmdir waits
 * for populated 0.
 */
static void
test_reap_cgroup_sits_under_the_supervisor(void)
{
	const gchar *script;

	script = clawt_condition_reap_script();
	g_assert_nonnull(strstr(script, "/proc/self/cgroup"));
	g_assert_nonnull(strstr(script, "cgroup.events"));
	g_assert_nonnull(strstr(script, "populated "));
	g_assert_nonnull(strstr(script, "def own_cgroup_dir"));
	g_assert_null(strstr(script, "/sys/fs/cgroup/clawt-reap-%d"));
}

/* ── The URL leaf stops reading at the stdout cap (B1) ──────────── */

/*
 * 8 MiB is libsoup's requeue cap (SOUP_SESSION_MAX_REQUEUE_BODY_SIZE).
 * A 3xx or a 401 under that size is read in full inside
 * soup_session_send, before this leaf's own cap runs.  Past that size
 * the splice allocator refuses to grow and the read can stop short, so
 * the body here is exactly the cap.
 */
#define URL_HEAVY_BODY ((gsize)8 * 1024 * 1024)

/*
 * Bytes the server may write before it sees the close.  The leaf
 * reads the cap plus one.  The socket has already accepted more than
 * that: one run wrote 124 KiB (126976) for each status after the fix,
 * and the whole 8 MiB body (8388608) before it.  1 MiB is above the
 * send buffer and still the splice's failure.
 */
#define URL_HEAVY_SERVER_MAX ((guint64)1024 * 1024)

typedef struct {
	GMainContext *context;
	GMainLoop    *loop;
	SoupServer   *server;
	GThread      *thread;
	gchar        *base;
	GMutex        lock;
	guint64       written;
	gint          finished;
	gint          hits;
} BlobServer;

static void
blob_note_written(
	SoupServerMessage *message,
	guint              chunk_size,
	gpointer           user_data
){
	BlobServer *blob = user_data;

	(void)message;
	g_mutex_lock(&blob->lock);
	blob->written += chunk_size;
	g_mutex_unlock(&blob->lock);
}

static void
blob_note_finished(
	SoupServerMessage *message,
	gpointer           user_data
){
	BlobServer *blob = user_data;

	(void)message;
	g_mutex_lock(&blob->lock);
	blob->finished = 1;
	g_mutex_unlock(&blob->lock);
}

/*
 * A 302 whose Location is a closed port, or a 401 with an auth
 * challenge.  The body is the thing under test: libsoup reads it
 * while deciding whether to follow or to splice a retry, and the
 * signal counts bytes that left this process, not bytes the leaf
 * copied afterwards.  A small send buffer keeps a correct client
 * from accepting the whole body into the kernel before the close.
 */
static void
blob_arm_heavy(
	SoupServerMessage *message,
	BlobServer        *blob,
	guint              status
){
	GSocket *sock;
	gchar *body;
	gboolean set;

	g_mutex_lock(&blob->lock);
	blob->hits += 1;
	blob->finished = 0;
	g_mutex_unlock(&blob->lock);

	sock = soup_server_message_get_socket(message);

	if (sock != NULL) {
		set = g_socket_set_option(sock, SOL_SOCKET, SO_SNDBUF,
		                          4096, NULL);
		(void)set;
	}

	if (status == 302)
		soup_message_headers_replace(
			soup_server_message_get_response_headers(message),
			"Location", "http://127.0.0.1:1/");
	else if (status == 401)
		soup_message_headers_replace(
			soup_server_message_get_response_headers(message),
			"WWW-Authenticate", "Basic realm=\"clawt\"");

	body = g_malloc(URL_HEAVY_BODY);
	memset(body, 'B', URL_HEAVY_BODY);
	soup_server_message_set_status(message, status, NULL);
	soup_server_message_set_response(message, "text/plain",
	                                 SOUP_MEMORY_TAKE, body,
	                                 URL_HEAVY_BODY);
	g_signal_connect(message, "wrote-body-data",
	                 G_CALLBACK(blob_note_written), blob);
	g_signal_connect(message, "finished",
	                 G_CALLBACK(blob_note_finished), blob);
}

static void
blob_handler(
	SoupServer        *server,
	SoupServerMessage *message,
	const char        *path,
	GHashTable        *query,
	gpointer           user_data
){
	gsize size;
	gchar *body;

	(void)server;
	(void)query;

	if (g_strcmp0(path, "/heavy-302") == 0) {
		blob_arm_heavy(message, user_data, 302);
		return;
	}

	if (g_strcmp0(path, "/heavy-401") == 0) {
		blob_arm_heavy(message, user_data, 401);
		return;
	}

	if (g_strcmp0(path, "/heavy-421") == 0) {
		blob_arm_heavy(message, user_data, 421);
		return;
	}

	/* Both are far past the 64 KiB cap.  The client must not grow. */
	if (g_strcmp0(path, "/blob-1m") == 0)
		size = 1024 * 1024;
	else
		size = 256 * 1024;

	body = g_malloc(size);
	memset(body, 'A', size);
	soup_server_message_set_status(message, 200, NULL);
	soup_server_message_set_response(message, "text/plain",
	                                 SOUP_MEMORY_TAKE, body, size);
}

static gpointer
blob_thread(
	gpointer data
){
	BlobServer *blob = data;

	g_main_context_push_thread_default(blob->context);
	g_main_loop_run(blob->loop);
	g_main_context_pop_thread_default(blob->context);

	return NULL;
}

static void
blob_start(
	BlobServer *blob
){
	g_autoptr(GError) error = NULL;
	GSList *uris;

	memset(blob, 0, sizeof(*blob));
	g_mutex_init(&blob->lock);
	blob->context = g_main_context_new();
	blob->loop = g_main_loop_new(blob->context, FALSE);
	g_main_context_push_thread_default(blob->context);
	blob->server = soup_server_new(NULL, NULL);
	soup_server_add_handler(blob->server, NULL, blob_handler, blob, NULL);
	g_assert_true(soup_server_listen_local(blob->server, 0,
	                                       SOUP_SERVER_LISTEN_IPV4_ONLY,
	                                       &error));
	g_main_context_pop_thread_default(blob->context);
	g_assert_no_error(error);

	uris = soup_server_get_uris(blob->server);
	blob->base = g_uri_to_string(uris->data);
	g_slist_free_full(uris, (GDestroyNotify)g_uri_unref);
	blob->thread = g_thread_new("blob", blob_thread, blob);
}

static void
blob_stop(
	BlobServer *blob
){
	g_main_loop_quit(blob->loop);
	g_main_context_wakeup(blob->context);
	g_thread_join(blob->thread);
	g_clear_object(&blob->server);
	g_main_loop_unref(blob->loop);
	g_main_context_unref(blob->context);
	g_free(blob->base);
	g_mutex_clear(&blob->lock);
}

static guint64
fetch_blob(
	Fixture     *fixture,
	const gchar *url
){
	g_autofree gchar *json = NULL;
	JsonNode *node;
	JsonObject *value;
	const gchar *body;
	guint64 read_bytes;

	clawt_daemon_condition_url_test_reset_bytes();
	json = g_strdup_printf("{\"kind\": \"url\", \"url\": \"%s\"}", url);
	node = test_tree(fixture, "chief", json);

	if (g_strcmp0(result_of(node), "true") != 0)
		g_error("url leaf result %s: %s", result_of(node),
		        leaf_error(node));

	value = json_object_get_object_member(first_leaf(node), "value");
	g_assert_true(json_object_has_member(value, "truncated"));
	g_assert_true(json_object_get_boolean_member(value, "truncated"));
	body = json_object_get_string_member(value, "body");
	g_assert_cmpuint(strlen(body), ==, CLAWT_CONDITION_STDOUT_CAP);
	g_assert_cmpint(body[0], ==, 'A');
	read_bytes = clawt_daemon_condition_url_test_bytes_read();
	json_node_unref(node);

	return read_bytes;
}

/*
 * A body past the cap must not be allocated.  Two sizes, both much
 * larger than CLAWT_CONDITION_STDOUT_CAP, have to pull the same number
 * of bytes: the cap plus the one byte that proves the body went on.
 */
static void
test_url_body_stops_at_the_cap(void)
{
	Fixture fixture;
	BlobServer blob;
	g_autofree gchar *small = NULL;
	g_autofree gchar *large = NULL;
	guint64 small_bytes;
	guint64 large_bytes;

	fixture_setup(&fixture);
	blob_start(&blob);
	clawt_daemon_condition_url_test_allow_private(TRUE);

	if (g_str_has_suffix(blob.base, "/")) {
		small = g_strdup_printf("%sblob-256k", blob.base);
		large = g_strdup_printf("%sblob-1m", blob.base);
	} else {
		small = g_strdup_printf("%s/blob-256k", blob.base);
		large = g_strdup_printf("%s/blob-1m", blob.base);
	}

	small_bytes = fetch_blob(&fixture, small);
	large_bytes = fetch_blob(&fixture, large);

	g_assert_cmpuint(small_bytes, ==, CLAWT_CONDITION_STDOUT_CAP + 1);
	g_assert_cmpuint(large_bytes, ==, CLAWT_CONDITION_STDOUT_CAP + 1);
	g_assert_cmpuint(small_bytes, ==, large_bytes);

	clawt_daemon_condition_url_test_allow_private(FALSE);
	blob_stop(&blob);
	fixture_teardown(&fixture);
}

typedef struct {
	guint64 server;
	guint64 client;
	gchar  *result;
	gchar  *error;
	gint    status;
	gsize   body_len;
	gchar   first;
	gboolean truncated;
	gint    hits;
} HeavyRead;

/*
 * One request.  The leaf is asked for this status, so a 302 or a 401
 * that came back as itself is TRUE.  The server count is taken after
 * the response finishes: the leaf's own counter misses bytes libsoup
 * already consumed inside soup_session_send.
 */
static void
measure_heavy(
	Fixture     *fixture,
	BlobServer  *blob,
	const gchar *url,
	gint         status,
	HeavyRead   *out
){
	g_autofree gchar *json = NULL;
	JsonNode *node;
	JsonObject *value = NULL;
	JsonObject *leaf;
	const gchar *body;
	gint64 until;
	gint finished = 0;

	memset(out, 0, sizeof(*out));
	g_mutex_lock(&blob->lock);
	blob->written = 0;
	blob->finished = 0;
	blob->hits = 0;
	g_mutex_unlock(&blob->lock);
	clawt_daemon_condition_url_test_reset_bytes();
	json = g_strdup_printf(
		"{\"kind\": \"url\", \"url\": \"%s\", \"status\": %d, "
		"\"timeout\": 5}",
		url, status);
	node = test_tree(fixture, "chief", json);
	out->client = clawt_daemon_condition_url_test_bytes_read();
	out->result = g_strdup(result_of(node));
	out->error = g_strdup(leaf_error(node));
	leaf = first_leaf(node);

	if (json_object_has_member(leaf, "value"))
		value = json_object_get_object_member(leaf, "value");

	if (value != NULL && json_object_has_member(value, "status"))
		out->status = (gint)json_object_get_int_member(value, "status");

	if (value != NULL && json_object_has_member(value, "truncated"))
		out->truncated = json_object_get_boolean_member(value,
		                                                 "truncated");

	if (value != NULL && json_object_has_member(value, "body") &&
	    json_object_get_string_member(value, "body") != NULL) {
		body = json_object_get_string_member(value, "body");
		out->body_len = strlen(body);

		if (out->body_len > 0)
			out->first = body[0];
	}

	json_node_unref(node);

	until = g_get_monotonic_time() + 2 * G_TIME_SPAN_SECOND;

	while (g_get_monotonic_time() < until) {
		g_mutex_lock(&blob->lock);
		finished = blob->finished;
		out->server = blob->written;
		out->hits = blob->hits;
		g_mutex_unlock(&blob->lock);

		if (finished)
			break;

		g_usleep(20 * 1000);
	}
}

/*
 * A redirect body and a 401 body are not a second request's payload.
 * The leaf reads the stdout cap plus the one byte that proves the
 * body went on.  The server may write more than that into the
 * socket before the close; URL_HEAVY_SERVER_MAX is that slack, and
 * it is still far under the 8 MiB splice.  A 421 is the same bound:
 * libsoup splices that body inside soup_session_send, twice, unless
 * the leaf cancels at the headers.  All three are measured before
 * any failure is reported, so one run shows every count.
 */
static void
test_redirect_and_401_bodies_stay_capped(void)
{
	Fixture fixture;
	BlobServer blob;
	g_autofree gchar *redirect_url = NULL;
	g_autofree gchar *unauth_url = NULL;
	g_autofree gchar *misdirect_url = NULL;
	HeavyRead redirect;
	HeavyRead unauth;
	HeavyRead misdirect;
	guint64 cap;

	fixture_setup(&fixture);
	blob_start(&blob);
	clawt_daemon_condition_url_test_allow_private(TRUE);

	if (g_str_has_suffix(blob.base, "/")) {
		redirect_url = g_strdup_printf("%sheavy-302", blob.base);
		unauth_url = g_strdup_printf("%sheavy-401", blob.base);
		misdirect_url = g_strdup_printf("%sheavy-421", blob.base);
	} else {
		redirect_url = g_strdup_printf("%s/heavy-302", blob.base);
		unauth_url = g_strdup_printf("%s/heavy-401", blob.base);
		misdirect_url = g_strdup_printf("%s/heavy-421", blob.base);
	}

	measure_heavy(&fixture, &blob, redirect_url, 302, &redirect);
	measure_heavy(&fixture, &blob, unauth_url, 401, &unauth);
	measure_heavy(&fixture, &blob, misdirect_url, 421, &misdirect);
	cap = (guint64)CLAWT_CONDITION_STDOUT_CAP + 1;

	if (redirect.server > URL_HEAVY_SERVER_MAX ||
	    unauth.server > URL_HEAVY_SERVER_MAX ||
	    misdirect.server > URL_HEAVY_SERVER_MAX ||
	    redirect.client > cap || unauth.client > cap)
		g_error("302 server %" G_GUINT64_FORMAT
		        " client %" G_GUINT64_FORMAT " result %s; "
		        "401 server %" G_GUINT64_FORMAT
		        " client %" G_GUINT64_FORMAT " result %s; "
		        "421 server %" G_GUINT64_FORMAT
		        " client %" G_GUINT64_FORMAT
		        " hits %d result %s error %s; "
		        "cap+1 %" G_GUINT64_FORMAT
		        " server-max %" G_GUINT64_FORMAT,
		        redirect.server, redirect.client, redirect.result,
		        unauth.server, unauth.client, unauth.result,
		        misdirect.server, misdirect.client, misdirect.hits,
		        misdirect.result, misdirect.error, cap,
		        URL_HEAVY_SERVER_MAX);

	g_assert_cmpstr(redirect.result, ==, "true");
	g_assert_cmpint(redirect.status, ==, 302);
	g_assert_true(redirect.truncated);
	g_assert_cmpuint(redirect.body_len, ==, CLAWT_CONDITION_STDOUT_CAP);
	g_assert_cmpint(redirect.first, ==, 'B');
	g_assert_cmpuint(redirect.client, ==, cap);
	g_assert_cmpuint(redirect.server, >=, redirect.client);

	g_assert_cmpstr(unauth.result, ==, "true");
	g_assert_cmpint(unauth.status, ==, 401);
	g_assert_true(unauth.truncated);
	g_assert_cmpuint(unauth.body_len, ==, CLAWT_CONDITION_STDOUT_CAP);
	g_assert_cmpint(unauth.first, ==, 'B');
	g_assert_cmpuint(unauth.client, ==, cap);
	g_assert_cmpuint(unauth.server, >=, unauth.client);

	/*
	 * 421 is not a status the leaf keeps.  libsoup would read the
	 * body before this cap, so the request is cancelled at the
	 * headers and the leaf is an error.  The server still must not
	 * have written the splice.
	 */
	g_assert_cmpstr(misdirect.result, ==, "error");
	g_assert_nonnull(misdirect.error);
	g_assert_nonnull(strstr(misdirect.error, "421"));
	g_assert_cmpuint(misdirect.client, ==, 0);
	g_assert_cmpint(misdirect.hits, ==, 1);
	g_assert_cmpuint(misdirect.server, <=, URL_HEAVY_SERVER_MAX);

	g_free(redirect.result);
	g_free(redirect.error);
	g_free(unauth.result);
	g_free(unauth.error);
	g_free(misdirect.result);
	g_free(misdirect.error);
	clawt_daemon_condition_url_test_allow_private(FALSE);
	blob_stop(&blob);
	fixture_teardown(&fixture);
}

/*
 * A git leaf runs git for the timeout on the leaf.  3600 is refused
 * before git starts.  45 has to be the timeout the computer was given,
 * not the 30-second default query_git used to pass for both commands.
 */
static void
test_git_leaf_uses_its_timeout(void)
{
	Fixture fixture;
	JsonNode *node;
	g_autoptr(GError) error = NULL;
	g_autoptr(JsonParser) parser = json_parser_new();

	if (!have_program("git")) {
		g_test_skip("git is not installed");
		return;
	}

	fixture_setup(&fixture);
	give_computer(&fixture, "worker");
	clawt_daemon_condition_exec_test_reset_timeout();

	node = test_tree(&fixture, "worker",
	                 "{\"kind\": \"git\", \"repo\": \".\", \"ref\": \"HEAD\", "
	                 "\"moved\": true, \"timeout\": 45}");
	g_assert_cmpuint(clawt_daemon_condition_exec_test_last_timeout(), ==, 45);
	json_node_unref(node);

	clawt_daemon_condition_exec_test_reset_timeout();
	g_assert_true(json_parser_load_from_data(
		parser,
		"{\"kind\": \"git\", \"repo\": \".\", \"ref\": \"HEAD\", "
		"\"moved\": true, \"timeout\": 3600}",
		-1, &error));
	g_assert_no_error(error);
	node = clawt_routine_runner_test(fixture.daemon->routines, NULL,
	                                 json_parser_get_root(parser), "worker",
	                                 &error);
	g_assert_null(node);
	g_assert_error(error, CLAWT_ERROR, CLAWT_ERROR_CONFIG_INVALID);
	g_assert_nonnull(strstr(error->message,
	                        "must be from 1 to 3599 seconds"));
	g_assert_cmpuint(clawt_daemon_condition_exec_test_last_timeout(), ==, 0);

	fixture_teardown(&fixture);
}

/* Runs git in @repo; its stdout, trimmed. */
static gchar *
git_in(
	const gchar *repo,
	const gchar *first,
	const gchar *second,
	const gchar *third,
	const gchar *fourth
){
	const gchar *argv[] = {
		"git", "-C", repo, "-c", "user.name=t", "-c",
		"user.email=t@example.invalid", first, second, third, fourth, NULL
	};
	gchar *out = NULL;
	gint status = -1;

	g_assert_true(g_spawn_sync(NULL, (gchar **)argv, NULL,
	                           G_SPAWN_SEARCH_PATH, NULL, NULL, &out, NULL,
	                           &status, NULL));
	g_assert_cmpint(status, ==, 0);

	return g_strchomp(out);
}

/*
 * An awaited tag is seen however many the repository has.  Every tag was
 * listed and the listing cut at the output limit, so one that sorts after
 * the cut never fired (#1002).
 */
static void
test_git_leaf_finds_a_tag_among_thousands(void)
{
	Fixture fixture;
	g_autoptr(GError) error = NULL;
	g_autoptr(JsonNode) before = NULL;
	g_autoptr(JsonNode) after = NULL;
	g_autofree gchar *repo = NULL;
	g_autofree gchar *packed = NULL;
	g_autofree gchar *when = NULL;
	g_autofree gchar *sha = NULL;
	GString *refs;
	guint i;

	if (!have_program("git")) {
		g_test_skip("git is not installed");
		return;
	}

	fixture_setup(&fixture);
	give_computer(&fixture, "worker");

	repo = g_build_filename(fixture.dir, "repo", NULL);
	g_assert_cmpint(g_mkdir(repo, 0700), ==, 0);
	g_free(git_in(repo, "init", "-q", NULL, NULL));
	g_free(git_in(repo, "commit", "-q", "--allow-empty", "-mx"));
	sha = git_in(repo, "rev-parse", "HEAD", NULL, NULL);

	refs = g_string_new("# pack-refs with: peeled fully-peeled sorted \n");
	for (i = 0; i < 8000; i++)
		g_string_append_printf(refs,
			"%s refs/tags/build-of-the-nightly-pipeline-number-%05u\n",
			sha, i);
	packed = g_build_filename(repo, ".git", "packed-refs", NULL);
	g_assert_true(g_file_set_contents(packed, refs->str, -1, NULL));
	g_string_free(refs, TRUE);

	when = g_strdup_printf("{\"id\": \"release\", \"agent\": \"worker\", "
		"\"instructions\": \"Ship.\", \"kind\": \"conditional\", "
		"\"every\": \"1h\", \"when\": {\"kind\": \"git\", "
		"\"repo\": \"%s\", \"ref\": \"HEAD\", \"tag\": \"v1.0\"}}",
		repo);
	{
		g_autoptr(JsonParser) parser = json_parser_new();

		g_assert_true(json_parser_load_from_data(parser, when, -1, NULL));
		g_assert_true(clawt_daemon_routine_save(fixture.daemon, "release",
			json_node_get_object(json_parser_get_root(parser)), TRUE,
			&error));
		g_assert_no_error(error);
	}

	before = clawt_routine_runner_check_now(fixture.daemon->routines,
	                                        "release", &error);
	g_assert_no_error(error);
	g_assert_cmpstr(result_of(before), ==, "false");

	g_free(git_in(repo, "tag", "v1.0", NULL, NULL));
	after = clawt_routine_runner_check_now(fixture.daemon->routines,
	                                       "release", &error);
	g_assert_no_error(error);
	g_assert_cmpstr(result_of(after), ==, "true");

	fixture_teardown(&fixture);
}

/* ── The URL leaf's timeout (G3b) ────────────────────────────────── */

/*
 * The url leaf reads its timeout as every leaf does: seconds or a
 * duration.  Read as an int, "45s" was 0 and became the 30-second
 * default without a word.
 */
static void
test_url_timeout_is_a_duration(void)
{
	g_autoptr(JsonObject) fields = NULL;

	fields = json_object_new();
	g_assert_cmpuint(clawt_daemon_condition_url_timeout(fields), ==,
	                 CLAWT_CONDITION_TIMEOUT_DEFAULT);

	json_object_set_string_member(fields, "timeout", "30s");
	g_assert_cmpuint(clawt_daemon_condition_url_timeout(fields), ==, 30);

	json_object_set_string_member(fields, "timeout", "45s");
	g_assert_cmpuint(clawt_daemon_condition_url_timeout(fields), ==, 45);

	json_object_set_string_member(fields, "timeout", "2m");
	g_assert_cmpuint(clawt_daemon_condition_url_timeout(fields), ==, 120);

	json_object_set_int_member(fields, "timeout", 50);
	g_assert_cmpuint(clawt_daemon_condition_url_timeout(fields), ==, 50);

	/* an hour or more is the default, as it always was */
	json_object_set_string_member(fields, "timeout", "2h");
	g_assert_cmpuint(clawt_daemon_condition_url_timeout(fields), ==,
	                 CLAWT_CONDITION_TIMEOUT_DEFAULT);
}

/*
 * The sentence a command wait uses when clawtilla_computer_exec is
 * withheld. routine_add, routine_update and the runner share it.
 */
static const gchar EXEC_WITHHELD[] =
	"You may not run commands (clawtilla_computer_exec), so you "
	"may not have clawtilla run one for you either.";

/*
 * Saving a when that starts a process is the same act as running the
 * command. With the tool withheld, add and update refuse and save
 * nothing of that tree. A mailbox leaf still saves.
 */
static void
test_saved_routine_refuses_exec_without_computer_exec(void)
{
	Fixture fixture;
	g_autofree gchar *text = NULL;
	g_autoptr(JsonNode) when = NULL;
	gboolean is_error = FALSE;
	ClawtRoutine *routine;

	fixture_setup(&fixture);
	give_computer(&fixture, "worker");
	deny_computer_exec(&fixture, "worker");

	text = add_through_the_tool(
		&fixture, "worker",
		"{\"id\": \"gate\", \"instructions\": \"look\", "
		"\"kind\": \"conditional\", \"every\": \"1h\", "
		"\"when\": {\"kind\": \"command\", \"command\": \"true\"}}",
		&is_error);

	if (!is_error || strstr(text, EXEC_WITHHELD) == NULL)
		g_error("denied routine_add: is_error=%d text=%s",
		        is_error, text);

	g_assert_null(clawt_config_get_routine(fixture.daemon->config,
	                                       "gate"));
	g_clear_pointer(&text, g_free);

	/* the save above was refused, so the deny is still on the agent */
	text = add_through_the_tool(
		&fixture, "worker",
		"{\"id\": \"quiet\", \"instructions\": \"look\", "
		"\"kind\": \"conditional\", \"every\": \"1h\", "
		"\"when\": {\"kind\": \"mailbox\", \"depth\": 1}}",
		&is_error);

	if (is_error)
		g_error("mailbox routine_add: %s", text);

	g_assert_false(is_error);
	g_clear_pointer(&text, g_free);

	/*
	 * That save reloaded the config from the file, which has no deny.
	 * Put it back, then an update that plants a command leaf is the
	 * same refusal and leaves the mailbox tree in place.
	 */
	deny_computer_exec(&fixture, "worker");
	text = update_through_the_tool(
		&fixture, "worker",
		"{\"id\": \"quiet\", "
		"\"when\": {\"kind\": \"command\", \"command\": \"true\"}}",
		&is_error);

	if (!is_error || strstr(text, EXEC_WITHHELD) == NULL)
		g_error("denied routine_update: is_error=%d text=%s",
		        is_error, text);

	routine = clawt_config_get_routine(fixture.daemon->config, "quiet");
	g_assert_nonnull(routine);
	when = clawt_routine_get_json(routine, "when");
	g_assert_nonnull(when);
	g_assert_cmpstr(json_object_get_string_member(
		                json_node_get_object(when), "kind"),
	                ==, "mailbox");

	fixture_teardown(&fixture);
}

/*
 * A routine saved while the agent may run commands is checked again
 * when it runs. Withdrawing clawtilla_computer_exec makes that leaf
 * ERROR, and the computer is not asked: the marker stays absent and
 * the timeout seam stays 0. A git leaf takes the same path.
 */
static void
test_withdrawn_exec_permission_refuses_at_evaluation(void)
{
	Fixture fixture;
	g_autofree gchar *text = NULL;
	g_autofree gchar *workspace = NULL;
	g_autofree gchar *marker = NULL;
	g_autoptr(JsonNode) ran = NULL;
	g_autoptr(JsonNode) refused = NULL;
	g_autoptr(JsonNode) git = NULL;
	g_autoptr(GError) error = NULL;
	gboolean is_error = TRUE;

	fixture_setup(&fixture);
	give_computer(&fixture, "worker");

	workspace = clawt_agent_config_get_workspace(
		clawt_config_get_agent(fixture.daemon->config, "worker"));
	g_assert_nonnull(workspace);
	g_assert_cmpint(g_mkdir_with_parents(workspace, 0700), ==, 0);
	marker = g_build_filename(workspace, "ran-marker", NULL);
	g_unlink(marker);

	text = add_through_the_tool(
		&fixture, "worker",
		"{\"id\": \"touchy\", \"instructions\": \"look\", "
		"\"kind\": \"conditional\", \"every\": \"1h\", "
		"\"when\": {\"kind\": \"command\", "
		"\"command\": \"touch ran-marker\"}}",
		&is_error);

	if (is_error)
		g_error("routine_add while permitted: %s", text);

	clawt_daemon_condition_exec_test_reset_timeout();
	ran = clawt_routine_runner_test(fixture.daemon->routines, "touchy",
	                                NULL, "worker", &error);
	g_assert_no_error(error);
	g_assert_nonnull(ran);
	g_assert_cmpstr(result_of(ran), ==, "true");
	g_assert_true(g_file_test(marker, G_FILE_TEST_EXISTS));
	g_assert_cmpuint(clawt_daemon_condition_exec_test_last_timeout(), >, 0);

	g_assert_cmpint(g_unlink(marker), ==, 0);
	deny_computer_exec(&fixture, "worker");
	clawt_daemon_condition_exec_test_reset_timeout();

	refused = clawt_routine_runner_test(fixture.daemon->routines, "touchy",
	                                    NULL, "worker", &error);
	g_assert_no_error(error);
	g_assert_nonnull(refused);
	g_assert_cmpstr(result_of(refused), ==, "error");
	g_assert_nonnull(strstr(leaf_error(refused), EXEC_WITHHELD));
	g_assert_false(g_file_test(marker, G_FILE_TEST_EXISTS));
	g_assert_cmpuint(clawt_daemon_condition_exec_test_last_timeout(), ==, 0);

	clawt_daemon_condition_exec_test_reset_timeout();
	git = test_tree(&fixture, "worker",
	                "{\"kind\": \"git\", \"repo\": \"src\", "
	                "\"moved\": true}");
	g_assert_cmpstr(result_of(git), ==, "error");
	g_assert_nonnull(strstr(leaf_error(git), EXEC_WITHHELD));
	g_assert_cmpuint(clawt_daemon_condition_exec_test_last_timeout(), ==, 0);

	fixture_teardown(&fixture);
}

/* ── What the daemon's leaves read, and where ────────────────────── */

typedef struct {
	Fixture     *fixture;
	const gchar *tree;
	JsonNode    *answer;
	gint         done;      /* atomic */
} WorkerCheck;

static gpointer
check_on_a_worker(
	gpointer data
){
	WorkerCheck *check = data;

	/* the chief of staff, who may read the operator's decisions */
	check->answer = test_tree(check->fixture, "chief", check->tree);
	g_atomic_int_set(&check->done, TRUE);
	return NULL;
}

/*
 * A check runs on a worker while the daemon's loop goes on editing the
 * config, the agents, their computers and mailboxes, the decisions and
 * the runner's records.  So those are read on the loop: with the loop
 * held, a check that needs one of them waits for it (#999).
 */
static void
test_live_state_is_read_on_the_loop(void)
{
	static const gchar *const trees[] = {
		"{\"kind\": \"agent\", \"state\": \"running\"}",
		"{\"kind\": \"mailbox\", \"depth\": 5}",
		"{\"kind\": \"decision\", \"pending_gt\": 99}",
		"{\"kind\": \"routine\", \"routine\": \"none\", "
		"\"last\": \"succeeded\"}",
		"{\"kind\": \"file\", \"path\": \"no-such-file\"}",
		"{\"kind\": \"command\", \"command\": \"false\", "
		"\"expect_exit\": 0}"
	};
	Fixture fixture;
	guint i;

	fixture_setup(&fixture);
	give_computer(&fixture, "chief");

	for (i = 0; i < G_N_ELEMENTS(trees); i++) {
		WorkerCheck check = { NULL, NULL, NULL, FALSE };
		gint64 deadline;
		GThread *thread;

		g_test_message("%s", trees[i]);
		check.fixture = &fixture;
		check.tree = trees[i];
		thread = g_thread_new("check", check_on_a_worker, &check);

		/* this thread owns the daemon's context, and does not run it */
		g_usleep(200 * G_TIME_SPAN_MILLISECOND);
		g_assert_false(g_atomic_int_get(&check.done));

		deadline = g_get_monotonic_time() + 20 * G_TIME_SPAN_SECOND;
		while (!g_atomic_int_get(&check.done) &&
		       g_get_monotonic_time() < deadline) {
			g_main_context_iteration(fixture.context, FALSE);
			g_usleep(1000);
		}
		g_assert_true(g_atomic_int_get(&check.done));
		g_thread_join(thread);
		g_assert_cmpstr(result_of(check.answer), !=, "true");
		json_node_unref(check.answer);
	}

	fixture_teardown(&fixture);
}

#define STANDUP \
	"{\"agent\": \"worker\", \"instructions\": \"report\", " \
	"\"schedule\": \"daily\"}"

/*
 * `last: succeeded` is how the run went, not that it started: a routine
 * waiting for another's work woke before it was done, and when it had
 * failed (#1001).
 */
static void
test_a_routine_succeeds_when_its_work_does(void)
{
	static const gchar succeeded[] =
		"{\"kind\": \"routine\", \"routine\": \"standup\", "
		"\"last\": \"succeeded\"}";
	static const gchar failed[] =
		"{\"kind\": \"routine\", \"routine\": \"standup\", "
		"\"last\": \"failed\"}";
	Fixture fixture;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *task = NULL;
	guint i;

	fixture_setup(&fixture);
	g_assert_true(save(&fixture, "standup", STANDUP, TRUE, &error));
	g_assert_no_error(error);

	for (i = 0; i < 2; i++) {
		g_autoptr(JsonNode) before = NULL;
		g_autoptr(JsonNode) not_yet = NULL;
		g_autoptr(JsonNode) good = NULL;
		g_autoptr(JsonNode) bad = NULL;

		g_free(task);
		task = g_strdup(clawt_routine_runner_run_now(
			fixture.daemon->routines, "standup", &error));
		g_assert_no_error(error);
		g_assert_nonnull(task);

		/* started, not finished: neither */
		before = test_tree(&fixture, "worker", succeeded);
		g_assert_cmpstr(result_of(before), ==, "false");
		not_yet = test_tree(&fixture, "worker", failed);
		g_assert_cmpstr(result_of(not_yet), ==, "false");

		if (i == 0)
			g_assert_true(clawt_task_manager_fail(fixture.daemon->tasks,
			                                      task, "no"));
		else {
			clawt_task_manager_start(fixture.daemon->tasks, task);
			g_assert_true(clawt_task_manager_complete(
				fixture.daemon->tasks, task, "done"));
		}

		good = test_tree(&fixture, "worker", succeeded);
		g_assert_cmpstr(result_of(good), ==, i == 0 ? "false" : "true");
		bad = test_tree(&fixture, "worker", failed);
		g_assert_cmpstr(result_of(bad), ==, i == 0 ? "true" : "false");
	}

	fixture_teardown(&fixture);
}

/*
 * An event leaf's `agent:` finds an event about the agent whose subject
 * is something else, a routine here, and no other agent's (#1001).
 */
static void
test_an_event_leaf_reads_the_agent_detail(void)
{
	Fixture fixture;
	g_autoptr(GError) error = NULL;
	g_autoptr(JsonNode) baseline = NULL;
	g_autoptr(JsonNode) theirs = NULL;
	g_autoptr(JsonNode) mine = NULL;
	guint i;

	fixture_setup(&fixture);
	g_assert_true(save(&fixture, "watch",
		"{\"agent\": \"worker\", \"instructions\": \"look\", "
		"\"kind\": \"conditional\", \"every\": \"1h\", \"when\": "
		"{\"kind\": \"event\", \"event\": \"routine.turned_off\", "
		"\"agent\": \"worker\"}}", TRUE, &error));
	g_assert_no_error(error);

	baseline = clawt_routine_runner_check_now(fixture.daemon->routines,
	                                          "watch", &error);
	g_assert_no_error(error);
	g_assert_cmpstr(result_of(baseline), ==, "false");

	for (i = 0; i < 2; i++) {
		g_autoptr(ClawtEvent) event = clawt_event_new("routine.turned_off",
		                                              "standup");

		g_usleep(2000);
		clawt_event_set_detail(event, "agent", i == 0 ? "chief" : "worker");
		clawt_event_bus_publish(clawt_daemon_get_event_bus(fixture.daemon),
		                        event);
		clawt_store_writer_flush();
		if (i == 0)
			theirs = clawt_routine_runner_check_now(
				fixture.daemon->routines, "watch", &error);
		else
			mine = clawt_routine_runner_check_now(
				fixture.daemon->routines, "watch", &error);
		g_assert_no_error(error);
	}

	g_assert_cmpstr(result_of(theirs), ==, "false");
	g_assert_cmpstr(result_of(mine), ==, "true");

	fixture_teardown(&fixture);
}

int
main(
	int    argc,
	char **argv
){
	clawt_test_init(&argc, &argv);

	g_test_add_func("/condition-daemon/task-counts-every-task",
	                test_a_task_condition_counts_every_task);
	g_test_add_func("/condition-daemon/live-state-read-on-the-loop",
	                test_live_state_is_read_on_the_loop);
	g_test_add_func("/condition-daemon/routine-outcome",
	                test_a_routine_succeeds_when_its_work_does);
	g_test_add_func("/condition-daemon/event-agent-detail",
	                test_an_event_leaf_reads_the_agent_detail);
	g_test_add_func("/condition-daemon/test-leaves-the-loop-running",
	                test_routine_test_leaves_the_loop_running);
	g_test_add_func("/condition-daemon/test-caps",
	                test_routine_tests_are_capped);
	g_test_add_func("/condition-daemon/test-shutdown",
	                test_routine_test_survives_shutdown);
	g_test_add_func("/condition-daemon/timeout-command-wrap",
	                test_a_timeout_command_still_gets_the_outer_wrap);
	g_test_add_func("/condition-daemon/pod-command-argv",
	                test_pod_commands_are_killed_on_the_computer);
	g_test_add_func("/condition-daemon/pod-command-killed",
	                test_the_wrapped_command_is_really_gone);
	g_test_add_func("/condition-daemon/background-child-reaped",
	                test_a_background_child_dies_when_the_wrap_returns);
	g_test_add_func("/condition-daemon/setsid-child-reaped",
	                test_a_setsid_child_dies_when_the_wrap_returns);
	g_test_add_func("/condition-daemon/term-ignoring-child-reaped",
	                test_a_term_ignoring_child_dies_when_the_wrap_returns);
	g_test_add_func("/condition-daemon/inner-timeout-reaped",
	                test_an_inner_timeout_dies_at_the_outer_deadline);
	g_test_add_func("/condition-daemon/crispy-reaps-setsid",
	                test_crispy_reaps_a_setsid_child);
	g_test_add_func("/condition-daemon/forking-setsid-loop-reaped",
	                test_a_forking_setsid_loop_is_gone_after_the_deadline);
	g_test_add_func("/condition-daemon/missing-python3-refused",
	                test_missing_python3_is_refused);
	g_test_add_func("/condition-daemon/leaf-keeps-daemon-uid",
	                test_the_leaf_keeps_the_daemon_uid_and_gid);
	g_test_add_func("/condition-daemon/fallback-background-status",
	                test_fallback_keeps_a_background_helper_status);
	g_test_add_func("/condition-daemon/fallback-vanished-process",
	                test_fallback_skips_a_process_that_vanishes);
	g_test_add_func("/condition-daemon/fallback-name-not-utf8",
	                test_fallback_reads_a_name_that_is_not_utf8);
	g_test_add_func("/condition-daemon/fallback-prctl-refused",
	                test_fallback_prctl_failure_is_refused);
	g_test_add_func("/condition-daemon/fallback-subreaper-lie-refused",
	                test_fallback_subreaper_lie_is_refused);
	g_test_add_func("/condition-daemon/fallback-fake-proc-refused",
	                test_fallback_fake_proc_is_refused);
	g_test_add_func("/condition-daemon/fallback-listdir-refused",
	                test_fallback_listdir_failure_is_refused);
	g_test_add_func("/condition-daemon/supervise-sentence-last-line",
	                test_supervise_sentence_is_stderr_last_line);
	g_test_add_func("/condition-daemon/command-126-quotes-sentence",
	                test_command_126_quoting_the_sentence_stays_126);
	g_test_add_func("/condition-daemon/pidns-proc-names-the-leaf",
	                test_pidns_proc_names_the_leaf);
	g_test_add_func("/condition-daemon/direct-unshare-falls-through",
	                test_direct_unshare_failure_tries_user_namespace);
	g_test_add_func("/condition-daemon/proc-mount-failure-supervised",
	                test_proc_mount_failure_stays_supervised);
	g_test_add_func("/condition-daemon/pidns-setup-refused",
	                test_pidns_setup_failure_is_refused);
	g_test_add_func("/condition-daemon/private-mount-pidns-sentence",
	                test_private_mount_failure_uses_pidns_sentence);
	g_test_add_func("/condition-daemon/reap-cgroup-under-supervisor",
	                test_reap_cgroup_sits_under_the_supervisor);
	g_test_add_func("/condition-daemon/url-body-cap",
	                test_url_body_stops_at_the_cap);
	g_test_add_func("/condition-daemon/url-redirect-401-cap",
	                test_redirect_and_401_bodies_stay_capped);
	g_test_add_func("/condition-daemon/url-timeout",
	                test_url_timeout_is_a_duration);
	g_test_add_func("/condition-daemon/git-timeout",
	                test_git_leaf_uses_its_timeout);

	g_test_add_func("/condition-daemon/yaml-boolean-command",
	                test_a_boolean_word_command_survives_a_reload);
	g_test_add_func("/condition-daemon/negated-command-needs-expect-exit",
	                test_a_negated_command_needs_expect_exit);
	g_test_add_func("/condition-daemon/yaml-round-trip",
	                test_every_string_field_survives_a_reload);
	g_test_add_func("/condition-daemon/yaml-null-kept",
	                test_a_nullish_string_survives_a_reload);
	g_test_add_func("/condition-daemon/yaml-hand-written",
	                test_a_hand_written_when_is_read_as_yaml_says);

	g_test_add_func("/condition-daemon/venture",
	                test_venture_through_the_daemon);
	g_test_add_func("/condition-daemon/usage", test_usage_through_the_daemon);
	g_test_add_func("/condition-daemon/integration",
	                test_integration_through_the_daemon);
	g_test_add_func("/condition-daemon/crispy",
	                test_crispy_through_the_daemon);
	g_test_add_func("/condition-daemon/exec-cap",
	                test_exec_leaves_are_capped);
	g_test_add_func("/condition-daemon/saved-exec-needs-computer-exec",
	                test_saved_routine_refuses_exec_without_computer_exec);
	g_test_add_func("/condition-daemon/withdrawn-exec-refuses-at-eval",
	                test_withdrawn_exec_permission_refuses_at_evaluation);

	g_test_add_func("/condition-daemon/git-tag-among-thousands",
	                test_git_leaf_finds_a_tag_among_thousands);

	return g_test_run();
}
