/*
 * test-agent-gone.c - What a removed agent leaves behind in the task list
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * VENTURE #1034.  Removing an agent failed the tasks it was working on
 * and left the rest of what it was part of open for good:
 *
 *   - a task it had blocked, waiting on somebody, fails, and its
 *     delegator is told;
 *   - a task waiting on *it* goes on, told that nobody will answer;
 *   - its finished work stays in review, to be accepted; asking it for
 *     changes is refused, and the card in the inbox is put up again;
 *   - what it was to review is the operator's to review;
 *   - an agent that is only missing from the file, on a reload or over a
 *     restart, keeps its work for a while and has it again when it is
 *     back; after orchestration.stopped_assignee_hours it is settled as
 *     a removed one is.
 */

#include <clawtilla.h>

#include <glib/gstdio.h>
#include <string.h>

#include "clawt-test-util.h"
#include "core/clawt-daemon-private.h"

typedef struct {
	gchar        *dir;
	gchar        *config_path;
	ClawtDaemon  *daemon;
	GMainContext *context;
	const gchar  *patience;     /* what the file says of it, or NULL */
} Fixture;

/* The fleet's file, with worker in it or taken out by hand. */
static void
write_config(Fixture *fixture, gboolean with_worker)
{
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
		"agents:\n"
		"  - id: chief\n    chief_of_staff: true\n"
		"  - id: helper\n"
		"%s%s",
		fixture->dir, fixture->dir, fixture->dir, fixture->dir,
		fixture->dir, with_worker ? "  - id: worker\n" : "",
		fixture->patience != NULL ? fixture->patience : "");
	g_file_set_contents(fixture->config_path, yaml, -1, &error);
	g_assert_no_error(error);
}

static void
daemon_start(Fixture *fixture)
{
	g_autoptr(GError) error = NULL;

	fixture->context = g_main_context_new();
	fixture->daemon = clawt_daemon_new(fixture->config_path,
	                                   fixture->context);
	clawt_daemon_start(fixture->daemon, &error);
	g_assert_no_error(error);
}

static void
daemon_stop(Fixture *fixture)
{
	clawt_daemon_stop(fixture->daemon);
	clawt_test_daemon_stopped();
	g_clear_object(&fixture->daemon);

	while (g_main_context_iteration(fixture->context, FALSE))
		;
	g_clear_pointer(&fixture->context, g_main_context_unref);
}

/* What was asked for is on disk, and what that led to is done. */
static void
settle(Fixture *fixture)
{
	guint i;

	for (i = 0; i < 3; i++) {
		clawt_store_writer_flush();
		while (g_main_context_iteration(fixture->context, FALSE))
			;
	}
}

static void
fixture_setup(Fixture *fixture)
{
	fixture->dir = g_dir_make_tmp("clawt-gone-XXXXXX", NULL);
	fixture->config_path = g_build_filename(fixture->dir, "config.yaml",
	                                        NULL);
	write_config(fixture, TRUE);
	daemon_start(fixture);
}

static void
fixture_teardown(Fixture *fixture)
{
	daemon_stop(fixture);
	clawt_test_remove_tree(fixture->dir);
	g_free(fixture->dir);
	g_free(fixture->config_path);
}

static JsonNode *
frame(Fixture *fixture, const gchar *kind, JsonNode *payload)
{
	g_autoptr(JsonNode) request = clawt_ipc_request_new(kind, "1");

	clawt_ipc_frame_set_payload(request, payload);

	return clawt_daemon_handle_request(fixture->daemon, request);
}

static const gchar *
frame_error(JsonNode *reply)
{
	JsonObject *object = json_node_get_object(reply);

	return json_object_has_member(object, "error")
		? json_object_get_string_member(object, "error") : "";
}

/* A task from @origin that @assignee has started; its id. */
static gchar *
started(Fixture *fixture, const gchar *origin, const gchar *assignee)
{
	g_autoptr(GError) error = NULL;
	ClawtTask *task = clawt_task_manager_create(fixture->daemon->tasks,
		origin, assignee, "Build the parser.", NULL, &error);

	g_assert_no_error(error);
	g_assert_true(clawt_task_manager_start(fixture->daemon->tasks,
		clawt_task_get_id(task)));

	return g_strdup(clawt_task_get_id(task));
}

