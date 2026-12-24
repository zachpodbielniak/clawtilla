/*
 * test-post-durable.c - A post is confirmed only once it is on disk
 * (VENTURE #361)
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * A mailbox writes its in-memory copy first and its file after, on the
 * store writer.  A lease or an acknowledgement that a crash loses is a
 * redelivery; a post that a crash loses is a message its sender was told
 * was queued.  So a request that queues a message answers only once the
 * writer has committed the post to the mailbox file.
 *
 * The proof is a slow disk (clawt_store_writer_set_delay(), 200 ms per
 * job) and a client on the daemon's own socket: when the confirmation
 * arrives, the test opens the mailbox file itself and looks for the row.
 * Meanwhile a 50 ms tick on the daemon's context keeps a record of the
 * longest gap, so the wait is shown not to block the loop.
 *
 * Without the fix (a074ac74) the confirmation arrives first and the file
 * does not have the row yet.
 */

#include <clawtilla.h>

#include <glib/gstdio.h>
#include <sqlite3.h>

#include "clawt-test-util.h"
#include "clawt-store-writer.h"
#include "core/clawt-daemon-private.h"

#ifndef POST_DURABLE_BASE
#include "mailbox/clawt-mailbox-private.h"
#endif

/* How slow the disk is made, and how often the main context must answer. */
#define STORE_DELAY_MS    (200)
#define TICK_MS           (50)

/* Three ticks: room for a loaded machine, well under one store delay. */
#define MAX_GAP_USEC      (3 * TICK_MS * 1000)

/* ── A ticking main context ──────────────────────────────────────── */

typedef struct {
	gint64 last;
	gint64 max_gap;
	guint  ticks;
} Ticker;

static gboolean
on_tick(
	gpointer data
){
	Ticker *ticker = data;
	gint64 now = g_get_monotonic_time();

	if (ticker->last != 0 && now - ticker->last > ticker->max_gap)
		ticker->max_gap = now - ticker->last;
	ticker->last = now;
	ticker->ticks++;

	return G_SOURCE_CONTINUE;
}

static GSource *
ticker_attach(
	GMainContext *context,
	Ticker       *ticker
){
	GSource *source = g_timeout_source_new(TICK_MS);

	memset(ticker, 0, sizeof(*ticker));
	ticker->last = g_get_monotonic_time();
	g_source_set_callback(source, on_tick, ticker, NULL);
	g_source_attach(source, context);

	return source;
}

/* Runs @context until @flag is set, giving up after 30 s. */
static void
run_until(
	GMainContext   *context,
	const gboolean *flag
){
	gint64 give_up = g_get_monotonic_time() + 30 * G_USEC_PER_SEC;

	while (!*flag && g_get_monotonic_time() < give_up)
		g_main_context_iteration(context, TRUE);
}

/* ── The mailbox file, read as a crash would leave it ───────────────── */

/*
 * How many rows of the mailbox file at @path carry @body (in their body).  A connection
 * of the test's own, read-only: what a daemon started after a SIGKILL
 * would find.  -1 when the file cannot be read.
 */
static gint
rows_on_disk(
	const gchar *path,
	const gchar *body
){
	sqlite3 *db = NULL;
	sqlite3_stmt *stmt = NULL;
	gint rows = -1;

	if (sqlite3_open_v2(path, &db, SQLITE_OPEN_READONLY, NULL) != SQLITE_OK)
		goto out;
	sqlite3_busy_timeout(db, 2000);

	/* contains, not equals: a hand-over wraps the work in its own text */
	if (sqlite3_prepare_v2(db,
	        "SELECT count(*) FROM items WHERE instr(body, ?) > 0",
	        -1, &stmt, NULL) != SQLITE_OK)
		goto out;
	sqlite3_bind_text(stmt, 1, body, -1, SQLITE_TRANSIENT);
	if (sqlite3_step(stmt) == SQLITE_ROW)
		rows = sqlite3_column_int(stmt, 0);

out:
	sqlite3_finalize(stmt);
	sqlite3_close(db);
	return rows;
}

/* ── A daemon with a client on its socket ──────────────────────────── */

typedef struct {
	gchar        *dir;
	gchar        *config_path;
	gchar        *mailbox_path;   /* worker's mailbox file */
	ClawtDaemon  *daemon;
	GMainContext *context;
	ClawtClient  *client;
} Fixture;

