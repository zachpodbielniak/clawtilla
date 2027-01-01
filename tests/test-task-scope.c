/*
 * test-task-scope.c - A task's processes end with the task
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 */

#include <clawtilla.h>
#include <libreclaw.h>

#include <errno.h>
#include <fcntl.h>
#include <glib/gstdio.h>
#include <signal.h>
#include <sqlite3.h>
#include <string.h>
#include <sys/prctl.h>
#include <sys/xattr.h>
#include <unistd.h>

#include "clawt-test-util.h"

#include "core/clawt-daemon-private.h"

#define FAKE_CLAUDE                                                            \
	"#!/bin/sh\n"                                                          \
	"echo ran >> \"$0.ran\"\n"                                             \
	"cat > /dev/null\n"                                                    \
	"sleep 1000 >/dev/null 2>&1 &\n"                                       \
	"said=\"task=${CLAWTILLA_TASK_ID-unset} sleep=$!\"\n"                  \
	"echo \"{\\\"type\\\":\\\"system\\\",\\\"subtype\\\":\\\"init\\\",\\\"session_id\\\":\\\"s-$$\\\"}\"\n" \
	"echo \"{\\\"type\\\":\\\"assistant\\\",\\\"message\\\":{\\\"content\\\":[{\\\"type\\\":\\\"text\\\",\\\"text\\\":\\\"$said\\\"}]}}\"\n" \
	"echo \"{\\\"type\\\":\\\"result\\\",\\\"subtype\\\":\\\"success\\\",\\\"result\\\":\\\"$said\\\",\\\"session_id\\\":\\\"s-$$\\\",\\\"usage\\\":{\\\"input_tokens\\\":1,\\\"output_tokens\\\":1}}\"\n"

#define GONE_WITHIN_MS (5000)

typedef struct {
	gchar              *dir;
	gchar              *old_cli;
	GMainContext       *context;
	ClawtDaemon        *daemon;
	LcClawtillaChannel *channel;
	LcSessionManager   *sessions;
	GQueue              inbound;
	gboolean            connected;
} Fixture;

typedef struct {
	gchar *task_id;
	gchar *task_cgroup;
	gchar *room;
	gchar *said;
	GPid   sleep_pid;
} Turn;

static void
turn_clear(Turn *turn)
{
	g_clear_pointer(&turn->task_id, g_free);
	g_clear_pointer(&turn->task_cgroup, g_free);
	g_clear_pointer(&turn->room, g_free);
	g_clear_pointer(&turn->said, g_free);
	turn->sleep_pid = 0;
}

static void
on_message_received(LcChannel *channel, LcInboundMessage *msg,
		    gpointer user_data)
{
	Fixture *fixture = user_data;

	(void)channel;
	g_queue_push_tail(&fixture->inbound, lc_inbound_message_copy(msg));
}

static void
on_connection_changed(LcChannel *channel, gboolean connected,
		      gpointer user_data)
{
	Fixture *fixture = user_data;

	(void)channel;
	fixture->connected = connected;
}

static void
pump(Fixture *fixture, guint ms)
{
	gint64 until = g_get_monotonic_time() + (gint64)ms * 1000;

	while (g_get_monotonic_time() < until) {
		g_main_context_iteration(fixture->context, FALSE);
		g_usleep(1000);
	}
}

static void
wait_for_probe(ClawtTaskScopes *scopes, GMainContext *context)
{
	gint64 until = g_get_monotonic_time() + 5 * G_USEC_PER_SEC;

	while (clawt_task_scopes_get_probing(scopes) &&
	       g_get_monotonic_time() < until) {
		g_main_context_iteration(context, FALSE);
		g_usleep(1000);
	}
	g_assert_false(clawt_task_scopes_get_probing(scopes));
}

static gchar *
write_fleet_config(const gchar *dir)
{
	g_autofree gchar *fake = g_build_filename(CLAWT_TEST_FIXTURES,
		"fake-libreclaw", NULL);
	g_autofree gchar *config_path = g_build_filename(dir, "config.yaml",
		NULL);
	g_autofree gchar *yaml = NULL;
	g_autoptr(GError) error = NULL;

	yaml = g_strdup_printf(
		"daemon:\n"
		"  tailscale: false\n"
		"  state_dir: \"%s/state\"\n"
		"  socket: \"%s/daemon.sock\"\n"
		"  automation_dir: \"%s/pods\"\n"
		"skills:\n  dir: \"%s/skills\"\n"
		"defaults:\n  workspace_root: \"%s/agents\"\n"
		"  libreclaw_binary: \"%s\"\n"
		"agents:\n"
		"  - id: chief\n"
		"    name: Chief\n"
		"    enabled: true\n"
		"    env:\n"
		"      FAKE_LIBRECLAW_SLEEP: \"600\"\n"
		"    computer:\n"
		"      type: none\n",
		dir, dir, dir, dir, dir, fake);
	g_assert_true(g_file_set_contents(config_path, yaml, -1, &error));
	g_assert_no_error(error);
	return g_steal_pointer(&config_path);
}

static void
fixture_make_dir(Fixture *fixture)
{
	g_autofree gchar *cli = NULL;
	g_autoptr(GError) error = NULL;

	memset(fixture, 0, sizeof(*fixture));
	g_queue_init(&fixture->inbound);
	fixture->dir = g_dir_make_tmp("clawt-task-scope-XXXXXX", &error);
	g_assert_no_error(error);

	cli = g_build_filename(fixture->dir, "claude", NULL);
	g_assert_true(g_file_set_contents(cli, FAKE_CLAUDE, -1, NULL));
	g_assert_cmpint(g_chmod(cli, 0700), ==, 0);
	fixture->old_cli = g_strdup(g_getenv("CLAUDE_CODE_PATH"));
	g_setenv("CLAUDE_CODE_PATH", cli, TRUE);

	fixture->context = g_main_context_new();
	g_main_context_push_thread_default(fixture->context);
}

static void
connect_as_chief(Fixture *fixture, const gchar *daemon_dir,
		 const gchar *token_path)
{
	g_autofree gchar *token = NULL;
	g_autofree gchar *socket_path = NULL;
	g_autofree gchar *workspace = NULL;

	g_assert_true(g_file_get_contents(token_path, &token, NULL, NULL));
	g_strstrip(token);

	socket_path = g_build_filename(daemon_dir, "state", "agents.sock",
		NULL);
	fixture->channel = lc_clawtilla_channel_new(socket_path, "chief");
	lc_clawtilla_channel_set_token(fixture->channel, token);
	g_signal_connect(fixture->channel, "message-received",
		G_CALLBACK(on_message_received), fixture);
	g_signal_connect(fixture->channel, "connection-changed",
		G_CALLBACK(on_connection_changed), fixture);
	lc_channel_connect_async(LC_CHANNEL(fixture->channel), NULL, NULL,
		NULL);

	workspace = g_build_filename(fixture->dir, "workspace", NULL);
	g_assert_cmpint(g_mkdir_with_parents(workspace, 0700), ==, 0);
	fixture->sessions = lc_session_manager_new(10, -1, "sonnet", "sys",
		workspace);
}

static void
fixture_setup(Fixture *fixture, gconstpointer data)
{
	g_autofree gchar *config_path = NULL;
	g_autofree gchar *state_dir = NULL;
	g_autofree gchar *token_path = NULL;
	g_autoptr(GError) error = NULL;
	ClawtAgent *agent;
	gint64 until;

	(void)data;

	fixture_make_dir(fixture);
	config_path = write_fleet_config(fixture->dir);
	fixture->daemon = clawt_daemon_new(config_path, fixture->context);
	g_assert_true(clawt_daemon_start(fixture->daemon, &error));
	g_assert_no_error(error);
	g_assert_true(clawt_daemon_start_agent(fixture->daemon, "chief",
		&error));
	g_assert_no_error(error);

	state_dir = clawt_config_agent_state_dir(
		clawt_daemon_get_config(fixture->daemon), "chief");
	token_path = g_build_filename(state_dir, "token", NULL);
	connect_as_chief(fixture, fixture->dir, token_path);

	agent = clawt_agent_manager_get(clawt_daemon_get_agents(fixture->daemon),
		"chief");
	until = g_get_monotonic_time() + 5 * G_USEC_PER_SEC;
	while (g_get_monotonic_time() < until &&
	       (!fixture->connected ||
		clawt_agent_get_state(agent) != CLAWT_AGENT_STATE_RUNNING))
		pump(fixture, 1);
	g_assert_true(fixture->connected);
	g_assert_cmpint(clawt_agent_get_state(agent), ==,
		CLAWT_AGENT_STATE_RUNNING);

	/* The probe has answered, so later tests see a settled scope. */
	wait_for_probe(fixture->daemon->task_scopes, fixture->context);
}

static void
fixture_teardown(Fixture *fixture, gconstpointer data)
{
	(void)data;

	g_clear_object(&fixture->sessions);
	g_clear_object(&fixture->channel);
	g_queue_clear_full(&fixture->inbound,
		(GDestroyNotify)lc_inbound_message_free);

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

	if (fixture->old_cli != NULL)
		g_setenv("CLAUDE_CODE_PATH", fixture->old_cli, TRUE);
	else
		g_unsetenv("CLAUDE_CODE_PATH");
	g_clear_pointer(&fixture->old_cli, g_free);

	clawt_test_remove_tree(fixture->dir);
	g_clear_pointer(&fixture->dir, g_free);
}

static JsonNode *
ask(Fixture *fixture, const gchar *kind, const gchar *payload_json)
{
	g_autoptr(JsonNode) frame = clawt_ipc_request_new(kind, "t1");
	g_autoptr(GError) error = NULL;
	JsonNode *payload = json_from_string(payload_json, &error);
	JsonNode *answer;

	g_assert_no_error(error);
	clawt_ipc_frame_set_payload(frame, payload);
	answer = clawt_daemon_handle_request(fixture->daemon, frame);
	g_assert_false(clawt_ipc_frame_is_error(answer));
	return answer;
}

static gchar *
give_task(Fixture *fixture, const gchar *prompt)
{
	g_autofree gchar *payload = g_strdup_printf(
		"{\"prompt\":\"%s\",\"agent\":\"chief\"}", prompt);
	g_autoptr(JsonNode) created = ask(fixture, "task.create", payload);
	JsonObject *task = json_object_get_object_member(
		clawt_ipc_frame_get_payload(created), "task");

	return g_strdup(json_object_get_string_member(task, "id"));
}

typedef struct {
	gboolean           done;
	LcOutboundMessage *out;
	GError            *error;
} Outcome;