static void
waits_on(Fixture *fixture, const gchar *id, const gchar *party)
{
	g_autoptr(GError) error = NULL;

	g_assert_true(clawt_task_manager_wait_on(fixture->daemon->tasks, id,
		party, "Which grammar?", NULL, 0, &error));
	g_assert_no_error(error);
}

/* @id is done and @reviewer is to look at it. */
static void
in_review(Fixture *fixture, const gchar *id, const gchar *reviewer)
{
	ClawtTask *task = clawt_task_manager_get(fixture->daemon->tasks, id);

	clawt_task_set_reviewer(task, reviewer);
	clawt_task_manager_save(fixture->daemon->tasks, task, "reviewed");
	g_assert_true(clawt_task_manager_complete(fixture->daemon->tasks, id,
		"The parser is built."));
	g_assert_cmpint(clawt_task_get_state(task), ==, CLAWT_TASK_REVIEW);
}

static void
assert_state(Fixture *fixture, const gchar *id, ClawtTaskState state)
{
	ClawtTask *task = clawt_task_manager_get(fixture->daemon->tasks, id);

	g_assert_nonnull(task);
	g_assert_cmpint(clawt_task_get_state(task), ==, state);
}

/* What waits for @agent_id says @needle. */
static gboolean
is_told(Fixture *fixture, const gchar *agent_id, const gchar *needle)
{
	ClawtMailbox *mailbox = clawt_agent_get_mailbox(clawt_agent_manager_get(
		fixture->daemon->agents, agent_id));
	g_autoptr(GPtrArray) items = clawt_mailbox_list(mailbox, NULL);
	guint i;

	for (i = 0; items != NULL && i < items->len; i++) {
		if (strstr(clawt_mailbox_item_get_body(g_ptr_array_index(items, i)),
		           needle) != NULL)
			return TRUE;
	}

	return FALSE;
}

/* The operator's open card about @task_id's result, or NULL. */
static ClawtDecision *
card_of(Fixture *fixture, const gchar *task_id)
{
	g_autofree gchar *id = g_strconcat("review-", task_id, NULL);
	g_autoptr(ClawtDecision) card = clawt_decision_store_get(
		fixture->daemon->decisions, id);

	if (card == NULL || clawt_decision_get_state(card) != CLAWT_DECISION_OPEN)
		return NULL;

	return g_steal_pointer(&card);
}

static void
remove_worker(Fixture *fixture)
{
	g_autoptr(JsonNode) reply = frame(fixture, "agent.remove",
		clawt_ipc_payload_new("agent", "worker", NULL));

	g_assert_cmpstr(frame_error(reply), ==, "");
	g_assert_null(clawt_agent_manager_get(fixture->daemon->agents,
	                                      "worker"));
}

static void
test_what_it_had_blocked_fails(void)
{
	Fixture fixture = { 0 };
	g_autofree gchar *mine = NULL;
	g_autofree gchar *theirs = NULL;

	fixture_setup(&fixture);
	mine = started(&fixture, "chief", "worker");
	waits_on(&fixture, mine, "operator");
	theirs = started(&fixture, "chief", "helper");
	waits_on(&fixture, theirs, "worker");
	remove_worker(&fixture);

	assert_state(&fixture, mine, CLAWT_TASK_FAILED);
	g_assert_true(is_told(&fixture, "chief", mine));

	/* And whoever waited on it goes on, knowing why. */
	assert_state(&fixture, theirs, CLAWT_TASK_RUNNING);
	g_assert_true(is_told(&fixture, "helper", "no longer in the fleet"));

	fixture_teardown(&fixture);
}

