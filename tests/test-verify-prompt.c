/*
 * test-verify-prompt.c - The Matrix verification prompt every client draws
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * VENTURE #716.  GTK, lrg, the web client and the CLI prompt a
 * verification card from one view model and one tracker.  These pin the
 * rules all four inherit: the stage a flow's state draws, a complete set
 * of seven single emoji or none, three numbers or none, only the answers
 * the card offers, text left as text, one prompt per flow, no prompt for
 * a card already answered or closed by the person, and a close that says
 * how it ended -- never "Ended" for a verification that worked because a
 * listing beat the settled event.
 */

#include "clawtilla.h"

#include <string.h>

static const gchar *const SEVEN =
	"[{\"symbol\":\"\xf0\x9f\x90\xb6\",\"name\":\"Dog\"},"
	"{\"symbol\":\"\xf0\x9f\x9a\x80\",\"name\":\"Rocket\"},"
	"{\"symbol\":\"\xf0\x9f\x8e\xb8\",\"name\":\"Guitar\"},"
	"{\"symbol\":\"\xe2\x9d\xa4\xef\xb8\x8f\",\"name\":\"Heart\"},"
	"{\"symbol\":\"\xf0\x9f\x8c\xb5\",\"name\":\"Cactus\"},"
	"{\"symbol\":\"\xf0\x9f\x94\x91\",\"name\":\"Key\"},"
	"{\"symbol\":\"\xf0\x9f\x90\xa7\",\"name\":\"Penguin\"}]";

static JsonNode *
parse(const gchar *json)
{
	g_autoptr(JsonParser) parser = json_parser_new();
	g_autoptr(GError) error = NULL;

	g_assert_true(json_parser_load_from_data(parser, json, -1, &error));
	g_assert_no_error(error);

	return json_node_copy(json_parser_get_root(parser));
}

/* One card as decision.list sends it. */
static gchar *
card_json(const gchar *id, const gchar *state, const gchar *emoji,
          const gchar *options, const gchar *sent)
{
	return g_strdup_printf(
		"{\"id\":\"%s\",\"agent\":\"chief\",\"kind\":\"matrix_verification\","
		"\"question\":\"Matrix device verification\",\"options\":%s,"
		"\"urgent\":true,%s%s%s"
		"\"verification\":{\"id\":\"flow-%s\",\"state\":\"%s\","
		"\"other_user\":\"@zach:example.org\",\"other_device\":\"DEV1\","
		"\"we_started\":true%s%s,\"decimals\":[1234,5678,9012]}}",
		id, options,
		sent != NULL ? "\"sent\":\"" : "", sent != NULL ? sent : "",
		sent != NULL ? "\"," : "",
		id, state, emoji != NULL ? ",\"emoji\":" : "",
		emoji != NULL ? emoji : "");
}

static ClawtVerifyPrompt *
prompt_from(const gchar *json)
{
	g_autoptr(JsonNode) node = parse(json);

	return clawt_verify_prompt_new_from_card(json_node_get_object(node));
}