static void
on_turn_done(GObject *source, GAsyncResult *result, gpointer data)
{
	Outcome *outcome = data;

	outcome->out = lc_session_process_message_finish(LC_SESSION(source),
		result, &outcome->error);
	outcome->done = TRUE;
}

static LcInboundMessage *
next_inbound(Fixture *fixture)
{
	gint64 until = g_get_monotonic_time() + 5 * G_USEC_PER_SEC;
	LcInboundMessage *msg;

	while (g_queue_is_empty(&fixture->inbound) &&
	       g_get_monotonic_time() < until)
		pump(fixture, 1);
	msg = g_queue_pop_head(&fixture->inbound);
	g_assert_nonnull(msg);
	return msg;
}

static void
process(Fixture *fixture, LcInboundMessage *msg, Outcome *outcome)
{
	LcSession *session = lc_session_manager_get_or_create(fixture->sessions,
		"clawtilla:chief");
	gint64 until = g_get_monotonic_time() + 15 * G_USEC_PER_SEC;

	lc_session_process_message_async(session, msg, NULL, on_turn_done,
		outcome);
	while (!outcome->done && g_get_monotonic_time() < until)
		pump(fixture, 1);
	g_assert_true(outcome->done);
}

static void
run_turn(Fixture *fixture, LcInboundMessage *msg, Turn *turn,
	 gboolean leave_typing)
{
	Outcome outcome = { 0 };
	LcOutboundMessage *reply;
	const gchar *pid_text;

	turn->task_id = g_strdup(lc_inbound_message_get_task_id(msg));
	turn->task_cgroup = g_strdup(lc_inbound_message_get_task_cgroup(msg));
	turn->room = g_strdup(lc_inbound_message_get_room_id(msg));

	lc_channel_set_typing(LC_CHANNEL(fixture->channel), turn->room, TRUE);
	process(fixture, msg, &outcome);
	g_assert_no_error(outcome.error);
	g_assert_nonnull(outcome.out);
	turn->said = g_strdup(lc_outbound_message_get_body(outcome.out));
	lc_outbound_message_free(outcome.out);

	pid_text = strstr(turn->said, "sleep=");
	g_assert_nonnull(pid_text);
	turn->sleep_pid = (GPid)g_ascii_strtoll(pid_text + 6, NULL, 10);
	g_assert_cmpint(turn->sleep_pid, >, 0);

	reply = lc_outbound_message_new("clawtilla", turn->room, NULL,
		turn->said, NULL, NULL);
	lc_channel_send_message_async(LC_CHANNEL(fixture->channel), reply,
		NULL, NULL, NULL);
	lc_outbound_message_free(reply);

	if (!leave_typing)
		lc_channel_set_typing(LC_CHANNEL(fixture->channel), turn->room,
			FALSE);
	pump(fixture, 50);
}

static void
take_turn(Fixture *fixture, Turn *turn, gboolean leave_typing)
{
	g_autoptr(LcInboundMessage) msg = next_inbound(fixture);

	run_turn(fixture, msg, turn, leave_typing);
}

static void
turn_end(Fixture *fixture, Turn *turn)
{
	lc_channel_set_typing(LC_CHANNEL(fixture->channel), turn->room, FALSE);
	pump(fixture, 50);
}

static gboolean
process_ended(GPid pid)
{
	g_autofree gchar *path = g_strdup_printf("/proc/%d/stat", (gint)pid);
	g_autofree gchar *stat = NULL;
	const gchar *state;

	if (kill(pid, 0) != 0 && errno == ESRCH)
		return TRUE;
	if (!g_file_get_contents(path, &stat, NULL, NULL))
		return TRUE;
	state = strrchr(stat, ')');
	return state != NULL && state[1] == ' ' && state[2] == 'Z';
}

static gboolean
ends_within(Fixture *fixture, GPid pid, guint ms)
{
	gint64 until = g_get_monotonic_time() + (gint64)ms * 1000;

	while (g_get_monotonic_time() < until) {
		if (process_ended(pid))
			return TRUE;
		pump(fixture, 10);
	}
	return process_ended(pid);
}

static gboolean
removed_within(Fixture *fixture, const gchar *path, guint ms)
{
	gint64 until = g_get_monotonic_time() + (gint64)ms * 1000;

	while (g_get_monotonic_time() < until) {
		if (!g_file_test(path, G_FILE_TEST_EXISTS))
			return TRUE;
		pump(fixture, 10);
	}
	return !g_file_test(path, G_FILE_TEST_EXISTS);
}

/*
 * Whether the task's end has reached its scope: the ended mark set, or
 * the directory already gone.  Either is what libreclaw reads when a
 * turn of the task comes off its queue.  Since VENTURE #308 both are
 * the scope worker's, queued by the cancel and done a moment later, so
 * a test that hands libreclaw a turn straight after the cancel races
 * the worker -- it lost five runs in six when run alone.
 */
static gboolean
end_marked_within(Fixture *fixture, const gchar *path, guint ms)
{
	gint64 until = g_get_monotonic_time() + (gint64)ms * 1000;

	while (g_get_monotonic_time() < until) {
		if (getxattr(path, LC_TASK_CGROUP_ENDED_XATTR, NULL, 0) >= 0 ||
		    !g_file_test(path, G_FILE_TEST_EXISTS))
			return TRUE;
		pump(fixture, 1);
	}
	return getxattr(path, LC_TASK_CGROUP_ENDED_XATTR, NULL, 0) >= 0 ||
	       !g_file_test(path, G_FILE_TEST_EXISTS);
}

static void
stop_sleep(GPid pid)
{
	if (pid > 0 && !process_ended(pid))
		kill(pid, SIGKILL);
}

static gboolean
scopes_here(Fixture *fixture, Turn *turn)
{
	if (turn->task_cgroup != NULL)
		return TRUE;
	g_assert_false(clawt_task_scopes_get_available(
		fixture->daemon->task_scopes));
	g_test_skip("this host gives the daemon no cgroup to make scopes in");
	return FALSE;
}

static void
test_task_id_only_in_a_task_turn(Fixture *fixture, gconstpointer data)
{
	g_autofree gchar *task_id = NULL;
	g_autofree gchar *want = NULL;
	g_autoptr(JsonNode) sent = NULL;
	Turn first = { 0 };
	Turn second = { 0 };

	(void)data;

	task_id = give_task(fixture, "look around");
	take_turn(fixture, &first, FALSE);
	g_assert_cmpstr(first.task_id, ==, task_id);
	want = g_strdup_printf("task=%s ", task_id);
	g_assert_true(g_str_has_prefix(first.said, want));

	sent = ask(fixture, "msg.send",
		"{\"target\":\"chief\",\"body\":\"and how are you\"}");
	take_turn(fixture, &second, FALSE);
	g_assert_null(second.task_id);
	g_assert_null(second.task_cgroup);
	g_assert_true(g_str_has_prefix(second.said, "task=unset "));

	stop_sleep(first.sleep_pid);
	stop_sleep(second.sleep_pid);
	turn_clear(&first);
	turn_clear(&second);
}

static void
test_background_job_ends_with_the_task(Fixture *fixture, gconstpointer data)
{
	g_autofree gchar *task_id = NULL;
	Turn turn = { 0 };

	(void)data;

	task_id = give_task(fixture, "start something");
	take_turn(fixture, &turn, FALSE);
	if (!scopes_here(fixture, &turn)) {
		stop_sleep(turn.sleep_pid);
		turn_clear(&turn);
		return;
	}
	g_assert_false(process_ended(turn.sleep_pid));

	g_assert_true(clawt_task_manager_complete(
		clawt_daemon_get_tasks(fixture->daemon), task_id, "done"));
	g_assert_true(ends_within(fixture, turn.sleep_pid, GONE_WITHIN_MS));
	g_assert_true(removed_within(fixture, turn.task_cgroup,
		GONE_WITHIN_MS));

	turn_clear(&turn);
}

static void
test_a_finishing_turn_is_not_cut_short(Fixture *fixture, gconstpointer data)
{
	g_autofree gchar *done_id = NULL;
	g_autofree gchar *cancelled_id = NULL;
	ClawtTaskManager *tasks = clawt_daemon_get_tasks(fixture->daemon);
	Turn done = { 0 };
	Turn cancelled = { 0 };

	(void)data;

	done_id = give_task(fixture, "finish from inside");
	take_turn(fixture, &done, TRUE);
	if (!scopes_here(fixture, &done)) {
		turn_end(fixture, &done);
		stop_sleep(done.sleep_pid);
		turn_clear(&done);
		return;
	}

	g_assert_true(clawt_task_manager_complete(tasks, done_id, "done"));
	pump(fixture, 500);
	g_assert_false(process_ended(done.sleep_pid));

	turn_end(fixture, &done);
	g_assert_true(ends_within(fixture, done.sleep_pid, GONE_WITHIN_MS));

	cancelled_id = give_task(fixture, "be cancelled");
	take_turn(fixture, &cancelled, TRUE);
	g_assert_cmpuint(clawt_task_manager_cancel(tasks, cancelled_id,
		"not wanted", "user"), >, 0);
	g_assert_true(ends_within(fixture, cancelled.sleep_pid,
		GONE_WITHIN_MS));
	turn_end(fixture, &cancelled);

	turn_clear(&done);
	turn_clear(&cancelled);
}

static void
test_one_task_ending_spares_another(Fixture *fixture, gconstpointer data)
{
	g_autofree gchar *ended_id = NULL;
	g_autofree gchar *running_id = NULL;
	ClawtTaskManager *tasks = clawt_daemon_get_tasks(fixture->daemon);
	Turn ended = { 0 };
	Turn running = { 0 };

	(void)data;

	ended_id = give_task(fixture, "the first");
	take_turn(fixture, &ended, FALSE);
	running_id = give_task(fixture, "the second");
	take_turn(fixture, &running, FALSE);
	if (!scopes_here(fixture, &ended)) {
		stop_sleep(ended.sleep_pid);
		stop_sleep(running.sleep_pid);
		turn_clear(&ended);
		turn_clear(&running);
		return;
	}
	g_assert_cmpstr(ended.task_id, ==, ended_id);
	g_assert_cmpstr(running.task_id, ==, running_id);
	g_assert_cmpstr(ended.task_cgroup, !=, running.task_cgroup);

	g_assert_cmpuint(clawt_task_manager_cancel(tasks, ended_id,
		"not wanted", "user"), >, 0);
	g_assert_true(ends_within(fixture, ended.sleep_pid, GONE_WITHIN_MS));

	pump(fixture, 500);
	g_assert_false(process_ended(running.sleep_pid));
	g_assert_true(g_file_test(running.task_cgroup, G_FILE_TEST_IS_DIR));
	g_assert_false(clawt_task_is_finished(
		clawt_task_manager_get(tasks, running_id)));

	g_assert_true(clawt_task_manager_complete(tasks, running_id, "done"));
	g_assert_true(ends_within(fixture, running.sleep_pid, GONE_WITHIN_MS));

	turn_clear(&ended);
	turn_clear(&running);
}

