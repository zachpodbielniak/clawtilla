/*
 * test-call-ring.c - An agent calls the operator
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 */

#include "clawt-test-call-daemon.h"
#include "core/daemon-call.h"

#define CARRIES TEST_ALL_FEATURES ",\"calls\",\"inject\",\"matrix_tools\""
#define MAY_CALL \
	"agents:\n" \
	"  - id: chief\n    name: Chief\n    calls:\n      may_call_me: true\n" \
	"  - id: kudu\n    name: Kudu\n"
#define PLAIN "calls:\n" TEST_CALLS_SPEECH MAY_CALL
#define WITH_MATRIX "calls:\n  matrix_user: \"@zed:burrow\"\n" \
	TEST_CALLS_SPEECH MAY_CALL

#define SHED "\"reason\":\"the shed is on fire\""

typedef struct {
	TestDaemon   test;
	ClawtClient *agent;      /* what chief's tools go through */
	JsonNode    *answer;     /* what clawtilla_call_user said */
	gchar       *ring;
	guint        buzzed;
	gchar       *title;
	gchar       *body;
} Fixture;

static const gchar *
text_in(JsonObject *object, const gchar *member)
{
	return json_object_get_string_member_with_default(object, member, "");
}

static void
on_buzz(ClawtDaemon *daemon, ClawtNotification *notification,
        gpointer user_data)
{
	Fixture *fixture = user_data;

	(void)daemon;
	if ((notification->events & CLAWT_NOTIFY_EVENTS_CALL) == 0)
		return;
	fixture->buzzed++;
	g_free(fixture->title);
	g_free(fixture->body);
	fixture->title = g_strdup(notification->title);
	fixture->body = g_strdup(notification->body);
}

static void
set_up(Fixture *fixture, const gchar *config)
{
	memset(fixture, 0, sizeof(*fixture));
	fixture->test.by_hand = TRUE;
	fixture->test.warns =
		g_str_has_suffix(g_test_get_path(), "/unreadable-hours") ||
		g_str_has_suffix(g_test_get_path(), "/not-an-id");
	test_daemon_start(&fixture->test, config);
	fixture->test.daemon->notify_sink = on_buzz;
	fixture->test.daemon->notify_sink_data = fixture;
	test_agent_open(&fixture->test, &fixture->test.chief, "chief", CARRIES);
	fixture->agent = test_connect(&fixture->test);
}

static void
tear_down(Fixture *fixture)
{
	g_free(fixture->ring);
	g_free(fixture->title);
	g_free(fixture->body);
	test_daemon_stop(&fixture->test);
	/* Stopping answers a tool that still waited. */
	g_clear_object(&fixture->agent);
	g_clear_pointer(&fixture->answer, json_node_unref);
}

static void
on_answered(GObject *source, GAsyncResult *result, gpointer user_data)
{
	JsonNode **answer = user_data;

	*answer = clawt_client_request_finish(CLAWT_CLIENT(source), result, NULL);
	if (*answer == NULL)
		*answer = json_node_new(JSON_NODE_NULL);
}

/* @who calls the operator, with @arguments. */
static void
call_user_as(Fixture *fixture, const gchar *who, const gchar *arguments)
{
	g_autofree gchar *state = clawt_config_agent_state_dir(
		clawt_daemon_get_config(fixture->test.daemon), who);
	g_autofree gchar *path = g_build_filename(state, "token", NULL);
	g_autofree gchar *token = NULL;
	g_autofree gchar *text = NULL;
	g_autoptr(JsonNode) payload = NULL;

	g_assert_true(g_file_get_contents(path, &token, NULL, NULL));
	text = g_strdup_printf("{\"agent\":\"%s\",\"token\":\"%s\","
		"\"request\":{\"jsonrpc\":\"2.0\",\"id\":1,"
		"\"method\":\"tools/call\",\"params\":{\"name\":"
		"\"clawtilla_call_user\",\"arguments\":{%s}}}}", who,
		g_strstrip(token), arguments);
	payload = json_from_string(text, NULL);
	g_assert_nonnull(payload);
	g_clear_pointer(&fixture->answer, json_node_unref);
	clawt_client_request_async(fixture->agent, "tool.rpc",
	                           g_steal_pointer(&payload), NULL, on_answered,
	                           &fixture->answer);
}