static void
fixture_setup_with(
	Fixture     *fixture,
	const gchar *chief_extra
){
	g_autofree gchar *yaml = NULL;
	g_autofree gchar *socket_path = NULL;
	g_autoptr(GError) error = NULL;

	fixture->dir = g_dir_make_tmp("clawt-post-durable-XXXXXX", NULL);
	fixture->config_path = g_build_filename(fixture->dir, "config.yaml", NULL);
	fixture->mailbox_path = g_build_filename(fixture->dir, "state", "stores",
	                                         "worker", "mailbox.db", NULL);

	/* hermetic, as test-daemon.c's fixture: nothing outside the temp dir */
	yaml = g_strdup_printf(
		"daemon:\n"
		"  tailscale: false\n"
		"  state_dir: \"%s/state\"\n"
		"  socket: \"%s/daemon.sock\"\n"
		"  automation_dir: \"%s/pods\"\n"
		"skills:\n  dir: \"%s/skills\"\n"
		"defaults:\n  workspace_root: \"%s/agents\"\n"
		"agents:\n  - id: chief\n%s  - id: worker\n",
		fixture->dir, fixture->dir, fixture->dir, fixture->dir,
		fixture->dir, chief_extra != NULL ? chief_extra : "");
	g_file_set_contents(fixture->config_path, yaml, -1, &error);
	g_assert_no_error(error);

	fixture->context = g_main_context_new();
	g_main_context_push_thread_default(fixture->context);
	fixture->daemon = clawt_daemon_new(fixture->config_path, fixture->context);
	g_assert_true(clawt_daemon_start(fixture->daemon, &error));
	g_assert_no_error(error);

	/*
	 * The agents' files -- send_tool() reads chief's link token -- are
	 * written by the render worker after start returns (VENTURE #358).
	 * An agent the daemon spawns waits for its render; this test reads
	 * the token itself, so it waits for the same thing: every render
	 * start queued, landed and delivered.
	 */
	clawt_daemon_render_flush(fixture->daemon);

	/* the client shares the daemon's context; connecting pumps it */
	socket_path = g_build_filename(fixture->dir, "daemon.sock", NULL);
	fixture->client = clawt_client_new(socket_path);
	g_assert_true(clawt_client_connect(fixture->client, &error));
	g_assert_no_error(error);

	/* whatever start queued is written before the disk is made slow */
	clawt_store_writer_flush();
}

static void
fixture_setup(
	Fixture *fixture
){
	fixture_setup_with(fixture, NULL);
}

static void
fixture_teardown(
	Fixture *fixture
){
	clawt_store_writer_set_delay(0);

	g_clear_object(&fixture->client);
	if (fixture->daemon != NULL) {
		clawt_daemon_stop(fixture->daemon);
		clawt_test_daemon_stopped();
		g_clear_object(&fixture->daemon);
	}
	while (g_main_context_iteration(fixture->context, FALSE))
		;
	g_main_context_pop_thread_default(fixture->context);
	g_clear_pointer(&fixture->context, g_main_context_unref);

	clawt_test_remove_tree(fixture->dir);
	g_clear_pointer(&fixture->dir, g_free);
	g_clear_pointer(&fixture->config_path, g_free);
	g_clear_pointer(&fixture->mailbox_path, g_free);
}

/* ── One confirmation, and what the file had when it came ──────────── */

typedef struct {
	Fixture     *fixture;
	const gchar *body;
	gboolean     done;
	gboolean     failed;
	gchar       *error;
	gboolean     is_error;      /* a tool result with isError */
	gint         rows_at_confirm;
	gint64       sent_at;
	gint64       took;
} Confirm;

static void
on_confirmed(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	Confirm *confirm = user_data;
	g_autoptr(JsonNode) reply = NULL;
	g_autoptr(GError) error = NULL;

	reply = clawt_client_request_finish(CLAWT_CLIENT(source), result, &error);

	/* the file, the moment the sender hears */
	confirm->rows_at_confirm = rows_on_disk(confirm->fixture->mailbox_path,
	                                        confirm->body);
	confirm->took = g_get_monotonic_time() - confirm->sent_at;

	if (reply == NULL) {
		confirm->failed = TRUE;
		confirm->error = g_strdup(error != NULL ? error->message : "?");
	} else if (JSON_NODE_HOLDS_OBJECT(reply)) {
		JsonObject *payload = json_node_get_object(reply);

		/* tool.rpc: {"response": {"result": {"isError": ...}}} */
		if (json_object_has_member(payload, "response")) {
			JsonObject *rpc = json_object_get_object_member(payload,
			                                                "response");
			JsonObject *res = (rpc != NULL &&
			                   json_object_has_member(rpc, "result"))
				? json_object_get_object_member(rpc, "result") : NULL;

			if (res != NULL && json_object_has_member(res, "isError"))
				confirm->is_error = json_object_get_boolean_member(res,
				                                                   "isError");
		}
	}

	confirm->done = TRUE;
}