static ClawtAgent *
chief(Fixture *fixture)
{
	return clawt_agent_manager_get(clawt_daemon_get_agents(fixture->daemon),
		"chief");
}

static guint
cli_runs(Fixture *fixture)
{
	g_autofree gchar *path = g_build_filename(fixture->dir, "claude.ran",
		NULL);
	g_autofree gchar *text = NULL;
	guint runs = 0;
	const gchar *p;

	if (!g_file_get_contents(path, &text, NULL, NULL))
		return 0;
	for (p = text; *p != '\0'; p++)
		if (*p == '\n')
			runs++;
	return runs;
}

static void
send_about(Fixture *fixture, const gchar *target, const gchar *from,
	   const gchar *task_id, const gchar *body)
{
	g_autoptr(GError) error = NULL;
	ClawtMessage *message = clawt_message_new(target, from, body);

	clawt_message_set_task_id(message, task_id);
	if (g_strcmp0(from, CLAWT_SYSTEM_SENDER) == 0)
		clawt_message_set_invites_reply(message, FALSE);
	g_assert_cmpint(clawt_mailbox_router_send(fixture->daemon->router,
		message, &error), >, 0);
	g_assert_no_error(error);
	clawt_message_free(message);
	pump(fixture, 50);
}

static void
test_a_queued_turn_of_a_cancelled_task_does_not_run(Fixture *fixture,
	gconstpointer data)
{
	g_autofree gchar *task_id = NULL;
	g_autoptr(LcInboundMessage) queued = NULL;
	ClawtTaskManager *tasks = clawt_daemon_get_tasks(fixture->daemon);
	Outcome outcome = { 0 };
	Turn first = { 0 };
	Turn after = { 0 };
	g_autoptr(JsonNode) sent = NULL;
	guint runs;

	(void)data;

	task_id = give_task(fixture, "start something");
	take_turn(fixture, &first, FALSE);
	if (!scopes_here(fixture, &first)) {
		stop_sleep(first.sleep_pid);
		turn_clear(&first);
		return;
	}

	send_about(fixture, "chief", "user", task_id, "and then this");
	queued = next_inbound(fixture);
	g_assert_cmpstr(lc_inbound_message_get_task_cgroup(queued), ==,
		first.task_cgroup);
	runs = cli_runs(fixture);

	g_assert_true(g_file_test(first.task_cgroup, G_FILE_TEST_IS_DIR));
	g_assert_cmpuint(clawt_task_manager_cancel(tasks, task_id,
		"not wanted", "user"), >, 0);

	/*
	 * The cancel queues the end on the scope worker; the turn is
	 * taken off the queue once it has landed, as in a running fleet,
	 * where the running turn ends because of the kill that follows
	 * the mark in the same job.
	 */
	g_assert_true(end_marked_within(fixture, first.task_cgroup,
		GONE_WITHIN_MS));

	lc_channel_set_typing(LC_CHANNEL(fixture->channel),
		lc_inbound_message_get_room_id(queued), TRUE);
	process(fixture, queued, &outcome);
	lc_channel_set_typing(LC_CHANNEL(fixture->channel),
		lc_inbound_message_get_room_id(queued), FALSE);

	g_assert_error(outcome.error, LC_ERROR, LC_ERROR_TASK_ENDED);
	g_assert_null(outcome.out);
	g_assert_null(lc_app_error_to_user_message(outcome.error));
	g_assert_cmpuint(cli_runs(fixture), ==, runs);
	g_assert_true(ends_within(fixture, first.sleep_pid, GONE_WITHIN_MS));
	g_assert_true(removed_within(fixture, first.task_cgroup,
		GONE_WITHIN_MS));

	sent = ask(fixture, "msg.send",
		"{\"target\":\"chief\",\"body\":\"and how are you\"}");
	take_turn(fixture, &after, FALSE);
	g_assert_null(after.task_cgroup);
	g_assert_true(g_str_has_prefix(after.said, "task=unset "));

	g_clear_error(&outcome.error);
	stop_sleep(after.sleep_pid);
	turn_clear(&first);
	turn_clear(&after);
}

/*
 * What is said about a task is handed over during a turn only to be steered
 * into it (VENTURE #1129).  A turn that refuses it leaves it queued inside
 * libreclaw, out of the daemon's reach, and the scope has to outlive the
 * running turn for it.
 */
static void
test_a_queued_turn_keeps_its_task_scope(Fixture *fixture, gconstpointer data)
{
	g_autofree gchar *task_id = NULL;
	g_autofree gchar *want = NULL;
	g_autoptr(LcInboundMessage) waiting = NULL;
	ClawtTaskManager *tasks = clawt_daemon_get_tasks(fixture->daemon);
	Turn running = { 0 };
	Turn queued = { 0 };

	(void)data;

	clawt_agent_config_set_from_string(clawt_agent_get_config(
		chief(fixture)), "steer", "all");
	task_id = give_task(fixture, "two turns of work");
	take_turn(fixture, &running, TRUE);
	if (!scopes_here(fixture, &running)) {
		turn_end(fixture, &running);
		stop_sleep(running.sleep_pid);
		turn_clear(&running);
		return;
	}
	send_about(fixture, "chief", "user", task_id, "one more thing");
	waiting = next_inbound(fixture);
	g_assert_true(lc_inbound_message_get_steer(waiting));
	g_assert_cmpstr(lc_inbound_message_get_task_cgroup(waiting), ==,
		running.task_cgroup);
	lc_channel_send_steered(LC_CHANNEL(fixture->channel), running.room,
		lc_inbound_message_get_message_id(waiting), "refused",
		"the turn is about to end", TRUE);
	pump(fixture, 50);

	g_assert_true(clawt_task_manager_complete(tasks, task_id, "done"));
	turn_end(fixture, &running);
	pump(fixture, 500);
	g_assert_true(g_file_test(running.task_cgroup, G_FILE_TEST_IS_DIR));
	g_assert_false(process_ended(running.sleep_pid));
	g_assert_true(clawt_agent_has_turn_for_task(chief(fixture), task_id));

	run_turn(fixture, waiting, &queued, TRUE);
	g_assert_cmpstr(queued.task_id, ==, task_id);
	g_assert_cmpstr(queued.task_cgroup, ==, running.task_cgroup);
	want = g_strdup_printf("task=%s ", task_id);
	g_assert_true(g_str_has_prefix(queued.said, want));
	pump(fixture, 500);
	g_assert_false(process_ended(queued.sleep_pid));
	g_assert_true(g_file_test(queued.task_cgroup, G_FILE_TEST_IS_DIR));

	turn_end(fixture, &queued);
	g_assert_true(ends_within(fixture, queued.sleep_pid, GONE_WITHIN_MS));
	g_assert_true(ends_within(fixture, running.sleep_pid, GONE_WITHIN_MS));
	g_assert_true(removed_within(fixture, queued.task_cgroup,
		GONE_WITHIN_MS));

	turn_clear(&running);
	turn_clear(&queued);
}

/* What waits in chief's mailbox and has not been handed over. */
static guint
waiting_for_chief(Fixture *fixture)
{
	g_autoptr(GPtrArray) waiting = clawt_mailbox_list(
		clawt_agent_get_mailbox(chief(fixture)), NULL);

	return waiting->len;
}

/*
 * A comment the mailbox holds for the end of the turn, whose task is over
 * by then.  The scope does not wait for it, and it is the operator's, so it
 * is still handed over, once, as no turn of that task.  Only what is asked
 * of the scope needs a cgroup; the rest holds on every host.
 */
static void
test_a_held_comment_outlives_its_task(Fixture *fixture, gconstpointer data)
{
	g_autofree gchar *task_id = NULL;
	g_autoptr(LcInboundMessage) comment = NULL;
	ClawtTaskManager *tasks = clawt_daemon_get_tasks(fixture->daemon);
	Turn running = { 0 };
	Turn after = { 0 };

	(void)data;

	task_id = give_task(fixture, "work that is commented on");
	take_turn(fixture, &running, TRUE);
	send_about(fixture, "chief", "user", task_id, "one more thing");
	pump(fixture, 200);
	g_assert_true(g_queue_is_empty(&fixture->inbound));
	g_assert_cmpuint(waiting_for_chief(fixture), ==, 1);

	g_assert_true(clawt_task_manager_complete(tasks, task_id, "done"));
	pump(fixture, 500);
	g_assert_true(g_queue_is_empty(&fixture->inbound));
	g_assert_cmpuint(waiting_for_chief(fixture), ==, 1);
	g_assert_false(process_ended(running.sleep_pid));

	turn_end(fixture, &running);
	comment = next_inbound(fixture);
	g_assert_nonnull(strstr(lc_inbound_message_get_body(comment),
		"one more thing"));
	g_assert_null(lc_inbound_message_get_task_id(comment));
	g_assert_null(lc_inbound_message_get_task_cgroup(comment));
	g_assert_false(clawt_agent_has_turn_for_task(chief(fixture), task_id));

	/* Gone while the comment still waits for its turn in libreclaw. */
	if (running.task_cgroup != NULL) {
		g_assert_true(ends_within(fixture, running.sleep_pid,
			GONE_WITHIN_MS));
		g_assert_true(removed_within(fixture, running.task_cgroup,
			GONE_WITHIN_MS));
	}

	run_turn(fixture, comment, &after, FALSE);
	g_assert_true(g_str_has_prefix(after.said, "task=unset "));
	clawt_mailbox_router_sweep(fixture->daemon->router);
	pump(fixture, 500);
	g_assert_true(g_queue_is_empty(&fixture->inbound));
	g_assert_cmpuint(waiting_for_chief(fixture), ==, 0);
	if (running.task_cgroup != NULL)
		g_assert_false(g_file_test(running.task_cgroup,
			G_FILE_TEST_EXISTS));

	stop_sleep(running.sleep_pid);
	stop_sleep(after.sleep_pid);
	turn_clear(&running);
	turn_clear(&after);
}