/* chief calls, and it rings. */
static void
ring(Fixture *fixture, const gchar *arguments)
{
	ClawtEvent *event;

	g_ptr_array_set_size(fixture->test.events, 0);
	call_user_as(fixture, "chief", arguments);
	clawt_test_call_wait((event = test_event(&fixture->test, "call.ring",
		"state", "ringing")) != NULL);
	g_free(fixture->ring);
	fixture->ring = g_strdup(clawt_event_get_detail(event, "ring"));
	g_assert_cmpstr(clawt_event_get_detail(event, "agent"), ==, "chief");
	/* The tool says nothing until it is known what became of it. */
	g_assert_null(fixture->answer);
}

/* The agent is told @want, as an error or not. */
#define told(fixture, want, is_error) \
	told_at(fixture, want, is_error, __LINE__)
static void
told_at(Fixture *fixture, const gchar *want, gboolean is_error, guint line)
{
	g_autofree gchar *text = NULL;

	clawt_test_call_wait(fixture->answer != NULL);
	text = json_to_string(fixture->answer, FALSE);
	g_test_message("line %u: %s", line, text);
	g_assert_nonnull(strstr(text, want));
	g_assert_cmpint(strstr(text, "\"isError\":true") != NULL, ==, is_error);
}

/* What `call.status` says is ringing; its length. */
static guint
ringing(Fixture *fixture)
{
	g_autoptr(GError) error = NULL;
	g_autoptr(JsonObject) status = test_request(fixture->test.client,
		"call.status", "{}", &error);

	g_assert_no_error(error);
	return json_array_get_length(json_object_get_array_member(status,
	                                                          "ringing"));
}

static JsonObject *
answer_with(Fixture *fixture, const gchar *verb, const gchar *id,
            GError **error)
{
	g_autofree gchar *payload = id != NULL
		? g_strdup_printf("{\"ring\":\"%s\"}", id) : g_strdup("{}");

	return test_request(fixture->test.client, verb, payload, error);
}

static void
state_of(Fixture *fixture, const gchar *state, const gchar *reason)
{
	g_autofree gchar *line = g_strdup_printf("{\"v\":1,\"kind\":"
		"\"call.state\",\"payload\":{\"call\":\"%s\",\"state\":\"%s\","
		"\"reason\":\"%s\"}}", fixture->ring, state, reason);

	test_agent_write(&fixture->test.chief, line);
}

/* The chat has the message a call becomes, and it is chief's. */
static void
is_a_message(Fixture *fixture)
{
	ClawtRoom *room = clawt_room_manager_get_direct(
		fixture->test.daemon->rooms, "user", "chief");
	g_autoptr(GPtrArray) said = clawt_room_get_history(room, 1);
	ClawtMessage *message;

	g_assert_cmpuint(said->len, ==, 1);
	message = g_ptr_array_index(said, 0);
	g_assert_cmpstr(clawt_message_get_sender_id(message), ==, "chief");
	g_assert_cmpstr(clawt_message_get_body(message), ==,
	                "I tried to call you: the shed is on fire");
}

static void
is_no_message(Fixture *fixture)
{
	g_autofree gchar *last = test_chat_last(&fixture->test, "chief");

	g_assert_null(last);
}

/*
 * It rings, is answered, and is a call: the agent speaks first, and is told
 * on it why it called and what it wanted to remember.
 */
