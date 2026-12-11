/*
 * test-roster.c - The roster's waiting mark, in the library (#198 #306)
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * What every sidebar reads through: the rule (a turn, then waiting, then
 * idle), the reason and tooltip words, a team header's counts, and the
 * one ticker per client that animates the dots and is gone when no row
 * shows a mark.
 */

#include "clawtilla.h"

#include <string.h>

/* An agent.list object from JSON text. */
static JsonNode *
agent_node(const gchar *json)
{
	g_autoptr(GError) error = NULL;
	JsonNode *node = json_from_string(json, &error);

	g_assert_no_error(error);
	g_assert_nonnull(node);
	return node;
}

/* The rule, every combination: a turn, then waiting, then idle. */
static void
test_the_rule(void)
{
	guint combo;

	for (combo = 0; combo < 8; combo++) {
		gboolean turn = (combo & 1) != 0;
		guint waits = (combo & 2) != 0 ? 2 : 0;
		guint tasks = (combo & 4) != 0 ? 1 : 0;
		ClawtAgentActivity got = clawt_roster_activity(turn, waits, tasks);

		if (turn)
			g_assert_cmpint(got, ==, CLAWT_AGENT_ACTIVITY_WORKING);
		else if (waits > 0 || tasks > 0)
			g_assert_cmpint(got, ==, CLAWT_AGENT_ACTIVITY_WAITING);
		else
			g_assert_cmpint(got, ==, CLAWT_AGENT_ACTIVITY_IDLE);

		/* #71's reading is this with no tasks */
		g_assert_cmpint(clawt_roster_activity(turn, waits, 0), ==,
		                clawt_board_agent_activity(turn, waits));
	}
}

/* The reason: the wait's words beat the task, and neither is NULL. */
static void
test_the_reason(void)
{
	g_autofree gchar *wait = clawt_roster_waiting_reason(1, "gate int6",
	                                                     "task-01");
	g_autofree gchar *blank = clawt_roster_waiting_reason(1, "", NULL);
	g_autofree gchar *task = clawt_roster_waiting_reason(0, "gate int6",
	                                                     "task-01");
	g_autofree gchar *none = clawt_roster_waiting_reason(0, NULL, NULL);

	g_assert_cmpstr(wait, ==, "wait: gate int6");
	g_assert_cmpstr(blank, ==, "wait: something in the background");
	g_assert_cmpstr(task, ==, "task: task-01");
	g_assert_null(none);
}

/* Reading an agent object back, and its tooltip. */
static void
test_an_agent_object(void)
{
	g_autoptr(JsonNode) working = agent_node(
		"{\"id\":\"a\",\"busy\":true,\"activity\":\"working\","
		"\"waiting\":false}");
	g_autoptr(JsonNode) both = agent_node(
		"{\"id\":\"a\",\"busy\":true,\"waiting\":true}");
	g_autoptr(JsonNode) waiting = agent_node(
		"{\"id\":\"a\",\"busy\":false,\"activity\":\"waiting\","
		"\"waiting\":true,\"waiting_reason\":\"wait: gate int6\","
		"\"waiting_since\":1000}");
	g_autoptr(JsonNode) task = agent_node(
		"{\"id\":\"a\",\"waiting\":true,\"waiting_reason\":\"task: t1\"}");
	g_autoptr(JsonNode) old = agent_node(
		"{\"id\":\"a\",\"activity\":\"waiting\",\"waits_pending\":1,"
		"\"wait_label\":\"deploy\"}");
	/* before #198: a nickname with no wait behind it was idle */
	g_autoptr(JsonNode) old_zero = agent_node(
		"{\"id\":\"a\",\"activity\":\"waiting\",\"waits_pending\":0}");
	g_autoptr(JsonNode) idle = agent_node(
		"{\"id\":\"a\",\"busy\":false,\"activity\":\"idle\","
		"\"waiting\":false}");
	g_autofree gchar *tip = NULL;

	g_assert_cmpint(clawt_roster_agent_activity(json_node_get_object(working)),
	                ==, CLAWT_AGENT_ACTIVITY_WORKING);
	/* a turn wins even over an object that says both */
	g_assert_cmpint(clawt_roster_agent_activity(json_node_get_object(both)),
	                ==, CLAWT_AGENT_ACTIVITY_WORKING);
	g_assert_cmpint(clawt_roster_agent_activity(json_node_get_object(waiting)),
	                ==, CLAWT_AGENT_ACTIVITY_WAITING);
	g_assert_cmpint(clawt_roster_agent_activity(json_node_get_object(idle)),
	                ==, CLAWT_AGENT_ACTIVITY_IDLE);
	g_assert_cmpint(clawt_roster_agent_activity(NULL), ==,
	                CLAWT_AGENT_ACTIVITY_IDLE);
	g_assert_cmpint(clawt_roster_agent_activity(json_node_get_object(old)),
	                ==, CLAWT_AGENT_ACTIVITY_WAITING);
	g_assert_cmpint(clawt_roster_agent_activity(json_node_get_object(old_zero)),
	                ==, CLAWT_AGENT_ACTIVITY_IDLE);

	tip = clawt_roster_agent_tip(json_node_get_object(working), 2000);
	g_assert_cmpstr(tip, ==, "taking a turn");
	g_clear_pointer(&tip, g_free);

	/* 1000 s is 16m */
	tip = clawt_roster_agent_tip(json_node_get_object(waiting), 2000);
	g_assert_true(g_str_has_prefix(tip, "waiting "));
	g_assert_true(g_str_has_suffix(tip, ": wait: gate int6"));
	g_assert_nonnull(strstr(tip, "16m"));
	g_clear_pointer(&tip, g_free);

	/* no age known: no age said */
	tip = clawt_roster_agent_tip(json_node_get_object(task), 2000);
	g_assert_cmpstr(tip, ==, "waiting: task: t1");
	g_clear_pointer(&tip, g_free);

	/* a daemon from before waiting_reason: the wait's label */
	tip = clawt_roster_agent_tip(json_node_get_object(old), 2000);
	g_assert_cmpstr(tip, ==, "waiting: wait: deploy");
	g_clear_pointer(&tip, g_free);

	g_assert_null(clawt_roster_agent_tip(json_node_get_object(idle), 2000));
}

