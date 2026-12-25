/*
 * test-store-offloop.c - The daemon's stores are written off its main
 * context (VENTURE #361)
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * Three paths used to run SQLite on the daemon's main context on every
 * turn: the usage drain after each reply, an agent's mailbox leasing and
 * acknowledging, and an office character's media spend.  Each now goes
 * to the store writer (src/clawt-store-writer.h).
 *
 * The proof is a slow disk: clawt_store_writer_set_delay() makes every
 * store job sleep 200 ms before it runs, and a 50 ms timeout on the main
 * context keeps a record of the longest gap between its ticks.  While a
 * reply is drained, a message is leased and acknowledged, or a media
 * spend is recorded, the ticks keep coming.  Code that waits on the store
 * on the main context shows a gap of at least the delay.
 */

/*
 * clawt-test: serial
 * Nearly every case here bounds wall-clock time -- the loop kept turning,
 * the call came back before the slow write did -- which a loaded machine
 * breaks, so the binary runs alone after the parallel run (VENTURE #426).
 */

#include <clawtilla.h>

#include <glib/gstdio.h>
#include <sqlite3.h>
#include <ai-glib.h>

#include "clawt-test-util.h"
#include "clawt-store-writer.h"

#include "core/clawt-daemon-private.h"
#include "usage/clawt-usage-private.h"
#include "chat/clawt-read-store.h"

/* How slow the disk is made, and how often the main context must answer. */
#define STORE_DELAY_MS    (200)
#define TICK_MS           (50)

/*
 * The longest gap allowed between two ticks.  Three ticks: room for a
 * loaded test machine, and still well under the one store delay a
 * blocking call would add (two, for a lease and its acknowledgement).
 */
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

/* A @TICK_MS timeout on @context, recording into @ticker. */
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

/* Runs @context until @flag is set (if given) and @usec have passed. */
static void
run_for(
	GMainContext   *context,
	gint64          usec,
	const gboolean *flag
){
	gint64 deadline = g_get_monotonic_time() + usec;
	gint64 give_up = g_get_monotonic_time() + 30 * G_USEC_PER_SEC;

	while ((g_get_monotonic_time() < deadline ||
	        (flag != NULL && !*flag)) &&
	       g_get_monotonic_time() < give_up)
		g_main_context_iteration(context, TRUE);
}

/* ── A daemon to drive ───────────────────────────────────────────── */

typedef struct {
	gchar        *dir;
	gchar        *config_path;
	ClawtDaemon  *daemon;
	GMainContext *context;
} Fixture;

static void
fixture_setup(
	Fixture     *fixture,
	const gchar *extra_yaml
){
	g_autofree gchar *yaml = NULL;
	g_autoptr(GError) error = NULL;

	fixture->dir = g_dir_make_tmp("clawt-offloop-XXXXXX", NULL);
	fixture->config_path = g_build_filename(fixture->dir, "config.yaml", NULL);

	/* hermetic, as test-daemon.c's fixture: nothing outside the temp dir */
	yaml = g_strdup_printf(
		"daemon:\n"
		"  tailscale: false\n"
		"  state_dir: \"%s/state\"\n"
		"  socket: \"%s/daemon.sock\"\n"
		"  automation_dir: \"%s/pods\"\n"
		"skills:\n  dir: \"%s/skills\"\n"
		"defaults:\n  workspace_root: \"%s/agents\"\n"
		"%s",
		fixture->dir, fixture->dir, fixture->dir, fixture->dir,
		fixture->dir, extra_yaml != NULL ? extra_yaml : "");
	g_file_set_contents(fixture->config_path, yaml, -1, &error);
	g_assert_no_error(error);

	fixture->context = g_main_context_new();
	fixture->daemon = clawt_daemon_new(fixture->config_path, fixture->context);
}

static void
fixture_teardown(
	Fixture *fixture
){
	clawt_store_writer_set_delay(0);

	if (fixture->daemon != NULL) {
		clawt_daemon_stop(fixture->daemon);
		clawt_test_daemon_stopped();
		g_clear_object(&fixture->daemon);
	}

	if (fixture->context != NULL)
		while (g_main_context_iteration(fixture->context, FALSE))
			;

	g_clear_pointer(&fixture->context, g_main_context_unref);
	if (fixture->dir != NULL)
		clawt_test_remove_tree(fixture->dir);
	g_clear_pointer(&fixture->dir, g_free);
	g_clear_pointer(&fixture->config_path, g_free);
}

/* ── (a) A reply's usage drain ───────────────────────────────────── */

typedef struct {
	Fixture     *fixture;
	const gchar *task_id;
	gint64       took;
	gboolean     sent;
} Reply;

/* On the daemon's context: the agent's reply, as the link delivers it. */
static gboolean
send_reply(
	gpointer data
){
	Reply *reply = data;
	ClawtLinkServer *links = clawt_daemon_get_link_server(reply->fixture->daemon);
	gint64 start = g_get_monotonic_time();

	g_signal_emit_by_name(links, "message", "worker", "dm:user:worker",
	                      "Done", reply->task_id);
	reply->took = g_get_monotonic_time() - start;
	reply->sent = TRUE;

	return G_SOURCE_REMOVE;
}

static void
test_reply_drain_keeps_the_loop_running(void)
{
	Fixture fixture = { 0 };
	g_autoptr(ClawtConfig) config = NULL;
	g_autoptr(LcDatabase) db = LC_DATABASE(lc_sqlite_database_new());
	g_autoptr(GError) error = NULL;
	g_autofree gchar *state_dir = NULL;
	g_autofree gchar *db_path = NULL;
	g_autofree gchar *sessions = NULL;
	ClawtTask *task;
	Ticker ticker;
	GSource *tick;
	Reply reply = { 0 };
	gint64 now = g_get_real_time() / G_USEC_PER_SEC;
	gint64 deadline;

	fixture_setup(&fixture, "agents:\n  - id: worker\n");
	config = clawt_config_load(fixture.config_path, &error);
	g_assert_no_error(error);
	state_dir = clawt_config_agent_state_dir(config, "worker");
	db_path = clawt_usage_database_path(state_dir);
	sessions = g_path_get_dirname(db_path);
	g_assert_cmpint(g_mkdir_with_parents(sessions, 0700), ==, 0);

	g_assert_true(clawt_daemon_start(fixture.daemon, &error));
	g_assert_no_error(error);
	task = clawt_task_manager_create(fixture.daemon->tasks, "user", "worker",
	                                 "a costly turn", NULL, &error);
	g_assert_no_error(error);
	g_assert_true(clawt_task_manager_start(fixture.daemon->tasks,
	                                       clawt_task_get_id(task)));

	/* the turn the reply ends, as libreclaw records it */
	g_assert_true(lc_database_open(db, db_path, &error));
	g_assert_true(lc_database_add_token_usage(db, "turn", "clawtilla", "room",
		"model", "model", 1, 1, 750000, now, &error));
	g_assert_no_error(error);
	lc_database_close(db);

	clawt_store_writer_set_delay(STORE_DELAY_MS);
	tick = ticker_attach(fixture.context, &ticker);
	reply.fixture = &fixture;
	reply.task_id = clawt_task_get_id(task);
	{
		GSource *idle = g_idle_source_new();

		g_source_set_callback(idle, send_reply, &reply, NULL);
		g_source_attach(idle, fixture.context);
		g_source_unref(idle);
	}

	/* until the charge lands, and a little past the store's delay */
	run_for(fixture.context, 2 * STORE_DELAY_MS * 1000, &reply.sent);
	deadline = g_get_monotonic_time() + 30 * G_USEC_PER_SEC;
	while (clawt_loop_guard_get_task_spend(fixture.daemon->guard,
	           clawt_task_get_id(task)) < 0.75 &&
	       g_get_monotonic_time() < deadline)
		g_main_context_iteration(fixture.context, TRUE);

	g_source_destroy(tick);
	g_source_unref(tick);

	g_test_message("reply took %" G_GINT64_FORMAT " us, longest gap %"
	               G_GINT64_FORMAT " us over %u ticks", reply.took,
	               ticker.max_gap, ticker.ticks);
	g_assert_cmpfloat(clawt_loop_guard_get_task_spend(fixture.daemon->guard,
		clawt_task_get_id(task)), ==, 0.75);
	g_assert_cmpint(reply.took, <, STORE_DELAY_MS * 1000);
	g_assert_cmpint(ticker.max_gap, <, MAX_GAP_USEC);

	fixture_teardown(&fixture);
}