static void
test_an_answer_sent_in_a_scope_keeps_it(Fixture *fixture, gconstpointer data)
{
	g_autofree gchar *task_id = NULL;
	g_autoptr(LcInboundMessage) answer = NULL;
	g_autoptr(GError) error = NULL;
	ClawtTaskManager *tasks = clawt_daemon_get_tasks(fixture->daemon);
	ClawtMessage *message;
	Turn running = { 0 };
	Turn after = { 0 };

	(void)data;

	task_id = give_task(fixture, "ask somebody");
	take_turn(fixture, &running, TRUE);
	if (!scopes_here(fixture, &running)) {
		turn_end(fixture, &running);
		stop_sleep(running.sleep_pid);
		turn_clear(&running);
		return;
	}
	turn_end(fixture, &running);

	message = clawt_message_new(running.room, CLAWT_SYSTEM_SENDER,
		"the answer to a question asked outside the task");
	clawt_message_set_task_id(message, task_id);
	clawt_message_set_invites_reply(message, FALSE);
	clawt_message_set_reply_to(message, "item-asked");
	clawt_message_set_request_context(message, running.room, "user", NULL);
	g_assert_cmpint(clawt_mailbox_router_send(fixture->daemon->router,
		message, &error), >, 0);
	g_assert_no_error(error);
	clawt_message_free(message);

	answer = next_inbound(fixture);
	g_assert_cmpstr(lc_inbound_message_get_task_cgroup(answer), ==,
		running.task_cgroup);

	g_assert_true(clawt_task_manager_complete(tasks, task_id, "done"));
	pump(fixture, 500);
	g_assert_true(g_file_test(running.task_cgroup, G_FILE_TEST_IS_DIR));
	g_assert_false(process_ended(running.sleep_pid));
	g_assert_true(clawt_agent_has_turn_for_task(chief(fixture), task_id));

	run_turn(fixture, answer, &after, FALSE);
	g_assert_cmpstr(after.task_cgroup, ==, running.task_cgroup);
	g_assert_true(ends_within(fixture, after.sleep_pid, GONE_WITHIN_MS));
	g_assert_true(ends_within(fixture, running.sleep_pid, GONE_WITHIN_MS));

	turn_clear(&running);
	turn_clear(&after);
}

static void
test_merged_results_of_one_task_keep_its_scope(Fixture *fixture,
	gconstpointer data)
{
	g_autofree gchar *task_id = NULL;
	g_autoptr(LcInboundMessage) merged = NULL;
	ClawtTaskManager *tasks = clawt_daemon_get_tasks(fixture->daemon);
	Turn running = { 0 };
	Turn after = { 0 };

	(void)data;

	task_id = give_task(fixture, "wait for two results");
	take_turn(fixture, &running, TRUE);
	if (!scopes_here(fixture, &running)) {
		turn_end(fixture, &running);
		stop_sleep(running.sleep_pid);
		turn_clear(&running);
		return;
	}
	send_about(fixture, running.room, CLAWT_SYSTEM_SENDER, task_id,
		"the first result");
	send_about(fixture, running.room, CLAWT_SYSTEM_SENDER, task_id,
		"the second result");
	g_assert_true(g_queue_is_empty(&fixture->inbound));

	turn_end(fixture, &running);
	merged = next_inbound(fixture);
	pump(fixture, 200);
	g_assert_true(g_queue_is_empty(&fixture->inbound));
	g_assert_nonnull(strstr(lc_inbound_message_get_body(merged),
		"the first result"));
	g_assert_nonnull(strstr(lc_inbound_message_get_body(merged),
		"the second result"));
	g_assert_cmpstr(lc_inbound_message_get_task_id(merged), ==, task_id);
	g_assert_cmpstr(lc_inbound_message_get_task_cgroup(merged), ==,
		running.task_cgroup);

	g_assert_true(clawt_task_manager_complete(tasks, task_id, "done"));
	pump(fixture, 500);
	g_assert_true(g_file_test(running.task_cgroup, G_FILE_TEST_IS_DIR));
	g_assert_false(process_ended(running.sleep_pid));
	g_assert_true(clawt_agent_has_turn_for_task(chief(fixture), task_id));

	run_turn(fixture, merged, &after, FALSE);
	g_assert_cmpstr(after.task_cgroup, ==, running.task_cgroup);
	g_assert_true(ends_within(fixture, after.sleep_pid, GONE_WITHIN_MS));
	g_assert_true(ends_within(fixture, running.sleep_pid, GONE_WITHIN_MS));

	turn_clear(&running);
	turn_clear(&after);
}

/* @delivery is about @task_id alone, in its scope, and takes its turn. */
static void
take_result_of(Fixture *fixture, LcInboundMessage *delivery,
	       const gchar *task_id, const gchar *said, const gchar *not_said,
	       const gchar *cgroup, Turn *turn)
{
	g_autofree gchar *want = g_strdup_printf("task=%s ", task_id);

	g_assert_nonnull(strstr(lc_inbound_message_get_body(delivery), said));
	g_assert_null(strstr(lc_inbound_message_get_body(delivery), not_said));
	g_assert_cmpstr(lc_inbound_message_get_task_id(delivery), ==, task_id);
	g_assert_cmpstr(lc_inbound_message_get_task_cgroup(delivery), ==,
		cgroup);
	g_assert_true(clawt_agent_has_turn_for_task(chief(fixture), task_id));

	/* The other one waits for this turn, which has not begun. */
	pump(fixture, 200);
	g_assert_true(g_queue_is_empty(&fixture->inbound));

	run_turn(fixture, delivery, turn, FALSE);
	g_assert_true(g_str_has_prefix(turn->said, want));
}

static void
test_results_of_two_tasks_keep_their_scopes(Fixture *fixture,
	gconstpointer data)
{
	g_autofree gchar *first_id = NULL;
	g_autofree gchar *second_id = NULL;
	g_autoptr(LcInboundMessage) of_first = NULL;
	g_autoptr(LcInboundMessage) of_second = NULL;
	ClawtTaskManager *tasks = clawt_daemon_get_tasks(fixture->daemon);
	Turn first = { 0 };
	Turn running = { 0 };
	Turn first_again = { 0 };
	Turn second_again = { 0 };

	(void)data;

	first_id = give_task(fixture, "the first");
	second_id = give_task(fixture, "the second");
	take_turn(fixture, &first, FALSE);
	take_turn(fixture, &running, TRUE);
	if (!scopes_here(fixture, &running)) {
		turn_end(fixture, &running);
		stop_sleep(first.sleep_pid);
		stop_sleep(running.sleep_pid);
		turn_clear(&first);
		turn_clear(&running);
		return;
	}
	g_assert_cmpstr(first.task_id, ==, first_id);
	g_assert_cmpstr(running.task_id, ==, second_id);
	g_assert_cmpstr(first.task_cgroup, !=, running.task_cgroup);

	send_about(fixture, running.room, CLAWT_SYSTEM_SENDER, first_id,
		"a result of the first");
	send_about(fixture, running.room, CLAWT_SYSTEM_SENDER, second_id,
		"a result of the second");
	g_assert_true(g_queue_is_empty(&fixture->inbound));

	turn_end(fixture, &running);
	of_first = next_inbound(fixture);
	take_result_of(fixture, of_first, first_id, "a result of the first",
		"a result of the second", first.task_cgroup, &first_again);
	of_second = next_inbound(fixture);
	take_result_of(fixture, of_second, second_id, "a result of the second",
		"a result of the first", running.task_cgroup, &second_again);

	g_assert_true(clawt_task_manager_complete(tasks, first_id, "done"));
	g_assert_true(ends_within(fixture, first.sleep_pid, GONE_WITHIN_MS));
	g_assert_true(ends_within(fixture, first_again.sleep_pid,
		GONE_WITHIN_MS));
	pump(fixture, 500);
	g_assert_false(process_ended(running.sleep_pid));
	g_assert_false(process_ended(second_again.sleep_pid));

	g_assert_true(clawt_task_manager_complete(tasks, second_id, "done"));
	g_assert_true(ends_within(fixture, running.sleep_pid, GONE_WITHIN_MS));
	g_assert_true(ends_within(fixture, second_again.sleep_pid,
		GONE_WITHIN_MS));

	turn_clear(&first);
	turn_clear(&running);
	turn_clear(&first_again);
	turn_clear(&second_again);
}

/* As the end of a wait tells the agent that set it, in @room_id. */
static void
tell_chief_in(Fixture *fixture, const gchar *room_id, const gchar *task_id,
	      const gchar *body)
{
	g_autoptr(GError) error = NULL;
	g_autoptr(ClawtMessage) message = clawt_message_new(room_id,
		CLAWT_SYSTEM_SENDER, body);

	clawt_message_set_task_id(message, task_id);
	clawt_message_set_invites_reply(message, FALSE);
	clawt_message_set_only_for(message, "chief");
	clawt_message_set_priority(message, CLAWT_PRIORITY_HIGH);
	g_assert_cmpint(clawt_mailbox_router_send(fixture->daemon->router,
		message, &error), ==, 1);
	g_assert_no_error(error);
}

/*
 * In a group, whose turns follow its rounds, results are still merged
 * whatever task they are about: two waits on two tasks set from there end
 * as one delivery.
 */