/* The five frames, in order, and round again. */
static void
test_the_frames(void)
{
	static const gchar *const want[] = { "", ".", "..", "...", "...." };
	guint i;

	g_assert_cmpint(CLAWT_ROSTER_DOTS_FRAMES, ==, 5);

	for (i = 0; i < 2 * CLAWT_ROSTER_DOTS_FRAMES; i++) {
		g_assert_cmpstr(clawt_roster_dots_frame(i), ==,
		                want[i % CLAWT_ROSTER_DOTS_FRAMES]);
		g_assert_cmpuint(strlen(clawt_roster_dots_frame(i)), <=,
		                 CLAWT_ROSTER_DOTS_WIDTH);
	}
}

/* A team header's counts and words. */
static void
test_the_team_header(void)
{
	g_autoptr(JsonNode) list = agent_node(
		"[{\"id\":\"a\",\"team\":\"forge\",\"busy\":true},"
		" {\"id\":\"b\",\"team\":\"forge\",\"waiting\":true},"
		" {\"id\":\"c\",\"team\":\"forge\",\"waiting\":true},"
		" {\"id\":\"d\",\"team\":\"forge\"},"
		" {\"id\":\"e\",\"team\":\"other\",\"busy\":true},"
		" {\"id\":\"f\",\"activity\":\"waiting\"},"
		" {\"id\":\"g\",\"team\":\"\",\"busy\":true}]");
	JsonArray *agents = json_node_get_array(list);
	guint working;
	guint waiting;
	g_autofree gchar *both = NULL;
	g_autofree gchar *work = NULL;
	g_autofree gchar *wait = NULL;

	clawt_roster_team_tally(agents, "forge", &working, &waiting);
	g_assert_cmpuint(working, ==, 1);
	g_assert_cmpuint(waiting, ==, 2);

	clawt_roster_team_tally(agents, "other", &working, &waiting);
	g_assert_cmpuint(working, ==, 1);
	g_assert_cmpuint(waiting, ==, 0);

	/* absent and empty are the same: no team */
	clawt_roster_team_tally(agents, NULL, &working, &waiting);
	g_assert_cmpuint(working, ==, 1);
	g_assert_cmpuint(waiting, ==, 1);

	clawt_roster_team_tally(agents, "nobody", &working, &waiting);
	g_assert_cmpuint(working + waiting, ==, 0);

	/* the ticker is wanted while anybody waits, and only then */
	g_assert_true(clawt_roster_any_waiting(agents));
	{
		g_autoptr(JsonNode) busy_only = agent_node(
			"[{\"id\":\"a\",\"busy\":true,\"waiting\":true},"
			" {\"id\":\"b\",\"activity\":\"idle\"}]");

		g_assert_false(clawt_roster_any_waiting(json_node_get_array(busy_only)));
		g_assert_false(clawt_roster_any_waiting(NULL));
	}

	both = clawt_roster_team_text(2, 3);
	work = clawt_roster_team_text(2, 0);
	wait = clawt_roster_team_text(0, 3);
	g_assert_cmpstr(both, ==, "2 working, 3 waiting");
	g_assert_cmpstr(work, ==, "2 working");
	g_assert_cmpstr(wait, ==, "3 waiting");
	g_assert_null(clawt_roster_team_text(0, 0));
}