static void
test_its_result_can_still_be_accepted(void)
{
	Fixture fixture = { 0 };
	g_autofree gchar *id = NULL;
	g_autofree gchar *decision = NULL;

	fixture_setup(&fixture);
	id = started(&fixture, "user", "worker");
	in_review(&fixture, id, "user");
	decision = g_strconcat("review-", id, NULL);
	remove_worker(&fixture);

	assert_state(&fixture, id, CLAWT_TASK_REVIEW);
	{
		g_autoptr(ClawtDecision) card = card_of(&fixture, id);

		g_assert_nonnull(card);
		g_assert_nonnull(strstr(clawt_decision_get_question(card),
		                        "changes cannot be asked for"));
	}

	/* Refused at the frame, saying what there is to do instead. */
	{
		g_autoptr(JsonNode) reply = frame(&fixture, "task.review",
			clawt_ipc_payload_new("task", id, "verdict", "changes",
			                      "notes", "Use tabs.", NULL));

		g_assert_nonnull(strstr(frame_error(reply),
		                        "not in the fleet"));
	}
	assert_state(&fixture, id, CLAWT_TASK_REVIEW);

	/* Answered so in the inbox, it is asked again rather than lost. */
	{
		GLogLevelFlags fatal = g_log_set_always_fatal(G_LOG_FATAL_MASK);
		g_autoptr(JsonNode) reply = frame(&fixture, "decision.answer",
			clawt_ipc_payload_new("decision", decision,
			                      "answer", "Use tabs.", NULL));
		g_autoptr(ClawtDecision) card = NULL;

		while (g_main_context_iteration(fixture.context, FALSE))
			;
		g_log_set_always_fatal(fatal);
		card = card_of(&fixture, id);
		g_assert_nonnull(card);
	}
	assert_state(&fixture, id, CLAWT_TASK_REVIEW);

	{
		g_autoptr(JsonNode) reply = frame(&fixture, "decision.answer",
			clawt_ipc_payload_new("decision", decision,
			                      "answer", "accept", NULL));

		g_assert_cmpstr(frame_error(reply), ==, "");
	}
	assert_state(&fixture, id, CLAWT_TASK_COMPLETED);

	fixture_teardown(&fixture);
}

static void
test_what_it_was_to_review_is_the_operators(void)
{
	Fixture fixture = { 0 };
	g_autofree gchar *waiting = NULL;
	g_autofree gchar *later = NULL;
	g_autoptr(ClawtDecision) card = NULL;

	fixture_setup(&fixture);
	waiting = started(&fixture, "chief", "helper");
	in_review(&fixture, waiting, "worker");
	later = started(&fixture, "chief", "helper");
	clawt_task_set_reviewer(clawt_task_manager_get(fixture.daemon->tasks,
		later), "worker");
	remove_worker(&fixture);

	g_assert_cmpstr(clawt_task_get_reviewer(clawt_task_manager_get(
		fixture.daemon->tasks, waiting)), ==, "user");
	card = card_of(&fixture, waiting);
	g_assert_nonnull(card);

	g_assert_cmpstr(clawt_task_get_reviewer(clawt_task_manager_get(
		fixture.daemon->tasks, later)), ==, "user");
	assert_state(&fixture, later, CLAWT_TASK_RUNNING);

	fixture_teardown(&fixture);
}

/* The file as @with_worker has it, read by a reload or by a restart. */
static void
take_in(Fixture *fixture, gboolean with_worker, gboolean restarted)
{
	g_autoptr(GError) error = NULL;

	if (restarted)
		daemon_stop(fixture);
	write_config(fixture, with_worker);
	if (restarted) {
		daemon_start(fixture);
	} else {
		/* As a frame that asks for it is handled: on the daemon's loop. */
		g_main_context_push_thread_default(fixture->context);
		g_assert_true(clawt_daemon_reload(fixture->daemon, &error));
		g_main_context_pop_thread_default(fixture->context);
		g_assert_no_error(error);
	}
	settle(fixture);

	g_assert_cmpint(clawt_agent_manager_get(fixture->daemon->agents,
		"worker") != NULL, ==, with_worker);
}

