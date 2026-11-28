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
#include <string.h>

#include "clawt-test-util.h"
#include "core/clawt-daemon-private.h"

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
		"      condition_exec_limit: -1\n",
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
	 * routine.test runs on the daemon's loop.  Owning its context here
	 * is that: the services read main-loop state in place, as they do
	 * for the IPC verb, rather than handing it to a loop nobody runs.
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

	clawt_daemon_stop(fixture->daemon);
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
 * tools.condition_exec_limit counts every command, script_file and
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
	g_assert_nonnull(strstr(error->message, "3 command, script_file and "
	                                        "crispy leaves (1 here, 2 in its "
	                                        "other routines)"));
	g_clear_error(&error);
	g_assert_null(clawt_config_get_routine(fixture.daemon->config, "third"));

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

int
main(
	int    argc,
	char **argv
){
	g_test_init(&argc, &argv, NULL);

	g_test_add_func("/condition-daemon/venture",
	                test_venture_through_the_daemon);
	g_test_add_func("/condition-daemon/usage", test_usage_through_the_daemon);
	g_test_add_func("/condition-daemon/integration",
	                test_integration_through_the_daemon);
	g_test_add_func("/condition-daemon/crispy",
	                test_crispy_through_the_daemon);
	g_test_add_func("/condition-daemon/exec-cap",
	                test_exec_leaves_are_capped);

	return g_test_run();
}
