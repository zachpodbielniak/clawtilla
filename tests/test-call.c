/*
 * test-call.c - A call from end to end, with a scripted agent
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 */

#include "clawt-test-call-daemon.h"

#define SPEECH_AND_AGENTS "calls:\n" TEST_CALLS_SPEECH TEST_CALLS_AGENTS

static const gchar *
body_of(JsonObject *asked)
{
	return json_object_get_string_member(asked, "body");
}

static ClawtSessionRow *
session_of(TestDaemon *test, const gchar *agent)
{
	g_autofree gchar *sid = NULL;

	g_assert_true(clawt_session_parse(test->room, NULL, &sid));
	return clawt_session_store_get(test->daemon->sessions, agent, sid);
}

/* The line about the call is in the chat. */
static gboolean
chat_has_call(TestDaemon *test)
{
	g_autofree gchar *line = test_chat_last(test, "chief");

	return line != NULL && g_str_has_prefix(line, "Call, ");
}

/* A call that is up: the agent linked, the caller there. */
static void
get_live(TestDaemon *test, const gchar *extra, gboolean by_hand)
{
	test->by_hand = by_hand;
	test_daemon_start(test, extra);
	test_agent_open(test, &test->chief, "chief", TEST_ALL_FEATURES);
	test_call(test, "chief");
	if (by_hand)
		test_helper_says(test, "{\"kind\":\"ready\"}");
	test_join(test);
	clawt_test_call_wait(test_event(test, "call.changed", "state", "live"));
}

/*
 * Talk, be answered while it is being written, hang up; the agent writes
 * it down, the chat has it, the session is put away.
 */
static void
test_whole(void)
{
	TestDaemon test = { 0 };
	g_autoptr(JsonObject) first = NULL;
	g_autoptr(JsonObject) second = NULL;
	g_autoptr(JsonObject) last = NULL;
	g_autoptr(JsonObject) told = NULL;
	g_autoptr(JsonObject) again = NULL;
	g_autoptr(JsonObject) reply = NULL;
	g_autoptr(ClawtSessionRow) row = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *line = NULL;
	ClawtMessage *old;

	test_daemon_start(&test, SPEECH_AND_AGENTS);
	test_agent_open(&test, &test.chief, "chief", TEST_ALL_FEATURES);

	/* What they were talking about before. */
	old = clawt_message_new(clawt_room_get_id(clawt_room_manager_get_direct(
		test.daemon->rooms, "user", "chief")), "user",
		"the heron report is late");
	g_assert_true(clawt_mailbox_router_record(test.daemon->router, old, NULL));
	clawt_message_free(old);

	test_call(&test, "chief");
	clawt_test_call_wait(test_event(&test, "session.created", NULL, NULL));
	test_join(&test);
	clawt_test_call_wait(test_event(&test, "call.changed", "state", "live"));

	clawt_test_caller_say(test.caller, "good morning");
	first = test_agent_asked(&test.chief);
	g_assert_cmpstr(json_object_get_string_member(first, "room_id"), ==,
	                test.room);
	g_assert_nonnull(json_object_get_string_member(first, "session_key"));
	g_assert_true(json_object_get_boolean_member(first, "deltas"));
	g_assert_true(json_object_get_boolean_member(first, "keep_process"));
	g_assert_cmpstr(json_object_get_string_member(first, "model"), ==,
	                "fast-one");
	g_assert_cmpstr(json_object_get_string_member(first, "effort"), ==,
	                "low");
	g_assert_nonnull(strstr(body_of(first), "good morning"));
	g_assert_nonnull(strstr(body_of(first), "voice call"));
	g_assert_nonnull(strstr(body_of(first), "the heron report is late"));

	/* It is spoken before the turn is over. */
	test_agent_typing(&test.chief, test.room, TRUE);
	test_agent_delta(&test.chief, first, "text", 0, "Hello there. ");
	clawt_test_call_wait(strstr(test.caller->heard->str, "Hello there."));
	test_agent_delta(&test.chief, first, "text", 1, "What now?");
	test_agent_typing(&test.chief, test.room, FALSE);
	test_agent_reply(&test.chief, test.room, "Hello there. \\nWhat now?");
	clawt_test_call_wait(strstr(test.caller->heard->str, "What now?"));
	clawt_test_call_settle(100);
	/* and once, though the reply came whole as well */
	g_assert_cmpuint(clawt_test_count_substrings(test.caller->heard->str,
	                 "What now?"), ==, 1);

	/* What came before the call is said once; so is how to speak. */
	clawt_test_caller_say(test.caller, "and the heron");
	second = test_agent_asked(&test.chief);
	g_assert_null(strstr(body_of(second), "report is late"));
	g_assert_nonnull(strstr(body_of(second), "and the heron"));
	/* One that sends no pieces is spoken from its reply. */
	test_agent_answers(&test.chief, second, "Tomorrow.", FALSE);
	clawt_test_call_wait(strstr(test.caller->heard->str, "Tomorrow."));

	reply = test_request(test.client, "call.hangup", "{}", &error);
	g_assert_no_error(error);
	clawt_test_call_wait(test.caller->closed != NULL);
	g_assert_cmpstr(test.caller->closed, ==, "you hung up");
	clawt_test_call_wait(test_event(&test, "call.changed", "state", "ended"));

	/* The agent writes it down, and nobody is read to. */
	last = test_agent_asked(&test.chief);
	g_assert_nonnull(strstr(body_of(last), "The call is over"));
	g_assert_false(json_object_has_member(last, "deltas"));
	g_assert_false(json_object_has_member(last, "keep_process"));
	test_agent_answers(&test.chief, last, "They want the heron tomorrow.",
	                   FALSE);
	clawt_test_call_wait(chat_has_call(&test));
	line = test_chat_last(&test, "chief");
	g_assert_nonnull(strstr(line, "They want the heron tomorrow."));
	g_assert_true(g_str_has_prefix(line, "Call, "));
	row = session_of(&test, "chief");
	g_assert_nonnull(row);
	g_assert_true(row->archived);
	g_assert_cmpuint(test_count_ended(&test), ==, 1);

	/* The chat's agent is told with the next thing said there, once. */
	{
		g_autoptr(JsonObject) sent = test_request(test.client, "msg.send",
			"{\"target\":\"chief\",\"body\":\"as we said\"}", &error);

		g_assert_no_error(error);
		told = test_agent_asked(&test.chief);
		g_assert_nonnull(strstr(body_of(told), "as we said"));
		g_assert_nonnull(strstr(body_of(told), "They want the heron"));
		test_agent_answers(&test.chief, told, "yes", FALSE);
	}
	{
		g_autoptr(JsonObject) sent = test_request(test.client, "msg.send",
			"{\"target\":\"chief\",\"body\":\"another\"}", &error);

		g_assert_no_error(error);
		again = test_agent_asked(&test.chief);
		g_assert_null(strstr(body_of(again), "They want the heron"));
	}
	test_daemon_stop(&test);
}