/* What the task list says about whom @id misses, or NULL. */
static gchar *
missing_note(Fixture *fixture, const gchar *id)
{
	g_autoptr(JsonNode) reply = frame(fixture, "task.show",
		clawt_ipc_payload_new("task", id, NULL));
	JsonObject *object = json_object_get_object_member(
		json_node_get_object(reply), "payload");

	if (json_object_has_member(object, "task"))
		object = json_object_get_object_member(object, "task");

	return g_strdup(json_object_get_string_member_with_default(object,
		"missing_note", NULL));
}

/*
 * Out of the file and back in it: somebody was editing.  Each task said
 * whom it was missing meanwhile, and goes on as if nothing had happened.
 */
static void
test_missing_for_a_moment(gconstpointer data)
{
	gboolean restarted = GPOINTER_TO_INT(data);
	Fixture fixture = { 0 };
	g_autofree gchar *running = NULL;
	g_autofree gchar *blocked = NULL;
	g_autofree gchar *waiting = NULL;
	g_autofree gchar *judged = NULL;
	g_autofree gchar *held = NULL;
	g_autofree gchar *first = NULL;
	ClawtTask *task;

	fixture_setup(&fixture);
	running = started(&fixture, "chief", "worker");
	blocked = started(&fixture, "chief", "worker");
	waits_on(&fixture, blocked, "operator");
	waiting = started(&fixture, "chief", "helper");
	waits_on(&fixture, waiting, "worker");
	judged = started(&fixture, "chief", "helper");
	clawt_task_set_reviewer(clawt_task_manager_get(fixture.daemon->tasks,
		judged), "worker");
	clawt_task_manager_save(fixture.daemon->tasks, clawt_task_manager_get(
		fixture.daemon->tasks, judged), "reviewed");
	first = started(&fixture, "chief", "helper");
	{
		g_autoptr(GError) error = NULL;
		g_autoptr(JsonNode) delivery = NULL;

		task = clawt_task_manager_create(fixture.daemon->tasks, "chief",
			"worker", "Then the printer.", NULL, &error);
		g_assert_no_error(error);
		held = g_strdup(clawt_task_get_id(task));
		g_assert_true(clawt_task_manager_link(fixture.daemon->tasks, held,
			first, &error));
		g_assert_no_error(error);
		g_assert_true(clawt_task_manager_block(fixture.daemon->tasks, held));
		delivery = clawt_task_build_held_delivery("router", "chief",
			"worker", "Then the printer.", 0, CLAWT_PRIORITY_NORMAL, NULL);
		g_assert_true(clawt_task_manager_hold_delivery(fixture.daemon->tasks,
			held, delivery, &error));
		g_assert_no_error(error);
		assert_state(&fixture, held, CLAWT_TASK_BLOCKED);
	}

	take_in(&fixture, FALSE, restarted);

	assert_state(&fixture, blocked, CLAWT_TASK_BLOCKED);
	assert_state(&fixture, waiting, CLAWT_TASK_BLOCKED);
	{
		g_autofree gchar *mine = missing_note(&fixture, running);
		g_autofree gchar *theirs = missing_note(&fixture, waiting);
		g_autofree gchar *review = missing_note(&fixture, judged);

		g_assert_nonnull(mine);
		g_assert_nonnull(strstr(mine, "worker is not in the fleet"));
		g_assert_nonnull(theirs);
		g_assert_nonnull(strstr(theirs, "waits on worker"));
		g_assert_nonnull(review);
		g_assert_nonnull(strstr(review, "who is to review it"));
	}

	/* Meanwhile, a result it is to review and a task it was to do next. */
	g_assert_true(clawt_task_manager_complete(fixture.daemon->tasks, judged,
		"The parser is built."));
	g_assert_true(clawt_task_manager_complete(fixture.daemon->tasks, first,
		"Done."));
	settle(&fixture);
	assert_state(&fixture, held, CLAWT_TASK_BLOCKED);

	take_in(&fixture, TRUE, restarted);

	assert_state(&fixture, running, CLAWT_TASK_PENDING);
	g_assert_true(is_told(&fixture, "worker", running));
	assert_state(&fixture, blocked, CLAWT_TASK_BLOCKED);
	assert_state(&fixture, waiting, CLAWT_TASK_BLOCKED);
	g_assert_cmpstr(clawt_task_get_waiting_on(clawt_task_manager_get(
		fixture.daemon->tasks, waiting)), ==, "worker");
	assert_state(&fixture, judged, CLAWT_TASK_REVIEW);
	g_assert_cmpstr(clawt_task_get_reviewer(clawt_task_manager_get(
		fixture.daemon->tasks, judged)), ==, "worker");
	g_assert_true(is_told(&fixture, "worker", judged));
	assert_state(&fixture, held, CLAWT_TASK_PENDING);
	g_assert_true(is_told(&fixture, "worker", "Then the printer."));
	{
		g_autofree gchar *mine = missing_note(&fixture, running);
		g_autofree gchar *review = missing_note(&fixture, judged);

		g_assert_null(mine);
		g_assert_null(review);
	}

	fixture_teardown(&fixture);
}