static void
test_compare_stage_reads_everything(void)
{
	g_autofree gchar *json = card_json("mxv-1", "sas", SEVEN,
		"[\"Match\",\"Does not match\",\"Cancel\"]", NULL);
	g_autoptr(ClawtVerifyPrompt) prompt = prompt_from(json);
	g_autofree gchar *heading = NULL;
	g_autofree gchar *line = NULL;
	g_autofree gchar *numbers = NULL;
	const gchar *const want[] = { "match", "mismatch", "cancel", NULL };
	gint decimals[3] = { 0, 0, 0 };

	g_assert_nonnull(prompt);
	g_assert_cmpstr(clawt_verify_prompt_get_decision_id(prompt), ==, "mxv-1");
	g_assert_cmpstr(clawt_verify_prompt_get_flow_id(prompt), ==, "flow-mxv-1");
	g_assert_cmpstr(clawt_verify_prompt_get_agent(prompt), ==, "chief");
	g_assert_cmpint(clawt_verify_prompt_get_stage(prompt), ==,
	                CLAWT_VERIFY_STAGE_COMPARE);
	g_assert_cmpuint(clawt_verify_prompt_get_emoji_count(prompt), ==, 7);
	g_assert_cmpstr(clawt_verify_prompt_get_emoji_name(prompt, 0), ==, "Dog");
	g_assert_cmpstr(clawt_verify_prompt_get_emoji_symbol(prompt, 3), ==,
	                "\xe2\x9d\xa4\xef\xb8\x8f");
	g_assert_null(clawt_verify_prompt_get_emoji_name(prompt, 7));
	g_assert_true(clawt_verify_prompt_get_decimals(prompt, decimals));
	g_assert_cmpint(decimals[0], ==, 1234);
	g_assert_cmpint(decimals[2], ==, 9012);
	g_assert_true(g_strv_equal(clawt_verify_prompt_get_answers(prompt), want));
	g_assert_true(clawt_verify_prompt_offers(prompt, "Does not match"));
	g_assert_false(clawt_verify_prompt_offers(prompt, "accept"));

	heading = clawt_verify_prompt_heading(prompt);
	g_assert_cmpstr(heading, ==,
	                "Verify chief with @zach:example.org, device DEV1");
	line = clawt_verify_prompt_emoji_line(prompt);
	g_assert_true(g_str_has_prefix(line, "\xf0\x9f\x90\xb6 Dog   "));
	g_assert_true(g_str_has_suffix(line, "Penguin"));
	numbers = clawt_verify_prompt_decimals_line(prompt);
	g_assert_cmpstr(numbers, ==, "Or compare the numbers: 1234 5678 9012");
}

/* Earlier states draw in the same prompt: Accept, or a wait. */
static void
test_stages_by_state(void)
{
	g_autofree gchar *requested = g_strdup(
		"{\"id\":\"mxv-2\",\"agent\":\"chief\","
		"\"kind\":\"matrix_verification\",\"options\":[\"Accept\",\"Cancel\"],"
		"\"verification\":{\"id\":\"f2\",\"state\":\"requested\","
		"\"we_started\":false}}");
	g_autofree gchar *ready = card_json("mxv-3", "ready", NULL,
		"[\"Cancel\"]", NULL);
	g_autoptr(ClawtVerifyPrompt) asked = prompt_from(requested);
	g_autoptr(ClawtVerifyPrompt) waiting = prompt_from(ready);

	g_assert_cmpint(clawt_verify_prompt_get_stage(asked), ==,
	                CLAWT_VERIFY_STAGE_REQUESTED);
	g_assert_true(clawt_verify_prompt_offers(asked, "accept"));
	g_assert_null(clawt_verify_prompt_get_other_user(asked));
	g_assert_cmpint(clawt_verify_prompt_get_stage(waiting), ==,
	                CLAWT_VERIFY_STAGE_WAITING);
	g_assert_cmpuint(clawt_verify_prompt_get_emoji_count(waiting), ==, 0);
	g_assert_false(clawt_verify_prompt_offers(waiting, "match"));
}

/*
 * Six of seven, a slot of two joined glyphs, a slot with no name: each
 * drops the whole set, and `sas` with no set is a stage that only
 * cancels.  Numbers out of the SAS range drop too.
 */