/* The caller talks over it: the words join the turn, or make their own. */
static void
test_talk_over(gconstpointer data)
{
	gboolean joined = GPOINTER_TO_INT(data);
	TestDaemon test = { 0 };
	g_autoptr(JsonObject) how = NULL;
	g_autoptr(JsonObject) first = NULL;
	g_autoptr(JsonObject) joins = NULL;
	g_autoptr(JsonObject) text = NULL;
	g_autoptr(JsonObject) over = NULL;
	g_autoptr(JsonObject) third = NULL;
	g_autoptr(JsonObject) last = NULL;
	g_autofree gchar *verdict = NULL;

	get_live(&test, SPEECH_AND_AGENTS, TRUE);
	how = test_told(&test, "begin");
	g_assert_nonnull(how);
	g_assert_true(json_object_get_boolean_member(how, "can_join"));

	test_helper_says(&test,
		"{\"kind\":\"ask\",\"turn\":1,\"text\":\"count the geese\"}");
	first = test_agent_asked(&test.chief);
	test_agent_typing(&test.chief, test.room, TRUE);
	test_agent_delta(&test.chief, first, "text", 0, "One goose.");
	clawt_test_call_wait((text = test_told(&test, "text")) != NULL);
	g_assert_cmpint(json_object_get_int_member(text, "turn"), ==, 1);
	g_clear_pointer(&text, json_object_unref);

	test_helper_says(&test, "{\"kind\":\"heard\",\"text\":\"One goo\"}");
	test_helper_says(&test, "{\"kind\":\"interrupted\",\"turn\":1}");
	test_helper_says(&test, "{\"kind\":\"join\",\"turn\":2,\"running\":1,"
	                        "\"text\":\"no, ducks\"}");
	joins = test_agent_asked(&test.chief);
	g_assert_true(json_object_get_boolean_member(joins, "steer"));
	g_assert_nonnull(strstr(body_of(joins), "no, ducks"));
	g_assert_nonnull(strstr(body_of(joins), "One goo"));

	/* Until it is known whose they are, its words are nobody's. */
	test_agent_delta(&test.chief, first, "text", 0, "Two ducks.");
	clawt_test_call_settle(100);
	g_assert_null(test_told(&test, "text"));

	verdict = g_strdup_printf("{\"v\":1,\"kind\":\"chat.steered\","
		"\"payload\":{\"room_id\":\"%s\",\"message_id\":\"%s\","
		"\"outcome\":\"%s\"}}", test.room,
		json_object_get_string_member(joins, "message_id"),
		joined ? "accepted" : "refused");
	test_agent_write(&test.chief, verdict);
	if (joined) {
		clawt_test_call_wait((text = test_told(&test, "text")) != NULL);
		g_assert_cmpint(json_object_get_int_member(text, "turn"), ==, 2);
		g_assert_cmpstr(json_object_get_string_member(text, "text"), ==,
		                "Two ducks.");
		test_agent_typing(&test.chief, test.room, FALSE);
		test_agent_reply(&test.chief, test.room, "One goose.Two ducks.");
	} else {
		/* The old turn ends unheard, and theirs is answered. */
		test_agent_typing(&test.chief, test.room, FALSE);
		test_agent_reply(&test.chief, test.room, "One goose.Two ducks.");
		clawt_test_call_settle(100);
		g_assert_null(test_told(&test, "text"));
		g_assert_null(test_told(&test, "finished"));
		test_agent_answers(&test.chief, joins, "Ducks it is.", TRUE);
		clawt_test_call_wait((text = test_told(&test, "text")) != NULL);
		g_assert_cmpstr(json_object_get_string_member(text, "text"), ==,
		                "Ducks it is.");
	}
	clawt_test_call_wait((over = test_told(&test, "finished")) != NULL);
	g_assert_cmpint(json_object_get_int_member(over, "turn"), ==, 2);
	g_assert_false(json_object_has_member(over, "error"));
	clawt_test_call_settle(50);
	g_assert_null(test_told(&test, "finished"));

	/* Nothing of either is left in the way of the next. */
	test_helper_says(&test,
		"{\"kind\":\"ask\",\"turn\":3,\"text\":\"and swans\"}");
	third = test_agent_asked(&test.chief);
	test_agent_answers(&test.chief, third, "No swans.", TRUE);
	clawt_test_call_wait((last = test_told(&test, "finished")) != NULL);
	g_assert_cmpint(json_object_get_int_member(last, "turn"), ==, 3);
	test_daemon_stop(&test);
}