/*
 * A drain lands on the thread that asked, never on the writer.  The
 * caller's context here is the global default, and the main thread is
 * not iterating it while the drain runs, so the writer could acquire it:
 * g_main_context_invoke() would then run the landing -- the daemon's
 * bookkeeping -- on the writer thread.
 */
typedef struct {
	GThread  *thread;
	gint64    cost;
	gboolean  landed;
} Landing;

static void
on_drained(
	ClawtUsage  *usage,
	const gchar *agent_id,
	gint64       cost_micros,
	gpointer     user_data
){
	Landing *landing = user_data;

	(void)usage;
	(void)agent_id;
	landing->thread = g_thread_self();
	landing->cost = cost_micros;
	landing->landed = TRUE;
}

static void
test_drain_lands_on_the_callers_thread(void)
{
	g_autofree gchar *dir = g_dir_make_tmp("clawt-offloop-land-XXXXXX", NULL);
	g_autofree gchar *db_path = g_build_filename(dir, "libreclaw.db", NULL);
	g_autoptr(LcDatabase) db = LC_DATABASE(lc_sqlite_database_new());
	g_autoptr(ClawtUsage) usage = clawt_usage_new();
	g_autoptr(GError) error = NULL;
	gint64 now = g_get_real_time() / G_USEC_PER_SEC;
	gint64 give_up;
	Landing landing = { NULL, 0, FALSE };

	g_assert_true(lc_database_open(db, db_path, &error));
	g_assert_no_error(error);
	lc_database_close(db);
	g_assert_true(clawt_usage_prime(usage, "worker", db_path, &error));
	g_assert_no_error(error);
	g_assert_true(lc_database_open(db, db_path, &error));
	g_assert_true(lc_database_add_token_usage(db, "turn", "clawtilla", "room",
		"model", "model", 1, 1, 125000, now, &error));
	g_assert_no_error(error);
	lc_database_close(db);

	clawt_usage_drain_tagged_async(usage, "worker", db_path, NULL,
	                               on_drained, &landing, NULL);

	/* the writer finishes while nobody iterates the default context */
	clawt_store_writer_flush();
	g_usleep(50 * 1000);

	give_up = g_get_monotonic_time() + 10 * G_USEC_PER_SEC;
	while (!landing.landed && g_get_monotonic_time() < give_up)
		g_main_context_iteration(NULL, TRUE);

	g_assert_true(landing.landed);
	g_assert_true(landing.thread == g_thread_self());
	g_assert_cmpint(landing.cost, ==, 125000);

	g_clear_object(&usage);
	clawt_test_remove_tree(dir);
}

/* ── (a') Priming an agent's usage when its link comes up ─────────── */

typedef struct {
	Fixture  *fixture;
	gint64    took;
	gboolean  sent;
} LinkUp;

/* On the daemon's context: the link server announcing the agent. */
static gboolean
announce_link(
	gpointer data
){
	LinkUp *up = data;
	ClawtLinkServer *links = clawt_daemon_get_link_server(up->fixture->daemon);
	gint64 start = g_get_monotonic_time();

	g_signal_emit_by_name(links, "link-added", "worker");
	up->took = g_get_monotonic_time() - start;
	up->sent = TRUE;

	return G_SOURCE_REMOVE;
}

/*
 * VENTURE #416: prime_agent_usage() opened and queried the agent's
 * libreclaw database on the daemon's context at every link-up and start.
 * It is queued on the store writer now, ahead of the drains -- so the
 * link-up returns in less than one slow store job, the ticks keep coming,
 * and the turn recorded before the link came up is still history: the
 * first drain afterwards charges only what came after it.
 */
static void
test_link_up_primes_off_the_loop(void)
{
	Fixture fixture = { 0 };
	g_autoptr(ClawtConfig) config = NULL;
	g_autoptr(LcDatabase) db = LC_DATABASE(lc_sqlite_database_new());
	g_autoptr(GError) error = NULL;
	g_autofree gchar *state_dir = NULL;
	g_autofree gchar *db_path = NULL;
	g_autofree gchar *sessions = NULL;
	gint64 now = g_get_real_time() / G_USEC_PER_SEC;
	gint64 give_up;
	Landing landing = { NULL, 0, FALSE };
	LinkUp up = { 0 };
	Ticker ticker;
	GSource *tick;
	GSource *idle;

	fixture_setup(&fixture, "agents:\n  - id: worker\n");
	config = clawt_config_load(fixture.config_path, &error);
	g_assert_no_error(error);
	state_dir = clawt_config_agent_state_dir(config, "worker");
	db_path = clawt_usage_database_path(state_dir);
	sessions = g_path_get_dirname(db_path);
	g_assert_cmpint(g_mkdir_with_parents(sessions, 0700), ==, 0);

	/* a turn from before this daemon: history, never charged */
	g_assert_true(lc_database_open(db, db_path, &error));
	g_assert_true(lc_database_add_token_usage(db, "old", "clawtilla", "room",
		"model", "model", 1, 1, 900000, now - 60, &error));
	g_assert_no_error(error);
	lc_database_close(db);

	g_assert_true(clawt_daemon_start(fixture.daemon, &error));
	g_assert_no_error(error);
	clawt_store_writer_flush();
	/* whatever start primed, so the link-up is the one that primes */
	clawt_usage_forget(fixture.daemon->usage, "worker");
	g_assert_false(clawt_usage_is_primed(fixture.daemon->usage, "worker"));

	clawt_store_writer_set_delay(STORE_DELAY_MS);
	tick = ticker_attach(fixture.context, &ticker);
	up.fixture = &fixture;
	idle = g_idle_source_new();
	g_source_set_callback(idle, announce_link, &up, NULL);
	g_source_attach(idle, fixture.context);
	g_source_unref(idle);

	/* less than one store delay: the prime is still queued after it */
	run_for(fixture.context, STORE_DELAY_MS * 1000 / 2, &up.sent);

	g_source_destroy(tick);
	g_source_unref(tick);

	g_test_message("link-up took %" G_GINT64_FORMAT " us, longest gap %"
	               G_GINT64_FORMAT " us over %u ticks", up.took,
	               ticker.max_gap, ticker.ticks);
	g_assert_cmpint(up.took, <, STORE_DELAY_MS * 1000);
	g_assert_cmpint(ticker.max_gap, <, MAX_GAP_USEC);

	/*
	 * Not primed on the caller: the job is still behind the slow writer.
	 * A link-up that primed synchronously is primed here already.
	 */
	g_assert_false(clawt_usage_is_primed(fixture.daemon->usage, "worker"));

	/* the turn after the link came up is the only one charged */
	clawt_store_writer_set_delay(0);
	clawt_store_writer_flush();
	g_assert_true(clawt_usage_is_primed(fixture.daemon->usage, "worker"));
	g_assert_true(lc_database_open(db, db_path, &error));
	g_assert_true(lc_database_add_token_usage(db, "new", "clawtilla", "room",
		"model", "model", 1, 1, 125000, now, &error));
	g_assert_no_error(error);
	lc_database_close(db);

	/* landing where this test iterates */
	g_main_context_push_thread_default(fixture.context);
	clawt_usage_drain_tagged_async(fixture.daemon->usage, "worker", db_path,
	                               NULL, on_drained, &landing, NULL);
	g_main_context_pop_thread_default(fixture.context);
	give_up = g_get_monotonic_time() + 10 * G_USEC_PER_SEC;
	while (!landing.landed && g_get_monotonic_time() < give_up)
		g_main_context_iteration(fixture.context, TRUE);

	g_assert_true(landing.landed);
	g_assert_cmpint(landing.cost, ==, 125000);

	fixture_teardown(&fixture);
}