static void
test_an_incomplete_set_is_no_set(void)
{
	static const gchar *const broken[] = {
		"[{\"symbol\":\"\xf0\x9f\x90\xb6\",\"name\":\"Dog\"}]",
		"[{\"symbol\":\"\xf0\x9f\x90\xb6\xe2\x80\x8d\xf0\x9f\x9a\x80\","
		"\"name\":\"Dog\"},{\"symbol\":\"a\",\"name\":\"b\"},"
		"{\"symbol\":\"a\",\"name\":\"b\"},{\"symbol\":\"a\",\"name\":\"b\"},"
		"{\"symbol\":\"a\",\"name\":\"b\"},{\"symbol\":\"a\",\"name\":\"b\"},"
		"{\"symbol\":\"a\",\"name\":\"b\"}]",
		"[{\"symbol\":\"ab\",\"name\":\"Two\"},{\"symbol\":\"a\",\"name\":\"b\"},"
		"{\"symbol\":\"a\",\"name\":\"b\"},{\"symbol\":\"a\",\"name\":\"b\"},"
		"{\"symbol\":\"a\",\"name\":\"b\"},{\"symbol\":\"a\",\"name\":\"b\"},"
		"{\"symbol\":\"a\",\"name\":\"b\"}]",
		"[{\"symbol\":\"a\"},{\"symbol\":\"a\",\"name\":\"b\"},"
		"{\"symbol\":\"a\",\"name\":\"b\"},{\"symbol\":\"a\",\"name\":\"b\"},"
		"{\"symbol\":\"a\",\"name\":\"b\"},{\"symbol\":\"a\",\"name\":\"b\"},"
		"{\"symbol\":\"a\",\"name\":\"b\"}]",
	};
	guint i;

	for (i = 0; i < G_N_ELEMENTS(broken); i++) {
		g_autofree gchar *json = card_json("mxv-4", "sas", broken[i],
			"[\"Cancel\"]", NULL);
		g_autoptr(ClawtVerifyPrompt) prompt = prompt_from(json);
		g_autofree gchar *line = NULL;

		g_assert_nonnull(prompt);
		g_assert_cmpuint(clawt_verify_prompt_get_emoji_count(prompt), ==, 0);
		g_assert_cmpint(clawt_verify_prompt_get_stage(prompt), ==,
		                CLAWT_VERIFY_STAGE_INCOMPLETE);
		line = clawt_verify_prompt_emoji_line(prompt);
		g_assert_null(line);
	}

	{
		g_autoptr(ClawtVerifyPrompt) prompt = prompt_from(
			"{\"id\":\"mxv-5\",\"agent\":\"chief\","
			"\"kind\":\"matrix_verification\",\"options\":[\"Cancel\"],"
			"\"verification\":{\"id\":\"f5\",\"state\":\"sas\","
			"\"decimals\":[12,5678,9012]}}");

		g_assert_false(clawt_verify_prompt_get_decimals(prompt, NULL));
	}
}

/* Not a verification card, or not a whole one: nothing to prompt. */
static void
test_other_cards_are_not_prompts(void)
{
	g_autoptr(ClawtVerifyPrompt) other = prompt_from(
		"{\"id\":\"d-1\",\"agent\":\"chief\",\"question\":\"Deploy?\"}");
	g_autoptr(ClawtVerifyPrompt) no_snapshot = prompt_from(
		"{\"id\":\"mxv-6\",\"agent\":\"chief\","
		"\"kind\":\"matrix_verification\"}");
	g_autoptr(ClawtVerifyPrompt) wrong_id = prompt_from(
		"{\"id\":\"d-7\",\"agent\":\"chief\",\"kind\":\"matrix_verification\","
		"\"verification\":{\"id\":\"f\",\"state\":\"sas\"}}");

	g_assert_null(other);
	g_assert_null(no_snapshot);
	g_assert_null(wrong_id);
	g_assert_null(clawt_verify_prompt_new_from_card(NULL));
	g_assert_true(clawt_verify_decision_id_is_one("mxv-abc"));
	g_assert_false(clawt_verify_decision_id_is_one("d-abc"));
}

/*
 * A peer's name arrives as it is; the view model never makes markup of
 * it, and hands it on unchanged for each client to draw as text.
 */
static void
test_peer_text_stays_text(void)
{
	g_autoptr(ClawtVerifyPrompt) prompt = prompt_from(
		"{\"id\":\"mxv-8\",\"agent\":\"chief\","
		"\"kind\":\"matrix_verification\",\"options\":[\"Cancel\"],"
		"\"verification\":{\"id\":\"f8\",\"state\":\"ready\","
		"\"other_user\":\"@x <b>&amp;</b>:evil\","
		"\"other_device\":\"<script>\"}}");
	g_autofree gchar *heading = clawt_verify_prompt_heading(prompt);

	g_assert_cmpstr(heading, ==,
	                "Verify chief with @x <b>&amp;</b>:evil, device <script>");
}