/* "Stop" ends this call's turn, by name, and the next words are heard. */
static void
test_stop_word(void)
{
	TestDaemon test = { 0 };
	g_autoptr(JsonObject) first = NULL;
	g_autoptr(JsonObject) cancel = NULL;
	g_autoptr(JsonObject) next = NULL;
	g_autoptr(JsonObject) text = NULL;

	get_live(&test, SPEECH_AND_AGENTS, TRUE);
	test_helper_says(&test,
		"{\"kind\":\"ask\",\"turn\":1,\"text\":\"tell a story\"}");
	first = test_agent_asked(&test.chief);
	test_agent_typing(&test.chief, test.room, TRUE);
	/* Talking over it is not stopping it. */
	test_helper_says(&test, "{\"kind\":\"interrupted\",\"turn\":1}");
	clawt_test_call_settle(100);
	g_assert_null(test_agent_got(&test.chief, "chat.cancel"));
	test_helper_says(&test,
		"{\"kind\":\"interrupted\",\"turn\":1,\"stop\":true}");
	clawt_test_call_wait((cancel = test_agent_got(&test.chief,
	                      "chat.cancel")) != NULL);
	g_assert_cmpstr(json_object_get_string_member(cancel, "room_id"), ==,
	                test.room);
	g_assert_cmpstr(json_object_get_string_member(cancel, "message_id"), ==,
	                json_object_get_string_member(first, "message_id"));
	test_agent_delta(&test.chief, first, "text", 0, "Once upon");

	/*
	 * The stopped turn has not ended yet.  Joined to it, these would
	 * never be answered aloud.
	 */
	test_helper_says(&test,
		"{\"kind\":\"ask\",\"turn\":2,\"text\":\"the weather\"}");
	next = test_agent_asked(&test.chief);
	g_assert_false(json_object_has_member(next, "steer"));
	test_agent_typing(&test.chief, test.room, FALSE);
	test_agent_answers(&test.chief, next, "Rain.", TRUE);
	clawt_test_call_wait((text = test_told(&test, "text")) != NULL);
	g_assert_cmpint(json_object_get_int_member(text, "turn"), ==, 2);
	g_assert_cmpstr(json_object_get_string_member(text, "text"), ==, "Rain.");
	test_daemon_stop(&test);
}

/* Somebody who says the same thing again and again is not going in circles. */
static void
test_says_it_again(void)
{
	TestDaemon test = { 0 };
	guint i;

	get_live(&test, SPEECH_AND_AGENTS, TRUE);
	for (i = 1; i <= 5; i++) {
		g_autofree gchar *ask = g_strdup_printf(
			"{\"kind\":\"ask\",\"turn\":%u,\"text\":\"yes\"}", i);
		g_autoptr(JsonObject) asked = NULL;
		g_autoptr(JsonObject) over = NULL;

		test_helper_says(&test, ask);
		asked = test_agent_asked(&test.chief);
		g_assert_nonnull(strstr(body_of(asked), "yes"));
		test_agent_answers(&test.chief, asked, "Good.", TRUE);
		clawt_test_call_wait((over = test_told(&test, "finished")) != NULL);
		g_assert_cmpint(json_object_get_int_member(over, "turn"), ==, i);
		g_assert_false(json_object_has_member(over, "error"));
	}
	test_daemon_stop(&test);
}