/* ── (a'') Indexing a routed message ─────────────────────────────── */

/*
 * VENTURE #416: the router indexed every message it recorded into the
 * transcript index on the daemon's context -- an INSERT, two more where
 * FTS5 exists.  It is a store job now: with the writer slowed the record
 * returns at once and the row is not there yet; after a flush it is.
 */
static void
test_transcript_index_off_the_loop(void)
{
	Fixture fixture = { 0 };
	g_autoptr(GError) error = NULL;
	g_autoptr(ClawtMessage) message = NULL;
	gint64 start;
	gint64 took;
	guint before;

	fixture_setup(&fixture, "agents:\n  - id: worker\n");
	g_assert_true(clawt_daemon_start(fixture.daemon, &error));
	g_assert_no_error(error);
	g_assert_nonnull(fixture.daemon->transcripts);
	clawt_store_writer_flush();
	before = clawt_transcript_index_count(fixture.daemon->transcripts);

	message = clawt_message_new("worker", "user",
	                            "a line worth finding later");
	clawt_store_writer_set_delay(STORE_DELAY_MS);
	start = g_get_monotonic_time();
	g_assert_true(clawt_mailbox_router_record(fixture.daemon->router,
	                                          message, &error));
	took = g_get_monotonic_time() - start;
	g_assert_no_error(error);

	g_test_message("record took %" G_GINT64_FORMAT " us", took);
	g_assert_cmpint(took, <, STORE_DELAY_MS * 1000);
	g_assert_cmpuint(clawt_transcript_index_count(fixture.daemon->transcripts),
	                 ==, before);

	clawt_store_writer_set_delay(0);
	clawt_store_writer_flush();
	g_assert_cmpuint(clawt_transcript_index_count(fixture.daemon->transcripts),
	                 ==, before + 1);

	fixture_teardown(&fixture);
}

/* ── An agent's skill links ──────────────────────────────────────── */

/*
 * VENTURE #416: plan_agent_regions() linked an agent's skills into its
 * workspace with clawt_skill_provision() on the daemon's context, at every
 * render and agent start.  The links are made on the store writer now:
 * with the writer slowed, a render returns and the link is not there yet;
 * after a flush it is.
 */
static void
test_skill_links_off_the_loop(void)
{
	Fixture fixture = { 0 };
	g_autoptr(GError) error = NULL;
	g_autoptr(GPtrArray) refusals = NULL;
	g_autofree gchar *skill = NULL;
	g_autofree gchar *md = NULL;
	g_autofree gchar *workspace = NULL;
	g_autofree gchar *link = NULL;

	fixture_setup(&fixture, "agents:\n  - id: worker\n    skills: [release]\n"
	                        "    model:\n      provider: claude-code\n");
	/* the fixture's skills.dir: one skill in it before the daemon reads it */
	skill = g_build_filename(fixture.dir, "skills", "release", NULL);
	g_assert_cmpint(g_mkdir_with_parents(skill, 0700), ==, 0);
	md = g_build_filename(skill, "SKILL.md", NULL);
	g_assert_true(g_file_set_contents(md,
		"---\nname: release\ndescription: Cut a release\n---\n\nDo it.\n",
		-1, NULL));

	g_assert_true(clawt_daemon_start(fixture.daemon, &error));
	g_assert_no_error(error);
	clawt_store_writer_flush();

	workspace = clawt_agent_config_get_workspace(
		clawt_config_get_agent(fixture.daemon->config, "worker"));
	link = g_build_filename(workspace, ".claude", "skills", "release", NULL);

	/* made at start; taken away, so the next render has to make it */
	g_assert_true(g_file_test(link, G_FILE_TEST_IS_SYMLINK));
	g_assert_cmpint(g_unlink(link), ==, 0);

	clawt_store_writer_set_delay(STORE_DELAY_MS);
	refusals = g_ptr_array_new();
	clawt_daemon_render_all_agents_into(fixture.daemon, refusals);
	g_assert_false(g_file_test(link, G_FILE_TEST_IS_SYMLINK));

	clawt_store_writer_set_delay(0);
	clawt_store_writer_flush();
	g_assert_true(g_file_test(link, G_FILE_TEST_IS_SYMLINK));

	fixture_teardown(&fixture);
}

/* ── An agent's credentials at launch ────────────────────────────── */

typedef struct {
	gboolean  done;
	gchar    *error;
} Started;

static void
on_agent_started(ClawtDaemon *self, const gchar *agent_id,
                 const GError *error, gpointer data)
{
	Started *started = data;

	(void)self;
	(void)agent_id;
	started->error = error != NULL ? g_strdup(error->message) : NULL;
	started->done = TRUE;
}

/*
 * VENTURE #416: a process runtime's credentials were resolved at launch,
 * on the daemon's context -- and a `command` backend runs a program, for
 * up to secrets.command_timeout_seconds.  They are resolved on the start's
 * worker now, beside the computer.  A credential whose command takes
 * 600 ms: a 50 ms tick keeps firing through the start.
 */
static void
test_launch_credentials_off_the_loop(void)
{
	Fixture fixture = { 0 };
	g_autoptr(GError) error = NULL;
	Started started = { FALSE, NULL };
	Ticker ticker;
	GSource *tick;

	fixture_setup(&fixture,
		"  libreclaw_binary: /bin/true\n"
		"agents:\n  - id: keyed\n"
		"    runtime:\n      autostart: false\n"
		"    computer:\n      type: none\n"
		"    credentials:\n"
		"      slow_key: {command: \"sh -c 'sleep 0.6; echo k'\"}\n");
	g_assert_true(clawt_daemon_start(fixture.daemon, &error));
	g_assert_no_error(error);
	run_for(fixture.context, 200 * 1000, NULL);
	{
		g_autoptr(GHashTable) refs = clawt_agent_config_get_credentials(
			clawt_config_get_agent(fixture.daemon->config, "keyed"));

		/* the credential is really there, or the test proves nothing */
		g_assert_cmpuint(g_hash_table_size(refs), ==, 1);
	}

	tick = ticker_attach(fixture.context, &ticker);
	/* the start's task lands on the caller's context: make it the daemon's */
	g_main_context_push_thread_default(fixture.context);
	clawt_daemon_start_agent_then(fixture.daemon, "keyed", on_agent_started,
	                              &started, NULL);
	g_main_context_pop_thread_default(fixture.context);
	/*
	 * And a little past the answer: the launch is the start's last step,
	 * so a stall there is only measured by the tick that follows it.
	 */
	run_for(fixture.context, 0, &started.done);
	run_for(fixture.context, 4 * TICK_MS * 1000, NULL);
	g_source_destroy(tick);
	g_source_unref(tick);

	g_test_message("start: %s; longest gap %" G_GINT64_FORMAT " us",
	               started.error != NULL ? started.error : "ok",
	               ticker.max_gap);
	g_assert_true(started.done);
	/* the credential resolved: any failure is not about it */
	g_assert_true(started.error == NULL ||
	              strstr(started.error, "slow_key") == NULL);
	g_assert_cmpint(ticker.max_gap, <, MAX_GAP_USEC);

	g_free(started.error);
	fixture_teardown(&fixture);
}

/* ── Removing a scratch tree ─────────────────────────────────────── */

/*
 * VENTURE #416: a skill test's scratch agent and a rehearsal's copy had
 * their workspace and state removed with clawt_remove_tree() on the
 * daemon's context.  clawt_store_writer_remove_tree() queues it: with the
 * writer slowed the call returns at once and the tree is still there;
 * after a flush it is gone, and a path outside its root is still refused.
 */