static void
test_answers_and_replies(void)
{
	g_assert_cmpstr(clawt_verify_answer_label("mismatch"), ==,
	                "Does not match");
	g_assert_null(clawt_verify_answer_label("maybe"));
	g_assert_cmpstr(clawt_verify_answer_from_reply("y"), ==, "match");
	g_assert_cmpstr(clawt_verify_answer_from_reply(" N\n"), ==, "mismatch");
	g_assert_cmpstr(clawt_verify_answer_from_reply("c"), ==, "cancel");
	g_assert_cmpstr(clawt_verify_answer_from_reply("Does not match"), ==,
	                "mismatch");
	g_assert_null(clawt_verify_answer_from_reply("x"));
	g_assert_null(clawt_verify_answer_from_reply(NULL));
}

static void
test_outcomes(void)
{
	static const struct {
		const gchar        *answer;
		ClawtVerifyOutcome  outcome;
	} cases[] = {
		{ "verified", CLAWT_VERIFY_OUTCOME_VERIFIED },
		{ "cancelled", CLAWT_VERIFY_OUTCOME_CANCELLED },
		{ "cancelled: m.user", CLAWT_VERIFY_OUTCOME_CANCELLED },
		{ "cancelled: m.timeout", CLAWT_VERIFY_OUTCOME_TIMED_OUT },
		{ "cancelled: m.mismatched_sas", CLAWT_VERIFY_OUTCOME_MISMATCH },
		{ "chief stopped", CLAWT_VERIFY_OUTCOME_ENDED },
		{ NULL, CLAWT_VERIFY_OUTCOME_ENDED },
	};
	guint i;
	g_autofree gchar *ended = NULL;

	for (i = 0; i < G_N_ELEMENTS(cases); i++)
		g_assert_cmpint(clawt_verify_outcome_from_answer(cases[i].answer),
		                ==, cases[i].outcome);

	ended = clawt_verify_outcome_text(CLAWT_VERIFY_OUTCOME_ENDED,
	                                  "chief stopped");
	g_assert_cmpstr(ended, ==, "Ended: chief stopped");
}

/* A decision.list `decisions` array of the given cards. */
static JsonArray *
listing(const gchar *first, ...)
{
	JsonArray *array = json_array_new();
	const gchar *card = first;
	va_list args;

	va_start(args, first);
	while (card != NULL) {
		json_array_add_element(array, parse(card));
		card = va_arg(args, const gchar *);
	}
	va_end(args);

	return array;
}

static ClawtVerifyChange *
only_change(GPtrArray *changes)
{
	g_assert_cmpuint(changes->len, ==, 1);

	return g_ptr_array_index(changes, 0);
}

/*
 * One prompt per flow: opened once, redrawn when the card moves on,
 * quiet when it did not, and closed with how it ended.  A card already
 * answered elsewhere is not prompted; one the person closed is not
 * reopened by the next republish.
 */