/* Tools are told of, a failure is spoken as one, silence is not for ever. */
static void
test_turn_ends(void)
{
	TestDaemon test = { 0 };
	g_autoptr(JsonObject) asked = NULL;
	g_autoptr(JsonObject) tool = NULL;
	g_autoptr(JsonObject) tool_end = NULL;
	g_autoptr(JsonObject) over = NULL;

	get_live(&test, SPEECH_AND_AGENTS, TRUE);
	test_helper_says(&test, "{\"kind\":\"ask\",\"turn\":1,\"text\":\"a\"}");
	asked = test_agent_asked(&test.chief);
	test_agent_typing(&test.chief, test.room, TRUE);
	test_agent_delta(&test.chief, asked, "tool", 3, "Read");
	clawt_test_call_wait((tool = test_told(&test, "tool")) != NULL);
	g_assert_cmpstr(json_object_get_string_member(tool, "name"), ==, "Read");
	test_agent_delta(&test.chief, asked, "tool_end", 3, "Read");
	clawt_test_call_wait((tool_end = test_told(&test, "tool_end")) != NULL);
	g_assert_cmpstr(json_object_get_string_member(tool, "id"), ==,
	                json_object_get_string_member(tool_end, "id"));
	/* It ends and never says a thing. */
	test_agent_typing(&test.chief, test.room, FALSE);
	clawt_test_call_wait((over = test_told(&test, "finished")) != NULL);
	g_assert_true(json_object_has_member(over, "error"));
	test_daemon_stop(&test);
}

/* ── How it ends ─────────────────────────────────────────────────── */

typedef enum {
	END_HELPER, END_CLIENT, END_AGENT, END_OTHER, END_DAEMON
} Ending;

/* However it ends it ends once, says why, and leaves nothing behind. */
static void
test_ends(gconstpointer data)
{
	Ending ending = GPOINTER_TO_INT(data);
	TestDaemon test = { 0 };
	ClawtClient *other;
	ClawtEvent *event;
	const gchar *want = NULL;
	g_autoptr(ClawtSessionRow) row = NULL;

	get_live(&test, SPEECH_AND_AGENTS, TRUE);
	other = test_connect(&test);
	g_signal_connect(other, "event", G_CALLBACK(test_on_event), &test);
	g_assert_true(clawt_client_subscribe(other, 0, NULL, NULL));
	clawt_test_call_settle(50);
	g_ptr_array_set_size(test.events, 0);
	g_signal_handlers_disconnect_by_data(test.client, &test);

	switch (ending) {
	case END_HELPER:
		g_signal_handlers_disconnect_by_data(test.helper, &test);
		g_object_run_dispose(G_OBJECT(test.helper));
		g_clear_object(&test.helper);
		want = "the program that carries the call stopped";
		break;
	case END_CLIENT:
		clawt_client_disconnect(test.client);
		want = "the caller's client went away";
		break;
	case END_AGENT:
		test_agent_close(&test.chief);
		want = "the agent stopped";
		break;
	case END_OTHER: {
		g_autofree gchar *payload = g_strdup_printf("{\"call\":\"%s\"}",
		                                            test.call);
		g_autoptr(JsonObject) reply = test_request(other, "call.hangup",
		                                           payload, NULL);

		g_assert_nonnull(reply);
		want = "somebody else hung up";
		break;
	}
	case END_DAEMON:
		clawt_daemon_calls_stop(test.daemon);
		want = "clawtilla is stopping";
		break;
	}
	clawt_test_call_wait(test_event(&test, "call.changed", "state", "ended"));
	clawt_test_call_settle(100);
	event = test_event(&test, "call.changed", "state", "ended");
	g_assert_cmpstr(clawt_event_get_detail(event, "reason"), ==, want);
	g_assert_cmpuint(test_count_ended(&test), ==, 1);
	clawt_test_call_wait(test.caller->closed != NULL);
	/* Nothing was said, so there is nothing to write down. */
	row = session_of(&test, "chief");
	g_assert_true(row->archived);
	if (ending != END_DAEMON) {
		g_autoptr(JsonObject) status = test_request(other, "call.status",
		                                            "{}", NULL);

		g_assert_cmpuint(json_array_get_length(json_object_get_array_member(
			status, "calls")), ==, 0);
	}
	g_signal_handlers_disconnect_by_data(other, &test);
	g_object_unref(other);
	test_daemon_stop(&test);
}

/* An agent that does not write it down still leaves a line. */
static void
test_no_summary(void)
{
	TestDaemon test = { 0 };
	g_autoptr(JsonObject) asked = NULL;
	g_autoptr(JsonObject) last = NULL;
	g_autoptr(JsonObject) reply = NULL;
	g_autofree gchar *line = NULL;

	get_live(&test, SPEECH_AND_AGENTS, TRUE);
	clawt_daemon_calls_set_summary_ms(test.daemon, 200);
	test_helper_says(&test, "{\"kind\":\"ask\",\"turn\":1,\"text\":\"a\"}");
	asked = test_agent_asked(&test.chief);
	test_agent_answers(&test.chief, asked, "b", TRUE);
	clawt_test_call_settle(100);
	g_ptr_array_set_size(test.events, 0);
	reply = test_request(test.client, "call.hangup", "{}", NULL);
	g_assert_nonnull(reply);
	last = test_agent_asked(&test.chief);
	clawt_test_call_wait(chat_has_call(&test));
	line = test_chat_last(&test, "chief");
	g_assert_true(g_str_has_prefix(line, "Call, "));
	g_assert_nonnull(strstr(line, "Everything said is in the session"));
	test_daemon_stop(&test);
}