static void
test_merged_results_of_two_tasks_have_no_scope(Fixture *fixture,
	gconstpointer data)
{
	g_autofree gchar *first_id = NULL;
	g_autofree gchar *second_id = NULL;
	g_autoptr(LcInboundMessage) merged = NULL;
	g_autoptr(GError) error = NULL;
	ClawtRoom *group;
	ClawtTaskManager *tasks = clawt_daemon_get_tasks(fixture->daemon);
	Turn first = { 0 };
	Turn second = { 0 };
	Turn after = { 0 };

	(void)data;

	group = clawt_room_manager_create(fixture->daemon->rooms, "standup",
		"Standup", &error);
	g_assert_no_error(error);
	clawt_room_add_member(group, "user");
	clawt_room_add_member(group, "chief");
	clawt_room_add_member(group, "scribe");
	g_assert_true(clawt_room_is_group(group));
	clawt_room_set_require_mention(group, FALSE);

	first_id = give_task(fixture, "the first");
	second_id = give_task(fixture, "the second");
	take_turn(fixture, &first, FALSE);
	take_turn(fixture, &second, FALSE);
	if (!scopes_here(fixture, &second)) {
		stop_sleep(first.sleep_pid);
		stop_sleep(second.sleep_pid);
		turn_clear(&first);
		turn_clear(&second);
		return;
	}
	g_assert_cmpstr(first.task_id, ==, first_id);
	g_assert_cmpstr(second.task_id, ==, second_id);

	/* A turn of chief's in the group, which holds the two back. */
	lc_channel_set_typing(LC_CHANNEL(fixture->channel), "standup", TRUE);
	pump(fixture, 50);
	g_assert_true(clawt_agent_is_typing_in(chief(fixture), "standup"));
	tell_chief_in(fixture, "standup", first_id, "a result of the first");
	tell_chief_in(fixture, "standup", second_id, "a result of the second");
	pump(fixture, 200);
	g_assert_true(g_queue_is_empty(&fixture->inbound));

	lc_channel_set_typing(LC_CHANNEL(fixture->channel), "standup", FALSE);
	merged = next_inbound(fixture);
	g_assert_nonnull(strstr(lc_inbound_message_get_body(merged),
		"a result of the first"));
	g_assert_nonnull(strstr(lc_inbound_message_get_body(merged),
		"a result of the second"));
	g_assert_null(lc_inbound_message_get_task_id(merged));
	g_assert_null(lc_inbound_message_get_task_cgroup(merged));
	g_assert_false(clawt_agent_has_turn_for_task(chief(fixture), first_id));
	g_assert_false(clawt_agent_has_turn_for_task(chief(fixture),
		second_id));

	g_assert_true(clawt_task_manager_complete(tasks, first_id, "done"));
	g_assert_true(ends_within(fixture, first.sleep_pid, GONE_WITHIN_MS));

	run_turn(fixture, merged, &after, FALSE);
	g_assert_null(after.task_cgroup);
	g_assert_true(g_str_has_prefix(after.said, "task=unset "));

	g_assert_true(clawt_task_manager_complete(tasks, second_id, "done"));
	g_assert_true(ends_within(fixture, second.sleep_pid, GONE_WITHIN_MS));

	stop_sleep(after.sleep_pid);
	turn_clear(&first);
	turn_clear(&second);
	turn_clear(&after);
}

static void
test_scopes_refuse_a_foreign_id(void)
{
	g_autoptr(ClawtTaskScopes) scopes = clawt_task_scopes_new(NULL);
	g_autoptr(GError) error = NULL;

	g_assert_null(clawt_task_scopes_enter(scopes, "../escape", &error));
	g_assert_error(error, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT);
	g_clear_error(&error);
	g_assert_null(clawt_task_scopes_enter(scopes, "", &error));
	g_assert_error(error, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT);
	g_assert_true(clawt_task_scopes_get_available(scopes));
}

/* Probes @base and asserts the scopes are unavailable before any task. */
static void
assert_probe_refuses(const gchar *base)
{
	g_autoptr(ClawtTaskScopes) scopes = clawt_task_scopes_new(NULL);
	g_autoptr(GError) error = NULL;

	clawt_task_scopes_probe(scopes, base);

	/* Not yet answered: not available, and no scope is made. */
	g_assert_true(clawt_task_scopes_get_probing(scopes));
	g_assert_false(clawt_task_scopes_get_available(scopes));
	g_assert_null(clawt_task_scopes_enter(scopes, "task-early", &error));
	g_assert_error(error, G_IO_ERROR, G_IO_ERROR_PENDING);
	g_clear_error(&error);

	wait_for_probe(scopes, NULL);
	g_assert_false(clawt_task_scopes_get_available(scopes));
	g_assert_null(clawt_task_scopes_enter(scopes, "task-later", &error));
	g_assert_error(error, G_IO_ERROR, G_IO_ERROR_NOT_SUPPORTED);
}

static void
test_probe_refuses_a_read_only_base(void)
{
	g_autofree gchar *dir = NULL;
	g_autoptr(GError) error = NULL;

	dir = g_dir_make_tmp("clawt-task-probe-XXXXXX", &error);
	g_assert_no_error(error);
	g_assert_cmpint(g_chmod(dir, 0555), ==, 0);

	assert_probe_refuses(dir);

	g_assert_cmpint(g_chmod(dir, 0700), ==, 0);
	clawt_test_remove_tree(dir);
}

/* A plain directory takes a child, which has no cgroup.kill. */
static void
test_probe_refuses_a_base_without_cgroup_kill(void)
{
	g_autoptr(GError) error = NULL;
	g_autofree gchar *dir = g_dir_make_tmp("clawt-task-probe-XXXXXX",
		&error);

	g_assert_no_error(error);

	assert_probe_refuses(dir);

	/* The trial directory was removed again. */
	g_assert_cmpint(g_rmdir(dir), ==, 0);
}

/* mkdir fails below a file, for root as well. */
static void
test_probe_refuses_a_base_it_cannot_write(void)
{
	assert_probe_refuses("/dev/null");
}

static void
join_cgroup(gpointer data)
{
	const gchar *procs = data;
	gint fd = open(procs, O_WRONLY | O_CLOEXEC);

	if (fd < 0 || write(fd, "0", 1) != 1)
		_exit(127);
	close(fd);
}

static gchar *
own_cgroup_dir(void)
{
	g_autofree gchar *contents = NULL;
	g_auto(GStrv) lines = NULL;
	gsize i;

	if (!g_file_get_contents("/proc/self/cgroup", &contents, NULL, NULL))
		return NULL;
	lines = g_strsplit(contents, "\n", -1);
	for (i = 0; lines[i] != NULL; i++) {
		if (g_str_has_prefix(lines[i], "0::"))
			return g_build_filename("/sys/fs/cgroup", lines[i] + 3,
				NULL);
	}
	return NULL;
}

typedef struct {
	gchar *dir;
	GPid   pid;
} Leftover;

static gboolean
leave_scope(const gchar *task_id, const gchar *owner, Leftover *left)
{
	g_autofree gchar *own = own_cgroup_dir();
	g_autofree gchar *name = NULL;
	g_autofree gchar *procs = NULL;
	g_autofree gchar *out = NULL;
	g_autoptr(GError) error = NULL;
	gchar *argv[] = { "/bin/sh", "-c",
		"sleep 1000 >/dev/null 2>&1 & echo $!", NULL };
	gint status = 0;

	memset(left, 0, sizeof(*left));
	if (own == NULL) {
		g_test_skip("no cgroup v2 hierarchy");
		return FALSE;
	}
	name = g_strconcat("clawtilla-task-", task_id, NULL);
	left->dir = g_build_filename(own, name, NULL);
	if (g_mkdir(left->dir, 0755) != 0) {
		g_autofree gchar *why = g_strdup_printf(
			"cannot make a child cgroup: %s", g_strerror(errno));

		g_clear_pointer(&left->dir, g_free);
		g_test_skip(why);
		return FALSE;
	}
	if (owner != NULL)
		g_assert_cmpint(setxattr(left->dir, "user.clawtilla.owner",
			owner, strlen(owner), 0), ==, 0);
	procs = g_build_filename(left->dir, "cgroup.procs", NULL);
	g_assert_true(g_spawn_sync(NULL, argv, NULL, G_SPAWN_STDERR_TO_DEV_NULL,
		join_cgroup, procs, &out, NULL, &status, &error));
	g_assert_no_error(error);
	g_assert_true(g_spawn_check_wait_status(status, NULL));
	left->pid = (GPid)g_ascii_strtoll(out, NULL, 10);
	g_assert_cmpint(left->pid, >, 0);
	g_assert_false(process_ended(left->pid));
	return TRUE;
}

static void
leftover_clear(Leftover *left)
{
	gint64 until = g_get_monotonic_time() + GONE_WITHIN_MS * 1000;

	stop_sleep(left->pid);
	while (left->dir != NULL && g_rmdir(left->dir) != 0 && errno != ENOENT &&
	       g_get_monotonic_time() < until)
		g_usleep(10000);
	g_clear_pointer(&left->dir, g_free);
	left->pid = 0;
}

static gboolean
left_ends_within(Leftover *left, guint ms)
{
	gint64 until = g_get_monotonic_time() + (gint64)ms * 1000;

	while (g_get_monotonic_time() < until) {
		if (process_ended(left->pid) &&
		    !g_file_test(left->dir, G_FILE_TEST_EXISTS))
			return TRUE;
		g_main_context_iteration(NULL, FALSE);
		g_usleep(1000);
	}
	return FALSE;
}

typedef struct {
	gchar *dir;
	GError *error;
	gboolean done;
} ScopeResult;

static void
on_scope_result(ClawtTaskScopes *scopes, const gchar *task_id,
		const gchar *dir, const GError *error, gpointer user_data)
{
	ScopeResult *result = user_data;

	(void)scopes;
	(void)task_id;
	g_free(result->dir);
	result->dir = g_strdup(dir);
	g_clear_error(&result->error);
	if (error != NULL)
		result->error = g_error_copy(error);
	result->done = TRUE;
}

static void
wait_scope_result(ClawtTaskScopes *scopes, GMainContext *context,
		ScopeResult *got)
{
	gint64 until = g_get_monotonic_time() + 5 * G_USEC_PER_SEC;

	while (!got->done && g_get_monotonic_time() < until) {
		g_main_context_iteration(context, FALSE);
		g_usleep(1000);
	}
	while (clawt_task_scopes_get_pending_for_testing(scopes) > 0 &&
	       g_get_monotonic_time() < until) {
		g_main_context_iteration(context, FALSE);
		g_usleep(1000);
	}
}

static void
test_a_left_scope_is_ended_beside_a_new_one(void)
{
	g_autoptr(ClawtTaskScopes) scopes = clawt_task_scopes_new(NULL);
	g_autofree gchar *task_id = g_strdup_printf("task-left-%d",
		(gint)getpid());
	g_autofree gchar *next = NULL;
	g_autofree gchar *again = NULL;
	ScopeResult got = { 0 };
	Leftover left;

	clawt_task_scopes_set_owner(scopes, "1:1");
	if (!leave_scope(task_id, "1:1", &left))
		return;

	clawt_task_scopes_enter_async(scopes, task_id, on_scope_result,
		&got, NULL);
	wait_scope_result(scopes, NULL, &got);
	g_assert_true(got.done);
	if (got.error != NULL) {
		g_assert_error(got.error, G_IO_ERROR, G_IO_ERROR_NOT_SUPPORTED);
		g_test_skip(got.error->message);
		g_clear_error(&got.error);
		g_free(got.dir);
		leftover_clear(&left);
		return;
	}
	again = g_steal_pointer(&got.dir);
	next = g_strconcat(left.dir, ".2", NULL);
	g_assert_cmpstr(again, ==, next);
	g_assert_true(g_file_test(again, G_FILE_TEST_IS_DIR));

	g_assert_true(left_ends_within(&left, GONE_WITHIN_MS));
	g_assert_true(g_file_test(again, G_FILE_TEST_IS_DIR));

	clawt_task_scopes_end(scopes, task_id);
	g_clear_pointer(&left.dir, g_free);
	left.dir = g_strdup(again);
	g_assert_true(left_ends_within(&left, GONE_WITHIN_MS));
	leftover_clear(&left);
	wait_scope_result(scopes, NULL, &got);
}