/* Gone for as long as a stopped agent may be, over a restart, it is gone. */
static void
test_missing_for_too_long(void)
{
	Fixture fixture = { 0 };
	g_autofree gchar *blocked = NULL;
	g_autofree gchar *waiting = NULL;
	g_autofree gchar *judged = NULL;
	gint64 since;

	fixture_setup(&fixture);
	blocked = started(&fixture, "chief", "worker");
	waits_on(&fixture, blocked, "operator");
	waiting = started(&fixture, "chief", "helper");
	waits_on(&fixture, waiting, "worker");
	judged = started(&fixture, "chief", "helper");
	in_review(&fixture, judged, "worker");

	take_in(&fixture, FALSE, FALSE);
	since = clawt_task_get_missing_since(clawt_task_manager_get(
		fixture.daemon->tasks, blocked));
	g_assert_cmpint(since, >, 0);

	/* The restart does not start its time again. */
	take_in(&fixture, FALSE, TRUE);
	g_assert_cmpint(clawt_task_get_missing_since(clawt_task_manager_get(
		fixture.daemon->tasks, blocked)), ==, since);

	clawt_daemon_missing_check(fixture.daemon, since + 24 * 60 * 60 - 1,
	                           FALSE);
	assert_state(&fixture, blocked, CLAWT_TASK_BLOCKED);

	clawt_daemon_missing_check(fixture.daemon, since + 24 * 60 * 60 + 60,
	                           FALSE);
	assert_state(&fixture, blocked, CLAWT_TASK_FAILED);
	g_assert_true(is_told(&fixture, "chief", blocked));
	assert_state(&fixture, waiting, CLAWT_TASK_RUNNING);
	g_assert_cmpstr(clawt_task_get_reviewer(clawt_task_manager_get(
		fixture.daemon->tasks, judged)), ==, "user");

	fixture_teardown(&fixture);
}

/*
 * A task ended while its agent was missing, either way that leaves it to
 * be retried, and is retried once that agent is back and at work on another.
 * The other is not begun a second time: nothing has just come back.
 */
typedef enum {
	ENDED_STALLED = 1 << 0,   /* or else failed */
	ENDED_RESTART   = 1 << 1,   /* back by a restart, not a reload */
	ENDED_OLD_MARK  = 1 << 2    /* stored as a daemon left it that kept it */
} EndedHow;