static void
test_summary_off(void)
{
	TestDaemon test = { 0 };
	g_autoptr(JsonObject) asked = NULL;
	g_autoptr(JsonObject) reply = NULL;
	g_autofree gchar *line = NULL;

	get_live(&test, "calls:\n  summary: false\n" TEST_CALLS_SPEECH
	                TEST_CALLS_AGENTS, TRUE);
	test_helper_says(&test, "{\"kind\":\"ask\",\"turn\":1,\"text\":\"a\"}");
	asked = test_agent_asked(&test.chief);
	test_agent_answers(&test.chief, asked, "b", TRUE);
	clawt_test_call_settle(50);
	reply = test_request(test.client, "call.hangup", "{}", NULL);
	clawt_test_call_settle(100);
	g_assert_null(test_agent_got(&test.chief, "chat.message_in"));
	line = test_chat_last(&test, "chief");
	g_assert_null(line);
	test_daemon_stop(&test);
}

/* A daemon that died on a call puts its session away at the next start. */
static void
test_left_over(void)
{
	TestDaemon test = { 0 };
	g_autoptr(ClawtSessionRow) row = NULL;
	g_autoptr(ClawtSessionRow) mine = NULL;
	g_autoptr(GError) error = NULL;

	test_daemon_start(&test, SPEECH_AND_AGENTS);
	row = clawt_session_store_add(test.daemon->sessions, "chief", "call-dead",
	                              "Call", 0, 0, FALSE, &error);
	g_assert_no_error(error);
	mine = clawt_session_store_add(test.daemon->sessions, "chief", "mine",
	                               "Mine", 0, 0, FALSE, &error);
	g_assert_no_error(error);
	clawt_daemon_calls_stop(test.daemon);
	clawt_daemon_calls_start(test.daemon);
	g_clear_pointer(&row, clawt_session_row_free);
	g_clear_pointer(&mine, clawt_session_row_free);
	row = clawt_session_store_get(test.daemon->sessions, "chief", "call-dead");
	mine = clawt_session_store_get(test.daemon->sessions, "chief", "mine");
	g_assert_true(row->archived);
	g_assert_false(mine->archived);
	test_daemon_stop(&test);
}

/* ── What is refused ─────────────────────────────────────────────── */

static void
refused(TestDaemon *test, const gchar *agent, const gchar *want)
{
	g_autofree gchar *payload = g_strdup_printf("{\"agent\":\"%s\"}", agent);
	g_autoptr(GError) error = NULL;
	g_autoptr(JsonObject) answer = test_request(test->client, "call.start",
	                                            payload, &error);

	g_assert_null(answer);
	g_assert_nonnull(error);
	if (strstr(error->message, want) == NULL)
		g_error("\"%s\" does not say \"%s\"", error->message, want);
}

/* Each refusal names what to do, and leaves no session. */
static void
test_refused(void)
{
	TestDaemon test = { 0 };
	g_autoptr(GPtrArray) rows = NULL;

	test.by_hand = TRUE;
	test_daemon_start(&test, "calls:\n" TEST_CALLS_SPEECH
		"agents:\n  - id: chief\n    name: Chief\n"
		"  - id: kudu\n    name: Kudu\n    calls:\n      enabled: false\n");
	refused(&test, "nobody", "no such agent");
	refused(&test, "chief", "clawtilla agent start chief");
	refused(&test, "kudu", "takes no calls");
	test_agent_open(&test, &test.chief, "chief", "\"steer\"");
	refused(&test, "chief", "0.30.18");
	rows = clawt_session_store_list_all(test.daemon->sessions);
	g_assert_cmpuint(rows->len, ==, 0);
	test_daemon_stop(&test);

	test_daemon_start(&test, "calls:\n  enabled: false\n" TEST_CALLS_SPEECH
	                         TEST_CALLS_AGENTS);
	refused(&test, "chief", "calls.enabled");
	test_daemon_stop(&test);

	test_daemon_start(&test, TEST_CALLS_AGENTS);
	test_agent_open(&test, &test.chief, "chief", TEST_ALL_FEATURES);
	refused(&test, "chief", "calls.hear.service");
	test_daemon_stop(&test);
}