static void
test_the_tracker_follows_a_flow(void)
{
	g_autoptr(ClawtVerifyPrompts) prompts = clawt_verify_prompts_new();
	g_autofree gchar *ready = card_json("mxv-9", "ready", NULL,
		"[\"Cancel\"]", NULL);
	g_autofree gchar *sas = card_json("mxv-9", "sas", SEVEN,
		"[\"Match\",\"Does not match\",\"Cancel\"]", NULL);
	g_autofree gchar *answered = card_json("mxv-10", "sas", SEVEN,
		"[\"Match\",\"Does not match\",\"Cancel\"]", "match");
	g_autofree gchar *other = card_json("mxv-11", "ready", NULL,
		"[\"Cancel\"]", NULL);
	g_autoptr(GPtrArray) changes = NULL;
	g_autoptr(JsonArray) list = NULL;
	ClawtVerifyChange *close;

	list = listing(ready, answered, NULL);
	changes = clawt_verify_prompts_take_list(prompts, list, NULL);
	g_assert_cmpint(only_change(changes)->kind, ==, CLAWT_VERIFY_CHANGE_OPEN);
	g_assert_cmpstr(clawt_verify_prompt_get_decision_id(
		only_change(changes)->prompt), ==, "mxv-9");
	g_clear_pointer(&changes, g_ptr_array_unref);

	/* the same again: nothing to redraw */
	changes = clawt_verify_prompts_take_list(prompts, list, NULL);
	g_assert_cmpuint(changes->len, ==, 0);
	g_clear_pointer(&changes, g_ptr_array_unref);
	g_clear_pointer(&list, json_array_unref);

	/* the emoji arrive: the same prompt, redrawn */
	list = listing(sas, NULL);
	changes = clawt_verify_prompts_take_list(prompts, list, NULL);
	g_assert_cmpint(only_change(changes)->kind, ==,
	                CLAWT_VERIFY_CHANGE_UPDATE);
	g_assert_cmpint(clawt_verify_prompt_get_stage(
		only_change(changes)->prompt), ==, CLAWT_VERIFY_STAGE_COMPARE);
	g_clear_pointer(&changes, g_ptr_array_unref);
	g_clear_pointer(&list, json_array_unref);

	close = clawt_verify_prompts_take_settled(prompts, "mxv-9", "verified");
	g_assert_nonnull(close);
	g_assert_cmpint(close->kind, ==, CLAWT_VERIFY_CHANGE_CLOSE);
	g_assert_cmpint(close->outcome, ==, CLAWT_VERIFY_OUTCOME_VERIFIED);
	g_assert_cmpstr(close->outcome_text, ==, "Verified.");
	clawt_verify_change_free(close);
	g_assert_null(clawt_verify_prompts_get(prompts, "mxv-9"));

	/* dismissed: not reopened by the next republish */
	list = listing(other, NULL);
	changes = clawt_verify_prompts_take_list(prompts, list, NULL);
	g_assert_cmpint(only_change(changes)->kind, ==, CLAWT_VERIFY_CHANGE_OPEN);
	g_clear_pointer(&changes, g_ptr_array_unref);
	clawt_verify_prompts_dismiss(prompts, "mxv-11");
	changes = clawt_verify_prompts_take_list(prompts, list, NULL);
	g_assert_cmpuint(changes->len, ==, 0);
	g_clear_pointer(&changes, g_ptr_array_unref);
	g_assert_null(clawt_verify_prompts_take_settled(prompts, "mxv-11",
	                                                "cancelled"));
}

/*
 * The ordering a client really sees: a listing read after the card
 * closed is handled before the settled event saying it was verified.
 * The prompt waits for the event, which says "Verified.", rather than
 * saying "Ended" first.  A listing read before the close and handled
 * after the event does not open it again.  Missing from two listings,
 * it closes on its own.
 */