static gboolean
owns_only_mine(const gchar *task_id, gpointer user_data)
{
	return g_strcmp0(task_id, user_data) == 0;
}

/* A 20 ms timeout on the scopes' context.  It must keep firing. */
static guint stall_beats;

static gboolean
stall_beat(gpointer data)
{
	(void)data;

	stall_beats++;
	return G_SOURCE_CONTINUE;
}

/*
 * clawt-test: serial /task-scope/the-loop-keeps-firing
 * Its bound is on wall-clock time, which a loaded machine breaks,
 * so it runs alone after the parallel run (VENTURE #426).
 */
static void
test_the_loop_keeps_firing(void)
{
	g_autoptr(ClawtTaskScopes) scopes = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *base = NULL;
	g_autoptr(GPtrArray) ids = NULL;
	GMainContext *context;
	GSource *tick;
	ScopeResult got = { 0 };
	guint before;
	gint64 started;
	gint64 elapsed;

	alarm(15);
	base = g_dir_make_tmp("clawt-scope-loop-XXXXXX", &error);
	g_assert_no_error(error);
	context = g_main_context_new();
	scopes = clawt_task_scopes_new(context);
	tick = g_timeout_source_new(20);
	g_source_set_callback(tick, stall_beat, NULL, NULL);
	g_source_attach(tick, context);
	stall_beats = 0;

	/*
	 * The probe is slowed on the worker.  The enter is not answered,
	 * and this timeout keeps firing, until that probe comes back.
	 */
	clawt_task_scopes_set_delay_for_testing(scopes, 300);
	clawt_task_scopes_probe(scopes, "/dev/null");
	clawt_task_scopes_enter_async(scopes, "probe-wait", on_scope_result,
		&got, NULL);
	while (stall_beats < 5 && !got.done)
		g_main_context_iteration(context, TRUE);
	g_assert_cmpuint(stall_beats, >=, 5);
	g_assert_false(got.done);
	while (!got.done)
		g_main_context_iteration(context, TRUE);
	g_assert_error(got.error, G_IO_ERROR, G_IO_ERROR_NOT_SUPPORTED);

	g_clear_error(&got.error);
	g_free(got.dir);
	got.dir = NULL;
	got.done = FALSE;
	clawt_task_scopes_set_plain_for_testing(scopes, base);
	clawt_task_scopes_set_delay_for_testing(scopes, 300);
	before = stall_beats;
	clawt_task_scopes_enter_async(scopes, "live-task", on_scope_result,
		&got, NULL);
	while (stall_beats < before + 5 && !got.done)
		g_main_context_iteration(context, TRUE);
	g_assert_cmpuint(stall_beats, >=, before + 5);
	g_assert_false(got.done);
	while (!got.done)
		g_main_context_iteration(context, TRUE);
	g_assert_no_error(got.error);
	g_assert_nonnull(got.dir);

	before = stall_beats;
	clawt_task_scopes_end(scopes, "live-task");
	while (stall_beats < before + 5 &&
	       clawt_task_scopes_get_pending_for_testing(scopes) > 0)
		g_main_context_iteration(context, TRUE);
	g_assert_cmpuint(stall_beats, >=, before + 5);
	g_assert_cmpuint(clawt_task_scopes_get_pending_for_testing(scopes), >, 0);
	while (clawt_task_scopes_get_pending_for_testing(scopes) > 0)
		g_main_context_iteration(context, TRUE);
	g_assert_false(g_file_test(got.dir, G_FILE_TEST_EXISTS));
	ids = clawt_task_scopes_dup_ids(scopes);
	g_assert_cmpuint(ids->len, ==, 0);

	/*
	 * Dropping a live scope does not sleep.  The timeout is still
	 * attached to this context and fires again afterwards.
	 */
	clawt_task_scopes_set_delay_for_testing(scopes, 0);
	g_free(got.dir);
	got.dir = NULL;
	g_clear_error(&got.error);
	got.done = FALSE;
	clawt_task_scopes_enter_async(scopes, "drop-task", on_scope_result,
		&got, NULL);
	while (!got.done ||
	       clawt_task_scopes_get_pending_for_testing(scopes) > 0)
		g_main_context_iteration(context, TRUE);
	g_assert_no_error(got.error);
	started = g_get_monotonic_time();
	g_clear_object(&scopes);
	elapsed = g_get_monotonic_time() - started;
	g_assert_true(elapsed < 200000);
	before = stall_beats;
	while (stall_beats == before)
		g_main_context_iteration(context, TRUE);
	g_assert_cmpuint(stall_beats, >, before);

	g_free(got.dir);
	g_clear_error(&got.error);
	g_source_destroy(tick);
	g_source_unref(tick);
	while (g_main_context_iteration(context, FALSE))
		;
	g_main_context_unref(context);
	alarm(0);
	clawt_test_remove_tree(base);
}

/*
 * A source already ready on the scopes' context must not run inside
 * clawt_task_scopes_stop().  Stop waits on a context of its own, so a
 * broker callback or a spend refresh attached beside the scopes stays
 * queued until that context is iterated again (VENTURE #308).
 */
static gint stop_reentered;

static gboolean
stop_reenter(gpointer data)
{
	(void)data;

	stop_reentered++;
	return G_SOURCE_CONTINUE;
}

static void
test_stop_does_not_run_the_daemon_context(void)
{
	g_autoptr(ClawtTaskScopes) scopes = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *base = NULL;
	GMainContext *context;
	GSource *idle;
	ScopeResult got = { 0 };

	alarm(15);
	base = g_dir_make_tmp("clawt-scope-stop-XXXXXX", &error);
	g_assert_no_error(error);
	context = g_main_context_new();
	scopes = clawt_task_scopes_new(context);
	clawt_task_scopes_set_plain_for_testing(scopes, base);
	clawt_task_scopes_set_delay_for_testing(scopes, 80);
	clawt_task_scopes_enter_async(scopes, "stop-quiet", on_scope_result,
		&got, NULL);
	while (!got.done)
		g_main_context_iteration(context, TRUE);
	g_assert_no_error(got.error);
	g_assert_nonnull(got.dir);
	g_assert_true(g_file_test(got.dir, G_FILE_TEST_IS_DIR));

	/*
	 * Ready for the whole wait, at a lower priority than the job
	 * completion, so it cannot starve that completion.  One iteration
	 * of this context runs it.  Stop must not.
	 */
	idle = g_idle_source_new();
	g_source_set_callback(idle, stop_reenter, NULL, NULL);
	g_source_attach(idle, context);
	stop_reentered = 0;

	clawt_task_scopes_stop(scopes);

	g_assert_cmpint(stop_reentered, ==, 0);
	g_assert_false(g_file_test(got.dir, G_FILE_TEST_EXISTS));

	while (stop_reentered == 0)
		g_main_context_iteration(context, TRUE);
	g_assert_cmpint(stop_reentered, ==, 1);

	g_source_destroy(idle);
	g_source_unref(idle);
	g_free(got.dir);
	g_clear_error(&got.error);
	g_clear_object(&scopes);
	while (g_main_context_iteration(context, FALSE))
		;
	g_main_context_unref(context);
	alarm(0);
	clawt_test_remove_tree(base);
}

static void
test_enter_then_end_leaves_nothing(void)
{
	g_autoptr(ClawtTaskScopes) scopes = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *base = NULL;
	g_autofree gchar *dir = NULL;
	g_autoptr(GPtrArray) ids = NULL;
	ScopeResult got = { 0 };
	gint64 until;

	alarm(8);
	base = g_dir_make_tmp("clawt-scope-order-XXXXXX", &error);
	g_assert_no_error(error);
	scopes = clawt_task_scopes_new(NULL);
	clawt_task_scopes_set_plain_for_testing(scopes, base);
	clawt_task_scopes_set_delay_for_testing(scopes, 200);
	clawt_task_scopes_enter_async(scopes, "order-task", on_scope_result,
		&got, NULL);
	clawt_task_scopes_end(scopes, "order-task");
	until = g_get_monotonic_time() + 5 * G_USEC_PER_SEC;
	while (clawt_task_scopes_get_pending_for_testing(scopes) > 0 &&
	       g_get_monotonic_time() < until) {
		g_main_context_iteration(NULL, FALSE);
		g_usleep(1000);
	}
	g_assert_cmpuint(clawt_task_scopes_get_pending_for_testing(scopes), ==,
		0);
	g_assert_true(got.done);
	g_assert_error(got.error, G_IO_ERROR, G_IO_ERROR_CANCELLED);
	dir = g_build_filename(base, "clawtilla-task-order-task", NULL);
	g_assert_false(g_file_test(dir, G_FILE_TEST_EXISTS));
	ids = clawt_task_scopes_dup_ids(scopes);
	g_assert_cmpuint(ids->len, ==, 0);
	clawt_task_scopes_set_delay_for_testing(scopes, 0);
	g_clear_error(&got.error);
	g_free(got.dir);
	alarm(0);
	clawt_test_remove_tree(base);
}

static void
test_delivery_waits_for_the_scope(Fixture *fixture, gconstpointer data)
{
	g_autofree gchar *base = NULL;
	g_autofree gchar *task_id = NULL;
	g_autofree gchar *name = NULL;
	g_autofree gchar *scope = NULL;
	g_autoptr(GError) error = NULL;
	LcInboundMessage *msg;
	const gchar *got;

	(void)data;

	base = g_dir_make_tmp("clawt-scope-deliver-XXXXXX", &error);
	g_assert_no_error(error);
	clawt_task_scopes_set_plain_for_testing(fixture->daemon->task_scopes,
		base);
	clawt_task_scopes_set_delay_for_testing(fixture->daemon->task_scopes,
		1000);
	task_id = give_task(fixture, "wait for the scope");
	name = g_strconcat("clawtilla-task-", task_id, NULL);
	scope = g_build_filename(base, name, NULL);
	g_assert_false(g_file_test(scope, G_FILE_TEST_EXISTS));
	g_assert_true(g_queue_is_empty(&fixture->inbound));
	pump(fixture, 150);
	g_assert_false(g_file_test(scope, G_FILE_TEST_EXISTS));
	g_assert_true(g_queue_is_empty(&fixture->inbound));

	msg = next_inbound(fixture);
	got = lc_inbound_message_get_task_cgroup(msg);
	g_assert_cmpstr(got, ==, scope);
	g_assert_cmpstr(lc_inbound_message_get_task_id(msg), ==, task_id);
	g_assert_true(g_file_test(scope, G_FILE_TEST_IS_DIR));
	lc_inbound_message_free(msg);

	clawt_task_scopes_set_delay_for_testing(fixture->daemon->task_scopes,
		0);
	clawt_task_scopes_end(fixture->daemon->task_scopes, task_id);
	g_assert_true(removed_within(fixture, scope, GONE_WITHIN_MS));
	clawt_test_remove_tree(base);
}