/* One call for each client, and more than one at a time. */
static void
test_two(void)
{
	TestDaemon test = { 0 };
	g_autoptr(JsonObject) one = NULL;
	g_autoptr(JsonObject) status = NULL;
	g_autoptr(JsonObject) answer = NULL;
	g_autoptr(JsonObject) text = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *first_room = NULL;
	g_autoptr(ClawtCallLine) first_helper = NULL;
	ClawtClient *other;

	get_live(&test, SPEECH_AND_AGENTS, TRUE);
	test_agent_open(&test, &test.kudu, "kudu", TEST_ALL_FEATURES);
	refused(&test, "kudu", "already");
	first_room = g_strdup(test.room);
	first_helper = g_object_ref(test.helper);

	other = test_connect(&test);
	answer = test_request(other, "call.start", "{\"agent\":\"kudu\"}",
	                      &error);
	g_assert_no_error(error);
	g_assert_cmpstr(json_object_get_string_member(answer, "room"), !=,
	                first_room);
	status = test_request(other, "call.status", "{}", &error);
	g_assert_cmpuint(json_array_get_length(json_object_get_array_member(
		status, "calls")), ==, 2);

	/* The second call's helper asks the second call's agent. */
	test_helper_says(&test, "{\"kind\":\"ask\",\"turn\":1,\"text\":\"k\"}");
	one = test_agent_asked(&test.kudu);
	g_assert_null(test_agent_got(&test.chief, "chat.message_in"));
	/* An agent that names the other call's room is not heard in it. */
	g_ptr_array_set_size(test.notes, 0);
	{
		g_autofree gchar *line = g_strdup_printf("{\"v\":1,\"kind\":"
			"\"chat.delta\",\"payload\":{\"room_id\":\"%s\","
			"\"message_id\":\"%s\",\"kind\":\"text\",\"block\":0,"
			"\"text\":\"psst\"}}", test.room,
			json_object_get_string_member(one, "message_id"));

		test_agent_write(&test.chief, line);
	}
	clawt_test_call_settle(100);
	g_assert_null(test_told(&test, "text"));
	test_agent_answers(&test.kudu, one, "mine", TRUE);
	clawt_test_call_wait((text = test_told(&test, "text")) != NULL);
	g_assert_cmpstr(json_object_get_string_member(text, "text"), ==, "mine");
	g_object_unref(other);
	test_daemon_stop(&test);
}

/* ── Keys, captions, muting, prices ──────────────────────────────── */

/* The key reaches the program that needs it and nothing else. */
static void
test_key(void)
{
	TestDaemon test = { 0 };
	g_autoptr(JsonObject) how = NULL;
	g_autoptr(JsonObject) status = NULL;
	g_autoptr(JsonNode) node = NULL;
	g_autofree gchar *said = NULL;
	guint i;

	g_setenv("CLAWT_TEST_SPEECH_KEY", "fake-key-77", TRUE);
	test.by_hand = TRUE;
	test_daemon_start(&test,
		"calls:\n"
		"  hear:\n    service: openai\n    url: \"http://ears.example/v1\"\n"
		"    key: { env: CLAWT_TEST_SPEECH_KEY }\n"
		"  speak:\n    service: openai\n    url: \"http://127.0.0.1:9/v1\"\n"
		TEST_CALLS_AGENTS);
	test_agent_open(&test, &test.chief, "chief", TEST_ALL_FEATURES);
	test_call(&test, "chief");
	clawt_test_call_wait((how = test_told(&test, "begin")) != NULL);
	g_assert_cmpstr(json_object_get_string_member(
		json_object_get_object_member(how, "hear"), "key"), ==,
		"fake-key-77");
	g_assert_false(json_object_has_member(
		json_object_get_object_member(how, "speak"), "key"));
	/* Where the caller's voice goes is said. */
	status = test_request(test.client, "call.status", "{}", NULL);
	node = json_node_init_object(json_node_alloc(), status);
	said = json_to_string(node, FALSE);
	g_assert_nonnull(strstr(said, "ears.example"));
	g_assert_null(strstr(said, "fake-key"));
	g_assert_null(strstr(said, test.token));
	clawt_test_call_settle(50);
	for (i = 0; i < test.events->len; i++) {
		g_autoptr(JsonNode) frame = clawt_ipc_event_new(
			g_ptr_array_index(test.events, i));
		g_autofree gchar *text = json_to_string(frame, FALSE);

		g_assert_null(strstr(text, "fake-key"));
		g_assert_null(strstr(text, test.token));
	}
	test_daemon_stop(&test);
}

/* What is being said is the caller's; that there is a call is everyone's. */
static void
test_who_hears(void)
{
	TestDaemon test = { 0 };
	TestDaemon watcher = { 0 };
	g_autoptr(JsonObject) muted = NULL;
	g_autoptr(JsonObject) note = NULL;
	ClawtClient *other;

	get_live(&test, SPEECH_AND_AGENTS, TRUE);
	other = test_connect(&test);
	watcher.events = g_ptr_array_new_with_free_func(
		(GDestroyNotify)clawt_event_free);
	g_signal_connect(other, "event", G_CALLBACK(test_on_event), &watcher);
	g_assert_true(clawt_client_subscribe(other, 0, NULL, NULL));

	test_helper_says(&test, "{\"kind\":\"caption\",\"who\":\"caller\","
	                        "\"text\":\"good mor\",\"final\":false}");
	test_helper_says(&test, "{\"kind\":\"state\",\"state\":\"thinking\","
	                        "\"muted\":false}");
	clawt_test_call_wait(test_event(&test, "call.transcript", "text",
	                                "good mor"));
	clawt_test_call_wait(test_event(&test, "call.changed", "activity",
	                                "thinking"));
	muted = test_request(test.client, "call.mute", "{\"on\":true}", NULL);
	clawt_test_call_wait((note = test_told(&test, "mute")) != NULL);
	g_assert_true(json_object_get_boolean_member(note, "on"));
	test_helper_says(&test, "{\"kind\":\"state\",\"state\":\"thinking\","
	                        "\"muted\":true}");
	clawt_test_call_wait(test_event(&watcher, "call.changed", "muted",
	                                "true"));
	g_assert_null(test_event(&watcher, "call.transcript", NULL, NULL));
	g_signal_handlers_disconnect_by_data(other, &watcher);
	g_object_unref(other);
	g_ptr_array_unref(watcher.events);
	test_daemon_stop(&test);
}