/* msg.send, the operator's post, from the client. */
static void
send_msg(
	Fixture *fixture,
	Confirm *confirm
){
	g_autoptr(JsonBuilder) builder = json_builder_new();

	json_builder_begin_object(builder);
	json_builder_set_member_name(builder, "target");
	json_builder_add_string_value(builder, "worker");
	json_builder_set_member_name(builder, "body");
	json_builder_add_string_value(builder, confirm->body);
	json_builder_end_object(builder);

	confirm->fixture = fixture;
	confirm->sent_at = g_get_monotonic_time();
	clawt_client_request_async(fixture->client, "msg.send",
	                           json_builder_get_root(builder), NULL,
	                           on_confirmed, confirm);
}

/* clawtilla_message_agent, chief to worker, as the MCP server sends it. */
static void
send_tool(
	Fixture *fixture,
	Confirm *confirm
){
	g_autofree gchar *token = NULL;
	g_autofree gchar *token_path = NULL;
	g_autofree gchar *frame = NULL;
	g_autoptr(JsonNode) payload = NULL;
	g_autoptr(GError) error = NULL;

	token_path = g_build_filename(fixture->dir, "state", "agents", "chief",
	                              "token", NULL);
	g_assert_true(g_file_get_contents(token_path, &token, NULL, NULL));
	g_strstrip(token);

	frame = g_strdup_printf(
		"{\"agent\":\"chief\",\"token\":\"%s\",\"request\":"
		"{\"jsonrpc\":\"2.0\",\"id\":7,\"method\":\"tools/call\","
		"\"params\":{\"name\":\"clawtilla_message_agent\","
		"\"arguments\":{\"agent_id\":\"worker\",\"body\":\"%s\"}}}}",
		token, confirm->body);
	payload = json_from_string(frame, &error);
	g_assert_no_error(error);

	confirm->fixture = fixture;
	confirm->sent_at = g_get_monotonic_time();
	clawt_client_request_async(fixture->client, "tool.rpc",
	                           g_steal_pointer(&payload), NULL,
	                           on_confirmed, confirm);
}

typedef void (*SendFunc)(Fixture *fixture, Confirm *confirm);

/*
 * The sender hears "queued" only once the row is in the file, and the
 * daemon's context goes on ticking while the post waits for the disk.
 *
 * clawt-test: serial /post-durable/msg-send/confirmed-after-the-file
 * clawt-test: serial /post-durable/message-agent/confirmed-after-the-file
 * Its bound is on wall-clock time, which a loaded machine breaks,
 * so it runs alone after the parallel run (VENTURE #426).
 */
static void
check_confirmed_after_the_file(
	SendFunc     send,
	const gchar *body
){
	Fixture fixture = { 0 };
	Confirm confirm = { 0 };
	Ticker ticker;
	GSource *tick;

	fixture_setup(&fixture);
	confirm.body = body;

	clawt_store_writer_set_delay(STORE_DELAY_MS);
	tick = ticker_attach(fixture.context, &ticker);

	send(&fixture, &confirm);
	run_until(fixture.context, &confirm.done);

	g_source_destroy(tick);
	g_source_unref(tick);

	g_test_message("confirmed after %" G_GINT64_FORMAT " us; rows in the "
	               "file then: %d; longest gap %" G_GINT64_FORMAT " us over "
	               "%u ticks", confirm.took, confirm.rows_at_confirm,
	               ticker.max_gap, ticker.ticks);

	g_assert_true(confirm.done);
	g_assert_false(confirm.failed);
	g_assert_false(confirm.is_error);
	g_assert_cmpint(confirm.rows_at_confirm, ==, 1);
	g_assert_cmpuint(ticker.ticks, >=, 2);
	g_assert_cmpint(ticker.max_gap, <, MAX_GAP_USEC);

	fixture_teardown(&fixture);
}

static void
test_msg_send_confirmed_after_the_file(void)
{
	check_confirmed_after_the_file(send_msg, "durable by msg.send");
}

static void
test_tool_confirmed_after_the_file(void)
{
	check_confirmed_after_the_file(send_tool, "durable by message_agent");
}

/*
 * A message an action rule held until somebody said yes is sent when the
 * answer comes, long after its request was dispatched -- and its sender
 * still hears "queued" only once it is on disk.  The daemon's own policy
 * hook is replaced by one that says yes from an idle, a moment later.
 */

typedef struct {
	ClawtPolicyReplyFunc reply;
	gpointer             reply_data;
	guint               *asked;
} Approval;

