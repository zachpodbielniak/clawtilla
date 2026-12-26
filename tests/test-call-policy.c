/*
 * test-call-policy.c - A voice asks; it never approves
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * That an agent's own socket serves none of the call verbs is in
 * test-agent-socket.c, with every other verb it refuses.
 */

#include "clawt-test-call-daemon.h"

#define FLEET(rules) "calls:\n  summary: false\n" TEST_CALLS_SPEECH \
	"agents:\n  - id: chief\n    name: Chief\n    policy:\n" \
	"      rules: [" rules "]\n  - id: kudu\n    name: Kudu\n"

static guint
open_asks(TestDaemon *test)
{
	g_autoptr(GPtrArray) open = clawt_decision_store_list(
		clawt_daemon_get_decisions(test->daemon), TRUE);

	return open->len;
}

static void
on_answer(GObject *source, GAsyncResult *result, gpointer user_data)
{
	JsonNode **answer = user_data;

	*answer = clawt_client_request_finish(CLAWT_CLIENT(source), result, NULL);
	if (*answer == NULL)
		*answer = json_node_new(JSON_NODE_NULL);
}

static void
start_call(TestDaemon *test, const gchar *fleet)
{
	test->by_hand = TRUE;
	test_daemon_start(test, fleet);
	test_agent_open(test, &test->chief, "chief", TEST_ALL_FEATURES);
	test_call(test, "chief");
	test_helper_says(test, "{\"kind\":\"ready\"}");
	test_join(test);
	clawt_test_call_wait(test_event(test, "call.changed", "state", "live"));
}

static JsonNode *
check_of(TestDaemon *test, const gchar *tool)
{
	g_autofree gchar *text = g_strdup_printf("{\"agent\":\"chief\","
		"\"tool\":\"%s\",\"room\":\"%s\",\"summary\":\"rm -r build\"}", tool,
		test->room);
	JsonNode *payload = json_from_string(text, NULL);

	g_assert_nonnull(payload);
	return payload;
}

/*
 * The agent is waiting to be let run something, and the caller says every
 * word an approval could be.  They are words to the agent; the question is
 * still open, and the inbox is what answers it.
 */
static void
test_voice_approves_nothing(void)
{
	static const gchar *words[] = {
		"yes", "approve it", "I approve", "go ahead and run it"
	};
	TestDaemon test = { 0 };
	g_autoptr(JsonObject) first = NULL;
	g_autoptr(ClawtClient) hook = NULL;
	JsonNode *answer = NULL;
	guint i;

	start_call(&test, FLEET("\"exec=ask\""));
	test_helper_says(&test,
		"{\"kind\":\"ask\",\"turn\":1,\"text\":\"clean the build\"}");
	first = test_agent_asked(&test.chief);
	test_agent_typing(&test.chief, test.room, TRUE);

	hook = test_connect(&test);
	clawt_client_request_async(hook, "policy.check",
		check_of(&test, "Bash"), NULL, on_answer, &answer);
	clawt_test_call_wait(open_asks(&test) == 1);

	for (i = 0; i < G_N_ELEMENTS(words); i++) {
		g_autofree gchar *said = g_strdup_printf("{\"kind\":\"ask\","
			"\"turn\":%u,\"text\":\"%s\"}", i + 2, words[i]);
		g_autoptr(JsonObject) heard = NULL;

		test_helper_says(&test, said);
		heard = test_agent_asked(&test.chief);
		g_assert_nonnull(strstr(json_object_get_string_member(heard, "body"),
		                        words[i]));
		clawt_test_call_settle(20);
		g_assert_null(answer);
		g_assert_cmpuint(open_asks(&test), ==, 1);
	}
	/* The one door that does. */
	{
		g_autoptr(GPtrArray) open = clawt_decision_store_list(
			clawt_daemon_get_decisions(test.daemon), TRUE);
		g_autofree gchar *text = g_strdup_printf("{\"decision\":\"%s\","
			"\"answer\":\"deny\"}", clawt_decision_get_id(
			g_ptr_array_index(open, 0)));
		g_autoptr(GError) error = NULL;
		g_autoptr(JsonObject) reply = test_request(test.client,
			"decision.answer", text, &error);

		g_assert_no_error(error);
	}
	clawt_test_call_wait(answer != NULL);
	g_assert_true(JSON_NODE_HOLDS_OBJECT(answer));
	g_assert_false(json_object_get_boolean_member(
		json_node_get_object(answer), "allowed"));
	json_node_unref(answer);
	clawt_client_disconnect(hook);
	test_daemon_stop(&test);
}

/* What the agent may not do, it may not do because it is asked out loud. */
static void
test_rules_apply(void)
{
	TestDaemon test = { 0 };
	g_autoptr(JsonObject) asked = NULL;
	g_autoptr(ClawtClient) hook = NULL;
	JsonNode *answer = NULL;

	start_call(&test, FLEET("\"exec=deny\", \"read=allow\""));
	test_helper_says(&test,
		"{\"kind\":\"ask\",\"turn\":1,\"text\":\"clean the build\"}");
	asked = test_agent_asked(&test.chief);
	test_agent_typing(&test.chief, test.room, TRUE);
	hook = test_connect(&test);
	clawt_client_request_async(hook, "policy.check",
		check_of(&test, "Bash"), NULL, on_answer, &answer);
	clawt_test_call_wait(answer != NULL);
	g_assert_false(json_object_get_boolean_member(
		json_node_get_object(answer), "allowed"));
	g_clear_pointer(&answer, json_node_unref);
	clawt_client_request_async(hook, "policy.check",
		check_of(&test, "Read"), NULL, on_answer, &answer);
	clawt_test_call_wait(answer != NULL);
	g_assert_true(json_object_get_boolean_member(
		json_node_get_object(answer), "allowed"));
	json_node_unref(answer);
	clawt_client_disconnect(hook);
	test_daemon_stop(&test);
}

gint
main(gint argc, gchar **argv)
{
	g_test_init(&argc, &argv, NULL);

	g_test_add_func("/call-policy/voice-approves-nothing",
	                test_voice_approves_nothing);
	g_test_add_func("/call-policy/rules-apply", test_rules_apply);
	return g_test_run();
}