static void
test_tree_removal_off_the_loop(void)
{
	g_autofree gchar *root = g_dir_make_tmp("clawt-offloop-tree-XXXXXX", NULL);
	g_autofree gchar *tree = g_build_filename(root, "scratch-1", "deep", NULL);
	g_autofree gchar *top = g_build_filename(root, "scratch-1", NULL);
	g_autofree gchar *file = g_build_filename(tree, "f.txt", NULL);
	g_autofree gchar *outside = g_dir_make_tmp("clawt-offloop-out-XXXXXX",
	                                           NULL);
	gint64 start;

	g_assert_cmpint(g_mkdir_with_parents(tree, 0700), ==, 0);
	g_assert_true(g_file_set_contents(file, "x", -1, NULL));

	clawt_store_writer_set_delay(STORE_DELAY_MS);
	start = g_get_monotonic_time();
	clawt_store_writer_remove_tree(top, root, "scratch-1");
	clawt_store_writer_remove_tree(outside, root, "outside");
	g_assert_cmpint(g_get_monotonic_time() - start, <, STORE_DELAY_MS * 1000);
	g_assert_true(g_file_test(file, G_FILE_TEST_EXISTS));

	clawt_store_writer_set_delay(0);
	clawt_store_writer_flush_removals();
	g_assert_false(g_file_test(top, G_FILE_TEST_EXISTS));
	/* not inside the root: refused there, as clawt_remove_tree() does */
	g_assert_true(g_file_test(outside, G_FILE_TEST_IS_DIR));

	clawt_test_remove_tree(outside);
	clawt_test_remove_tree(root);
}

/* ── (b) A lease and its acknowledgement ─────────────────────────── */

typedef struct {
	ClawtMailbox *mailbox;
	gchar        *leased_id;
	gint64        took;
	gboolean      done;
} RoundTrip;

/* On the context: lease the next message and acknowledge it. */
static gboolean
lease_and_ack(
	gpointer data
){
	RoundTrip *trip = data;
	g_autoptr(ClawtMailboxItem) item = NULL;
	g_autoptr(GError) error = NULL;
	gint64 start = g_get_monotonic_time();

	item = clawt_mailbox_lease(trip->mailbox, 0);
	g_assert_nonnull(item);
	trip->leased_id = g_strdup(clawt_mailbox_item_get_id(item));
	g_assert_true(clawt_mailbox_ack(trip->mailbox, trip->leased_id, &error));
	g_assert_no_error(error);
	trip->took = g_get_monotonic_time() - start;
	trip->done = TRUE;

	return G_SOURCE_REMOVE;
}

static void
test_lease_ack_keeps_the_loop_running(void)
{
	g_autofree gchar *dir = g_dir_make_tmp("clawt-offloop-mb-XXXXXX", NULL);
	g_autofree gchar *path = g_build_filename(dir, "mailbox.db", NULL);
	g_autoptr(GMainContext) context = g_main_context_new();
	g_autoptr(ClawtMailbox) reopened = NULL;
	g_autoptr(ClawtMailboxItem) after = NULL;
	g_autoptr(ClawtMailboxItem) posted = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *id = NULL;
	RoundTrip trip = { 0 };
	Ticker ticker;
	GSource *tick;
	GSource *idle;

	trip.mailbox = clawt_mailbox_new("worker", path, &error);
	g_assert_no_error(error);
	posted = clawt_mailbox_item_new("user", "worker", "the message");
	id = clawt_mailbox_post(trip.mailbox, posted, &error);
	g_assert_no_error(error);

	clawt_store_writer_set_delay(STORE_DELAY_MS);
	tick = ticker_attach(context, &ticker);
	idle = g_idle_source_new();
	g_source_set_callback(idle, lease_and_ack, &trip, NULL);
	g_source_attach(idle, context);
	g_source_unref(idle);

	/* through both writes reaching the file */
	run_for(context, 3 * STORE_DELAY_MS * 1000, &trip.done);

	g_source_destroy(tick);
	g_source_unref(tick);

	g_test_message("lease + ack took %" G_GINT64_FORMAT " us, longest gap %"
	               G_GINT64_FORMAT " us over %u ticks", trip.took,
	               ticker.max_gap, ticker.ticks);
	g_assert_cmpstr(trip.leased_id, ==, id);
	g_assert_cmpint(trip.took, <, STORE_DELAY_MS * 1000);
	g_assert_cmpint(ticker.max_gap, <, MAX_GAP_USEC);

	/* And the file has both: closing waits for the writer. */
	clawt_store_writer_set_delay(0);
	g_clear_object(&trip.mailbox);
	reopened = clawt_mailbox_new("worker", path, &error);
	g_assert_no_error(error);
	after = clawt_mailbox_get(reopened, id);
	g_assert_nonnull(after);
	g_assert_cmpint(clawt_mailbox_item_get_state(after), ==,
	                CLAWT_MAILBOX_ACKED);
	g_assert_cmpuint(clawt_mailbox_item_get_attempts(after), ==, 1);

	g_clear_object(&reopened);
	g_free(trip.leased_id);
	clawt_test_remove_tree(dir);
}

/*
 * The writer keeps the order the calls were made in.  The same item is
 * leased (attempts 1), put back (0), leased again (1) and acknowledged,
 * all while the store is slow.  The lease only takes a pending item, so
 * had the acknowledgement reached the file before the second lease, the
 * lease would have found nothing to take and the file would say acked
 * with 0 attempts; it has to say acked with 1.  And every read in
 * between is answered with every write before it, queued or not.
 */
static void
test_ack_then_lease_in_order(void)
{
	g_autofree gchar *dir = g_dir_make_tmp("clawt-offloop-order-XXXXXX", NULL);
	g_autofree gchar *path = g_build_filename(dir, "mailbox.db", NULL);
	g_autoptr(ClawtMailbox) mailbox = NULL;
	g_autoptr(ClawtMailbox) reopened = NULL;
	g_autoptr(ClawtMailboxItem) first = NULL;
	g_autoptr(ClawtMailboxItem) second = NULL;
	g_autoptr(ClawtMailboxItem) again = NULL;
	g_autoptr(ClawtMailboxItem) other = NULL;
	g_autoptr(ClawtMailboxItem) none = NULL;
	g_autoptr(ClawtMailboxItem) a_after = NULL;
	g_autoptr(ClawtMailboxItem) b_after = NULL;
	g_autoptr(ClawtMailboxItem) last = NULL;
	g_autoptr(GPtrArray) acked = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *a = NULL;
	g_autofree gchar *b = NULL;
	ClawtMailboxFilter filter = { CLAWT_MAILBOX_ACKED, 50, TRUE };
	gint64 start;

	mailbox = clawt_mailbox_new("worker", path, &error);
	g_assert_no_error(error);
	first = clawt_mailbox_item_new("user", "worker", "first");
	a = clawt_mailbox_post(mailbox, first, &error);
	g_assert_no_error(error);
	second = clawt_mailbox_item_new("user", "worker", "second");
	b = clawt_mailbox_post(mailbox, second, &error);
	g_assert_no_error(error);

	clawt_store_writer_set_delay(50);
	start = g_get_monotonic_time();

	again = clawt_mailbox_lease(mailbox, 0);
	g_assert_cmpstr(clawt_mailbox_item_get_id(again), ==, a);
	g_assert_true(clawt_mailbox_unlease(mailbox, a, &error));
	g_assert_no_error(error);
	g_clear_pointer(&again, clawt_mailbox_item_free);
	again = clawt_mailbox_lease_id(mailbox, a, 0);
	g_assert_nonnull(again);
	g_assert_true(clawt_mailbox_ack(mailbox, a, &error));
	g_assert_no_error(error);

	/* the acknowledged item is not leased again; the next one is */
	other = clawt_mailbox_lease(mailbox, 0);
	g_assert_nonnull(other);
	g_assert_cmpstr(clawt_mailbox_item_get_id(other), ==, b);
	none = clawt_mailbox_lease(mailbox, 0);
	g_assert_null(none);

	/* a listing reflects the writes still queued for the file */
	acked = clawt_mailbox_list(mailbox, &filter);
	g_assert_cmpuint(acked->len, ==, 1);
	g_assert_cmpstr(clawt_mailbox_item_get_id(g_ptr_array_index(acked, 0)),
	                ==, a);
	g_assert_cmpuint(clawt_mailbox_depth(mailbox), ==, 1);

	/* none of it waited on the slow store */
	g_assert_cmpint(g_get_monotonic_time() - start, <, 50 * 1000);

	/* closing waits for every write; the file then says what the calls did */
	g_clear_object(&mailbox);
	clawt_store_writer_set_delay(0);
	reopened = clawt_mailbox_new("worker", path, &error);
	g_assert_no_error(error);
	a_after = clawt_mailbox_get(reopened, a);
	b_after = clawt_mailbox_get(reopened, b);
	g_assert_cmpint(clawt_mailbox_item_get_state(a_after), ==,
	                CLAWT_MAILBOX_ACKED);
	g_assert_cmpuint(clawt_mailbox_item_get_attempts(a_after), ==, 1);
	g_assert_cmpint(clawt_mailbox_item_get_state(b_after), ==,
	                CLAWT_MAILBOX_LEASED);
	last = clawt_mailbox_lease(reopened, 0);
	g_assert_null(last);

	g_clear_object(&reopened);
	clawt_test_remove_tree(dir);
}