static void
test_ended_while_missing(gconstpointer data)
{
	EndedHow how = (EndedHow)GPOINTER_TO_INT(data);
	Fixture fixture = { 0 };
	g_autofree gchar *id = NULL;
	g_autofree gchar *busy = NULL;
	g_autoptr(GError) error = NULL;
	ClawtTask *task;

	fixture_setup(&fixture);
	id = started(&fixture, "chief", "worker");
	take_in(&fixture, FALSE, FALSE);
	task = clawt_task_manager_get(fixture.daemon->tasks, id);
	g_assert_cmpstr(clawt_task_get_missing_agent(task), ==, "worker");

	if (how & ENDED_STALLED)
		g_assert_true(clawt_task_manager_stall(fixture.daemon->tasks, id,
			"Nobody is there."));
	else
		g_assert_true(clawt_task_manager_fail(fixture.daemon->tasks, id,
			"It broke."));
	g_assert_null(clawt_task_get_missing_agent(task));
	if (how & ENDED_OLD_MARK) {
		clawt_task_set_missing(task, "worker",
			g_get_real_time() / G_USEC_PER_SEC);
		clawt_task_manager_save(fixture.daemon->tasks, task, "as it was");
	}

	take_in(&fixture, TRUE, (how & ENDED_RESTART) != 0);
	busy = started(&fixture, "chief", "worker");
	g_assert_true(clawt_task_manager_retry(fixture.daemon->tasks, id, "user",
		&error));
	g_assert_no_error(error);
	g_assert_null(clawt_task_get_missing_agent(clawt_task_manager_get(
		fixture.daemon->tasks, id)));

	clawt_daemon_missing_check(fixture.daemon,
		g_get_real_time() / G_USEC_PER_SEC, FALSE);
	settle(&fixture);
	assert_state(&fixture, busy, CLAWT_TASK_RUNNING);
	g_assert_false(is_told(&fixture, "worker", busy));

	fixture_teardown(&fixture);
}

/* Only being added is coming back: a mark by itself starts nothing. */
static void
test_a_mark_is_not_a_return(void)
{
	Fixture fixture = { 0 };
	g_autofree gchar *id = NULL;
	ClawtTask *task;

	fixture_setup(&fixture);
	id = started(&fixture, "chief", "worker");
	task = clawt_task_manager_get(fixture.daemon->tasks, id);
	clawt_task_set_missing(task, "worker",
		g_get_real_time() / G_USEC_PER_SEC);

	clawt_daemon_missing_check(fixture.daemon,
		g_get_real_time() / G_USEC_PER_SEC, FALSE);
	settle(&fixture);
	assert_state(&fixture, id, CLAWT_TASK_RUNNING);
	g_assert_false(is_told(&fixture, "worker", id));
	g_assert_null(clawt_task_get_missing_agent(task));

	fixture_teardown(&fixture);
}

/* The clock is set back a year: a day is still a day. */
static void
test_missing_as_the_clock_goes_back(void)
{
	Fixture fixture = { 0 };
	g_autofree gchar *id = NULL;
	gint64 before;

	fixture_setup(&fixture);
	id = started(&fixture, "chief", "worker");
	take_in(&fixture, FALSE, FALSE);
	before = clawt_task_get_missing_since(clawt_task_manager_get(
		fixture.daemon->tasks, id)) - 365 * 24 * 60 * 60;

	clawt_daemon_missing_check(fixture.daemon, before, FALSE);
	g_assert_cmpint(clawt_task_get_missing_since(clawt_task_manager_get(
		fixture.daemon->tasks, id)), ==, before);
	clawt_daemon_missing_check(fixture.daemon, before + 24 * 60 * 60 - 1,
	                           FALSE);
	assert_state(&fixture, id, CLAWT_TASK_RUNNING);
	clawt_daemon_missing_check(fixture.daemon, before + 24 * 60 * 60, FALSE);
	assert_state(&fixture, id, CLAWT_TASK_FAILED);

	fixture_teardown(&fixture);
}

/* `stopped_assignee_hours: 0`: no time is too long. */
static void
test_missing_for_ever(void)
{
	Fixture fixture = { 0 };
	g_autofree gchar *id = NULL;

	fixture_setup(&fixture);
	id = started(&fixture, "chief", "worker");
	waits_on(&fixture, id, "operator");
	fixture.patience = "orchestration:\n  stopped_assignee_hours: 0\n";
	take_in(&fixture, FALSE, FALSE);

	clawt_daemon_missing_check(fixture.daemon,
		g_get_real_time() / G_USEC_PER_SEC + 365 * 24 * 60 * 60, FALSE);
	assert_state(&fixture, id, CLAWT_TASK_BLOCKED);

	fixture_teardown(&fixture);
}