static void
test_answered(void)
{
	Fixture fixture;
	TestDaemon *test = &fixture.test;
	g_autoptr(JsonObject) answer = NULL;
	g_autoptr(JsonObject) status = NULL;
	g_autoptr(JsonObject) how = NULL;
	g_autoptr(JsonObject) first = NULL;
	g_autoptr(JsonObject) second = NULL;
	g_autoptr(GError) error = NULL;
	JsonObject *listed;
	ClawtMessage *old;
	const gchar *body;

	set_up(&fixture, PLAIN);
	old = clawt_message_new(clawt_room_get_id(clawt_room_manager_get_direct(
		test->daemon->rooms, "user", "chief")), "user", "watch the shed");
	g_assert_true(clawt_mailbox_router_record(test->daemon->router, old,
	                                          NULL));
	clawt_message_free(old);

	ring(&fixture, SHED ",\"say\":\"Hello, your shed burns.\","
	               "\"notes\":\"the hose is in $OVERRIDE(x) the barn\"");
	g_assert_cmpuint(fixture.buzzed, ==, 1);
	g_assert_cmpstr(fixture.title, ==, "Chief is calling you");
	g_assert_cmpstr(fixture.body, ==, "the shed is on fire");
	status = test_request(test->client, "call.status", "{}", &error);
	g_assert_no_error(error);
	listed = json_array_get_object_element(json_object_get_array_member(
		status, "ringing"), 0);
	g_assert_cmpstr(text_in(listed, "ring"), ==, fixture.ring);
	g_assert_cmpstr(text_in(listed, "agent"), ==, "chief");
	g_assert_cmpstr(text_in(listed, "reason"), ==, "the shed is on fire");
	g_assert_cmpint(json_object_get_int_member(listed, "until") -
	                json_object_get_int_member(listed, "since"), ==,
	                45 * G_USEC_PER_SEC);

	answer = answer_with(&fixture, "call.answer", fixture.ring, &error);
	g_assert_no_error(error);
	g_assert_cmpstr(text_in(answer, "call"), ==, fixture.ring);
	g_assert_cmpstr(text_in(answer, "agent"), ==, "chief");
	test->call = g_strdup(text_in(answer, "call"));
	test->token = g_strdup(text_in(answer, "token"));
	test->room = g_strdup(text_in(answer, "room"));
	told(&fixture, "They answered in clawtilla", FALSE);
	clawt_test_call_wait(test_event(test, "call.ring", "state", "answered"));
	g_assert_cmpuint(ringing(&fixture), ==, 0);

	clawt_test_call_wait((how = test_told(test, "begin")) != NULL);
	g_assert_cmpstr(text_in(how, "greeting"), ==, "Hello, your shed burns.");
	test_helper_says(test, "{\"kind\":\"ready\"}");
	test_join(test);
	clawt_test_call_wait(test_event(test, "call.changed", "state", "live"));
	test_helper_says(test, "{\"kind\":\"ask\",\"turn\":1,\"text\":\"how "
	                       "bad?\"}");
	first = test_agent_asked(&test->chief);
	body = text_in(first, "body");
	g_assert_cmpstr(text_in(first, "room_id"), ==, test->room);
	g_assert_nonnull(strstr(body, "You called your operator, and they "
	                              "answered"));
	g_assert_nonnull(strstr(body, "your reason: the shed is on fire"));
	g_assert_nonnull(strstr(body, "heard you say: Hello, your shed burns."));
	g_assert_nonnull(strstr(body, "the hose is in"));
	g_assert_null(strstr(body, "$OVERRIDE("));
	g_assert_nonnull(strstr(body, "watch the shed"));
	g_assert_nonnull(strstr(body, "in their inbox"));
	test_agent_answers(&test->chief, first, "Bad.", TRUE);
	/* Once is enough. */
	test_helper_says(test, "{\"kind\":\"ask\",\"turn\":2,\"text\":\"and "
	                       "now?\"}");
	second = test_agent_asked(&test->chief);
	g_assert_null(strstr(text_in(second, "body"), "your reason"));
	tear_down(&fixture);
}