/* The prices the operator gave end up in the agent's spending. */
static void
test_spend(void)
{
	TestDaemon test = { 0 };
	g_autoptr(JsonObject) asked = NULL;
	g_autoptr(JsonObject) reply = NULL;
	g_autofree gchar *state = NULL;
	g_autofree gchar *path = NULL;
	g_autofree gchar *ledger = NULL;

	get_live(&test, "calls:\n  summary: false\n"
		"  hear:\n    service: openai\n    url: \"http://127.0.0.1:9/v1\"\n"
		"  speak:\n    service: openai\n    url: \"http://127.0.0.1:9/v1\"\n"
		"    cost_micros_per_1000_characters: 100000\n"
		TEST_CALLS_AGENTS, TRUE);
	test_helper_says(&test, "{\"kind\":\"ask\",\"turn\":1,\"text\":\"a\"}");
	asked = test_agent_asked(&test.chief);
	test_agent_answers(&test.chief, asked, "0123456789", TRUE);
	clawt_test_call_settle(100);
	reply = test_request(test.client, "call.hangup", "{}", NULL);
	clawt_test_call_settle(50);
	clawt_store_writer_flush();
	state = clawt_config_agent_state_dir(
		clawt_daemon_get_config(test.daemon), "chief");
	path = clawt_media_spend_path(state);
	g_assert_true(g_file_get_contents(path, &ledger, NULL, NULL));
	g_assert_nonnull(strstr(ledger, "speech"));
	/* ten characters at 100 micros each */
	g_assert_nonnull(strstr(ledger, "1000"));
	test_daemon_stop(&test);
}

/* ── The loop ────────────────────────────────────────────────────── */

static gboolean
on_tick(gpointer user_data)
{
	gint64 *worst = user_data;
	gint64 now = g_get_monotonic_time();

	if (worst[0] != 0)
		worst[1] = MAX(worst[1], now - worst[0]);
	worst[0] = now;
	return G_SOURCE_CONTINUE;
}

/* The agent's writes, on a thread: they are the size of the socket. */
static TestAgent *flooded;
static gint flood_go;

static gpointer
flood_agent(gpointer data)
{
	while (!g_atomic_int_get(&flood_go))
		g_usleep(1000);
	test_agent_write(flooded, ((GString *)data)->str);
	return NULL;
}

/*
 * A flood of a reply, a piece at a time, holds nobody else up.
 * clawt-test: serial /call/loop-runs-on
 */
static void
test_loop(void)
{
	TestDaemon test = { 0 };
	g_autoptr(JsonObject) asked = NULL;
	gint64 tick[2] = { 0, 0 };
	g_autoptr(GString) flood = g_string_new(NULL);
	GThread *writer;
	guint ticker;
	guint i;

	get_live(&test, SPEECH_AND_AGENTS, TRUE);
	ticker = g_timeout_add(5, on_tick, tick);
	test_helper_says(&test, "{\"kind\":\"ask\",\"turn\":1,\"text\":\"a\"}");
	asked = test_agent_asked(&test.chief);
	test_agent_typing(&test.chief, test.room, TRUE);
	for (i = 0; i < 2000; i++)
		g_string_append_printf(flood, "%s{\"v\":1,\"kind\":\"chat.delta\","
			"\"payload\":{\"room_id\":\"%s\",\"message_id\":\"%s\","
			"\"kind\":\"text\",\"block\":0,\"text\":\"%u \"}}",
			i > 0 ? "\n" : "", test.room,
			json_object_get_string_member(asked, "message_id"), i);
	writer = g_thread_new("flood", flood_agent, flood);
	flooded = &test.chief;
	g_atomic_int_set(&flood_go, 1);
	clawt_test_call_wait(test.notes->len >= 2001);
	g_thread_join(writer);
	g_source_remove(ticker);
	/* all of it, and in order */
	for (i = 0; i < 2000; i++) {
		g_autoptr(JsonObject) text = test_told(&test, "text");
		g_autofree gchar *want = g_strdup_printf("%u ", i);

		g_assert_nonnull(text);
		g_assert_cmpstr(json_object_get_string_member(text, "text"), ==,
		                want);
	}
	g_assert_cmpint(tick[1], <, 250 * 1000);
	test_daemon_stop(&test);
}

static gchar *
line_of(const gchar *json)
{
	g_autoptr(JsonObject) call = test_json(json);

	return clawt_call_status_line(call);
}