static gboolean
approve_now(
	gpointer data
){
	Approval *approval = data;

	approval->reply(TRUE, NULL, approval->reply_data);
	g_free(approval);
	return G_SOURCE_REMOVE;
}

static void
approve_later(
	const gchar          *agent_id,
	const gchar          *tool,
	ClawtActionClass      action,
	ClawtPolicyMode       mode,
	const gchar          *rule,
	const gchar          *summary,
	ClawtPolicyReplyFunc  reply,
	gpointer              reply_data,
	gpointer              user_data
){
	Approval *approval = g_new0(Approval, 1);
	guint *asked = user_data;

	(void)agent_id; (void)tool; (void)action; (void)mode; (void)rule;
	(void)summary;
	(*asked)++;
	approval->reply = reply;
	approval->reply_data = reply_data;
	/* on the daemon's context, which the fixture made thread-default */
	{
		GSource *later = g_timeout_source_new(20);

		g_source_set_callback(later, approve_now, approval, NULL);
		g_source_attach(later, g_main_context_get_thread_default());
		g_source_unref(later);
	}
}

static void
test_approved_tool_confirmed_after_the_file(void)
{
	Fixture fixture = { 0 };
	Confirm confirm = { 0 };
	guint asked = 0;

	fixture_setup_with(&fixture,
		"    policy:\n      rules: [\"clawtilla_message_agent=ask\"]\n");
	clawt_mcp_tools_set_policy_func(fixture.daemon->mcp_tools, approve_later,
	                                &asked, NULL);

	clawt_store_writer_set_delay(STORE_DELAY_MS);
	confirm.body = "durable after an approval";
	send_tool(&fixture, &confirm);
	run_until(fixture.context, &confirm.done);

	g_test_message("asked %u time(s); confirmed after %" G_GINT64_FORMAT
	               " us; rows in the file then: %d", asked, confirm.took,
	               confirm.rows_at_confirm);

	g_assert_cmpuint(asked, ==, 1);
	g_assert_false(confirm.failed);
	g_assert_false(confirm.is_error);
	g_assert_cmpint(confirm.rows_at_confirm, ==, 1);

	fixture_teardown(&fixture);
}

#ifndef POST_DURABLE_BASE

/*
 * A delegation with a repository hands its work over only once the
 * checkout exists, from git's callback, long after the request returned
 * (VENTURE #362).  The hand-over is still confirmed only once it is in
 * the assignee's mailbox file.
 */
static void
send_delegate(
	Fixture *fixture,
	Confirm *confirm
){
	g_autofree gchar *token = NULL;
	g_autofree gchar *token_path = NULL;
	g_autofree gchar *frame = NULL;
	g_autofree gchar *repo = g_build_filename(fixture->dir, "src", "proj",
	                                          NULL);
	g_autofree gchar *command = NULL;
	g_autoptr(JsonNode) payload = NULL;
	g_autoptr(GError) error = NULL;
	gint status = 1;

	/* a one-commit repository, made without the user's git config */
	command = g_strdup_printf(
		"sh -c 'cd \"%s\" && export GIT_CONFIG_GLOBAL=/dev/null "
		"GIT_CONFIG_NOSYSTEM=1 && git -c init.defaultBranch=main init -q && "
		"echo one > README && git add README && git -c user.name=t "
		"-c user.email=t@example.org -c commit.gpgsign=false commit -q "
		"-m first'", repo);
	g_assert_cmpint(g_mkdir_with_parents(repo, 0700), ==, 0);
	g_assert_true(g_spawn_command_line_sync(command, NULL, NULL, &status,
	                                        NULL));
	g_assert_cmpint(status, ==, 0);

	token_path = g_build_filename(fixture->dir, "state", "agents", "chief",
	                              "token", NULL);
	g_assert_true(g_file_get_contents(token_path, &token, NULL, NULL));
	g_strstrip(token);

	frame = g_strdup_printf(
		"{\"agent\":\"chief\",\"token\":\"%s\",\"request\":"
		"{\"jsonrpc\":\"2.0\",\"id\":9,\"method\":\"tools/call\","
		"\"params\":{\"name\":\"clawtilla_delegate\","
		"\"arguments\":{\"agent_id\":\"worker\",\"task\":\"%s\","
		"\"repo\":\"%s\"}}}}",
		token, confirm->body, repo);
	payload = json_from_string(frame, &error);
	g_assert_no_error(error);

	confirm->fixture = fixture;
	confirm->sent_at = g_get_monotonic_time();
	clawt_client_request_async(fixture->client, "tool.rpc",
	                           g_steal_pointer(&payload), NULL,
	                           on_confirmed, confirm);
}