/*
 * Closing a mailbox with writes queued (VENTURE #416): the close returns
 * without waiting for the slow store, every queued write still reaches
 * the file, and nothing reaches it after the close -- once the writer
 * has drained, the file is the same a moment later.
 */
static void
test_close_drains_then_stops(void)
{
	g_autofree gchar *dir = g_dir_make_tmp("clawt-offloop-close-XXXXXX", NULL);
	g_autofree gchar *path = g_build_filename(dir, "mailbox.db", NULL);
	g_autoptr(ClawtMailbox) mailbox = NULL;
	g_autoptr(ClawtMailbox) reopened = NULL;
	g_autoptr(GError) error = NULL;
	GStatBuf closed;
	GStatBuf later;
	gint64 start;
	guint i;

	mailbox = clawt_mailbox_new("worker", path, &error);
	g_assert_no_error(error);

	clawt_store_writer_set_delay(30);
	for (i = 0; i < 5; i++) {
		g_autoptr(ClawtMailboxItem) item = clawt_mailbox_item_new("user",
			"worker", "queued behind a slow disk");
		g_autofree gchar *id = clawt_mailbox_post(mailbox, item, &error);

		g_assert_no_error(error);
		g_assert_nonnull(id);
	}

	/* five writes and a close queued at 30 ms each: none of it waited */
	start = g_get_monotonic_time();
	g_clear_object(&mailbox);
	g_assert_cmpint(g_get_monotonic_time() - start, <, 30 * 1000);

	clawt_store_writer_flush();
	g_assert_cmpint(g_stat(path, &closed), ==, 0);
	g_usleep(150 * 1000);
	g_assert_cmpint(g_stat(path, &later), ==, 0);
	g_assert_cmpint((gint64)later.st_size, ==, (gint64)closed.st_size);
	g_assert_cmpint((gint64)later.st_mtime, ==, (gint64)closed.st_mtime);

	clawt_store_writer_set_delay(0);
	reopened = clawt_mailbox_new("worker", path, &error);
	g_assert_no_error(error);
	g_assert_cmpuint(clawt_mailbox_depth(reopened), ==, 5);

	g_clear_object(&reopened);
	clawt_test_remove_tree(dir);
}

/*
 * A mailbox made again on a file whose close is still queued -- an agent
 * removed and added back at once -- reads every write the old one
 * queued: clawt_mailbox_new() waits for the writer only then.
 */
static void
test_reopen_while_closing(void)
{
	g_autofree gchar *dir = g_dir_make_tmp("clawt-offloop-reopen-XXXXXX",
	                                       NULL);
	g_autofree gchar *path = g_build_filename(dir, "mailbox.db", NULL);
	g_autoptr(ClawtMailbox) mailbox = NULL;
	g_autoptr(ClawtMailbox) reopened = NULL;
	g_autoptr(GError) error = NULL;
	guint i;

	mailbox = clawt_mailbox_new("worker", path, &error);
	g_assert_no_error(error);

	clawt_store_writer_set_delay(STORE_DELAY_MS);
	for (i = 0; i < 3; i++) {
		g_autoptr(ClawtMailboxItem) item = clawt_mailbox_item_new("user",
			"worker", "still queued at the close");
		g_autofree gchar *id = clawt_mailbox_post(mailbox, item, &error);

		g_assert_no_error(error);
	}
	g_clear_object(&mailbox);

	/* straight away, with all three writes and the close still queued */
	reopened = clawt_mailbox_new("worker", path, &error);
	g_assert_no_error(error);
	g_assert_cmpuint(clawt_mailbox_depth(reopened), ==, 3);
	clawt_store_writer_set_delay(0);

	g_clear_object(&reopened);
	clawt_store_writer_flush();
	clawt_test_remove_tree(dir);
}

/*
 * VENTURE #416: removing an agent dropped its mailbox, and the mailbox's
 * close waited for the store writer to reach it -- on the daemon's
 * context, behind every write still queued.  With the store slowed and
 * writes queued, agent.remove answers at once, a 50 ms tick keeps
 * firing, and the agent added back under the same id reads every write
 * the removed one queued.
 */
typedef struct {
	Fixture  *fixture;
	gint64    took;
	gboolean  done;
	gboolean  ok;
} Removal;

static void on_opened(ClawtMailbox *mailbox, gboolean ok, const gchar *error,
                      gpointer data);

static gboolean
remove_worker(
	gpointer data
){
	Removal *removal = data;
	g_autoptr(JsonNode) request = clawt_ipc_request_new("agent.remove", "r1");
	g_autoptr(JsonNode) reply = NULL;
	gint64 start = g_get_monotonic_time();

	clawt_ipc_frame_set_payload(request,
		clawt_ipc_payload_new("agent", "worker", NULL));
	reply = clawt_daemon_handle_request(removal->fixture->daemon, request);
	removal->took = g_get_monotonic_time() - start;
	removal->ok = reply != NULL && !clawt_ipc_frame_is_error(reply);
	removal->done = TRUE;

	return G_SOURCE_REMOVE;
}

static void
test_agent_removal_keeps_the_loop(void)
{
	Fixture fixture = { 0 };
	g_autoptr(GError) error = NULL;
	ClawtAgent *agent;
	ClawtMailbox *mailbox;
	Removal removal = { 0 };
	Ticker ticker;
	GSource *tick;
	GSource *idle;
	gint opened = 0;
	guint i;

	fixture_setup(&fixture, "agents:\n  - id: worker\n");
	g_main_context_push_thread_default(fixture.context);
	g_assert_true(clawt_daemon_start(fixture.daemon, &error));
	g_assert_no_error(error);

	agent = clawt_agent_manager_get(fixture.daemon->agents, "worker");
	mailbox = clawt_agent_get_mailbox(agent);
	g_assert_nonnull(mailbox);

	/* five writes queued behind a slow disk, then the removal */
	clawt_store_writer_set_delay(STORE_DELAY_MS);
	for (i = 0; i < 5; i++) {
		g_autoptr(ClawtMailboxItem) item = clawt_mailbox_item_new("user",
			"worker", "queued when the agent was removed");
		g_autofree gchar *id = clawt_mailbox_post(mailbox, item, &error);

		g_assert_no_error(error);
	}
	mailbox = NULL;
	agent = NULL;

	removal.fixture = &fixture;
	tick = ticker_attach(fixture.context, &ticker);
	idle = g_idle_source_new();
	g_source_set_callback(idle, remove_worker, &removal, NULL);
	g_source_attach(idle, fixture.context);
	g_source_unref(idle);

	run_for(fixture.context, 3 * STORE_DELAY_MS * 1000, &removal.done);
	g_source_destroy(tick);
	g_source_unref(tick);

	g_test_message("agent.remove took %" G_GINT64_FORMAT " us, longest gap %"
	               G_GINT64_FORMAT " us over %u ticks", removal.took,
	               ticker.max_gap, ticker.ticks);
	g_assert_true(removal.ok);
	g_assert_null(clawt_agent_manager_get(fixture.daemon->agents, "worker"));
	g_assert_cmpint(removal.took, <, STORE_DELAY_MS * 1000);
	g_assert_cmpint(ticker.max_gap, <, MAX_GAP_USEC);

	/* added back at once: opened behind the close, with all five */
	g_assert_nonnull(clawt_config_add_agent(fixture.daemon->config, "worker",
	                                        &error));
	g_assert_no_error(error);
	clawt_agent_manager_load(fixture.daemon->agents, NULL);
	agent = clawt_agent_manager_get(fixture.daemon->agents, "worker");
	g_assert_nonnull(agent);
	mailbox = clawt_agent_get_mailbox(agent);
	if (clawt_mailbox_is_loading(mailbox)) {
		g_signal_connect(mailbox, "opened", G_CALLBACK(on_opened), &opened);
		run_for(fixture.context, 0, (const gboolean *)&opened);
		g_assert_cmpint(opened, ==, 1);
	}
	clawt_store_writer_set_delay(0);
	g_assert_cmpuint(clawt_mailbox_depth(mailbox), ==, 5);

	g_main_context_pop_thread_default(fixture.context);
	fixture_teardown(&fixture);
}