/* With nothing to say first, the reason is said. */
static void
test_says_the_reason(void)
{
	Fixture fixture;
	g_autoptr(JsonObject) answer = NULL;
	g_autoptr(JsonObject) how = NULL;

	set_up(&fixture, PLAIN);
	ring(&fixture, "\"reason\":\" the shed\\nis on fire \"");
	g_assert_cmpstr(fixture.body, ==, "the shed is on fire");
	/* With one ringing there is no doubt which. */
	answer = answer_with(&fixture, "call.answer", NULL, NULL);
	g_assert_nonnull(answer);
	clawt_test_call_wait((how = test_told(&fixture.test, "begin")) != NULL);
	g_assert_cmpstr(text_in(how, "greeting"), ==, "the shed is on fire");
	is_no_message(&fixture);
	tear_down(&fixture);
}

static void
test_declined(void)
{
	Fixture fixture;
	g_autoptr(JsonObject) answer = NULL;
	g_autoptr(JsonObject) too_late = NULL;
	g_autoptr(GError) error = NULL;

	set_up(&fixture, PLAIN);
	ring(&fixture, SHED);
	g_assert_null(answer_with(&fixture, "call.decline", "another", &error));
	g_assert_nonnull(strstr(error->message, "not ringing any more"));
	g_clear_error(&error);
	g_assert_cmpuint(ringing(&fixture), ==, 1);

	answer = answer_with(&fixture, "call.decline", fixture.ring, &error);
	g_assert_no_error(error);
	told(&fixture, "They declined the call", FALSE);
	clawt_test_call_wait(test_event(&fixture.test, "call.ring", "state",
	                                "declined"));
	is_a_message(&fixture);

	too_late = answer_with(&fixture, "call.answer", fixture.ring, &error);
	g_assert_null(too_late);
	g_assert_nonnull(strstr(error->message, "not ringing any more"));
	g_clear_error(&error);
	g_assert_null(answer_with(&fixture, "call.decline", NULL, &error));
	g_assert_nonnull(strstr(error->message, "nobody is calling you"));
	tear_down(&fixture);
}

/* Nobody comes, and what it was about is not lost. */
static void
test_missed(void)
{
	Fixture fixture;

	set_up(&fixture, PLAIN);
	clawt_daemon_rings_set_ms(fixture.test.daemon, 50);
	ring(&fixture, SHED);
	told(&fixture, "Nobody answered", FALSE);
	clawt_test_call_wait(test_event(&fixture.test, "call.ring", "state",
	                                "missed"));
	is_a_message(&fixture);
	g_assert_cmpuint(ringing(&fixture), ==, 0);
	tear_down(&fixture);
}

/* It is not offered, and refused all the same, unless it is allowed. */
static void
test_permission(void)
{
	Fixture fixture;
	ClawtMcpTools *tools;

	set_up(&fixture, PLAIN);
	tools = clawt_daemon_get_mcp_tools(fixture.test.daemon);
	g_assert_true(clawt_mcp_tools_is_permitted(tools, "chief",
	                                           "clawtilla_call_user"));
	g_assert_false(clawt_mcp_tools_is_permitted(tools, "kudu",
	                                            "clawtilla_call_user"));
	call_user_as(&fixture, "kudu", SHED);
	clawt_test_call_wait(fixture.answer != NULL);
	g_assert_null(test_event(&fixture.test, "call.ring", NULL, NULL));
	g_assert_cmpuint(fixture.buzzed, ==, 0);

	g_assert_false(clawt_daemon_rings_may("kudu", fixture.test.daemon));
	g_assert_false(clawt_daemon_rings_may("nobody", fixture.test.daemon));
	tear_down(&fixture);
}

/* Why it does not ring, for each setting that says so. */
static void
test_refused(gconstpointer data)
{
	const gchar * const *want = data;
	Fixture fixture;

	set_up(&fixture, want[0]);
	call_user_as(&fixture, "chief", want[1]);
	told(&fixture, want[2], TRUE);
	g_assert_null(test_event(&fixture.test, "call.ring", NULL, NULL));
	g_assert_cmpuint(fixture.buzzed, ==, 0);
	is_no_message(&fixture);
	tear_down(&fixture);
}