static void
test_leftovers_of_own_tasks_end_at_start(void)
{
	g_autoptr(ClawtTaskScopes) scopes = clawt_task_scopes_new(NULL);
	g_autofree gchar *mine = g_strdup_printf("task-mine-%d",
		(gint)getpid());
	g_autofree gchar *theirs = g_strdup_printf("task-theirs-%d",
		(gint)getpid());
	Leftover left_mine;
	Leftover left_theirs;

	clawt_task_scopes_set_owner(scopes, "1:1");
	if (!leave_scope(mine, "1:1", &left_mine))
		return;
	g_assert_true(leave_scope(theirs, "1:1", &left_theirs));

	clawt_task_scopes_end_leftovers(scopes, owns_only_mine, mine);
	g_assert_true(left_ends_within(&left_mine, GONE_WITHIN_MS));
	g_assert_false(process_ended(left_theirs.pid));
	g_assert_true(g_file_test(left_theirs.dir, G_FILE_TEST_IS_DIR));

	leftover_clear(&left_mine);
	leftover_clear(&left_theirs);
}

/*
 * A scope for a task this daemon has, made by another daemon on a copy of
 * its state or by a version that left no mark: what runs in it lives on.
 */
static void
test_leftovers_of_another_daemon_are_spared(void)
{
	static const gchar *const owners[] = { NULL, "2:2", "1:11" };
	guint i;

	for (i = 0; i < G_N_ELEMENTS(owners); i++) {
		g_autoptr(ClawtTaskScopes) scopes = clawt_task_scopes_new(NULL);
		g_autofree gchar *task_id = g_strdup_printf("task-copy-%d-%u",
			(gint)getpid(), i);
		Leftover left;

		clawt_task_scopes_set_owner(scopes, "1:1");
		if (!leave_scope(task_id, owners[i], &left))
			return;

		clawt_task_scopes_end_leftovers(scopes, owns_only_mine,
			task_id);
		g_assert_false(left_ends_within(&left, 1000));
		g_assert_false(process_ended(left.pid));
		g_assert_true(g_file_test(left.dir, G_FILE_TEST_IS_DIR));

		clawt_task_scopes_stop(scopes);
		leftover_clear(&left);
	}
}

/*
 * A task enters while a directory of its name is there that is not this
 * daemon's: another's by its mark, or an older version's with none.  The
 * task gets the next generation, and what runs in the other lives on.
 */
static void
test_an_unmarked_scope_is_stepped_over(void)
{
	static const gchar *const owners[] = { NULL, "2:2" };
	guint i;

	for (i = 0; i < G_N_ELEMENTS(owners); i++) {
		g_autoptr(ClawtTaskScopes) scopes = clawt_task_scopes_new(NULL);
		g_autofree gchar *task_id = g_strdup_printf("task-other-%d-%u",
			(gint)getpid(), i);
		g_autofree gchar *second = NULL;
		ScopeResult got = { 0 };
		Leftover left;

		clawt_task_scopes_set_owner(scopes, "1:1");
		if (!leave_scope(task_id, owners[i], &left))
			return;
		second = g_strconcat(left.dir, ".2", NULL);

		clawt_task_scopes_enter_async(scopes, task_id, on_scope_result,
			&got, NULL);
		wait_scope_result(scopes, NULL, &got);
		g_assert_no_error(got.error);
		g_assert_cmpstr(got.dir, ==, second);
		g_assert_false(left_ends_within(&left, 1000));
		g_assert_false(process_ended(left.pid));

		clawt_task_scopes_stop(scopes);
		g_assert_false(g_file_test(second, G_FILE_TEST_EXISTS));
		g_assert_false(process_ended(left.pid));
		g_free(got.dir);
		leftover_clear(&left);
	}
}

typedef struct {
	gchar       *dir;
	gchar       *log_path;
	GSubprocess *process;
	ClawtClient *client;
} DaemonProcess;

typedef struct {
	Fixture       chief;
	DaemonProcess first;
	DaemonProcess second;
} TwoDaemons;

static void
daemon_process_connect(DaemonProcess *daemon)
{
	g_autofree gchar *socket_path = g_build_filename(daemon->dir,
		"daemon.sock", NULL);
	gint64 until = g_get_monotonic_time() + 30 * G_USEC_PER_SEC;

	g_clear_object(&daemon->client);
	daemon->client = clawt_client_new(socket_path);
	while (!clawt_client_connect(daemon->client, NULL)) {
		g_assert_cmpint(g_get_monotonic_time(), <, until);
		g_usleep(50 * 1000);
	}
}

static void
die_with_the_test_program(gpointer data)
{
	(void)data;
	prctl(PR_SET_PDEATHSIG, SIGKILL);
}

static void
daemon_process_start(DaemonProcess *daemon)
{
	g_autofree gchar *self = g_file_read_link("/proc/self/exe", NULL);
	g_autofree gchar *tests = g_path_get_dirname(self);
	g_autofree gchar *build = g_path_get_dirname(tests);
	g_autofree gchar *program = g_build_filename(build, "clawtillad", NULL);
	g_autofree gchar *config_path = write_fleet_config(daemon->dir);
	g_autoptr(GSubprocessLauncher) launcher = NULL;
	g_autoptr(GError) error = NULL;

	launcher = g_subprocess_launcher_new(G_SUBPROCESS_FLAGS_STDERR_MERGE);
	g_subprocess_launcher_set_stdout_file_path(launcher, daemon->log_path);
	g_subprocess_launcher_set_child_setup(launcher,
		die_with_the_test_program, NULL, NULL);
	daemon->process = g_subprocess_launcher_spawn(launcher, &error, program,
		"--no-bind", "--config", config_path, NULL);
	g_assert_no_error(error);
	daemon_process_connect(daemon);
}

static void
daemon_process_kill(DaemonProcess *daemon)
{
	g_clear_object(&daemon->client);
	if (daemon->process == NULL)
		return;
	g_subprocess_force_exit(daemon->process);
	g_assert_true(g_subprocess_wait(daemon->process, NULL, NULL));
	g_clear_object(&daemon->process);
}

static void
daemon_process_init(DaemonProcess *daemon, const gchar *parent,
		    const gchar *name)
{
	g_autofree gchar *log_name = g_strconcat(name, ".log", NULL);

	daemon->dir = g_build_filename(parent, name, NULL);
	daemon->log_path = g_build_filename(parent, log_name, NULL);
	g_assert_cmpint(g_mkdir(daemon->dir, 0700), ==, 0);
}

static void
show_what_it_said_of_scopes(DaemonProcess *daemon)
{
	g_autofree gchar *log = NULL;
	g_auto(GStrv) lines = NULL;
	gsize i;

	g_assert_true(g_file_get_contents(daemon->log_path, &log, NULL, NULL));
	lines = g_strsplit(log, "\n", -1);
	for (i = 0; lines[i] != NULL; i++) {
		if (strstr(lines[i], "task scope") != NULL)
			g_test_message("%s", lines[i]);
	}
}

static void
daemon_process_clear(DaemonProcess *daemon)
{
	daemon_process_kill(daemon);
	g_clear_pointer(&daemon->dir, g_free);
	g_clear_pointer(&daemon->log_path, g_free);
}

static JsonNode *
daemon_process_ask(DaemonProcess *daemon, const gchar *kind,
		   const gchar *payload_json, GError **error)
{
	return clawt_client_request(daemon->client, kind,
		json_from_string(payload_json, NULL), error);
}

static gboolean
daemon_process_has_task(DaemonProcess *daemon, const gchar *task_id)
{
	g_autofree gchar *payload = g_strdup_printf("{\"task\":\"%s\"}",
		task_id);
	g_autoptr(JsonNode) shown = daemon_process_ask(daemon, "task.show",
		payload, NULL);

	return shown != NULL;
}

/* @from as it stood at one moment, whoever is writing to it. */
static void
copy_database(const gchar *from, const gchar *to)
{
	sqlite3 *source = NULL;
	sqlite3 *copy = NULL;
	sqlite3_backup *backup;
	gint step;

	g_assert_cmpint(sqlite3_open_v2(from, &source, SQLITE_OPEN_READWRITE,
		NULL), ==, SQLITE_OK);
	sqlite3_busy_timeout(source, 20000);
	g_assert_cmpint(sqlite3_open(to, &copy), ==, SQLITE_OK);
	backup = sqlite3_backup_init(copy, "main", source, "main");
	g_assert_nonnull(backup);
	step = sqlite3_backup_step(backup, -1);
	g_assert_cmpint(step, ==, SQLITE_DONE);
	g_assert_cmpint(sqlite3_backup_finish(backup), ==, SQLITE_OK);
	sqlite3_close(copy);
	sqlite3_close(source);
}

/*
 * A copy of a running daemon's directory.  `cp -a` of it failed when a
 * journal it had listed was gone again, and could have taken a database
 * halfway through a write (VENTURE #1133).  So each database is asked for
 * a backup of itself, its journals stay with it, and a file that went
 * between the listing and the reading was a temporary one.  The git
 * repository is one the daemon makes where there is none.
 */