/* ── A mailbox opened on the writer (VENTURE #416) ───────────────── */

static void
on_opened(
	ClawtMailbox *mailbox,
	gboolean      ok,
	const gchar  *error,
	gpointer      data
){
	gint *opened = data;

	(void)mailbox;
	(void)error;

	*opened = ok ? 1 : -1;
}

/*
 * clawt_mailbox_new_deferred() on a file that is not there: it returns
 * without waiting on the slow store, a post works on the copy at once,
 * and the file exists only once the writer has run -- with the post in
 * it.  The copy started empty, so there is nothing to load.
 */
static void
test_deferred_open_new_file(void)
{
	g_autofree gchar *dir = g_dir_make_tmp("clawt-offloop-dfr-XXXXXX", NULL);
	g_autofree gchar *path = g_build_filename(dir, "stores", "fresh",
	                                          "mailbox.db", NULL);
	g_autoptr(GMainContext) context = g_main_context_new();
	g_autoptr(ClawtMailbox) mailbox = NULL;
	g_autoptr(ClawtMailbox) reopened = NULL;
	g_autoptr(ClawtMailboxItem) item = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *id = NULL;
	gint opened = 0;
	gint64 start;

	g_main_context_push_thread_default(context);
	clawt_store_writer_set_delay(STORE_DELAY_MS);
	start = g_get_monotonic_time();

	mailbox = clawt_mailbox_new_deferred("fresh", path);
	g_assert_nonnull(mailbox);
	g_signal_connect(mailbox, "opened", G_CALLBACK(on_opened), &opened);
	g_assert_true(clawt_mailbox_is_loading(mailbox));

	item = clawt_mailbox_item_new("user", "fresh", "hello");
	id = clawt_mailbox_post(mailbox, item, &error);
	g_assert_no_error(error);
	g_assert_cmpuint(clawt_mailbox_depth(mailbox), ==, 1);
	g_assert_cmpint(g_get_monotonic_time() - start, <, STORE_DELAY_MS * 1000);
	g_assert_false(g_file_test(path, G_FILE_TEST_EXISTS));

	run_for(context, 0, (const gboolean *)&opened);
	g_assert_cmpint(opened, ==, 1);
	g_assert_false(clawt_mailbox_is_loading(mailbox));
	g_assert_cmpuint(clawt_mailbox_depth(mailbox), ==, 1);

	clawt_store_writer_set_delay(0);
	g_clear_object(&mailbox);
	reopened = clawt_mailbox_new("fresh", path, &error);
	g_assert_no_error(error);
	{
		g_autoptr(ClawtMailboxItem) kept = clawt_mailbox_get(reopened, id);

		g_assert_nonnull(kept);
	}
	g_assert_cmpuint(clawt_mailbox_depth(reopened), ==, 1);

	g_clear_object(&reopened);
	g_main_context_pop_thread_default(context);
	clawt_test_remove_tree(dir);
}

/*
 * A file whose rows are all gone but whose turn numbers have moved on,
 * opened deferred: a turn opened after it lands does not take the number
 * of one already closed.
 */
static void
test_deferred_open_keeps_turn_numbers(void)
{
	g_autofree gchar *dir = g_dir_make_tmp("clawt-offloop-dfr-XXXXXX", NULL);
	g_autofree gchar *path = g_build_filename(dir, "mailbox.db", NULL);
	g_autoptr(GMainContext) context = g_main_context_new();
	g_autoptr(ClawtMailbox) before = NULL;
	g_autoptr(ClawtMailbox) mailbox = NULL;
	g_autoptr(GError) error = NULL;
	const gchar *items[] = { "item-1", NULL };
	gint64 last = 0;
	gint opened = 0;
	guint i;

	g_main_context_push_thread_default(context);

	before = clawt_mailbox_new("chief", path, &error);
	g_assert_no_error(error);
	for (i = 0; i < 3; i++) {
		last = clawt_mailbox_turn_open(before, "room-a", items, 0, &error);
		g_assert_no_error(error);
		g_assert_true(clawt_mailbox_turn_close(before, last, &error));
		g_assert_no_error(error);
	}
	g_clear_object(&before);

	mailbox = clawt_mailbox_new_deferred("chief", path);
	g_signal_connect(mailbox, "opened", G_CALLBACK(on_opened), &opened);
	run_for(context, 0, (const gboolean *)&opened);
	g_assert_cmpint(opened, ==, 1);

	g_assert_cmpint(clawt_mailbox_turn_open(mailbox, "room-a", items, 0,
	                                        &error), >, last);
	g_assert_no_error(error);

	g_clear_object(&mailbox);
	g_main_context_pop_thread_default(context);
	clawt_test_remove_tree(dir);
}

/*
 * A file that already holds a pending item and an open turn record,
 * opened deferred behind a slow store.  Until it lands the copy has
 * neither; a post and a turn record made meanwhile are not lost; once it
 * lands the copy has the old and the new, item-added is said for the
 * pending ones, and the file -- reopened -- agrees on every id,
 * including the turn record opened before the load, whose id the file
 * did not choose.
 */
static void
on_item_added(
	ClawtMailbox *mailbox,
	const gchar  *id,
	gpointer      data
){
	GPtrArray *ids = data;

	(void)mailbox;
	g_ptr_array_add(ids, g_strdup(id));
}