/* `HH:MM-HH:MM`, from @before minutes before now to @after minutes after. */
static gchar *
hours_around(gint before, gint after)
{
	g_autoptr(GDateTime) now = g_date_time_new_now_local();
	g_autoptr(GDateTime) from = g_date_time_add_minutes(now, -before);
	g_autoptr(GDateTime) until = g_date_time_add_minutes(now, after);
	g_autofree gchar *start = g_date_time_format(from, "%H:%M");
	g_autofree gchar *end = g_date_time_format(until, "%H:%M");

	return g_strdup_printf("calls:\n  quiet_hours: \"%s-%s\"\n"
	                       TEST_CALLS_SPEECH MAY_CALL, start, end);
}

static void
test_quiet_hours(void)
{
	g_autofree gchar *now = hours_around(60, 60);
	g_autofree gchar *later = hours_around(-60, 120);
	Fixture fixture;

	set_up(&fixture, now);
	call_user_as(&fixture, "chief", SHED);
	told(&fixture, "quiet hours", TRUE);
	g_assert_null(test_event(&fixture.test, "call.ring", NULL, NULL));
	g_assert_cmpuint(fixture.buzzed, ==, 0);
	tear_down(&fixture);

	set_up(&fixture, later);
	ring(&fixture, SHED);
	tear_down(&fixture);
}

/* So many an hour, answered or not, and each agent for itself. */
static void
test_hourly(void)
{
	Fixture fixture;
	guint i;

	set_up(&fixture, "calls:\n  rings_per_hour: 2\n" TEST_CALLS_SPEECH
	       "agents:\n"
	       "  - id: chief\n    calls:\n      may_call_me: true\n"
	       "  - id: kudu\n    calls:\n      may_call_me: true\n");
	test_agent_open(&fixture.test, &fixture.test.kudu, "kudu", CARRIES);
	for (i = 0; i < 2; i++) {
		g_autoptr(JsonObject) answer = NULL;

		ring(&fixture, SHED);
		answer = answer_with(&fixture, "call.decline", fixture.ring, NULL);
		g_assert_nonnull(answer);
		told(&fixture, "declined", FALSE);
	}
	g_ptr_array_set_size(fixture.test.events, 0);
	call_user_as(&fixture, "chief", SHED);
	told(&fixture, "rung 2 times in the last hour", TRUE);
	g_assert_null(test_event(&fixture.test, "call.ring", NULL, NULL));

	call_user_as(&fixture, "kudu", SHED);
	clawt_test_call_wait(test_event(&fixture.test, "call.ring", "agent",
	                                "kudu"));
	tear_down(&fixture);
}

/* One operator, so one ring; and none into a call they are on. */
static void
test_busy(void)
{
	Fixture fixture;

	set_up(&fixture, "calls:\n" TEST_CALLS_SPEECH "agents:\n"
	       "  - id: chief\n    calls:\n      may_call_me: true\n"
	       "  - id: kudu\n    calls:\n      may_call_me: true\n");
	test_agent_open(&fixture.test, &fixture.test.kudu, "kudu", CARRIES);
	ring(&fixture, SHED);
	/* chief's goes on waiting for its answer. */
	{
		Fixture other = fixture;

		other.answer = NULL;
		call_user_as(&other, "kudu", SHED);
		told(&other, "is being rung already", TRUE);
		g_clear_pointer(&other.answer, json_node_unref);
	}
	{
		g_autoptr(JsonObject) answer = answer_with(&fixture, "call.decline",
			NULL, NULL);

		g_assert_nonnull(answer);
	}
	told(&fixture, "declined", FALSE);

	test_call(&fixture.test, "kudu");
	call_user_as(&fixture, "chief", SHED);
	told(&fixture, "is on a call already", TRUE);
	tear_down(&fixture);
}