static void
copy_directory(const gchar *from, const gchar *to)
{
	g_autoptr(GDir) listing = NULL;
	g_autoptr(GError) error = NULL;
	const gchar *name;

	g_assert_cmpint(g_mkdir(to, 0700), ==, 0);
	listing = g_dir_open(from, 0, &error);
	g_assert_no_error(error);
	while ((name = g_dir_read_name(listing)) != NULL) {
		g_autofree gchar *source = g_build_filename(from, name, NULL);
		g_autofree gchar *copy = g_build_filename(to, name, NULL);
		g_autofree gchar *data = NULL;
		GStatBuf st;
		gsize length = 0;

		if (g_str_equal(name, ".git") || g_lstat(source, &st) != 0)
			continue;
		if (S_ISDIR(st.st_mode)) {
			copy_directory(source, copy);
			continue;
		}
		if (!S_ISREG(st.st_mode) || g_str_has_suffix(name, "-journal") ||
		    g_str_has_suffix(name, "-wal") ||
		    g_str_has_suffix(name, "-shm"))
			continue;
		if (g_str_has_suffix(name, ".db")) {
			copy_database(source, copy);
			continue;
		}
		if (!g_file_get_contents(source, &data, &length, &error)) {
			g_assert_error(error, G_FILE_ERROR, G_FILE_ERROR_NOENT);
			g_clear_error(&error);
			continue;
		}
		g_assert_true(g_file_set_contents_full(copy, data,
			(gssize)length, G_FILE_SET_CONTENTS_CONSISTENT,
			(gint)(st.st_mode & 0777), &error));
		g_assert_no_error(error);
	}
}

static void
copy_state(DaemonProcess *from, DaemonProcess *to)
{
	g_autofree gchar *source = g_build_filename(from->dir, "state", NULL);
	g_autofree gchar *copy = g_build_filename(to->dir, "state", NULL);

	copy_directory(source, copy);
}

/*
 * Has the daemon start chief, which it does only once it knows chief's
 * token, and answers when it has.  The token's file is there before that:
 * a worker writes it, and the daemon is told afterwards, so a link that
 * went by the file alone was refused as "not authorised" on a loaded
 * machine (VENTURE #1133).
 */
static void
start_chief(DaemonProcess *daemon)
{
	g_autoptr(GError) error = NULL;
	g_autoptr(JsonNode) started = daemon_process_ask(daemon,
		"agent.start", "{\"agent\":\"chief\"}", &error);

	g_assert_no_error(error);
	g_assert_nonnull(started);
}

static void
two_daemons_setup(TwoDaemons *two, gconstpointer data)
{
	g_autofree gchar *token_path = NULL;
	gint64 until;

	(void)data;

	fixture_make_dir(&two->chief);
	daemon_process_init(&two->first, two->chief.dir, "first");
	daemon_process_init(&two->second, two->chief.dir, "second");
	daemon_process_start(&two->first);

	token_path = g_build_filename(two->first.dir, "state", "agents",
		"chief", "token", NULL);
	start_chief(&two->first);
	connect_as_chief(&two->chief, two->first.dir, token_path);
	until = g_get_monotonic_time() + 10 * G_USEC_PER_SEC;
	while (!two->chief.connected && g_get_monotonic_time() < until)
		pump(&two->chief, 1);
	g_assert_true(two->chief.connected);
}

static void
two_daemons_teardown(TwoDaemons *two, gconstpointer data)
{
	daemon_process_clear(&two->second);
	daemon_process_clear(&two->first);
	fixture_teardown(&two->chief, data);
}

static gboolean
first_daemon_runs_a_task(TwoDaemons *two, Turn *turn)
{
	g_autoptr(GError) error = NULL;
	g_autoptr(JsonNode) created = daemon_process_ask(&two->first,
		"task.create",
		"{\"prompt\":\"start the build\",\"agent\":\"chief\"}", &error);

	g_assert_no_error(error);
	take_turn(&two->chief, turn, TRUE);
	if (turn->task_cgroup == NULL) {
		g_test_skip("this host gives the daemon no cgroup to make "
			"scopes in");
		stop_sleep(turn->sleep_pid);
		return FALSE;
	}
	g_assert_true(daemon_process_has_task(&two->first, turn->task_id));
	g_assert_false(process_ended(turn->sleep_pid));
	return TRUE;
}

static void
test_a_restarted_daemon_ends_its_own_leftover(TwoDaemons *two,
					      gconstpointer data)
{
	Turn turn = { 0 };
	gboolean sleep_ended;

	(void)data;

	if (first_daemon_runs_a_task(two, &turn)) {
		g_clear_object(&two->chief.channel);
		daemon_process_kill(&two->first);
		g_assert_false(ends_within(&two->chief, turn.sleep_pid, 1000));

		daemon_process_start(&two->first);
		g_assert_true(daemon_process_has_task(&two->first,
			turn.task_id));
		sleep_ended = ends_within(&two->chief, turn.sleep_pid,
			GONE_WITHIN_MS);
		show_what_it_said_of_scopes(&two->first);
		g_assert_true(sleep_ended);
	}
	turn_clear(&turn);
}

static void
test_a_second_daemon_spares_a_task_it_does_not_have(TwoDaemons *two,
						    gconstpointer data)
{
	Turn turn = { 0 };
	gboolean sleep_ended;

	(void)data;

	copy_state(&two->first, &two->second);
	if (first_daemon_runs_a_task(two, &turn)) {
		daemon_process_start(&two->second);
		g_assert_false(daemon_process_has_task(&two->second,
			turn.task_id));
		sleep_ended = ends_within(&two->chief, turn.sleep_pid,
			GONE_WITHIN_MS);
		show_what_it_said_of_scopes(&two->second);
		g_assert_false(sleep_ended);
		stop_sleep(turn.sleep_pid);
	}
	turn_clear(&turn);
}

static void
test_a_second_daemon_spares_a_task_of_the_first(TwoDaemons *two,
						gconstpointer data)
{
	Turn turn = { 0 };
	gboolean sleep_ended;

	(void)data;

	if (first_daemon_runs_a_task(two, &turn)) {
		copy_state(&two->first, &two->second);
		daemon_process_start(&two->second);
		g_assert_true(daemon_process_has_task(&two->second,
			turn.task_id));
		sleep_ended = ends_within(&two->chief, turn.sleep_pid,
			GONE_WITHIN_MS);
		show_what_it_said_of_scopes(&two->second);
		g_assert_false(sleep_ended);
		stop_sleep(turn.sleep_pid);
	}
	turn_clear(&turn);
}

int
main(int argc, char *argv[])
{
	clawt_test_obey_file_modes(argv);
	clawt_test_init(&argc, &argv);
	g_unsetenv("CLAWTILLA_TASK_ID");

	g_test_add("/task-scope/task-id-only-in-a-task-turn", Fixture, NULL,
		fixture_setup, test_task_id_only_in_a_task_turn,
		fixture_teardown);
	g_test_add("/task-scope/background-job-ends-with-the-task", Fixture,
		NULL, fixture_setup, test_background_job_ends_with_the_task,
		fixture_teardown);
	g_test_add("/task-scope/a-finishing-turn-is-not-cut-short", Fixture,
		NULL, fixture_setup, test_a_finishing_turn_is_not_cut_short,
		fixture_teardown);
	g_test_add("/task-scope/one-task-ending-spares-another", Fixture,
		NULL, fixture_setup, test_one_task_ending_spares_another,
		fixture_teardown);
	g_test_add("/task-scope/a-queued-turn-of-a-cancelled-task-does-not-run",
		Fixture, NULL, fixture_setup,
		test_a_queued_turn_of_a_cancelled_task_does_not_run,
		fixture_teardown);
	g_test_add("/task-scope/a-queued-turn-keeps-its-task-scope", Fixture,
		NULL, fixture_setup, test_a_queued_turn_keeps_its_task_scope,
		fixture_teardown);
	g_test_add("/task-scope/a-held-comment-outlives-its-task", Fixture,
		NULL, fixture_setup, test_a_held_comment_outlives_its_task,
		fixture_teardown);
	g_test_add("/task-scope/an-answer-sent-in-a-scope-keeps-it", Fixture,
		NULL, fixture_setup, test_an_answer_sent_in_a_scope_keeps_it,
		fixture_teardown);
	g_test_add("/task-scope/merged-results-of-one-task-keep-its-scope",
		Fixture, NULL, fixture_setup,
		test_merged_results_of_one_task_keep_its_scope, fixture_teardown);
	g_test_add("/task-scope/results-of-two-tasks-keep-their-scopes",
		Fixture, NULL, fixture_setup,
		test_results_of_two_tasks_keep_their_scopes, fixture_teardown);
	g_test_add("/task-scope/merged-results-of-two-tasks-have-no-scope",
		Fixture, NULL, fixture_setup,
		test_merged_results_of_two_tasks_have_no_scope, fixture_teardown);
	g_test_add_func("/task-scope/scopes-refuse-a-foreign-id",
		test_scopes_refuse_a_foreign_id);
	g_test_add_func("/task-scope/probe-refuses-a-read-only-base",
		test_probe_refuses_a_read_only_base);
	g_test_add_func("/task-scope/probe-refuses-a-base-without-cgroup-kill",
		test_probe_refuses_a_base_without_cgroup_kill);
	g_test_add_func("/task-scope/probe-refuses-a-base-it-cannot-write",
		test_probe_refuses_a_base_it_cannot_write);
	g_test_add_func("/task-scope/a-left-scope-is-ended-beside-a-new-one",
		test_a_left_scope_is_ended_beside_a_new_one);
	g_test_add_func("/task-scope/leftovers-of-own-tasks-end-at-start",
		test_leftovers_of_own_tasks_end_at_start);
	g_test_add("/task-scope/delivery-waits-for-the-scope", Fixture, NULL,
		fixture_setup, test_delivery_waits_for_the_scope,
		fixture_teardown);
	g_test_add_func("/task-scope/enter-then-end-leaves-nothing",
		test_enter_then_end_leaves_nothing);
	g_test_add_func("/task-scope/the-loop-keeps-firing",
		test_the_loop_keeps_firing);
	g_test_add_func("/task-scope/stop-does-not-run-the-daemon-context",
		test_stop_does_not_run_the_daemon_context);
	g_test_add_func("/task-scope/leftovers-of-another-daemon-are-spared",
		test_leftovers_of_another_daemon_are_spared);
	g_test_add_func("/task-scope/an-unmarked-scope-is-stepped-over",
		test_an_unmarked_scope_is_stepped_over);
	g_test_add("/task-scope/a-restarted-daemon-ends-its-own-leftover",
		TwoDaemons, NULL, two_daemons_setup,
		test_a_restarted_daemon_ends_its_own_leftover,
		two_daemons_teardown);
	g_test_add("/task-scope/a-second-daemon-spares-a-task-it-does-not-have",
		TwoDaemons, NULL, two_daemons_setup,
		test_a_second_daemon_spares_a_task_it_does_not_have,
		two_daemons_teardown);
	g_test_add("/task-scope/a-second-daemon-spares-a-task-of-the-first",
		TwoDaemons, NULL, two_daemons_setup,
		test_a_second_daemon_spares_a_task_of_the_first,
		two_daemons_teardown);

	return g_test_run();
}