static void
test_repo_delegation_confirmed_after_the_file(void)
{
	Fixture fixture = { 0 };
	Confirm confirm = { 0 };
	g_autofree gchar *git = g_find_program_in_path("git");

	if (git == NULL) {
		g_test_skip("git is not installed");
		return;
	}

	fixture_setup_with(&fixture, "    chief_of_staff: true\n");
	clawt_store_writer_set_delay(STORE_DELAY_MS);
	confirm.body = "durable hand-over after a checkout";
	send_delegate(&fixture, &confirm);
	run_until(fixture.context, &confirm.done);

	g_test_message("delegated: failed=%d isError=%d; confirmed after %"
	               G_GINT64_FORMAT " us; rows in the file then: %d",
	               confirm.failed, confirm.is_error, confirm.took,
	               confirm.rows_at_confirm);

	g_assert_false(confirm.failed);
	g_assert_false(confirm.is_error);
	g_assert_cmpint(confirm.rows_at_confirm, ==, 1);

	g_free(confirm.error);
	fixture_teardown(&fixture);
}

/* worker's mailbox, as the daemon holds it */
static ClawtMailbox *
worker_mailbox(
	Fixture *fixture
){
	ClawtAgent *agent = clawt_agent_manager_get(
		clawt_daemon_get_agents(fixture->daemon), "worker");

	g_assert_nonnull(agent);
	return clawt_agent_get_mailbox(agent);
}

/*
 * The file refuses the post: the sender is told so -- an error for
 * msg.send, a tool result with isError for message_agent -- and the post
 * is withdrawn from the mailbox, never having been deliverable.  The next
 * post goes through.
 */
static void
check_refused_write(
	SendFunc     send,
	const gchar *body,
	gboolean     tool
){
	Fixture fixture = { 0 };
	Confirm confirm = { 0 };
	Confirm next = { 0 };
	ClawtMailbox *mailbox;
	g_autofree gchar *next_body = g_strconcat(body, ", again", NULL);

	fixture_setup(&fixture);
	mailbox = worker_mailbox(&fixture);
	confirm.body = body;

	clawt_mailbox_test_fail_writes(mailbox, 1);
	send(&fixture, &confirm);
	run_until(fixture.context, &confirm.done);

	g_test_message("refused: failed=%d isError=%d error=%s",
	               confirm.failed, confirm.is_error,
	               confirm.error != NULL ? confirm.error : "(none)");

	if (tool)
		g_assert_true(confirm.is_error);
	else {
		g_assert_true(confirm.failed);
		g_assert_nonnull(strstr(confirm.error, "not queued"));
	}
	g_assert_cmpint(confirm.rows_at_confirm, ==, 0);

	/* withdrawn from the copy: nothing to lease, nothing counted */
	g_assert_cmpuint(clawt_mailbox_depth(mailbox), ==, 0);

	next.body = next_body;
	send(&fixture, &next);
	run_until(fixture.context, &next.done);
	g_assert_false(next.failed);
	g_assert_false(next.is_error);
	g_assert_cmpint(next.rows_at_confirm, ==, 1);
	g_assert_cmpuint(clawt_mailbox_depth(mailbox), ==, 1);

	g_free(confirm.error);
	g_free(next.error);
	fixture_teardown(&fixture);
}

static void
test_msg_send_refused_write_is_an_error(void)
{
	check_refused_write(send_msg, "refused by msg.send", FALSE);
}

static void
test_tool_refused_write_is_an_error(void)
{
	check_refused_write(send_tool, "refused by message_agent", TRUE);
}

/*
 * A request that posts and saves the configuration hears both outcomes.
 * No verb does both today, so the save is made where the request's post
 * is announced -- "mailbox.queued", emitted inside the request -- and the
 * config file is edited by hand first, so that save is refused.  The
 * answer is the refusal, saying the message was queued; and it was: the
 * row is in the file when the answer comes.
 */
typedef struct {
	ClawtConfig *config;
	gboolean     saved;
} SaveOnQueue;

static void
on_event_save(
	ClawtEventBus *bus,
	ClawtEvent    *event,
	gpointer       user_data
){
	SaveOnQueue *save = user_data;

	(void)bus;

	if (save->saved ||
	    g_strcmp0(clawt_event_get_kind(event), "mailbox.queued") != 0)
		return;

	save->saved = TRUE;
	clawt_config_set_boolean(save->config, "orchestration.incidents.enabled",
	                         FALSE);
	/* captured by the request; refused when it reaches the file */
	clawt_config_save(save->config, NULL);
}