/* A rename's stores have the new id before the fleet does. */
static void
test_a_rename_is_not_a_removal(void)
{
	Fixture fixture = { 0 };

	fixture_setup(&fixture);
	g_assert_true(clawt_daemon_agent_is_gone(fixture.daemon, "smith"));

	if (fixture.daemon->renaming == NULL)
		fixture.daemon->renaming = g_hash_table_new_full(g_str_hash,
			g_str_equal, g_free, g_free);
	g_hash_table_insert(fixture.daemon->renaming, g_strdup("worker"),
	                    g_strdup("smith"));
	g_assert_false(clawt_daemon_agent_is_gone(fixture.daemon, "smith"));

	g_hash_table_remove(fixture.daemon->renaming, "worker");
	fixture_teardown(&fixture);
}

/*
 * A task already left behind, as a fleet upgraded with one has it until
 * its next start: unblocking it reported it running, under nobody.
 */
static void
test_unblocking_what_nobody_has_is_refused(void)
{
	Fixture fixture = { 0 };
	g_autofree gchar *id = NULL;
	g_autoptr(JsonNode) reply = NULL;

	fixture_setup(&fixture);
	id = started(&fixture, "chief", "helper");
	waits_on(&fixture, id, "operator");
	g_assert_true(clawt_task_transfer_owner(clawt_task_manager_get(
		fixture.daemon->tasks, id), "ghost"));

	reply = frame(&fixture, "task.unblock",
	              clawt_ipc_payload_new("task", id, NULL));
	g_assert_nonnull(strstr(frame_error(reply), "not in the fleet"));
	assert_state(&fixture, id, CLAWT_TASK_BLOCKED);

	fixture_teardown(&fixture);
}

int
main(int argc, char *argv[])
{
	clawt_test_init(&argc, &argv);

	g_test_add_func("/agent-gone/blocked", test_what_it_had_blocked_fails);
	g_test_add_func("/agent-gone/in-review",
	                test_its_result_can_still_be_accepted);
	g_test_add_func("/agent-gone/reviewer",
	                test_what_it_was_to_review_is_the_operators);
	g_test_add_data_func("/agent-gone/reload", GINT_TO_POINTER(FALSE),
	                     test_missing_for_a_moment);
	g_test_add_data_func("/agent-gone/restart", GINT_TO_POINTER(TRUE),
	                     test_missing_for_a_moment);
	g_test_add_func("/agent-gone/too-long", test_missing_for_too_long);
	g_test_add_func("/agent-gone/for-ever", test_missing_for_ever);
	g_test_add_data_func("/agent-gone/ended/stalled",
	                     GINT_TO_POINTER(ENDED_STALLED),
	                     test_ended_while_missing);
	g_test_add_data_func("/agent-gone/ended/failed", GINT_TO_POINTER(0),
	                     test_ended_while_missing);
	g_test_add_data_func("/agent-gone/ended/old-mark",
	                     GINT_TO_POINTER(ENDED_OLD_MARK),
	                     test_ended_while_missing);
	g_test_add_data_func("/agent-gone/ended/stalled-restart",
	                     GINT_TO_POINTER(ENDED_STALLED | ENDED_RESTART),
	                     test_ended_while_missing);
	g_test_add_data_func("/agent-gone/ended/old-mark-restart",
	                     GINT_TO_POINTER(ENDED_RESTART | ENDED_OLD_MARK),
	                     test_ended_while_missing);
	g_test_add_func("/agent-gone/mark-is-not-a-return",
	                test_a_mark_is_not_a_return);
	g_test_add_func("/agent-gone/clock-back",
	                test_missing_as_the_clock_goes_back);
	g_test_add_func("/agent-gone/rename", test_a_rename_is_not_a_removal);
	g_test_add_func("/agent-gone/unblock",
	                test_unblocking_what_nobody_has_is_refused);

	return g_test_run();
}