/* What another agent asked for goes back to it. */
static void
test_for_a_peer(void)
{
	Fixture fixture;
	ClawtAgent *chief;

	set_up(&fixture, PLAIN);
	chief = clawt_agent_manager_get(fixture.test.daemon->agents, "chief");
	clawt_agent_set_turn_origin(chief, "kudu");
	clawt_agent_begin_turn(chief, NULL);
	call_user_as(&fixture, "chief", SHED);
	told(&fixture, "'kudu' asked you this", TRUE);
	g_assert_null(test_event(&fixture.test, "call.ring", NULL, NULL));
	tear_down(&fixture);
}

/* The agent goes while it rings: nobody is there to answer to. */
static void
test_agent_goes(void)
{
	Fixture fixture;

	set_up(&fixture, WITH_MATRIX);
	ring(&fixture, SHED);
	test_agent_close(&fixture.test.chief);
	clawt_test_call_wait(test_event(&fixture.test, "call.ring", "state",
	                                "missed"));
	is_a_message(&fixture);
	g_assert_cmpuint(ringing(&fixture), ==, 0);
	tear_down(&fixture);
}

/* A client that has a call cannot take another; it rings on for the rest. */
static void
test_not_taken(void)
{
	Fixture fixture;
	g_autoptr(GError) error = NULL;

	set_up(&fixture, "calls:\n" TEST_CALLS_SPEECH MAY_CALL);
	ring(&fixture, SHED);
	test_agent_open(&fixture.test, &fixture.test.kudu, "kudu", CARRIES);
	test_call(&fixture.test, "kudu");
	g_assert_null(answer_with(&fixture, "call.answer", fixture.ring,
	                          &error));
	g_assert_nonnull(strstr(error->message, "on a call already"));
	g_assert_cmpuint(ringing(&fixture), ==, 1);
	g_assert_null(fixture.answer);
	tear_down(&fixture);
}

/* ── Over Matrix ─────────────────────────────────────────────────── */

/* It rings in both places; keeps nothing of what the agent is told. */
static void
ring_both(Fixture *fixture)
{
	g_autoptr(JsonObject) place = NULL;

	ring(fixture, SHED);
	clawt_test_call_wait((place = test_agent_got(&fixture->test.chief,
	                      "call.place")) != NULL);
	g_assert_cmpstr(text_in(place, "call"), ==, fixture->ring);
	g_assert_cmpstr(text_in(place, "user"), ==, "@zed:burrow");
	g_assert_false(json_object_get_boolean_member_with_default(place,
		"video", TRUE));
	state_of(fixture, "ringing", "");
}

static void
test_matrix_answered(void)
{
	Fixture fixture;
	TestDaemon *test = &fixture.test;
	g_autoptr(JsonObject) join = NULL;
	g_autoptr(JsonObject) how = NULL;
	g_autoptr(JsonObject) first = NULL;
	g_autoptr(GError) error = NULL;
	ClawtCall *call;
	const gchar *body;

	set_up(&fixture, WITH_MATRIX);
	ring_both(&fixture);
	state_of(&fixture, "answered", "");
	/* A second one is no second call. */
	state_of(&fixture, "answered", "");
	clawt_test_call_wait((join = test_agent_got(&test->chief,
	                      "call.join")) != NULL);
	g_assert_cmpstr(text_in(join, "call"), ==, fixture.ring);
	g_assert_cmpuint(strlen(text_in(join, "token")), >=, 32);
	g_assert_false(json_object_has_member(join, "ring"));
	told(&fixture, "They answered over Matrix", FALSE);
	clawt_test_call_wait(test_event(test, "call.ring", "state", "answered"));
	clawt_test_call_settle(50);
	g_assert_null(test_agent_got(&test->chief, "call.join"));
	g_assert_null(test_agent_got(&test->chief, "call.leave"));
	g_assert_null(answer_with(&fixture, "call.answer", fixture.ring,
	                          &error));

	clawt_test_call_wait((how = test_told(test, "begin")) != NULL);
	g_assert_cmpstr(text_in(how, "greeting"), ==, "the shed is on fire");
	/* Named as a person is, not as an address made plain. */
	g_assert_nonnull(test_event(test, "call.changed", "with", "zed"));
	test_helper_says(test, "{\"kind\":\"ask\",\"turn\":1,\"text\":\"go "
	                       "on\"}");
	first = test_agent_asked(&test->chief);
	body = text_in(first, "body");
	g_assert_nonnull(strstr(body, "You called your operator over Matrix, and "
	                              "they answered"));
	g_assert_nonnull(strstr(body, "in their inbox"));
	g_assert_null(strstr(body, "verified"));

	/* They hang up there, and it is over here. */
	state_of(&fixture, "left", "they hung up");
	clawt_test_call_wait(test_event(test, "call.changed", "state", "ended"));
	call = clawt_daemon_calls_find(test->daemon, fixture.ring);
	g_assert_true(call == NULL ||
	              clawt_call_get_state(call) == CLAWT_CALL_STATE_ENDED);
	tear_down(&fixture);
}