static void
test_refused_save_beside_a_post_is_the_answer(void)
{
	Fixture fixture = { 0 };
	Confirm confirm = { 0 };
	SaveOnQueue save = { 0 };
	g_autofree gchar *text = NULL;
	g_autofree gchar *edited = NULL;
	gulong handler;

	fixture_setup(&fixture);
	save.config = clawt_daemon_get_config(fixture.daemon);

	/* a hand edit: the daemon's next save is refused */
	g_assert_true(g_file_get_contents(fixture.config_path, &text, NULL,
	                                  NULL));
	edited = g_strconcat(text, "federation:\n  ping_seconds: 31\n", NULL);
	g_assert_true(g_file_set_contents(fixture.config_path, edited, -1, NULL));

	handler = g_signal_connect(clawt_daemon_get_event_bus(fixture.daemon),
	                           "event", G_CALLBACK(on_event_save), &save);

	clawt_store_writer_set_delay(STORE_DELAY_MS);
	confirm.body = "posted beside a refused save";
	send_msg(&fixture, &confirm);
	run_until(fixture.context, &confirm.done);
	g_signal_handler_disconnect(clawt_daemon_get_event_bus(fixture.daemon),
	                            handler);

	g_test_message("answer: failed=%d error=%s", confirm.failed,
	               confirm.error != NULL ? confirm.error : "(none)");

	g_assert_true(save.saved);
	g_assert_true(confirm.failed);
	g_assert_nonnull(strstr(confirm.error, "changed on disk"));
	g_assert_nonnull(strstr(confirm.error, "was queued"));
	g_assert_cmpint(confirm.rows_at_confirm, ==, 1);

	g_free(confirm.error);
	fixture_teardown(&fixture);
}

/* ── The mailbox itself ──────────────────────────────────────────── */

typedef struct {
	gboolean  done;
	gboolean  ok;
	GError   *error;
} Landed;

static void
on_landed(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	Landed *landed = user_data;

	(void)source;
	landed->ok = clawt_mailbox_landed_finish(result, &landed->error);
	landed->done = TRUE;
}

/*
 * A held post is in the queue -- listed, counted -- but no lease takes
 * it until its write has landed; then a lease does.  A plain post behind
 * it is not held up by it.
 */
static void
test_held_until_landed(void)
{
	g_autofree gchar *dir = g_dir_make_tmp("clawt-held-XXXXXX", NULL);
	g_autofree gchar *path = g_build_filename(dir, "mailbox.db", NULL);
	g_autoptr(GMainContext) context = g_main_context_new();
	g_autoptr(ClawtMailbox) mailbox = NULL;
	g_autoptr(ClawtMailboxItem) held_item = NULL;
	g_autoptr(ClawtMailboxItem) plain_item = NULL;
	g_autoptr(ClawtMailboxItem) leased = NULL;
	g_autoptr(ClawtMailboxItem) none = NULL;
	g_autoptr(ClawtMailboxItem) after = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *held_id = NULL;
	g_autofree gchar *plain_id = NULL;
	Landed landed = { 0 };

	g_main_context_push_thread_default(context);
	mailbox = clawt_mailbox_new("worker", path, &error);
	g_assert_no_error(error);

	clawt_store_writer_set_delay(STORE_DELAY_MS);

	held_item = clawt_mailbox_item_new("user", "worker", "held");
	clawt_mailbox_item_set_priority(held_item, CLAWT_PRIORITY_URGENT);
	held_id = clawt_mailbox_post_held(mailbox, held_item, &error);
	g_assert_no_error(error);
	g_assert_true(clawt_mailbox_is_held(mailbox, held_id));
	g_assert_cmpuint(clawt_mailbox_depth(mailbox), ==, 1);

	/* not by band, not by id */
	none = clawt_mailbox_lease_id(mailbox, held_id, 0);
	g_assert_null(none);

	/* a plain post behind it is leased past it */
	plain_item = clawt_mailbox_item_new("user", "worker", "plain");
	plain_id = clawt_mailbox_post(mailbox, plain_item, &error);
	g_assert_no_error(error);
	leased = clawt_mailbox_lease(mailbox, 0);
	g_assert_nonnull(leased);
	g_assert_cmpstr(clawt_mailbox_item_get_id(leased), ==, plain_id);
	g_clear_pointer(&leased, clawt_mailbox_item_free);

	clawt_mailbox_landed_async(mailbox, held_id, on_landed, &landed);
	run_until(context, &landed.done);
	g_assert_true(landed.ok);
	g_assert_no_error(landed.error);
	g_assert_false(clawt_mailbox_is_held(mailbox, held_id));
	g_assert_cmpint(rows_on_disk(path, "held"), ==, 1);

	clawt_store_writer_set_delay(0);
	leased = clawt_mailbox_lease(mailbox, 0);
	g_assert_nonnull(leased);
	g_assert_cmpstr(clawt_mailbox_item_get_id(leased), ==, held_id);

	/* an id that is not held answers at once, and TRUE */
	memset(&landed, 0, sizeof(landed));
	clawt_mailbox_landed_async(mailbox, plain_id, on_landed, &landed);
	run_until(context, &landed.done);
	g_assert_true(landed.ok);

	/* the file has the lease too, once the mailbox closes */
	g_clear_object(&mailbox);
	mailbox = clawt_mailbox_new("worker", path, &error);
	g_assert_no_error(error);
	after = clawt_mailbox_get(mailbox, held_id);
	g_assert_nonnull(after);
	g_assert_cmpint(clawt_mailbox_item_get_state(after), ==,
	                CLAWT_MAILBOX_LEASED);

	g_clear_object(&mailbox);
	while (g_main_context_iteration(context, FALSE))
		;
	g_main_context_pop_thread_default(context);
	clawt_test_remove_tree(dir);
}