static void
test_a_listing_does_not_beat_the_settled_event(void)
{
	g_autoptr(ClawtVerifyPrompts) prompts = clawt_verify_prompts_new();
	g_autofree gchar *sas = card_json("mxv-12", "sas", SEVEN,
		"[\"Match\",\"Does not match\",\"Cancel\"]", NULL);
	g_autofree gchar *again = card_json("mxv-13", "ready", NULL,
		"[\"Cancel\"]", NULL);
	g_autoptr(JsonArray) with = listing(sas, NULL);
	g_autoptr(JsonArray) without = json_array_new();
	g_autoptr(JsonArray) second = listing(again, NULL);
	g_autoptr(GPtrArray) changes = NULL;
	ClawtVerifyChange *close;

	changes = clawt_verify_prompts_take_list(prompts, with, NULL);
	g_clear_pointer(&changes, g_ptr_array_unref);

	changes = clawt_verify_prompts_take_list(prompts, without, NULL);
	g_assert_cmpuint(changes->len, ==, 0);
	g_clear_pointer(&changes, g_ptr_array_unref);

	close = clawt_verify_prompts_take_settled(prompts, "mxv-12", "verified");
	g_assert_nonnull(close);
	g_assert_cmpint(close->outcome, ==, CLAWT_VERIFY_OUTCOME_VERIFIED);
	clawt_verify_change_free(close);

	/* a stale listing, handled late: settled stays settled */
	changes = clawt_verify_prompts_take_list(prompts, with, NULL);
	g_assert_cmpuint(changes->len, ==, 0);
	g_clear_pointer(&changes, g_ptr_array_unref);

	/* gone with no event at all: two listings, then Ended */
	changes = clawt_verify_prompts_take_list(prompts, second, NULL);
	g_assert_cmpint(only_change(changes)->kind, ==, CLAWT_VERIFY_CHANGE_OPEN);
	g_clear_pointer(&changes, g_ptr_array_unref);
	changes = clawt_verify_prompts_take_list(prompts, without, NULL);
	g_assert_cmpuint(changes->len, ==, 0);
	g_clear_pointer(&changes, g_ptr_array_unref);
	changes = clawt_verify_prompts_take_list(prompts, without, NULL);
	g_assert_cmpint(only_change(changes)->kind, ==, CLAWT_VERIFY_CHANGE_CLOSE);
	g_assert_cmpint(only_change(changes)->outcome, ==,
	                CLAWT_VERIFY_OUTCOME_ENDED);
}

/* A listing filtered to one agent leaves the others' prompts alone. */
static void
test_an_agent_filter_is_a_filter(void)
{
	g_autoptr(ClawtVerifyPrompts) prompts = clawt_verify_prompts_new();
	g_autofree gchar *chief = card_json("mxv-14", "ready", NULL,
		"[\"Cancel\"]", NULL);
	g_autoptr(JsonArray) list = listing(chief, NULL);
	g_autoptr(JsonArray) none = json_array_new();
	g_autoptr(GPtrArray) changes = NULL;

	changes = clawt_verify_prompts_take_list(prompts, list, "scout");
	g_assert_cmpuint(changes->len, ==, 0);
	g_clear_pointer(&changes, g_ptr_array_unref);
	changes = clawt_verify_prompts_take_list(prompts, list, "chief");
	g_assert_cmpuint(changes->len, ==, 1);
	g_clear_pointer(&changes, g_ptr_array_unref);
	changes = clawt_verify_prompts_take_list(prompts, none, "scout");
	g_clear_pointer(&changes, g_ptr_array_unref);
	changes = clawt_verify_prompts_take_list(prompts, none, "scout");
	g_assert_cmpuint(changes->len, ==, 0);
	g_assert_nonnull(clawt_verify_prompts_get(prompts, "mxv-14"));
}

int
main(int argc, char *argv[])
{
	g_test_init(&argc, &argv, NULL);

	g_test_add_func("/verify-prompt/compare-stage",
	                test_compare_stage_reads_everything);
	g_test_add_func("/verify-prompt/stages", test_stages_by_state);
	g_test_add_func("/verify-prompt/incomplete-set",
	                test_an_incomplete_set_is_no_set);
	g_test_add_func("/verify-prompt/other-cards",
	                test_other_cards_are_not_prompts);
	g_test_add_func("/verify-prompt/peer-text", test_peer_text_stays_text);
	g_test_add_func("/verify-prompt/answers", test_answers_and_replies);
	g_test_add_func("/verify-prompt/outcomes", test_outcomes);
	g_test_add_func("/verify-prompt/tracker-follows-a-flow",
	                test_the_tracker_follows_a_flow);
	g_test_add_func("/verify-prompt/listing-does-not-beat-settled",
	                test_a_listing_does_not_beat_the_settled_event);
	g_test_add_func("/verify-prompt/agent-filter",
	                test_an_agent_filter_is_a_filter);

	return g_test_run();
}