static void
test_deferred_open_loads_the_file(void)
{
	g_autofree gchar *dir = g_dir_make_tmp("clawt-offloop-dfl-XXXXXX", NULL);
	g_autofree gchar *path = g_build_filename(dir, "mailbox.db", NULL);
	g_autoptr(GMainContext) context = g_main_context_new();
	g_autoptr(ClawtMailbox) before = NULL;
	g_autoptr(ClawtMailbox) mailbox = NULL;
	g_autoptr(ClawtMailbox) reopened = NULL;
	g_autoptr(ClawtMailboxItem) old_item = NULL;
	g_autoptr(ClawtMailboxItem) new_item = NULL;
	g_autoptr(GPtrArray) added = g_ptr_array_new_with_free_func(g_free);
	g_autoptr(GPtrArray) turns = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *old_id = NULL;
	g_autofree gchar *new_id = NULL;
	const gchar *old_items[2] = { NULL, NULL };
	const gchar *new_items[2] = { NULL, NULL };
	gint64 old_turn;
	gint64 new_turn;
	gint opened = 0;
	guint i;
	gboolean saw_old = FALSE;
	gboolean saw_new = FALSE;

	g_main_context_push_thread_default(context);

	/* what an earlier life of this agent left */
	before = clawt_mailbox_new("again", path, &error);
	g_assert_no_error(error);
	old_item = clawt_mailbox_item_new("user", "again", "left over");
	old_id = clawt_mailbox_post(before, old_item, &error);
	g_assert_no_error(error);
	old_items[0] = old_id;
	old_turn = clawt_mailbox_turn_open(before, "room-a", old_items, 0, &error);
	g_assert_no_error(error);
	g_assert_cmpint(old_turn, >, 0);
	g_clear_object(&before);

	clawt_store_writer_set_delay(STORE_DELAY_MS);
	mailbox = clawt_mailbox_new_deferred("again", path);
	g_signal_connect(mailbox, "opened", G_CALLBACK(on_opened), &opened);
	g_signal_connect(mailbox, "item-added", G_CALLBACK(on_item_added), added);

	/* not loaded yet: the copy has only what is written to it now */
	g_assert_cmpuint(clawt_mailbox_depth(mailbox), ==, 0);
	new_item = clawt_mailbox_item_new("user", "again", "new");
	new_id = clawt_mailbox_post(mailbox, new_item, &error);
	g_assert_no_error(error);
	new_items[0] = new_id;
	new_turn = clawt_mailbox_turn_open(mailbox, "room-b", new_items, 0,
	                                   &error);
	g_assert_no_error(error);
	g_assert_cmpint(new_turn, !=, old_turn);

	run_for(context, 0, (const gboolean *)&opened);
	g_assert_cmpint(opened, ==, 1);

	/* the old and the new, and the old pending one announced */
	g_assert_cmpuint(clawt_mailbox_depth(mailbox), ==, 2);
	{
		g_autoptr(ClawtMailboxItem) loaded = clawt_mailbox_get(mailbox,
		                                                       old_id);

		g_assert_nonnull(loaded);
	}
	g_assert_true(g_ptr_array_find_with_equal_func(added, old_id,
	                                               g_str_equal, NULL));
	turns = clawt_mailbox_turn_list_open(mailbox);
	for (i = 0; i < turns->len; i++) {
		ClawtTurnRecord *record = g_ptr_array_index(turns, i);

		saw_old |= record->id == old_turn;
		saw_new |= record->id == new_turn;
	}
	g_assert_true(saw_old);
	g_assert_true(saw_new);
	g_clear_pointer(&turns, g_ptr_array_unref);

	/* and the file says the same, ids and all */
	clawt_store_writer_set_delay(0);
	g_clear_object(&mailbox);
	reopened = clawt_mailbox_new("again", path, &error);
	g_assert_no_error(error);
	g_assert_cmpuint(clawt_mailbox_depth(reopened), ==, 2);
	g_assert_cmpuint(clawt_mailbox_turn_count_open(reopened), ==, 2);
	g_assert_true(clawt_mailbox_turn_close(reopened, new_turn, &error));
	g_assert_no_error(error);
	g_assert_cmpuint(clawt_mailbox_turn_count_open(reopened), ==, 1);

	g_clear_object(&reopened);
	g_main_context_pop_thread_default(context);
	clawt_test_remove_tree(dir);
}

/*
 * An agent added while the daemon serves -- clawt_agent_manager_load()
 * after a configuration change, as agent.create, a reload, a scratch,
 * ephemeral or rehearsal agent does -- opened its mailbox and memory on
 * the daemon's context.  With the store slowed the load returns at once,
 * a 50 ms tick keeps firing, the agent is there with a mailbox that is
 * loading, and its memory file is not opened until it is used.
 */
static void
test_added_agent_opens_off_the_loop(void)
{
	Fixture fixture = { 0 };
	g_autoptr(GError) error = NULL;
	g_autofree gchar *memory_path = NULL;
	ClawtAgent *agent;
	ClawtMailbox *mailbox;
	Ticker ticker;
	GSource *tick;
	gint opened = 0;
	gint64 start;

	fixture_setup(&fixture, "memories:\n  enabled: true\n"
	                        "agents:\n  - id: worker\n");
	g_main_context_push_thread_default(fixture.context);
	g_assert_true(clawt_daemon_start(fixture.daemon, &error));
	g_assert_no_error(error);

	g_assert_nonnull(clawt_config_add_agent(fixture.daemon->config, "late",
	                                        &error));
	g_assert_no_error(error);

	clawt_store_writer_set_delay(STORE_DELAY_MS);
	tick = ticker_attach(fixture.context, &ticker);

	start = g_get_monotonic_time();
	clawt_agent_manager_load(fixture.daemon->agents, NULL);
	g_assert_cmpint(g_get_monotonic_time() - start, <, STORE_DELAY_MS * 1000);

	agent = clawt_agent_manager_get(fixture.daemon->agents, "late");
	g_assert_nonnull(agent);
	mailbox = clawt_agent_get_mailbox(agent);
	g_assert_nonnull(mailbox);
	g_assert_true(clawt_mailbox_is_loading(mailbox));
	g_signal_connect(mailbox, "opened", G_CALLBACK(on_opened), &opened);

	run_for(fixture.context, 2 * STORE_DELAY_MS * 1000,
	        (const gboolean *)&opened);
	g_source_destroy(tick);
	g_source_unref(tick);

	g_test_message("longest gap %" G_GINT64_FORMAT " us over %u ticks",
	               ticker.max_gap, ticker.ticks);
	g_assert_cmpint(opened, ==, 1);
	g_assert_cmpint(ticker.max_gap, <, MAX_GAP_USEC);
	g_assert_cmpuint(clawt_agent_get_state(agent), !=,
	                 CLAWT_AGENT_STATE_SHADOW);

	/* its memory: no file until it is first used */
	memory_path = g_build_filename(fixture.dir, "state", "stores", "late",
	                               "memory.db", NULL);
	g_assert_nonnull(clawt_agent_get_memory(agent));
	g_assert_false(g_file_test(memory_path, G_FILE_TEST_EXISTS));
	{
		g_autoptr(ClawtMemory) memory = clawt_memory_new("a fact");
		g_autofree gchar *id = clawt_memory_store_add(
			clawt_agent_get_memory(agent), memory, &error);

		g_assert_no_error(error);
		g_assert_nonnull(id);
	}
	g_assert_true(g_file_test(memory_path, G_FILE_TEST_EXISTS));

	g_main_context_pop_thread_default(fixture.context);
	fixture_teardown(&fixture);
}

/*
 * VENTURE #416: a read mark was a SQLite read on the daemon's context
 * every time a client drew a room's badge, and a write each time a room
 * was read.  The marks are held in memory and written on the store
 * writer: with it slowed, a set returns at once and a get answers with
 * it; the file has it once the writer has run.
 */
static void
test_read_marks_off_the_loop(void)
{
	g_autofree gchar *dir = g_dir_make_tmp("clawt-offloop-rd-XXXXXX", NULL);
	g_autofree gchar *path = g_build_filename(dir, "reads.db", NULL);
	g_autoptr(ClawtReadStore) store = NULL;
	g_autoptr(ClawtReadStore) reopened = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *last_id = NULL;
	g_autofree gchar *again_id = NULL;
	gint64 last_ts = 0;
	gint64 start;

	store = clawt_read_store_new(path, &error);
	g_assert_no_error(error);

	clawt_store_writer_set_delay(STORE_DELAY_MS);
	start = g_get_monotonic_time();
	g_assert_true(clawt_read_store_set(store, "dm:a:b", "m-7", 7, &error));
	g_assert_no_error(error);
	g_assert_true(clawt_read_store_get(store, "dm:a:b", &last_id, &last_ts));
	g_assert_cmpint(g_get_monotonic_time() - start, <, STORE_DELAY_MS * 1000);
	g_assert_cmpstr(last_id, ==, "m-7");
	g_assert_cmpint(last_ts, ==, 7);
	g_assert_cmpuint(clawt_read_store_count(store), ==, 1);

	clawt_store_writer_set_delay(0);
	clawt_store_writer_flush();
	reopened = clawt_read_store_new(path, &error);
	g_assert_no_error(error);
	g_assert_true(clawt_read_store_get(reopened, "dm:a:b", &again_id, NULL));
	g_assert_cmpstr(again_id, ==, "m-7");

	g_clear_object(&reopened);
	g_clear_object(&store);
	clawt_store_writer_flush();
	clawt_test_remove_tree(dir);
}