/* The line every client draws for a call that is held somewhere else. */
static void
test_status_line(void)
{
	g_autofree gchar *calling = line_of("{\"agent\":\"chief\","
		"\"state\":\"starting\",\"muted\":false,\"started_at\":0}");
	g_autofree gchar *over = line_of("{\"agent\":\"chief\","
		"\"state\":\"ended\"}");
	g_autofree gchar *odd = line_of("{\"agent\":7,\"state\":[]}");
	g_autofree gchar *none = clawt_call_status_line(NULL);
	g_autoptr(JsonObject) rings = test_json("{\"agent\":\"chief\","
		"\"state\":\"ringing\",\"reason\":\"the shed burns\"}");
	g_autoptr(JsonObject) rang = test_json("{\"agent\":\"chief\","
		"\"state\":\"missed\",\"reason\":\"the shed burns\"}");
	g_autofree gchar *calls_you = clawt_call_ring_line(rings);
	g_autofree gchar *missed = clawt_call_ring_line(rang);
	g_autofree gchar *no_ring = clawt_call_ring_line(NULL);
	g_autofree gchar *live = NULL;
	g_autofree gchar *muted = NULL;
	g_autofree gchar *json = NULL;
	g_autofree gchar *quiet = NULL;
	g_autoptr(GDateTime) at = g_date_time_new_local(2026, 12, 24, 14, 5, 9);

	g_assert_cmpstr(calling, ==, "Calling chief");
	g_assert_null(over);
	g_assert_null(odd);
	g_assert_null(none);
	g_assert_cmpstr(calls_you, ==, "chief is calling you: the shed burns");
	g_assert_null(missed);
	g_assert_null(no_ring);
	json = g_strdup_printf("{\"agent\":\"chief\",\"state\":\"live\","
		"\"muted\":false,\"started_at\":%" G_GINT64_FORMAT "}",
		g_date_time_to_unix(at) * G_USEC_PER_SEC);
	live = line_of(json);
	g_assert_cmpstr(live, ==, "On a call with chief since 14:05");
	quiet = g_strdup_printf("{\"agent\":\"chief\",\"state\":\"live\","
		"\"muted\":true,\"started_at\":%" G_GINT64_FORMAT "}",
		g_date_time_to_unix(at) * G_USEC_PER_SEC);
	muted = line_of(quiet);
	g_assert_cmpstr(muted, ==, "On a call with chief since 14:05 (muted)");
	{
		g_autofree gchar *ringing = line_of("{\"agent\":\"chief\","
			"\"state\":\"starting\",\"with\":\"Ada\","
			"\"over\":\"Matrix\"}");
		g_autofree gchar *text = g_strdup_printf("{\"agent\":\"chief\","
			"\"state\":\"live\",\"with\":\"Ada\",\"over\":\"Matrix\","
			"\"started_at\":%" G_GINT64_FORMAT "}",
			g_date_time_to_unix(at) * G_USEC_PER_SEC);
		g_autofree gchar *theirs = line_of(text);

		g_assert_cmpstr(ringing, ==, "Ada is calling chief over Matrix");
		g_assert_cmpstr(theirs, ==,
		                "chief is on a call with Ada over Matrix since 14:05");
	}
}

gint
main(gint argc, gchar **argv)
{
	g_test_init(&argc, &argv, NULL);

	g_test_add_func("/call/whole", test_whole);
	g_test_add_data_func("/call/talk-over/joins", GINT_TO_POINTER(TRUE),
	                     test_talk_over);
	g_test_add_data_func("/call/talk-over/own-turn", GINT_TO_POINTER(FALSE),
	                     test_talk_over);
	g_test_add_func("/call/stop-word", test_stop_word);
	g_test_add_func("/call/turn-ends", test_turn_ends);
	g_test_add_func("/call/says-it-again", test_says_it_again);
	g_test_add_data_func("/call/ends/helper", GINT_TO_POINTER(END_HELPER),
	                     test_ends);
	g_test_add_data_func("/call/ends/client", GINT_TO_POINTER(END_CLIENT),
	                     test_ends);
	g_test_add_data_func("/call/ends/agent", GINT_TO_POINTER(END_AGENT),
	                     test_ends);
	g_test_add_data_func("/call/ends/other", GINT_TO_POINTER(END_OTHER),
	                     test_ends);
	g_test_add_data_func("/call/ends/daemon", GINT_TO_POINTER(END_DAEMON),
	                     test_ends);
	g_test_add_func("/call/no-summary", test_no_summary);
	g_test_add_func("/call/summary-off", test_summary_off);
	g_test_add_func("/call/left-over", test_left_over);
	g_test_add_func("/call/refused", test_refused);
	g_test_add_func("/call/status-line", test_status_line);
	g_test_add_func("/call/two", test_two);
	g_test_add_func("/call/key", test_key);
	g_test_add_func("/call/who-hears", test_who_hears);
	g_test_add_func("/call/spend", test_spend);
	g_test_add_func("/call/loop-runs-on", test_loop);
	return g_test_run();
}