/* Counts the ticks and the frame each one carried. */
typedef struct {
	guint  ticks;
	guint  frames[16];
} TickLog;

static void
on_tick(ClawtRosterTicker *ticker, guint frame, gpointer user_data)
{
	TickLog *log = user_data;

	if (log->ticks < G_N_ELEMENTS(log->frames))
		log->frames[log->ticks] = frame;
	log->ticks++;
	g_assert_cmpuint(clawt_roster_ticker_get_frame(ticker), ==, frame);
}

/*
 * The ticker: off until a row wants it, five frames on its timeout, back
 * to the start, and removed -- no source left on the context -- once no
 * row is busy or waiting.
 */
static void
test_the_ticker(void)
{
	g_autoptr(GMainContext) context = g_main_context_new();
	g_autoptr(ClawtRosterTicker) ticker = NULL;
	TickLog log = { 0 };
	gint64 deadline;
	guint i;


	ticker = clawt_roster_ticker_new(context, 5);
	g_signal_connect(ticker, "tick", G_CALLBACK(on_tick), &log);

	g_assert_false(clawt_roster_ticker_is_running(ticker));
	g_assert_cmpstr(clawt_roster_ticker_get_text(ticker), ==, "");

	/* not wanted: nothing on the context, so nothing ever ticks */
	clawt_roster_ticker_set_wanted(ticker, FALSE);
	g_assert_false(g_main_context_pending(context));

	clawt_roster_ticker_set_wanted(ticker, TRUE);
	g_assert_true(clawt_roster_ticker_is_running(ticker));
	/* on the context it was given, not the default one */
	g_assert_nonnull(g_main_context_find_source_by_funcs_user_data(
		context, &g_timeout_funcs, ticker));
	g_assert_null(g_main_context_find_source_by_funcs_user_data(
		g_main_context_default(), &g_timeout_funcs, ticker));
	/* wanted twice is still one timeout */
	clawt_roster_ticker_set_wanted(ticker, TRUE);

	deadline = g_get_monotonic_time() + 5 * G_USEC_PER_SEC;
	while (log.ticks < 6 && g_get_monotonic_time() < deadline)
		g_main_context_iteration(context, TRUE);
	g_assert_cmpuint(log.ticks, >=, 6);

	/* 1, 2, 3, 4, 0, 1: through all five frames and round */
	for (i = 0; i < 6; i++)
		g_assert_cmpuint(log.frames[i], ==, (i + 1) % CLAWT_ROSTER_DOTS_FRAMES);
	g_assert_cmpstr(clawt_roster_dots_frame(log.frames[3]), ==, "....");
	g_assert_cmpstr(clawt_roster_dots_frame(log.frames[4]), ==, "");

	/* no row wants it: removed, and the context goes quiet */
	clawt_roster_ticker_set_wanted(ticker, FALSE);
	g_assert_false(clawt_roster_ticker_is_running(ticker));
	while (g_main_context_iteration(context, FALSE))
		;
	log.ticks = 0;
	g_usleep(30 * 1000);
	while (g_main_context_iteration(context, FALSE))
		;
	g_assert_cmpuint(log.ticks, ==, 0);
	g_assert_null(g_main_context_find_source_by_funcs_user_data(
		context, &g_timeout_funcs, ticker));

	/* wanted again: from the first frame */
	clawt_roster_ticker_set_wanted(ticker, TRUE);
	g_assert_cmpuint(clawt_roster_ticker_get_frame(ticker), ==, 0);

	/* disposed while running: the source goes with it */
	g_clear_object(&ticker);
	while (g_main_context_iteration(context, FALSE))
		;

}

int
main(int argc, char **argv)
{
	g_test_init(&argc, &argv, NULL);

	g_test_add_func("/roster/rule", test_the_rule);
	g_test_add_func("/roster/reason", test_the_reason);
	g_test_add_func("/roster/agent-object", test_an_agent_object);
	g_test_add_func("/roster/frames", test_the_frames);
	g_test_add_func("/roster/team-header", test_the_team_header);
	g_test_add_func("/roster/ticker", test_the_ticker);

	return g_test_run();
}