/*
 * A held post the file refuses is withdrawn: not in the copy, not in the
 * file, never leased -- not even reopened.
 */
static void
test_refused_post_is_withdrawn(void)
{
	g_autofree gchar *dir = g_dir_make_tmp("clawt-held-refused-XXXXXX", NULL);
	g_autofree gchar *path = g_build_filename(dir, "mailbox.db", NULL);
	g_autoptr(GMainContext) context = g_main_context_new();
	g_autoptr(ClawtMailbox) mailbox = NULL;
	g_autoptr(ClawtMailboxItem) item = NULL;
	g_autoptr(ClawtMailboxItem) gone = NULL;
	g_autoptr(ClawtMailboxItem) none = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *id = NULL;
	Landed landed = { 0 };

	g_main_context_push_thread_default(context);
	mailbox = clawt_mailbox_new("worker", path, &error);
	g_assert_no_error(error);

	clawt_mailbox_test_fail_writes(mailbox, 1);
	item = clawt_mailbox_item_new("user", "worker", "refused");
	id = clawt_mailbox_post_held(mailbox, item, &error);
	g_assert_no_error(error);

	clawt_mailbox_landed_async(mailbox, id, on_landed, &landed);
	run_until(context, &landed.done);
	g_assert_false(landed.ok);
	g_assert_error(landed.error, CLAWT_ERROR, CLAWT_ERROR_FAILED);
	g_test_message("refused: %s", landed.error->message);
	g_clear_error(&landed.error);

	gone = clawt_mailbox_get(mailbox, id);
	g_assert_null(gone);
	none = clawt_mailbox_lease(mailbox, 0);
	g_assert_null(none);
	g_assert_cmpuint(clawt_mailbox_depth(mailbox), ==, 0);

	g_clear_object(&mailbox);
	g_assert_cmpint(rows_on_disk(path, "refused"), ==, 0);

	while (g_main_context_iteration(context, FALSE))
		;
	g_main_context_pop_thread_default(context);
	clawt_test_remove_tree(dir);
}

/*
 * A mailbox closed with a sender still waiting: the close writes the
 * post, and the sender hears it landed -- from an idle afterwards, not
 * from inside the close.
 */
static void
test_close_answers_the_waiting_sender(void)
{
	g_autofree gchar *dir = g_dir_make_tmp("clawt-held-close-XXXXXX", NULL);
	g_autofree gchar *path = g_build_filename(dir, "mailbox.db", NULL);
	g_autoptr(GMainContext) context = g_main_context_new();
	g_autoptr(ClawtMailbox) mailbox = NULL;
	g_autoptr(ClawtMailboxItem) item = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *id = NULL;
	Landed landed = { 0 };

	g_main_context_push_thread_default(context);
	mailbox = clawt_mailbox_new("worker", path, &error);
	g_assert_no_error(error);

	clawt_store_writer_set_delay(50);
	item = clawt_mailbox_item_new("user", "worker", "closing");
	id = clawt_mailbox_post_held(mailbox, item, &error);
	g_assert_no_error(error);
	clawt_mailbox_landed_async(mailbox, id, on_landed, &landed);

	g_clear_object(&mailbox);
	g_assert_false(landed.done);
	clawt_store_writer_set_delay(0);

	run_until(context, &landed.done);
	g_assert_true(landed.ok);
	g_assert_cmpint(rows_on_disk(path, "closing"), ==, 1);

	while (g_main_context_iteration(context, FALSE))
		;
	g_main_context_pop_thread_default(context);
	clawt_test_remove_tree(dir);
}