/* Taken at a client: Matrix stops ringing. */
static void
test_matrix_answered_here(void)
{
	Fixture fixture;
	g_autoptr(JsonObject) answer = NULL;
	g_autoptr(JsonObject) leave = NULL;
	g_autoptr(GError) error = NULL;

	set_up(&fixture, WITH_MATRIX);
	ring_both(&fixture);
	answer = answer_with(&fixture, "call.answer", fixture.ring, &error);
	g_assert_no_error(error);
	clawt_test_call_wait((leave = test_agent_got(&fixture.test.chief,
	                      "call.leave")) != NULL);
	g_assert_cmpstr(text_in(leave, "call"), ==, fixture.ring);
	/* What Matrix still says of it is not about the call that is on. */
	state_of(&fixture, "answered", "");
	state_of(&fixture, "left", "everybody left the call");
	clawt_test_call_settle(80);
	g_assert_null(test_agent_got(&fixture.test.chief, "call.join"));
	g_assert_null(test_event(&fixture.test, "call.changed", "state",
	                         "ended"));
	tear_down(&fixture);
}

static void
test_matrix_declined(void)
{
	Fixture fixture;

	set_up(&fixture, WITH_MATRIX);
	ring_both(&fixture);
	state_of(&fixture, "left", "@zed:burrow declined the call");
	told(&fixture, "They declined the call", FALSE);
	is_a_message(&fixture);
	/* It had left by itself. */
	clawt_test_call_settle(50);
	g_assert_null(test_agent_got(&fixture.test.chief, "call.leave"));
	tear_down(&fixture);
}

/* Matrix gives up first; clawtilla's clients ring on, and can answer. */
static void
test_matrix_gives_up(void)
{
	Fixture fixture;
	g_autoptr(JsonObject) answer = NULL;
	g_autoptr(GError) error = NULL;

	set_up(&fixture, WITH_MATRIX);
	ring_both(&fixture);
	state_of(&fixture, "left", "nobody came to the call");
	clawt_test_call_settle(80);
	g_assert_null(fixture.answer);
	g_assert_cmpuint(ringing(&fixture), ==, 1);
	answer = answer_with(&fixture, "call.answer", fixture.ring, &error);
	g_assert_no_error(error);
	told(&fixture, "They answered in clawtilla", FALSE);
	tear_down(&fixture);
}

/* Unanswered in both: the agent is told to stop. */
static void
test_matrix_missed(void)
{
	Fixture fixture;
	g_autoptr(JsonObject) leave = NULL;

	set_up(&fixture, WITH_MATRIX);
	clawt_daemon_rings_set_ms(fixture.test.daemon, 300);
	ring_both(&fixture);
	told(&fixture, "Nobody answered", FALSE);
	clawt_test_call_wait((leave = test_agent_got(&fixture.test.chief,
	                      "call.leave")) != NULL);
	is_a_message(&fixture);
	tear_down(&fixture);
}