/* ── (c) An office character's media spend ───────────────────────── */

typedef struct {
	Fixture   *fixture;
	GPtrArray *jobs;
	gint64     took;
	gboolean   done;
} Spend;

static gboolean
record_spend(
	gpointer data
){
	Spend *spend = data;
	gint64 start = g_get_monotonic_time();

	clawt_daemon_office_media_record_spend(spend->fixture->daemon, "worker",
	                                       "meshy", spend->jobs);
	spend->took = g_get_monotonic_time() - start;
	spend->done = TRUE;

	return G_SOURCE_REMOVE;
}

/* What the agent's media spend file says, read on this thread. */
static gint64
spent_micros(
	Fixture *fixture,
	gint64  *calls
){
	g_autoptr(ClawtConfig) config = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *state_dir = NULL;
	g_autofree gchar *path = NULL;
	gint64 micros = 0;

	config = clawt_config_load(fixture->config_path, &error);
	g_assert_no_error(error);
	state_dir = clawt_config_agent_state_dir(config, "worker");
	path = clawt_media_spend_path(state_dir);
	clawt_media_spend_since(path, 0, 0, &micros, NULL, calls);

	return micros;
}

static void
test_media_spend_keeps_the_loop_running(void)
{
	Fixture fixture = { 0 };
	g_autoptr(GError) error = NULL;
	g_autoptr(GPtrArray) jobs = g_ptr_array_new_with_free_func(g_object_unref);
	Spend spend = { 0 };
	Ticker ticker;
	GSource *tick;
	GSource *idle;
	gint64 calls = 0;
	guint i;

	fixture_setup(&fixture, "agents:\n  - id: worker\n");
	g_assert_true(clawt_daemon_start(fixture.daemon, &error));
	g_assert_no_error(error);

	for (i = 0; i < 2; i++) {
		g_autofree gchar *job_id = g_strdup_printf("job-%u", i);
		AiMediaJob *job = ai_media_job_new(job_id, AI_MEDIA_JOB_STATE_DONE);

		ai_media_job_set_cost_micro_usd(job, 40000);
		g_ptr_array_add(jobs, job);
	}

	clawt_store_writer_set_delay(STORE_DELAY_MS);
	tick = ticker_attach(fixture.context, &ticker);
	spend.fixture = &fixture;
	spend.jobs = jobs;
	idle = g_idle_source_new();
	g_source_set_callback(idle, record_spend, &spend, NULL);
	g_source_attach(idle, fixture.context);
	g_source_unref(idle);

	run_for(fixture.context, 2 * STORE_DELAY_MS * 1000, &spend.done);

	g_source_destroy(tick);
	g_source_unref(tick);

	g_test_message("recording took %" G_GINT64_FORMAT " us, longest gap %"
	               G_GINT64_FORMAT " us over %u ticks", spend.took,
	               ticker.max_gap, ticker.ticks);
	g_assert_cmpint(spend.took, <, STORE_DELAY_MS * 1000);
	g_assert_cmpint(ticker.max_gap, <, MAX_GAP_USEC);

	/* the rows are written once the writer has run */
	clawt_store_writer_set_delay(0);
	clawt_store_writer_flush();
	g_assert_cmpint(spent_micros(&fixture, &calls), ==, 80000);
	g_assert_cmpint(calls, ==, 2);

	fixture_teardown(&fixture);
}

/*
 * A daemon stopped with store jobs queued: clawt_daemon_stop() returns
 * once they have run, so what was queued is on disk, and the daemon is
 * freed with nothing of it left behind.
 */
static void
test_stop_drains_queued_jobs(void)
{
	Fixture fixture = { 0 };
	g_autoptr(GError) error = NULL;
	g_autoptr(GPtrArray) jobs = g_ptr_array_new_with_free_func(g_object_unref);
	ClawtDaemon *gone;
	gint64 calls = 0;

	fixture_setup(&fixture, "agents:\n  - id: worker\n");
	g_assert_true(clawt_daemon_start(fixture.daemon, &error));
	g_assert_no_error(error);

	g_ptr_array_add(jobs, ai_media_job_new("queued", AI_MEDIA_JOB_STATE_DONE));
	ai_media_job_set_cost_micro_usd(g_ptr_array_index(jobs, 0), 5000);

	clawt_store_writer_set_delay(STORE_DELAY_MS);
	clawt_daemon_office_media_record_spend(fixture.daemon, "worker", "meshy",
	                                       jobs);

	clawt_daemon_stop(fixture.daemon);
	clawt_test_daemon_stopped();
	g_assert_cmpint(spent_micros(&fixture, &calls), ==, 5000);
	g_assert_cmpint(calls, ==, 1);

	/*
	 * The landing holds the daemon weakly: it goes with its last ref,
	 * once the context has let the stopped listeners go (see
	 * fixture_teardown()), and the landing then charges nothing.
	 */
	gone = fixture.daemon;
	g_object_add_weak_pointer(G_OBJECT(gone), (gpointer *)&gone);
	g_clear_object(&fixture.daemon);
	while (g_main_context_iteration(fixture.context, FALSE))
		;
	g_assert_null(gone);

	fixture_teardown(&fixture);
}

int
main(int argc, char *argv[])
{
	clawt_test_init(&argc, &argv);

	g_test_add_func("/store-offloop/usage/reply-drain-keeps-the-loop-running",
	                test_reply_drain_keeps_the_loop_running);
	g_test_add_func("/store-offloop/usage/drain-lands-on-the-callers-thread",
	                test_drain_lands_on_the_callers_thread);
	g_test_add_func("/store-offloop/usage/link-up-primes-off-the-loop",
	                test_link_up_primes_off_the_loop);
	g_test_add_func("/store-offloop/transcripts/index-off-the-loop",
	                test_transcript_index_off_the_loop);
	g_test_add_func("/store-offloop/skills/links-off-the-loop",
	                test_skill_links_off_the_loop);
	g_test_add_func("/store-offloop/agent/launch-credentials-off-the-loop",
	                test_launch_credentials_off_the_loop);
	g_test_add_func("/store-offloop/scratch/tree-removal-off-the-loop",
	                test_tree_removal_off_the_loop);
	g_test_add_func("/store-offloop/mailbox/lease-ack-keeps-the-loop-running",
	                test_lease_ack_keeps_the_loop_running);
	g_test_add_func("/store-offloop/mailbox/ack-then-lease-in-order",
	                test_ack_then_lease_in_order);
	g_test_add_func("/store-offloop/mailbox/reopen-while-closing",
	                test_reopen_while_closing);
	g_test_add_func("/store-offloop/agent/removal-keeps-the-loop",
	                test_agent_removal_keeps_the_loop);
	g_test_add_func("/store-offloop/mailbox/close-drains-then-stops",
	                test_close_drains_then_stops);
	g_test_add_func("/store-offloop/mailbox/deferred-open-new-file",
	                test_deferred_open_new_file);
	g_test_add_func("/store-offloop/mailbox/deferred-open-keeps-turn-numbers",
	                test_deferred_open_keeps_turn_numbers);
	g_test_add_func("/store-offloop/mailbox/deferred-open-loads-the-file",
	                test_deferred_open_loads_the_file);
	g_test_add_func("/store-offloop/agent/added-agent-opens-off-the-loop",
	                test_added_agent_opens_off_the_loop);
	g_test_add_func("/store-offloop/reads/marks-off-the-loop",
	                test_read_marks_off_the_loop);
	g_test_add_func("/store-offloop/media/spend-keeps-the-loop-running",
	                test_media_spend_keeps_the_loop_running);
	g_test_add_func("/store-offloop/daemon/stop-drains-queued-jobs",
	                test_stop_drains_queued_jobs);

	return g_test_run();
}