/*
 * The answer lands on the mailbox's context, not the thread-default
 * one (VENTURE #782).  An embedded daemon's loop is not the global
 * default, and nothing is pushed when msg.send asks: the GTask went to
 * a context nobody iterates, the deferred reply was never sent, and the
 * task kept its mailbox reference.  Nothing is pushed here either, and
 * only the mailbox's own context is iterated.
 */
static void
on_session_written(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	Landed *landed = user_data;

	landed->ok = clawt_mailbox_turn_set_cli_session_finish(
		CLAWT_MAILBOX(source), result, &landed->error);
	landed->done = TRUE;
}

static gboolean
wake_tick(
	gpointer user_data
){
	(void)user_data;
	return G_SOURCE_CONTINUE;
}

/* run_until(), with a ticker so a callback that never comes cannot hang. */
static void
run_until_ticking(
	GMainContext   *context,
	const gboolean *flag
){
	GSource *tick = g_timeout_source_new(20);
	gint64 give_up = g_get_monotonic_time() + 10 * G_USEC_PER_SEC;

	g_source_set_callback(tick, wake_tick, NULL, NULL);
	g_source_attach(tick, context);

	while (!*flag && g_get_monotonic_time() < give_up)
		g_main_context_iteration(context, TRUE);

	g_source_destroy(tick);
	g_source_unref(tick);
}

static void
test_answers_land_on_the_mailbox_context(void)
{
	g_autofree gchar *dir = g_dir_make_tmp("clawt-held-ctx-XXXXXX", NULL);
	g_autofree gchar *path = g_build_filename(dir, "mailbox.db", NULL);
	g_autoptr(GMainContext) context = g_main_context_new();
	g_autoptr(ClawtMailbox) mailbox = NULL;
	g_autoptr(ClawtMailboxItem) item = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *id = NULL;
	Landed landed = { 0 };
	Landed written = { 0 };

	mailbox = clawt_mailbox_new_on_context("worker", path, context, &error);
	g_assert_no_error(error);

	item = clawt_mailbox_item_new("user", "worker", "elsewhere");
	id = clawt_mailbox_post_held(mailbox, item, &error);
	g_assert_no_error(error);

	clawt_mailbox_landed_async(mailbox, id, on_landed, &landed);
	run_until_ticking(context, &landed.done);
	g_assert_true(landed.done);
	g_assert_true(landed.ok);

	clawt_mailbox_turn_set_cli_session_async(mailbox, "dm:user:worker",
		"0b6c1f3e-0000-4000-8000-000000000782", on_session_written,
		&written);
	run_until_ticking(context, &written.done);
	g_assert_true(written.done);
	g_assert_no_error(written.error);

	g_clear_object(&mailbox);
	while (g_main_context_iteration(context, FALSE))
		;
	clawt_test_remove_tree(dir);
}

#endif /* POST_DURABLE_BASE */

int
main(int argc, char *argv[])
{
	clawt_test_init(&argc, &argv);

	g_test_add_func("/post-durable/msg-send/confirmed-after-the-file",
	                test_msg_send_confirmed_after_the_file);
	g_test_add_func("/post-durable/message-agent/confirmed-after-the-file",
	                test_tool_confirmed_after_the_file);
	g_test_add_func("/post-durable/message-agent/approved-confirmed-after-the-file",
	                test_approved_tool_confirmed_after_the_file);
#ifndef POST_DURABLE_BASE
	g_test_add_func("/post-durable/delegate/repo-confirmed-after-the-file",
	                test_repo_delegation_confirmed_after_the_file);
	g_test_add_func("/post-durable/msg-send/refused-write-is-an-error",
	                test_msg_send_refused_write_is_an_error);
	g_test_add_func("/post-durable/message-agent/refused-write-is-an-error",
	                test_tool_refused_write_is_an_error);
	g_test_add_func("/post-durable/msg-send/refused-save-beside-a-post",
	                test_refused_save_beside_a_post_is_the_answer);
	g_test_add_func("/post-durable/mailbox/held-until-landed",
	                test_held_until_landed);
	g_test_add_func("/post-durable/mailbox/refused-post-is-withdrawn",
	                test_refused_post_is_withdrawn);
	g_test_add_func("/post-durable/mailbox/close-answers-the-waiting-sender",
	                test_close_answers_the_waiting_sender);
	g_test_add_func("/post-durable/mailbox/answers-on-its-context",
	                test_answers_land_on_the_mailbox_context);
#endif

	return g_test_run();
}