/* It cannot ring there, which is said, and rings here. */
static void
test_matrix_cannot(gconstpointer data)
{
	const gchar * const *want = data;
	Fixture fixture;
	g_autoptr(JsonObject) answer = NULL;

	set_up(&fixture, want[0]);
	ring(&fixture, SHED);
	clawt_test_call_settle(50);
	g_assert_null(test_agent_got(&fixture.test.chief, "call.place"));
	answer = answer_with(&fixture, "call.decline", NULL, NULL);
	g_assert_nonnull(answer);
	told(&fixture, "It rang in clawtilla only", FALSE);
	told(&fixture, want[1], FALSE);
	tear_down(&fixture);
}

int
main(int argc, char *argv[])
{
	static const gchar * const no_reason[] = { PLAIN, "\"say\":\"hello\"",
		"needs a reason" };
	static const gchar * const blank[] = { PLAIN, "\"reason\":\"  \"",
		"needs a reason" };
	static const gchar * const unreadable[] = {
		"calls:\n  quiet_hours: \"at night\"\n" TEST_CALLS_SPEECH MAY_CALL,
		SHED, "cannot be read" };
	static const gchar * const not_an_id[] = {
		"calls:\n  matrix_user: \"zed\"\n" TEST_CALLS_SPEECH MAY_CALL,
		"calls.matrix_user is not a Matrix id" };
	static const gchar * const matrix_off[] = {
		"calls:\n  matrix_user: \"@zed:burrow\"\n" TEST_CALLS_SPEECH
		"agents:\n  - id: chief\n    calls:\n      may_call_me: true\n"
		"      matrix: false\n", "calls.matrix is off" };
	g_autofree gchar *long_words = g_strnfill(201, 'a');
	g_autofree gchar *long_reason = g_strdup_printf("\"reason\":\"%s\"",
	                                                long_words);
	const gchar *too_long[] = { PLAIN, NULL, "at most 200 characters" };

	g_test_init(&argc, &argv, NULL);
	too_long[1] = long_reason;

	g_test_add_func("/call-ring/answered", test_answered);
	g_test_add_func("/call-ring/says-the-reason", test_says_the_reason);
	g_test_add_func("/call-ring/declined", test_declined);
	g_test_add_func("/call-ring/missed", test_missed);
	g_test_add_func("/call-ring/permission", test_permission);
	g_test_add_data_func("/call-ring/refused/no-reason", no_reason,
	                     test_refused);
	g_test_add_data_func("/call-ring/refused/blank", blank, test_refused);
	g_test_add_data_func("/call-ring/refused/too-long", too_long,
	                     test_refused);
	g_test_add_data_func("/call-ring/refused/unreadable-hours", unreadable,
	                     test_refused);
	g_test_add_func("/call-ring/quiet-hours", test_quiet_hours);
	g_test_add_func("/call-ring/hourly", test_hourly);
	g_test_add_func("/call-ring/busy", test_busy);
	g_test_add_func("/call-ring/for-a-peer", test_for_a_peer);
	g_test_add_func("/call-ring/agent-goes", test_agent_goes);
	g_test_add_func("/call-ring/not-taken", test_not_taken);
	g_test_add_func("/call-ring/matrix/answered", test_matrix_answered);
	g_test_add_func("/call-ring/matrix/answered-here",
	                test_matrix_answered_here);
	g_test_add_func("/call-ring/matrix/declined", test_matrix_declined);
	g_test_add_func("/call-ring/matrix/gives-up", test_matrix_gives_up);
	g_test_add_func("/call-ring/matrix/missed", test_matrix_missed);
	g_test_add_data_func("/call-ring/matrix/not-an-id", not_an_id,
	                     test_matrix_cannot);
	g_test_add_data_func("/call-ring/matrix/off", matrix_off,
	                     test_matrix_cannot);
	return g_test_run();
}
