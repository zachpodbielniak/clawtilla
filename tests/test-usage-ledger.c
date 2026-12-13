/*
 * test-usage-ledger.c - What the fleet spent, by model, by origin, by day
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * The costs are libreclaw's rows, written here through libreclaw's own
 * API exactly as test-usage.c does, so the reader is tested against the
 * schema it actually reads.  The origins are clawtilla's: classified by
 * one rule, written beside the rows, and joined back on the row id.
 */

#include <clawtilla.h>

#include <glib/gstdio.h>
#include <sqlite3.h>
#include <string.h>

#include "clawt-test-util.h"

/* For the daemon's own origin lookup and its task-source table. */
#include "core/clawt-daemon-private.h"

/* ── Helpers ─────────────────────────────────────────────────────── */

typedef struct {
	gchar *dir;
} Scratch;

static void
scratch_setup(
	Scratch *scratch
){
	scratch->dir = g_dir_make_tmp("clawt-ledger-XXXXXX", NULL);
	g_assert_nonnull(scratch->dir);
}

static void
scratch_teardown(
	Scratch *scratch
){
	if (scratch->dir != NULL)
		clawt_test_remove_tree(scratch->dir);
	g_clear_pointer(&scratch->dir, g_free);
}

/* An agent's state directory with its sessions/ directory made. */
static gchar *
make_state_dir(
	const gchar *root,
	const gchar *agent
){
	gchar *state_dir = g_build_filename(root, agent, NULL);
	g_autofree gchar *sessions = g_build_filename(state_dir, "sessions", NULL);

	g_assert_cmpint(g_mkdir_with_parents(sessions, 0700), ==, 0);
	return state_dir;
}

/* Appends one libreclaw row and returns its id. */
static gint64
add_row(
	const gchar *state_dir,
	const gchar *room,
	const gchar *channel,
	const gchar *model,
	gint64       input_tokens,
	gint64       output_tokens,
	gint64       cost_micros,
	gint64       recorded_at
){
	g_autofree gchar *db_path = clawt_usage_database_path(state_dir);
	g_autoptr(LcDatabase) db = LC_DATABASE(lc_sqlite_database_new());
	g_autoptr(GError) error = NULL;
	GPtrArray *rows;
	gint64 id = 0;
	guint i;

	g_assert_true(lc_database_open(db, db_path, &error));
	g_assert_no_error(error);
	g_assert_true(lc_database_add_token_usage(db, "key", channel, room, model,
						  model, input_tokens, output_tokens,
						  cost_micros, recorded_at, &error));
	g_assert_no_error(error);

	rows = lc_database_query_token_usage(db, NULL, NULL, 0, 0, &error);
	g_assert_no_error(error);
	for (i = 0; i < rows->len; i++) {
		LcDbTokenUsage *row = g_ptr_array_index(rows, i);

		id = MAX(id, row->id);
	}
	g_ptr_array_unref(rows);
	lc_database_close(db);

	return id;
}

static void
tag_row(
	const gchar         *state_dir,
	gint64               usage_id,
	gint64               recorded_at,
	ClawtUsageOriginKind kind,
	const gchar         *id
){
	g_autofree gchar *path = clawt_usage_ledger_path(state_dir);
	g_autoptr(ClawtUsageOrigin) origin = clawt_usage_origin_new(kind, id);
	g_autoptr(GError) error = NULL;

	g_assert_true(clawt_usage_ledger_record(path, usage_id, recorded_at, NULL,
						origin, &error));
	g_assert_no_error(error);
}

/* The group in a reply whose key is @key, or NULL. */
static JsonObject *
group_named(
	JsonObject  *reply,
	const gchar *key
){
	JsonArray *groups = json_object_get_array_member(reply, "groups");
	guint i;

	for (i = 0; i < json_array_get_length(groups); i++) {
		JsonObject *group = json_array_get_object_element(groups, i);

		if (g_strcmp0(json_object_get_string_member(group, "key"), key) == 0)
			return group;
	}

	return NULL;
}

static gint64
int_of(
	JsonObject  *object,
	const gchar *name
){
	g_assert_nonnull(object);
	return json_object_get_int_member_with_default(object, name, -999);
}

static void
expect_int(
	const gchar *given,
	const gchar *should,
	gint64       expected,
	gint64       got
){
	if (expected != got)
		g_error("given %s, should %s: expected %" G_GINT64_FORMAT
			", got %" G_GINT64_FORMAT, given, should, expected, got);
}

static void
expect_str(
	const gchar *given,
	const gchar *should,
	const gchar *expected,
	const gchar *got
){
	if (g_strcmp0(expected, got) != 0)
		g_error("given %s, should %s:\nexpected:\n%s\ngot:\n%s", given,
			should, expected != NULL ? expected : "(null)",
			got != NULL ? got : "(null)");
}

static JsonObject *
row_named(
	JsonObject  *reply,
	const gchar *member,
	const gchar *key
){
	JsonArray *rows = json_object_get_array_member(reply, member);
	guint i;

	for (i = 0; rows != NULL && i < json_array_get_length(rows); i++) {
		JsonObject *row = json_array_get_object_element(rows, i);

		if (g_strcmp0(json_object_get_string_member(row, "key"), key) == 0)
			return row;
	}

	return NULL;
}

static gint64
sum_of(
	JsonObject  *reply,
	const gchar *member,
	const gchar *name
){
	JsonArray *rows = json_object_get_array_member(reply, member);
	gint64 sum = 0;
	guint i;

	for (i = 0; rows != NULL && i < json_array_get_length(rows); i++)
		sum += int_of(json_array_get_object_element(rows, i), name);

	return sum;
}

static const gchar *const FIX_CHECKED[] = { "fix", "verification", NULL };
static const gchar *const FEATURE[] = { "feature", NULL };
static const gchar *const REVIEW[] = { "review", NULL };
static const gchar *const ROUTINE[] = { "routine", NULL };
static const gchar *const CHAT[] = { "chat", NULL };

static ClawtUsageLedger *
tag_fixture(void)
{
	ClawtUsageLedger *ledger = clawt_usage_ledger_new("tag");

	clawt_usage_ledger_add_tag_rule(ledger, "trigger:forge-pr-*", REVIEW);
	clawt_usage_ledger_add_tag_rule(ledger, "routine:*", ROUTINE);
	clawt_usage_ledger_add_tag_rule(ledger, "operator", CHAT);

	clawt_usage_ledger_add_turn(ledger, "worker", 1, "opus", "agent:chief",
				    FIX_CHECKED, 12000, 3400, 1234567);
	clawt_usage_ledger_add_turn(ledger, "checker", 1, "sonnet",
				    "agent:worker", FIX_CHECKED, 8000, 900, 333333);
	clawt_usage_ledger_add_turn(ledger, "chief", 1, "opus", "operator",
				    FEATURE, 30000, 5000, 2500001);
	clawt_usage_ledger_add_turn(ledger, "reviewer", 1, "sonnet",
				    "trigger:forge-pr-opened", NULL, 5000, 700,
				    410009);
	clawt_usage_ledger_add_turn(ledger, "chief", 1, "haiku",
				    "routine:morning", NULL, 2000, 300, 99999);
	clawt_usage_ledger_add_turn(ledger, "chief", 1, "sonnet",
				    "channel:matrix", NULL, 1500, 200, 77777);
	clawt_usage_ledger_add_turn(ledger, "chief", 1, "local", NULL, NULL,
				    100, 10, -1);

	return ledger;
}

static const gchar TAG_TABLE[] =
	"TAG                             TURNS  UNPRICED           IN          OUT         COST\n"
	"feature                             1         0        30000         5000        $2.50\n"
	"fix                                 2         0        20000         4300        $1.57\n"
	"verification                        2         0        20000         4300        $1.57\n"
	"review                              1         0         5000          700        $0.41\n"
	"routine                             1         0         2000          300        $0.10\n"
	"(a turn counts under every tag it has, so these rows overlap and do not add up to the total)\n"
	"\n"
	"TAGS                            TURNS  UNPRICED           IN          OUT         COST\n"
	"feature                             1         0        30000         5000        $2.50\n"
	"fix+verification                    2         0        20000         4300        $1.57\n"
	"review                              1         0         5000          700        $0.41\n"
	"routine                             1         0         2000          300        $0.10\n"
	"\n"
	"untagged                            2         1         1600          210        $0.08\n"
	"total                               7         1        58600        10510        $4.66\n"
	"\n"
	"1 turn has no recorded price and is not in the total -- unknown, not free.\n";

static void
test_tag_turn_counts_in_each_tag_and_once_in_its_region(void)
{
	g_autoptr(ClawtUsageLedger) ledger = tag_fixture();
	g_autoptr(JsonNode) node = clawt_usage_ledger_to_json(ledger);
	JsonObject *reply = json_node_get_object(node);
	const gchar *given = "two turns of a task tagged fix and verification";

	expect_int(given, "count both turns in the fix row", 2,
		   int_of(row_named(reply, "tags", "fix"), "turns"));
	expect_int(given, "count both turns in the verification row", 2,
		   int_of(row_named(reply, "tags", "verification"), "turns"));
	expect_int(given, "put their cost in the fix row", 1567900,
		   int_of(row_named(reply, "tags", "fix"), "cost_micros"));
	expect_int(given, "put their cost in the verification row", 1567900,
		   int_of(row_named(reply, "tags", "verification"), "cost_micros"));
	expect_int(given, "count them once, in the fix+verification region", 2,
		   int_of(row_named(reply, "groups", "fix+verification"), "turns"));
	expect_int(given, "make no fix-only region", 0,
		   row_named(reply, "groups", "fix") != NULL);
	expect_int(given, "make the tag rows overlap by their cost",
		   int_of(json_object_get_object_member(reply, "total"),
			  "cost_micros") - 77777 + 1567900,
		   sum_of(reply, "tags", "cost_micros"));
}

static void
test_tag_regions_add_up_to_the_total(void)
{
	g_autoptr(ClawtUsageLedger) ledger = tag_fixture();
	g_autoptr(JsonNode) node = clawt_usage_ledger_to_json(ledger);
	JsonObject *reply = json_node_get_object(node);
	JsonObject *total = json_object_get_object_member(reply, "total");
	g_autofree gchar *sum_label = NULL;
	g_autofree gchar *total_label = NULL;
	const gchar *given = "the fixture's seven turns, grouped by tag";

	expect_int(given, "sum its regions to the total cost to the micro",
		   int_of(total, "cost_micros"),
		   sum_of(reply, "groups", "cost_micros"));
	expect_int(given, "sum its regions to the total turns",
		   int_of(total, "turns"), sum_of(reply, "groups", "turns"));
	expect_int(given, "sum its regions to the total unpriced turns",
		   int_of(total, "unpriced_turns"),
		   sum_of(reply, "groups", "unpriced_turns"));

	sum_label = clawt_usage_format_cost(sum_of(reply, "groups", "cost_micros"));
	total_label = clawt_usage_ledger_cost_label(total);
	expect_str(given, "show the regions' sum as the total, to the cent",
		   total_label, sum_label);
	expect_str(given, "cost $4.66 in all", "$4.66", total_label);
}

static void
test_tag_rule_tags_a_trigger_turn(void)
{
	g_autoptr(ClawtUsageLedger) ledger = tag_fixture();
	g_autoptr(JsonNode) node = clawt_usage_ledger_to_json(ledger);
	JsonObject *reply = json_node_get_object(node);
	const gchar *given = "a trigger:forge-pr-opened turn with no task tags";

	expect_int(given, "be counted under review by trigger:forge-pr-*", 410009,
		   int_of(row_named(reply, "groups", "review"), "cost_micros"));

	given = "an operator turn whose task is tagged feature";
	expect_int(given, "keep its task's tag over the operator rule", 2500001,
		   int_of(row_named(reply, "groups", "feature"), "cost_micros"));
	expect_int(given, "leave the chat rule with nothing", 0,
		   row_named(reply, "groups", "chat") != NULL);
}

static void
test_tag_untagged_is_shown_and_last(void)
{
	g_autoptr(ClawtUsageLedger) ledger = tag_fixture();
	g_autoptr(JsonNode) node = clawt_usage_ledger_to_json(ledger);
	JsonObject *reply = json_node_get_object(node);
	JsonArray *groups = json_object_get_array_member(reply, "groups");
	const gchar *given = "a channel turn and a turn with no origin, no task "
			     "and no rule";

	expect_int(given, "count both as untagged", 2,
		   int_of(row_named(reply, "groups", CLAWT_USAGE_UNTAGGED),
			  "turns"));
	expect_int(given, "keep the unpriced one in sight", 1,
		   int_of(row_named(reply, "groups", CLAWT_USAGE_UNTAGGED),
			  "unpriced_turns"));
	expect_str(given, "put untagged last", CLAWT_USAGE_UNTAGGED,
		   json_object_get_string_member(
			   json_array_get_object_element(
				   groups, json_array_get_length(groups) - 1),
			   "key"));
	expect_int(given, "keep untagged out of the tag rows", 0,
		   row_named(reply, "tags", CLAWT_USAGE_UNTAGGED) != NULL);

	{
		g_autoptr(ClawtUsageLedger) tagged = clawt_usage_ledger_new("tag");
		g_autoptr(JsonNode) tagged_node = NULL;

		clawt_usage_ledger_add_turn(tagged, "a", 1, "m", "operator",
					    FEATURE, 1, 1, 500);
		tagged_node = clawt_usage_ledger_to_json(tagged);
		given = "a ledger whose every turn is tagged";
		expect_int(given, "still show untagged, at zero", 0,
			   int_of(row_named(json_node_get_object(tagged_node),
					    "groups", CLAWT_USAGE_UNTAGGED),
				  "turns"));
	}
}

static void
test_tag_table_and_csv(void)
{
	g_autoptr(ClawtUsageLedger) ledger = tag_fixture();
	g_autoptr(JsonNode) node = clawt_usage_ledger_to_json(ledger);
	JsonObject *reply = json_node_get_object(node);
	g_autofree gchar *table = clawt_usage_ledger_table(reply);
	g_autofree gchar *csv = clawt_usage_ledger_csv(reply);
	const gchar *given = "the fixture, as `clawtilla cost --by tag` prints it";

	expect_str(given, "print tags, then regions, then untagged, then the "
		   "total", TAG_TABLE, table);

	given = "the fixture, as `clawtilla cost --by tag --csv` prints it";
	expect_str(given, "print one line per region, which add up",
		   "tag,turns,unpriced_turns,input_tokens,output_tokens,cost_usd\r\n"
		   "feature,1,0,30000,5000,2.500001\r\n"
		   "fix+verification,2,0,20000,4300,1.567900\r\n"
		   "review,1,0,5000,700,0.410009\r\n"
		   "routine,1,0,2000,300,0.099999\r\n"
		   "untagged,2,1,1600,210,0.077777\r\n",
		   csv);
}

static void
test_tag_set_spelling(void)
{
	static const gchar *const messy[] = { " verification", "fix", "", "fix",
					      NULL };
	g_auto(GStrv) set = clawt_usage_tag_set_new(messy);
	g_auto(GStrv) parsed = clawt_usage_tag_set_parse("verification, fix,,fix");
	g_autofree gchar *label = clawt_usage_tag_set_label(
		(const gchar *const *)set);
	g_autofree gchar *none = clawt_usage_tag_set_label(NULL);
	g_auto(GStrv) empty = clawt_usage_tag_set_parse(" , ");
	const gchar *given = "\" verification\", \"fix\", \"\", \"fix\"";

	expect_str(given, "sort, trim and drop repeats and blanks",
		   "fix+verification", label);
	expect_int(given, "parse from a comma list to the same set", TRUE,
		   g_strv_equal((const gchar *const *)set,
				(const gchar *const *)parsed));
	expect_str("no tags", "be labelled untagged", CLAWT_USAGE_UNTAGGED, none);
	expect_int("only blanks", "be no set at all", TRUE, empty == NULL);
}

static void
test_tag_written_with_the_turn(void)
{
	Scratch scratch = { 0 };
	g_autofree gchar *state_dir = NULL;
	g_autofree gchar *path = NULL;
	g_autoptr(ClawtUsageLedger) ledger = clawt_usage_ledger_new("tag");
	g_autoptr(ClawtUsageOrigin) origin = NULL;
	g_autoptr(JsonNode) node = NULL;
	g_autoptr(GError) error = NULL;
	JsonObject *reply;
	gint64 row;
	const gchar *given = "a turn recorded with the tags fix and verification";

	scratch_setup(&scratch);
	state_dir = make_state_dir(scratch.dir, "worker");
	path = clawt_usage_ledger_path(state_dir);

	row = add_row(state_dir, "dm:chief:worker", "clawtilla", "opus",
		      10, 100, 20000, 5000);
	origin = clawt_usage_origin_new(CLAWT_USAGE_ORIGIN_AGENT, "chief");
	origin->tags = clawt_usage_tag_set_new(FIX_CHECKED);
	g_assert_true(clawt_usage_ledger_record(path, row, 5000, NULL, origin,
						&error));
	g_assert_no_error(error);
	add_row(state_dir, "nowhere", "clawtilla", "opus", 1, 1, 5, 5001);

	g_assert_true(clawt_usage_ledger_add_agent(ledger, "worker", state_dir, 0,
						   &error));
	g_assert_no_error(error);
	node = clawt_usage_ledger_to_json(ledger);
	reply = json_node_get_object(node);

	expect_int(given, "read back into its region", 20000,
		   int_of(row_named(reply, "groups", "fix+verification"),
			  "cost_micros"));
	expect_int("a turn with no ledger row", "be untagged", 5,
		   int_of(row_named(reply, "groups", CLAWT_USAGE_UNTAGGED),
			  "cost_micros"));

	scratch_teardown(&scratch);
}

/* ── The origin rule ─────────────────────────────────────────────── */

/*
 * Every kind, through the one function the daemon calls -- and the
 * label each one is grouped under, because a label is what a person
 * reads and what the CSV carries.
 */
static void
test_each_origin_kind_is_classified(void)
{
	const gchar *id = NULL;
	g_autofree gchar *label = NULL;

	/* the operator */
	g_assert_cmpint(clawt_usage_origin_classify("user", FALSE, NULL, NULL, NULL,
						    "clawtilla", &id),
			==, CLAWT_USAGE_ORIGIN_OPERATOR);
	g_assert_null(id);
	label = clawt_usage_origin_label(CLAWT_USAGE_ORIGIN_OPERATOR, id);
	g_assert_cmpstr(label, ==, "operator");
	g_clear_pointer(&label, g_free);

	/* a peer agent */
	g_assert_cmpint(clawt_usage_origin_classify("chief", TRUE, NULL, NULL, NULL,
						    "clawtilla", &id),
			==, CLAWT_USAGE_ORIGIN_AGENT);
	g_assert_cmpstr(id, ==, "chief");
	label = clawt_usage_origin_label(CLAWT_USAGE_ORIGIN_AGENT, id);
	g_assert_cmpstr(label, ==, "agent:chief");
	g_clear_pointer(&label, g_free);

	/*
	 * A routine wins over the agent that delivered its delegated work:
	 * the question is which routine costs most, and a routine that
	 * hands its job to a peer would otherwise vanish from the answer.
	 */
	g_assert_cmpint(clawt_usage_origin_classify("chief", TRUE, "task-9",
						    "morning", NULL, "clawtilla",
						    &id),
			==, CLAWT_USAGE_ORIGIN_ROUTINE);
	g_assert_cmpstr(id, ==, "morning");
	label = clawt_usage_origin_label(CLAWT_USAGE_ORIGIN_ROUTINE, id);
	g_assert_cmpstr(label, ==, "routine:morning");
	g_clear_pointer(&label, g_free);

	/* a trigger, the same way */
	g_assert_cmpint(clawt_usage_origin_classify("user", FALSE, "task-3", NULL,
						    "github-push", NULL, &id),
			==, CLAWT_USAGE_ORIGIN_TRIGGER);
	g_assert_cmpstr(id, ==, "github-push");

	/* a routine's task whose run the daemon no longer remembers */
	g_assert_cmpint(clawt_usage_origin_classify("routine", FALSE, "task-7",
						    NULL, NULL, "clawtilla", &id),
			==, CLAWT_USAGE_ORIGIN_TASK);
	g_assert_cmpstr(id, ==, "task-7");
	label = clawt_usage_origin_label(CLAWT_USAGE_ORIGIN_TASK, id);
	g_assert_cmpstr(label, ==, "task:task-7");
	g_clear_pointer(&label, g_free);

	/* the agent's own Matrix room, which clawtilla never routed */
	g_assert_cmpint(clawt_usage_origin_classify(NULL, FALSE, NULL, NULL, NULL,
						    "matrix", &id),
			==, CLAWT_USAGE_ORIGIN_CHANNEL);
	g_assert_cmpstr(id, ==, "matrix");

	/* a sender known by name only */
	g_assert_cmpint(clawt_usage_origin_classify("grok:helper", FALSE, NULL,
						    NULL, NULL, "clawtilla", &id),
			==, CLAWT_USAGE_ORIGIN_OTHER);
	g_assert_cmpstr(id, ==, "grok:helper");

	/* and nothing on record on clawtilla's own channel is not a guess */
	g_assert_cmpint(clawt_usage_origin_classify(NULL, FALSE, NULL, NULL, NULL,
						    "clawtilla", &id),
			==, CLAWT_USAGE_ORIGIN_UNKNOWN);
	g_assert_null(id);
	label = clawt_usage_origin_label(CLAWT_USAGE_ORIGIN_UNKNOWN, id);
	g_assert_cmpstr(label, ==, "untagged");
}

/* The nick is what the ledger file stores; it has to come back. */
static void
test_origin_kind_nicks_round_trip(void)
{
	gint kind;

	for (kind = (gint)CLAWT_USAGE_ORIGIN_UNKNOWN;
	     kind <= (gint)CLAWT_USAGE_ORIGIN_OTHER; kind++)
		g_assert_cmpint(clawt_usage_origin_kind_from_nick(
					clawt_usage_origin_kind_nick(
						(ClawtUsageOriginKind)kind)),
				==, kind);

	g_assert_cmpint(clawt_usage_origin_kind_from_nick("nonsense"), ==,
			CLAWT_USAGE_ORIGIN_UNKNOWN);
	g_assert_cmpint(clawt_usage_origin_kind_from_nick(NULL), ==,
			CLAWT_USAGE_ORIGIN_UNKNOWN);
}

/* ── Prices ──────────────────────────────────────────────────────── */

static void
test_unpriced_turns_are_recognised(void)
{
	/* -1 is unknown all the way through */
	g_assert_false(clawt_usage_turn_is_priced(-1, 10, 100));
	/* libreclaw's 0 for "no figure and no price table" */
	g_assert_false(clawt_usage_turn_is_priced(0, 10, 100));
	/* a real price, however small */
	g_assert_true(clawt_usage_turn_is_priced(1, 10, 100));
	/* nothing moved and nothing charged is a real zero */
	g_assert_true(clawt_usage_turn_is_priced(0, 0, 0));
}

/* ── Grouping ────────────────────────────────────────────────────── */

static void
test_group_enumeration(void)
{
	guint i;

	g_assert_cmpuint(clawt_usage_group_count(), ==, 5);
	g_assert_cmpstr(clawt_usage_group_nth(0), ==, "agent");
	g_assert_cmpstr(clawt_usage_group_label(0), ==, "Agent");
	g_assert_cmpstr(clawt_usage_group_nth(4), ==, "tag");
	g_assert_cmpstr(clawt_usage_group_label(4), ==, "Tag");

	for (i = 0; i < clawt_usage_group_count(); i++)
		g_assert_cmpint(clawt_usage_group_index(clawt_usage_group_nth(i)), ==,
				(gint)i);

	g_assert_cmpint(clawt_usage_group_index("provider"), ==, -1);
	g_assert_cmpint(clawt_usage_group_index(NULL), ==, -1);
}

/*
 * The same five turns, four ways.  Unpriced turns are counted in every
 * grouping and added to no cost, and the total agrees with the groups.
 */
static void
test_grouping_and_unpriced_handling(void)
{
	static const gchar *const bys[] = { "agent", "model", "origin", "day" };
	g_autoptr(GDateTime) day_one = g_date_time_new_local(2026, 11, 10, 9, 0, 0);
	g_autoptr(GDateTime) day_two = g_date_time_new_local(2026, 11, 11, 23, 30, 0);
	gint64 one = g_date_time_to_unix(day_one);
	gint64 two = g_date_time_to_unix(day_two);
	guint b;

	for (b = 0; b < G_N_ELEMENTS(bys); b++) {
		g_autoptr(ClawtUsageLedger) ledger = clawt_usage_ledger_new(bys[b]);
		g_autoptr(JsonNode) node = NULL;
		JsonObject *reply;
		JsonObject *total;
		JsonArray *groups;
		gint64 sum = 0;
		gint64 unpriced = 0;
		guint i;

		clawt_usage_ledger_add_turn(ledger, "chief", one, "sonnet",
					    "operator", NULL, 10, 100, 20000);
		clawt_usage_ledger_add_turn(ledger, "chief", one, "sonnet",
					    "routine:morning", NULL, 10, 100, 30000);
		clawt_usage_ledger_add_turn(ledger, "worker", two, "opus",
					    "routine:morning", NULL, 10, 100, 500000);
		/* two with no price: -1, and libreclaw's 0-with-tokens */
		clawt_usage_ledger_add_turn(ledger, "worker", two, "local",
					    NULL, NULL, 10, 100, -1);
		clawt_usage_ledger_add_turn(ledger, "worker", two, "local",
					    NULL, NULL, 10, 100, 0);

		node = clawt_usage_ledger_to_json(ledger);
		reply = json_node_get_object(node);
		total = json_object_get_object_member(reply, "total");
		groups = json_object_get_array_member(reply, "groups");

		g_assert_cmpstr(json_object_get_string_member(reply, "by"), ==, bys[b]);
		g_assert_cmpint(int_of(total, "turns"), ==, 5);
		g_assert_cmpint(int_of(total, "unpriced_turns"), ==, 2);
		/* the -1 did not subtract a micro-dollar */
		g_assert_cmpint(int_of(total, "cost_micros"), ==, 550000);

		for (i = 0; i < json_array_get_length(groups); i++) {
			JsonObject *group = json_array_get_object_element(groups, i);

			sum += int_of(group, "cost_micros");
			unpriced += int_of(group, "unpriced_turns");
		}
		g_assert_cmpint(sum, ==, 550000);
		g_assert_cmpint(unpriced, ==, 2);
	}

	/* by model: most expensive first, unpriced kept apart */
	{
		g_autoptr(ClawtUsageLedger) ledger = clawt_usage_ledger_new("model");
		g_autoptr(JsonNode) node = NULL;
		JsonObject *reply;
		JsonArray *groups;
		g_autofree gchar *cost = NULL;

		clawt_usage_ledger_add_turn(ledger, "a", one, "sonnet", NULL, NULL, 1, 1, 100);
		clawt_usage_ledger_add_turn(ledger, "a", one, "opus", NULL, NULL, 1, 1, 900);
		clawt_usage_ledger_add_turn(ledger, "a", one, "local", NULL, NULL, 1, 1, -1);
		clawt_usage_ledger_add_turn(ledger, "a", one, NULL, NULL, NULL, 1, 1, 5);

		node = clawt_usage_ledger_to_json(ledger);
		reply = json_node_get_object(node);
		groups = json_object_get_array_member(reply, "groups");

		g_assert_cmpstr(json_object_get_string_member(
					json_array_get_object_element(groups, 0), "key"),
				==, "opus");
		g_assert_cmpint(int_of(group_named(reply, "local"), "unpriced_turns"),
				==, 1);
		g_assert_cmpint(int_of(group_named(reply, "local"), "cost_micros"), ==, 0);
		g_assert_nonnull(group_named(reply, "(unknown)"));

		/* "$0.00" would say free; nobody knows */
		cost = clawt_usage_ledger_cost_label(group_named(reply, "local"));
		g_assert_cmpstr(cost, ==, "unpriced");
	}

	/* by origin: untagged rows are named, not dropped */
	{
		g_autoptr(ClawtUsageLedger) ledger = clawt_usage_ledger_new("origin");
		g_autoptr(JsonNode) node = NULL;
		JsonObject *reply;

		clawt_usage_ledger_add_turn(ledger, "a", one, "m", "routine:morning", NULL,
					    1, 1, 100);
		clawt_usage_ledger_add_turn(ledger, "b", one, "m", "routine:morning", NULL,
					    1, 1, 200);
		clawt_usage_ledger_add_turn(ledger, "a", one, "m", NULL, NULL, 1, 1, 50);

		node = clawt_usage_ledger_to_json(ledger);
		reply = json_node_get_object(node);
		g_assert_cmpint(int_of(group_named(reply, "routine:morning"),
				       "cost_micros"), ==, 300);
		g_assert_cmpint(int_of(group_named(reply, "routine:morning"), "turns"),
				==, 2);
		g_assert_cmpint(int_of(group_named(reply, "untagged"), "cost_micros"),
				==, 50);
	}

	/* by day: the person's local dates, oldest first */
	{
		g_autoptr(ClawtUsageLedger) ledger = clawt_usage_ledger_new("day");
		g_autoptr(JsonNode) node = NULL;
		JsonArray *groups;

		clawt_usage_ledger_add_turn(ledger, "a", two, "m", NULL, NULL, 1, 1, 900);
		clawt_usage_ledger_add_turn(ledger, "a", one, "m", NULL, NULL, 1, 1, 100);

		node = clawt_usage_ledger_to_json(ledger);
		groups = json_object_get_array_member(json_node_get_object(node),
						      "groups");
		g_assert_cmpuint(json_array_get_length(groups), ==, 2);
		g_assert_cmpstr(json_object_get_string_member(
					json_array_get_object_element(groups, 0), "key"),
				==, "2026-11-10");
		g_assert_cmpstr(json_object_get_string_member(
					json_array_get_object_element(groups, 1), "key"),
				==, "2026-11-11");
	}

	/* an unknown grouping is the default, not a crash */
	{
		g_autoptr(ClawtUsageLedger) ledger = clawt_usage_ledger_new("nonsense");

		g_assert_cmpstr(clawt_usage_ledger_get_by(ledger), ==, "agent");
	}
}

/* The words, which every client draws. */
static void
test_row_wording(void)
{
	g_autoptr(ClawtUsageLedger) ledger = clawt_usage_ledger_new("agent");
	g_autoptr(JsonNode) node = NULL;
	g_autofree gchar *subtitle = NULL;
	g_autofree gchar *line = NULL;
	g_autofree gchar *cost = NULL;
	JsonObject *reply;

	clawt_usage_ledger_add_turn(ledger, "chief", 1, "m", NULL, NULL, 1, 4210, 20000);
	clawt_usage_ledger_add_turn(ledger, "chief", 1, "m", NULL, NULL, 1, 0, -1);

	node = clawt_usage_ledger_to_json(ledger);
	reply = json_node_get_object(node);

	subtitle = clawt_usage_ledger_row_subtitle(group_named(reply, "chief"));
	g_assert_cmpstr(subtitle, ==,
			"2 turns \xc2\xb7 1 unpriced \xc2\xb7 4,210 tokens out");

	/* a mixed group shows what is known; the unpriced part is beside it */
	cost = clawt_usage_ledger_cost_label(group_named(reply, "chief"));
	g_assert_cmpstr(cost, ==, "$0.02");

	line = clawt_usage_ledger_unpriced_line(reply);
	g_assert_nonnull(line);
	g_assert_nonnull(strstr(line, "1 turn has no recorded price"));
	g_assert_nonnull(strstr(line, "not free"));

	/* and nothing to say when every turn has a price */
	{
		g_autoptr(ClawtUsageLedger) priced = clawt_usage_ledger_new("agent");
		g_autoptr(JsonNode) priced_node = NULL;

		clawt_usage_ledger_add_turn(priced, "chief", 1, "m", NULL, NULL, 1, 1, 5);
		priced_node = clawt_usage_ledger_to_json(priced);
		g_assert_null(clawt_usage_ledger_unpriced_line(
				      json_node_get_object(priced_node)));
	}
}

/* ── The ledger file ─────────────────────────────────────────────── */

/*
 * Costs from libreclaw's rows, origins from clawtilla's tags, joined on
 * the row id -- with the window applied to both, and a row with no tag
 * reported as untagged.
 */
static void
test_add_agent_joins_tags_to_rows(void)
{
	Scratch scratch = { 0 };
	g_autofree gchar *state_dir = NULL;
	g_autofree gchar *missing = NULL;
	g_autofree gchar *missing_db = NULL;
	g_autoptr(ClawtUsageLedger) ledger = clawt_usage_ledger_new("origin");
	g_autoptr(JsonNode) node = NULL;
	g_autoptr(GError) error = NULL;
	JsonObject *reply;
	gint64 first;
	gint64 second;

	scratch_setup(&scratch);
	state_dir = make_state_dir(scratch.dir, "chief");

	add_row(state_dir, "old", "clawtilla", "sonnet", 1, 1, 7000, 1000);
	first = add_row(state_dir, "dm:chief:user", "clawtilla", "sonnet",
			10, 100, 20000, 5000);
	second = add_row(state_dir, "routine:morning", "clawtilla", "opus",
			 10, 100, 40000, 5001);
	add_row(state_dir, "!abc:matrix", "matrix", "sonnet", 10, 100, 1000, 5002);

	tag_row(state_dir, first, 5000, CLAWT_USAGE_ORIGIN_OPERATOR, NULL);
	tag_row(state_dir, second, 5001, CLAWT_USAGE_ORIGIN_ROUTINE, "morning");

	g_assert_true(clawt_usage_ledger_add_agent(ledger, "chief", state_dir, 2000,
						   &error));
	g_assert_no_error(error);

	node = clawt_usage_ledger_to_json(ledger);
	reply = json_node_get_object(node);

	g_assert_cmpint(int_of(group_named(reply, "operator"), "cost_micros"), ==,
			20000);
	g_assert_cmpint(int_of(group_named(reply, "routine:morning"), "cost_micros"),
			==, 40000);
	g_assert_cmpint(int_of(group_named(reply, "untagged"), "turns"), ==, 1);
	/* the row before the window is in no group */
	g_assert_cmpint(int_of(json_object_get_object_member(reply, "total"),
			       "turns"), ==, 3);

	/* an agent that never ran: no history, and no file made to say so */
	missing = make_state_dir(scratch.dir, "never");
	missing_db = clawt_usage_database_path(missing);
	g_assert_true(clawt_usage_ledger_add_agent(ledger, "never", missing, 0,
						   &error));
	g_assert_no_error(error);
	g_assert_false(g_file_test(missing_db, G_FILE_TEST_EXISTS));

	scratch_teardown(&scratch);
}

/*
 * A ledger file written before a column existed is brought up to date
 * rather than refused, and a second tag for a row replaces the first.
 */
static void
test_ledger_migrates_additively(void)
{
	Scratch scratch = { 0 };
	g_autofree gchar *state_dir = NULL;
	g_autofree gchar *path = NULL;
	g_autoptr(ClawtUsageOrigin) origin = NULL;
	g_autoptr(GError) error = NULL;
	sqlite3 *db = NULL;
	sqlite3_stmt *stmt = NULL;
	gint columns = 0;

	scratch_setup(&scratch);
	state_dir = make_state_dir(scratch.dir, "chief");
	path = clawt_usage_ledger_path(state_dir);

	/* the oldest shape: the key columns and nothing else */
	g_assert_cmpint(sqlite3_open(path, &db), ==, SQLITE_OK);
	g_assert_cmpint(sqlite3_exec(db,
				     "CREATE TABLE turn_origin (usage_id INTEGER"
				     " PRIMARY KEY, recorded_at INTEGER NOT NULL,"
				     " origin_kind TEXT NOT NULL)",
				     NULL, NULL, NULL), ==, SQLITE_OK);
	sqlite3_close(db);
	db = NULL;

	origin = clawt_usage_origin_new(CLAWT_USAGE_ORIGIN_AGENT, "chief");
	origin->sender = g_strdup("chief");
	origin->task_id = g_strdup("t-1");
	origin->provider = g_strdup("claude-code");
	origin->model = g_strdup("opus");
	origin->tags = g_strsplit("fix,verification", ",", -1);
	origin->turn = g_strdup("turn-migrate");
	g_assert_true(clawt_usage_ledger_record(path, 1, 10, "room", origin, &error));
	g_assert_no_error(error);

	/* replaced, not duplicated */
	g_assert_true(clawt_usage_ledger_record(path, 1, 10, "room", origin, &error));
	g_assert_no_error(error);

	g_assert_cmpint(sqlite3_open(path, &db), ==, SQLITE_OK);
	g_assert_cmpint(sqlite3_prepare_v2(db, "PRAGMA table_info(turn_origin)", -1,
					   &stmt, NULL), ==, SQLITE_OK);
	while (sqlite3_step(stmt) == SQLITE_ROW)
		columns++;
	sqlite3_finalize(stmt);
	g_assert_cmpint(columns, ==, 11);

	g_assert_cmpint(sqlite3_prepare_v2(db,
					   "SELECT count(*), provider, task_id, tags, turn_id"
					   " FROM turn_origin", -1, &stmt, NULL),
			==, SQLITE_OK);
	g_assert_cmpint(sqlite3_step(stmt), ==, SQLITE_ROW);
	g_assert_cmpint(sqlite3_column_int(stmt, 0), ==, 1);
	g_assert_cmpstr((const gchar *)sqlite3_column_text(stmt, 1), ==,
			"claude-code");
	g_assert_cmpstr((const gchar *)sqlite3_column_text(stmt, 2), ==, "t-1");
	g_assert_cmpstr((const gchar *)sqlite3_column_text(stmt, 3), ==,
			"fix,verification");
	g_assert_cmpstr((const gchar *)sqlite3_column_text(stmt, 4), ==,
			"turn-migrate");
	sqlite3_finalize(stmt);
	sqlite3_close(db);

	scratch_teardown(&scratch);
}

/* What the tagger saw, and what it answers. */
typedef struct {
	guint  calls;
	gchar *room;
	gchar *channel;
} Tagger;

static ClawtUsageOrigin *
tag_as_operator(
	const gchar *agent_id,
	const gchar *room,
	const gchar *channel,
	gpointer     user_data
){
	Tagger *tagger = user_data;

	tagger->calls++;
	g_free(tagger->room);
	g_free(tagger->channel);
	tagger->room = g_strdup(room);
	tagger->channel = g_strdup(channel);

	return clawt_usage_origin_new(CLAWT_USAGE_ORIGIN_OPERATOR, NULL);
}

/*
 * The drain tags each new turn once, with the room libreclaw recorded,
 * and leaves history from before the baseline untagged -- it began
 * under a daemon that did not see it start.
 */
static void
test_drain_tags_new_turns_only(void)
{
	Scratch scratch = { 0 };
	g_autofree gchar *state_dir = NULL;
	g_autofree gchar *db_path = NULL;
	g_autoptr(ClawtUsage) usage = clawt_usage_new();
	g_autoptr(ClawtUsageLedger) ledger = clawt_usage_ledger_new("origin");
	g_autoptr(JsonNode) node = NULL;
	g_autoptr(GError) error = NULL;
	Tagger tagger = { 0, NULL, NULL };
	JsonObject *reply;

	scratch_setup(&scratch);
	state_dir = make_state_dir(scratch.dir, "chief");
	db_path = clawt_usage_database_path(state_dir);

	add_row(state_dir, "before", "clawtilla", "sonnet", 1, 1, 9000, 100);
	g_assert_true(clawt_usage_prime(usage, "chief", db_path, &error));
	g_assert_no_error(error);

	add_row(state_dir, "dm:chief:user", "clawtilla", "sonnet", 1, 1, 2000, 200);
	g_assert_cmpint(clawt_usage_drain_tagged(usage, "chief", db_path,
						 tag_as_operator, &tagger), ==, 2000);
	g_assert_cmpuint(tagger.calls, ==, 1);
	g_assert_cmpstr(tagger.room, ==, "dm:chief:user");
	g_assert_cmpstr(tagger.channel, ==, "clawtilla");

	/* nothing new: nothing tagged again */
	g_assert_cmpint(clawt_usage_drain_tagged(usage, "chief", db_path,
						 tag_as_operator, &tagger), ==, 0);
	g_assert_cmpuint(tagger.calls, ==, 1);

	g_assert_true(clawt_usage_ledger_add_agent(ledger, "chief", state_dir, 0,
						   &error));
	g_assert_no_error(error);
	node = clawt_usage_ledger_to_json(ledger);
	reply = json_node_get_object(node);
	g_assert_cmpint(int_of(group_named(reply, "operator"), "cost_micros"), ==,
			2000);
	g_assert_cmpint(int_of(group_named(reply, "untagged"), "cost_micros"), ==,
			9000);

	g_free(tagger.room);
	g_free(tagger.channel);
	scratch_teardown(&scratch);
}

/*
 * VENTURE #212: a tag is queued, not written, on the caller's thread.
 * With the writer made slow (50 ms a row, a loaded disk) queueing forty
 * tags returns at once; flushing lands every one, and in the order they
 * were queued -- the second tag for the same row is the one kept.
 */
static void
test_queued_tags_do_not_block_and_keep_order(void)
{
	Scratch scratch = { 0 };
	g_autofree gchar *state_dir = NULL;
	g_autofree gchar *path = NULL;
	sqlite3 *db = NULL;
	sqlite3_stmt *stmt = NULL;
	gint64 started;
	gint64 queued;
	guint i;

	scratch_setup(&scratch);
	state_dir = make_state_dir(scratch.dir, "chief");
	path = clawt_usage_ledger_path(state_dir);

	clawt_usage_ledger_set_write_delay(50);
	started = g_get_monotonic_time();
	for (i = 1; i <= 40; i++) {
		g_autoptr(ClawtUsageOrigin) origin = clawt_usage_origin_new(
			CLAWT_USAGE_ORIGIN_OPERATOR, NULL);
		g_autofree gchar *room = g_strdup_printf("room-%u", i);

		clawt_usage_ledger_record_queued(path, i, 1000 + i, room, origin);
	}
	/* The same row again: written after the first, so it wins. */
	{
		g_autoptr(ClawtUsageOrigin) origin = clawt_usage_origin_new(
			CLAWT_USAGE_ORIGIN_OPERATOR, NULL);

		clawt_usage_ledger_record_queued(path, 7, 1007, "room-7-again",
		                                 origin);
	}
	queued = g_get_monotonic_time() - started;
	g_test_message("queued 41 tags in %" G_GINT64_FORMAT " us", queued);
	g_assert_cmpint(queued, <, 500 * 1000);

	clawt_usage_ledger_flush();
	clawt_usage_ledger_set_write_delay(0);
	g_assert_cmpint(g_get_monotonic_time() - started, >=, 40 * 50 * 1000);

	g_assert_cmpint(sqlite3_open(path, &db), ==, SQLITE_OK);
	g_assert_cmpint(sqlite3_prepare_v2(db,
		"SELECT COUNT(*), (SELECT room FROM turn_origin WHERE usage_id = 7)"
		" FROM turn_origin", -1, &stmt, NULL), ==, SQLITE_OK);
	g_assert_cmpint(sqlite3_step(stmt), ==, SQLITE_ROW);
	g_assert_cmpint(sqlite3_column_int(stmt, 0), ==, 40);
	g_assert_cmpstr((const gchar *)sqlite3_column_text(stmt, 1), ==,
	                "room-7-again");
	sqlite3_finalize(stmt);
	sqlite3_close(db);

	scratch_teardown(&scratch);
}

/* ── CSV ─────────────────────────────────────────────────────────── */

static void
test_csv_cells_are_quoted_and_neutralised(void)
{
	static const struct {
		const gchar *in;
		const gchar *out;
	} cases[] = {
		{ "sonnet",            "sonnet" },
		{ NULL,                "" },
		{ "",                  "" },
		{ "a,b",               "\"a,b\"" },
		{ "say \"hi\"",        "\"say \"\"hi\"\"\"" },
		{ "two\nlines",        "\"two\nlines\"" },
		{ " padded",           "\" padded\"" },
		/* each opener a spreadsheet would evaluate */
		{ "=1+1",              "'=1+1" },
		{ "+cmd",              "'+cmd" },
		{ "-2",                "'-2" },
		{ "@SUM(A1)",          "'@SUM(A1)" },
		{ "\tx",               "'\tx" },
		{ "\rx",               "\"'\rx\"" },
		/* neutralised first, then quoted, with the quote doubled */
		{ "=HYPERLINK(\"x\",\"y\")", "\"'=HYPERLINK(\"\"x\"\",\"\"y\"\")\"" },
		/* not an opener anywhere but the start */
		{ "a=b",               "a=b" }
	};
	guint i;

	for (i = 0; i < G_N_ELEMENTS(cases); i++) {
		g_autofree gchar *cell = clawt_usage_csv_cell(cases[i].in);

		g_assert_cmpstr(cell, ==, cases[i].out);
	}
}

static void
test_csv_document(void)
{
	g_autoptr(ClawtUsageLedger) ledger = clawt_usage_ledger_new("model");
	g_autoptr(JsonNode) node = NULL;
	g_autofree gchar *csv = NULL;
	g_autofree gchar *name = NULL;
	g_autoptr(GDateTime) when = g_date_time_new_local(2026, 11, 14, 12, 0, 0);
	JsonObject *reply;

	clawt_usage_ledger_add_turn(ledger, "a", 1, "=evil()", NULL, NULL, 3, 4, 1230000);
	clawt_usage_ledger_add_turn(ledger, "a", 1, "local,model", NULL, NULL, 5, 6, -1);

	node = clawt_usage_ledger_to_json(ledger);
	reply = json_node_get_object(node);
	csv = clawt_usage_ledger_csv(reply);

	/*
	 * Exact dollars from integer micro-dollars; an empty cost for the
	 * group nobody priced; CRLF; no total line to double a sum.
	 */
	g_assert_cmpstr(csv, ==,
			"model,turns,unpriced_turns,input_tokens,output_tokens,cost_usd\r\n"
			"'=evil(),1,0,3,4,1.230000\r\n"
			"\"local,model\",1,1,5,6,\r\n");

	name = clawt_usage_ledger_csv_name(reply, g_date_time_to_unix(when));
	g_assert_cmpstr(name, ==, "clawtilla-spending-by-model-2026-11-14.csv");
}

static void
test_ledger_payload(void)
{
	g_autoptr(JsonNode) payload = clawt_usage_ledger_payload(42, "origin",
								 "chief");
	g_autoptr(JsonNode) fallback = clawt_usage_ledger_payload(0, "bogus", NULL);
	JsonObject *object = json_node_get_object(payload);

	g_assert_cmpint(json_object_get_int_member(object, "since"), ==, 42);
	g_assert_cmpstr(json_object_get_string_member(object, "by"), ==, "origin");
	g_assert_cmpstr(json_object_get_string_member(object, "agent"), ==, "chief");

	object = json_node_get_object(fallback);
	g_assert_cmpstr(json_object_get_string_member(object, "by"), ==, "agent");
	g_assert_false(json_object_has_member(object, "agent"));

	{
		g_autoptr(JsonNode) cross = clawt_usage_ledger_payload(0, "agent,tag",
								      NULL);

		object = json_node_get_object(cross);
		g_assert_cmpstr(json_object_get_string_member(object, "by"), ==,
				"agent,tag");
	}
}

/* ── By day and a second dimension: the Spend page's trend ───────── */

static const gchar *const FIX[] = { "fix", NULL };

/*
 * Six turns over two days, three days apart, so a day with none sits
 * between them:
 *
 *   Dec 1  worker  fix+verification   $1.00
 *          chief   feature            $2.00
 *          chief   (channel, no rule) $0.50   untagged
 *   Dec 3  worker  fix                $0.25
 *          chief   feature            unpriced (-1)
 *          reviewer (trigger:forge-pr-7, rule) $0.40  review
 *
 * Every turn is 100 tokens in and 10 out.
 */
static ClawtUsageLedger *
daily_fixture(
	const gchar *by
){
	ClawtUsageLedger *ledger = clawt_usage_ledger_new(by);
	g_autoptr(GDateTime) dec1 = g_date_time_new_local(2026, 12, 1, 10, 0, 0);
	g_autoptr(GDateTime) dec3 = g_date_time_new_local(2026, 12, 3, 10, 0, 0);
	gint64 one = g_date_time_to_unix(dec1);
	gint64 three = g_date_time_to_unix(dec3);

	clawt_usage_ledger_add_tag_rule(ledger, "trigger:forge-pr-*", REVIEW);

	clawt_usage_ledger_add_turn(ledger, "worker", one, "opus", "agent:chief",
				    FIX_CHECKED, 100, 10, 1000000);
	clawt_usage_ledger_add_turn(ledger, "chief", one, "opus", "operator",
				    FEATURE, 100, 10, 2000000);
	clawt_usage_ledger_add_turn(ledger, "chief", one, "sonnet",
				    "channel:matrix", NULL, 100, 10, 500000);
	clawt_usage_ledger_add_turn(ledger, "worker", three, "sonnet",
				    "agent:chief", FIX, 100, 10, 250000);
	clawt_usage_ledger_add_turn(ledger, "chief", three, "local", "operator",
				    FEATURE, 100, 10, -1);
	clawt_usage_ledger_add_turn(ledger, "reviewer", three, "sonnet",
				    "trigger:forge-pr-7", NULL, 100, 10, 400000);

	return ledger;
}

/*
 * The reply, whole: the window's tags most expensive first (a turn in
 * each of its tags, untagged among them), then each day that had turns,
 * oldest first -- Dec 2 had none and is not there -- with its total
 * (each turn once) and its tags.
 */
static const gchar DAY_TAG_REPLY[] =
	"{\"by\":\"day,tag\","
	"\"groups\":["
	"{\"key\":\"feature\",\"turns\":2,\"unpriced_turns\":1,\"input_tokens\":200,\"output_tokens\":20,\"cost_micros\":2000000},"
	"{\"key\":\"fix\",\"turns\":2,\"unpriced_turns\":0,\"input_tokens\":200,\"output_tokens\":20,\"cost_micros\":1250000},"
	"{\"key\":\"verification\",\"turns\":1,\"unpriced_turns\":0,\"input_tokens\":100,\"output_tokens\":10,\"cost_micros\":1000000},"
	"{\"key\":\"untagged\",\"turns\":1,\"unpriced_turns\":0,\"input_tokens\":100,\"output_tokens\":10,\"cost_micros\":500000},"
	"{\"key\":\"review\",\"turns\":1,\"unpriced_turns\":0,\"input_tokens\":100,\"output_tokens\":10,\"cost_micros\":400000}],"
	"\"days\":["
	"{\"key\":\"2026-12-01\","
	"\"total\":{\"turns\":3,\"unpriced_turns\":0,\"input_tokens\":300,\"output_tokens\":30,\"cost_micros\":3500000},"
	"\"groups\":["
	"{\"key\":\"feature\",\"turns\":1,\"unpriced_turns\":0,\"input_tokens\":100,\"output_tokens\":10,\"cost_micros\":2000000},"
	"{\"key\":\"fix\",\"turns\":1,\"unpriced_turns\":0,\"input_tokens\":100,\"output_tokens\":10,\"cost_micros\":1000000},"
	"{\"key\":\"verification\",\"turns\":1,\"unpriced_turns\":0,\"input_tokens\":100,\"output_tokens\":10,\"cost_micros\":1000000},"
	"{\"key\":\"untagged\",\"turns\":1,\"unpriced_turns\":0,\"input_tokens\":100,\"output_tokens\":10,\"cost_micros\":500000}]},"
	"{\"key\":\"2026-12-03\","
	"\"total\":{\"turns\":3,\"unpriced_turns\":1,\"input_tokens\":300,\"output_tokens\":30,\"cost_micros\":650000},"
	"\"groups\":["
	"{\"key\":\"review\",\"turns\":1,\"unpriced_turns\":0,\"input_tokens\":100,\"output_tokens\":10,\"cost_micros\":400000},"
	"{\"key\":\"fix\",\"turns\":1,\"unpriced_turns\":0,\"input_tokens\":100,\"output_tokens\":10,\"cost_micros\":250000},"
	"{\"key\":\"feature\",\"turns\":1,\"unpriced_turns\":1,\"input_tokens\":100,\"output_tokens\":10,\"cost_micros\":0}]}],"
	"\"total\":{\"turns\":6,\"unpriced_turns\":1,\"input_tokens\":600,\"output_tokens\":60,\"cost_micros\":4150000}}";

static const gchar DAY_AGENT_REPLY[] =
	"{\"by\":\"day,agent\","
	"\"groups\":["
	"{\"key\":\"chief\",\"turns\":3,\"unpriced_turns\":1,\"input_tokens\":300,\"output_tokens\":30,\"cost_micros\":2500000},"
	"{\"key\":\"worker\",\"turns\":2,\"unpriced_turns\":0,\"input_tokens\":200,\"output_tokens\":20,\"cost_micros\":1250000},"
	"{\"key\":\"reviewer\",\"turns\":1,\"unpriced_turns\":0,\"input_tokens\":100,\"output_tokens\":10,\"cost_micros\":400000}],"
	"\"days\":["
	"{\"key\":\"2026-12-01\","
	"\"total\":{\"turns\":3,\"unpriced_turns\":0,\"input_tokens\":300,\"output_tokens\":30,\"cost_micros\":3500000},"
	"\"groups\":["
	"{\"key\":\"chief\",\"turns\":2,\"unpriced_turns\":0,\"input_tokens\":200,\"output_tokens\":20,\"cost_micros\":2500000},"
	"{\"key\":\"worker\",\"turns\":1,\"unpriced_turns\":0,\"input_tokens\":100,\"output_tokens\":10,\"cost_micros\":1000000}]},"
	"{\"key\":\"2026-12-03\","
	"\"total\":{\"turns\":3,\"unpriced_turns\":1,\"input_tokens\":300,\"output_tokens\":30,\"cost_micros\":650000},"
	"\"groups\":["
	"{\"key\":\"reviewer\",\"turns\":1,\"unpriced_turns\":0,\"input_tokens\":100,\"output_tokens\":10,\"cost_micros\":400000},"
	"{\"key\":\"worker\",\"turns\":1,\"unpriced_turns\":0,\"input_tokens\":100,\"output_tokens\":10,\"cost_micros\":250000},"
	"{\"key\":\"chief\",\"turns\":1,\"unpriced_turns\":1,\"input_tokens\":100,\"output_tokens\":10,\"cost_micros\":0}]}],"
	"\"total\":{\"turns\":6,\"unpriced_turns\":1,\"input_tokens\":600,\"output_tokens\":60,\"cost_micros\":4150000}}";

static const gchar DAY_TAG_TABLE[] =
	"DAY                             TURNS  UNPRICED           IN          OUT         COST\n"
	"2026-12-01                          3         0          300           30        $3.50\n"
	"  feature                           1         0          100           10        $2.00\n"
	"  fix                               1         0          100           10        $1.00\n"
	"  verification                      1         0          100           10        $1.00\n"
	"  untagged                          1         0          100           10        $0.50\n"
	"2026-12-03                          3         1          300           30        $0.65\n"
	"  review                            1         0          100           10        $0.40\n"
	"  fix                               1         0          100           10        $0.25\n"
	"  feature                           1         1          100           10     unpriced\n"
	"(a tag line counts the whole turn, so a day's tag lines overlap; the day row is the turn once)\n"
	"total                               6         1          600           60        $4.15\n"
	"\n"
	"1 turn has no recorded price and is not in the total -- unknown, not free.\n";

static void
test_day_tag_reply(void)
{
	g_autoptr(ClawtUsageLedger) ledger = daily_fixture("day,tag");
	g_autoptr(JsonNode) node = clawt_usage_ledger_to_json(ledger);
	g_autofree gchar *text = json_to_string(node, FALSE);
	JsonObject *reply = json_node_get_object(node);
	g_autofree gchar *table = clawt_usage_ledger_table(reply);
	g_autofree gchar *csv = clawt_usage_ledger_csv(reply);
	g_autofree gchar *name = clawt_usage_ledger_csv_name(reply, 0);
	const gchar *given = "the six turns over Dec 1 and Dec 3, by day,tag";

	expect_str(given, "answer the window's tags and each day's", DAY_TAG_REPLY,
		   text);
	expect_int(given, "count the day's turns once in its total", 3,
		   int_of(json_object_get_object_member(json_array_get_object_element(
			   json_object_get_array_member(reply, "days"), 0), "total"),
			  "turns"));
	expect_int(given, "have no Dec 2: a day with no turns is not in the reply",
		   2, json_array_get_length(json_object_get_array_member(reply,
									 "days")));
	expect_str(given, "print each day, then its tags", DAY_TAG_TABLE, table);
	expect_str(given, "write a line per day per tag",
		   "day,tag,turns,unpriced_turns,input_tokens,output_tokens,cost_usd\r\n"
		   "2026-12-01,feature,1,0,100,10,2.000000\r\n"
		   "2026-12-01,fix,1,0,100,10,1.000000\r\n"
		   "2026-12-01,verification,1,0,100,10,1.000000\r\n"
		   "2026-12-01,untagged,1,0,100,10,0.500000\r\n"
		   "2026-12-03,review,1,0,100,10,0.400000\r\n"
		   "2026-12-03,fix,1,0,100,10,0.250000\r\n"
		   "2026-12-03,feature,1,1,100,10,\r\n",
		   csv);
	g_assert_true(g_str_has_prefix(name, "clawtilla-spending-by-day-tag-"));

	{
		g_autoptr(ClawtUsageLedger) empty = clawt_usage_ledger_new("day,tag");
		g_autoptr(JsonNode) none = clawt_usage_ledger_to_json(empty);
		g_autofree gchar *none_text = json_to_string(none, FALSE);

		given = "a day,tag ledger with no turns";
		expect_str(given, "have no untagged series of nothing",
			   "{\"by\":\"day,tag\",\"groups\":[],\"days\":[],"
			   "\"total\":{\"turns\":0,\"unpriced_turns\":0,"
			   "\"input_tokens\":0,\"output_tokens\":0,\"cost_micros\":0}}",
			   none_text);
	}
}

static void
test_day_agent_reply(void)
{
	g_autoptr(ClawtUsageLedger) ledger = daily_fixture("day,agent");
	g_autoptr(JsonNode) node = clawt_usage_ledger_to_json(ledger);
	g_autofree gchar *text = json_to_string(node, FALSE);
	g_autofree gchar *csv = clawt_usage_ledger_csv(json_node_get_object(node));
	const gchar *given = "the six turns over Dec 1 and Dec 3, by day,agent";

	expect_str(given, "answer the window's agents and each day's",
		   DAY_AGENT_REPLY, text);
	expect_str(given, "write a line per day per agent",
		   "day,agent,turns,unpriced_turns,input_tokens,output_tokens,cost_usd\r\n"
		   "2026-12-01,chief,2,0,200,20,2.500000\r\n"
		   "2026-12-01,worker,1,0,100,10,1.000000\r\n"
		   "2026-12-03,reviewer,1,0,100,10,0.400000\r\n"
		   "2026-12-03,worker,1,0,100,10,0.250000\r\n"
		   "2026-12-03,chief,1,1,100,10,\r\n",
		   csv);
}

/* Which groupings exist, and which need each turn's tags. */
static void
test_by_values(void)
{
	static const gchar *const known[] = {
		"agent", "model", "origin", "day", "tag", "agent,tag", "day,tag",
		"day,agent", NULL
	};
	static const gchar *const unknown[] = {
		"", "provider", "tag,agent", "day,model", "day,origin", "Day,tag", NULL
	};
	guint i;

	for (i = 0; known[i] != NULL; i++) {
		g_autoptr(ClawtUsageLedger) ledger = clawt_usage_ledger_new(known[i]);
		g_autoptr(JsonNode) payload = clawt_usage_ledger_payload(0, known[i],
									 NULL);

		expect_int(known[i], "be a grouping", 1,
			   clawt_usage_ledger_by_is_known(known[i]));
		expect_str(known[i], "be kept as asked", known[i],
			   clawt_usage_ledger_get_by(ledger));
		expect_str(known[i], "be sent as asked", known[i],
			   json_object_get_string_member(json_node_get_object(payload),
							 "by"));
	}
	for (i = 0; unknown[i] != NULL; i++)
		expect_int(unknown[i], "not be a grouping", 0,
			   clawt_usage_ledger_by_is_known(unknown[i]));
	expect_int("NULL", "not be a grouping", 0,
		   clawt_usage_ledger_by_is_known(NULL));

	expect_int("tag", "read tags", 1, clawt_usage_ledger_by_reads_tags("tag"));
	expect_int("agent,tag", "read tags", 1,
		   clawt_usage_ledger_by_reads_tags("agent,tag"));
	expect_int("day,tag", "read tags", 1,
		   clawt_usage_ledger_by_reads_tags("day,tag"));
	expect_int("day,agent", "not read tags", 0,
		   clawt_usage_ledger_by_reads_tags("day,agent"));
	expect_int("day", "not read tags", 0, clawt_usage_ledger_by_reads_tags("day"));
}

/* ── Through the daemon ──────────────────────────────────────────── */

typedef struct {
	gchar        *dir;
	gchar        *config_path;
	ClawtDaemon  *daemon;
	GMainContext *context;
} DaemonFixture;

static void
daemon_setup(
	DaemonFixture *fixture
){
	g_autofree gchar *yaml = NULL;
	g_autoptr(GError) error = NULL;
	gboolean started;

	fixture->dir = g_dir_make_tmp("clawt-ledger-daemon-XXXXXX", NULL);
	fixture->config_path = g_build_filename(fixture->dir, "config.yaml", NULL);

	/* every path the daemon would otherwise take from $HOME, pinned */
	yaml = g_strdup_printf(
		"daemon:\n"
		"  tailscale: false\n"
		"  state_dir: \"%s/state\"\n"
		"  socket: \"%s/daemon.sock\"\n"
		"  automation_dir: \"%s/pods\"\n"
		"skills:\n  dir: \"%s/skills\"\n"
		"agents:\n"
		"  - id: chief\n"
		"  - id: worker\n"
		"routines:\n"
		"  - id: morning\n"
		"    agent: chief\n"
		"    instructions: \"brief me\"\n"
		"    schedule: manual\n"
		"cost:\n"
		"  tag_rules:\n"
		"    - origin: \"trigger:forge-pr-*\"\n"
		"      tags: [review]\n"
		"defaults:\n  workspace_root: \"%s/agents\"\n",
		fixture->dir, fixture->dir, fixture->dir, fixture->dir, fixture->dir);
	g_file_set_contents(fixture->config_path, yaml, -1, &error);
	g_assert_no_error(error);

	fixture->context = g_main_context_new();
	fixture->daemon = clawt_daemon_new(fixture->config_path, fixture->context);
	started = clawt_daemon_start(fixture->daemon, &error);
	g_assert_no_error(error);
	g_assert_true(started);
}

static void
daemon_teardown(
	DaemonFixture *fixture
){
	if (fixture->daemon != NULL) {
		clawt_daemon_stop(fixture->daemon);
		clawt_test_daemon_stopped();
		g_clear_object(&fixture->daemon);
	}

	/* a stopped listener finishes on the next iteration */
	if (fixture->context != NULL)
		while (g_main_context_iteration(fixture->context, FALSE))
			;

	g_clear_pointer(&fixture->context, g_main_context_unref);
	if (fixture->dir != NULL)
		clawt_test_remove_tree(fixture->dir);
	g_clear_pointer(&fixture->dir, g_free);
	g_clear_pointer(&fixture->config_path, g_free);
}

static JsonNode *
daemon_request(
	DaemonFixture *fixture,
	const gchar   *kind,
	const gchar   *payload_json
){
	g_autoptr(JsonNode) frame = clawt_ipc_request_new(kind, "t1");
	g_autoptr(JsonParser) parser = json_parser_new();

	g_assert_true(json_parser_load_from_data(parser, payload_json, -1, NULL));
	clawt_ipc_frame_set_payload(frame,
				    json_node_copy(json_parser_get_root(parser)));

	return clawt_daemon_handle_request(fixture->daemon, frame);
}

/* The label the daemon gives a turn in @room of @agent_id. */
static gchar *
daemon_label(
	DaemonFixture *fixture,
	const gchar   *agent_id,
	const gchar   *room,
	const gchar   *channel
){
	g_autoptr(ClawtUsageOrigin) origin = clawt_daemon_usage_origin(
		fixture->daemon, agent_id, room, channel);

	return clawt_usage_origin_label(origin->kind, origin->id);
}

/*
 * Each origin kind, from the turn state the daemon actually keeps --
 * with two agents and two rooms, since a turn table read by the wrong
 * key looks right with one of each.
 */
static void
test_daemon_tags_each_origin_from_turn_state(void)
{
	DaemonFixture fixture = { 0 };
	g_autoptr(JsonNode) ran = NULL;
	ClawtAgent *chief;
	ClawtAgent *worker;
	ClawtTask *child;
	const gchar *routine_task;
	gchar *label;

	daemon_setup(&fixture);
	chief = clawt_agent_manager_get(fixture.daemon->agents, "chief");
	worker = clawt_agent_manager_get(fixture.daemon->agents, "worker");
	g_assert_nonnull(chief);
	g_assert_nonnull(worker);

	/* the operator, in their room */
	clawt_agent_deliver_turn(chief, "dm:chief:user", 0, TRUE, "user", NULL);
	clawt_agent_note_typing(chief, "dm:chief:user", TRUE);
	label = daemon_label(&fixture, "chief", "dm:chief:user", "clawtilla");
	g_assert_cmpstr(label, ==, "operator");
	g_free(label);

	/* a peer, in another room of the same agent */
	clawt_agent_deliver_turn(chief, "dm:chief:worker", 1, TRUE, "worker", NULL);
	clawt_agent_note_typing(chief, "dm:chief:worker", TRUE);
	label = daemon_label(&fixture, "chief", "dm:chief:worker", "clawtilla");
	g_assert_cmpstr(label, ==, "agent:worker");
	g_free(label);

	/* and the first room still answers for itself, not for the last */
	label = daemon_label(&fixture, "chief", "dm:chief:user", "clawtilla");
	g_assert_cmpstr(label, ==, "operator");
	g_free(label);

	/* a routine's run, through the frame a client sends */
	ran = daemon_request(&fixture, "routine.run", "{\"id\":\"morning\"}");
	g_assert_false(clawt_ipc_frame_is_error(ran));
	routine_task = clawt_ipc_payload_string(clawt_ipc_frame_get_payload(ran),
						"task");
	g_assert_nonnull(routine_task);

	clawt_agent_deliver_turn(chief, "dm:chief:user", 0, TRUE, "user",
				 routine_task);
	clawt_agent_note_typing(chief, "dm:chief:user", FALSE);
	clawt_agent_note_typing(chief, "dm:chief:user", TRUE);
	label = daemon_label(&fixture, "chief", "dm:chief:user", "clawtilla");
	g_assert_cmpstr(label, ==, "routine:morning");
	g_free(label);

	/* work the routine handed on is still the routine's bill */
	child = clawt_task_manager_create(fixture.daemon->tasks, "chief", "worker",
					  "do the part", routine_task, NULL);
	g_assert_nonnull(child);
	clawt_agent_deliver_turn(worker, "dm:chief:worker", 1, TRUE, "chief",
				 clawt_task_get_id(child));
	clawt_agent_note_typing(worker, "dm:chief:worker", TRUE);
	label = daemon_label(&fixture, "worker", "dm:chief:worker", "clawtilla");
	g_assert_cmpstr(label, ==, "routine:morning");
	g_free(label);

	/* a trigger's run, noted where run_trigger() notes it */
	{
		ClawtTask *fired = clawt_task_manager_create(
			fixture.daemon->tasks, "trigger", "worker", "on push", NULL,
			NULL);

		clawt_daemon_note_task_source(fixture.daemon,
					      clawt_task_get_id(fired),
					      CLAWT_USAGE_ORIGIN_TRIGGER, "push");
		clawt_agent_deliver_turn(worker, "trigger:push", 0, TRUE, "trigger",
					 clawt_task_get_id(fired));
		clawt_agent_note_typing(worker, "trigger:push", TRUE);
		label = daemon_label(&fixture, "worker", "trigger:push", "clawtilla");
		g_assert_cmpstr(label, ==, "trigger:push");
		g_free(label);
	}

	/* a task whose run is not on record names the task */
	{
		ClawtTask *orphan = clawt_task_manager_create(
			fixture.daemon->tasks, "routine", "worker", "x", NULL, NULL);
		g_autofree gchar *expected = g_strdup_printf(
			"task:%s", clawt_task_get_id(orphan));

		clawt_agent_deliver_turn(worker, "routine:gone", 0, TRUE, "routine",
					 clawt_task_get_id(orphan));
		clawt_agent_note_typing(worker, "routine:gone", TRUE);
		label = daemon_label(&fixture, "worker", "routine:gone", "clawtilla");
		g_assert_cmpstr(label, ==, expected);
		g_free(label);
	}

	/* the agent's own channel, and a room with nothing on record */
	label = daemon_label(&fixture, "worker", "!room:matrix", "matrix");
	g_assert_cmpstr(label, ==, "channel:matrix");
	g_free(label);
	label = daemon_label(&fixture, "worker", "nowhere", "clawtilla");
	g_assert_cmpstr(label, ==, "untagged");
	g_free(label);

	daemon_teardown(&fixture);
}

/*
 * A run that spans a restart is still its routine's bill.
 *
 * The next daemon restores both tasks from its task store, but the store
 * records the task and not which run made it; a mailbox item carries a
 * task id across the restart and the turn it starts is described by it.
 * Before, the map from task to run was a hash table on the daemon, and
 * both turns came back `task:<id>`.
 */
static void
test_daemon_keeps_a_run_across_a_restart(void)
{
	DaemonFixture fixture = { 0 };
	g_autoptr(JsonNode) ran = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *routine_task = NULL;
	g_autofree gchar *child_id = NULL;
	ClawtAgent *chief;
	ClawtAgent *worker;
	ClawtTask *child;
	gchar *label;

	daemon_setup(&fixture);

	ran = daemon_request(&fixture, "routine.run", "{\"id\":\"morning\"}");
	g_assert_false(clawt_ipc_frame_is_error(ran));
	routine_task = g_strdup(clawt_ipc_payload_string(
		clawt_ipc_frame_get_payload(ran), "task"));
	g_assert_nonnull(routine_task);

	/* The child's first turn is asked about before the restart. */
	child = clawt_task_manager_create(fixture.daemon->tasks, "chief", "worker",
					  "do the part", routine_task, NULL);
	g_assert_nonnull(child);
	child_id = g_strdup(clawt_task_get_id(child));
	worker = clawt_agent_manager_get(fixture.daemon->agents, "worker");
	clawt_agent_deliver_turn(worker, "dm:chief:worker", 1, TRUE, "chief",
				 child_id);
	clawt_agent_note_typing(worker, "dm:chief:worker", TRUE);
	label = daemon_label(&fixture, "worker", "dm:chief:worker", "clawtilla");
	g_assert_cmpstr(label, ==, "routine:morning");
	g_free(label);

	/* The restart: a new daemon on the same state, nothing carried over. */
	clawt_daemon_stop(fixture.daemon);
	clawt_test_daemon_stopped();
	g_clear_object(&fixture.daemon);
	while (g_main_context_iteration(fixture.context, FALSE))
		;
	fixture.daemon = clawt_daemon_new(fixture.config_path, fixture.context);
	g_assert_true(clawt_daemon_start(fixture.daemon, &error));
	g_assert_no_error(error);
	/* Kept across the restart, which is not what labels it. */
	g_assert_nonnull(clawt_task_manager_get(fixture.daemon->tasks,
	                                        routine_task));

	chief = clawt_agent_manager_get(fixture.daemon->agents, "chief");
	clawt_agent_deliver_turn(chief, "dm:chief:user", 0, TRUE, "user",
				 routine_task);
	clawt_agent_note_typing(chief, "dm:chief:user", TRUE);
	label = daemon_label(&fixture, "chief", "dm:chief:user", "clawtilla");
	g_assert_cmpstr(label, ==, "routine:morning");
	g_free(label);

	worker = clawt_agent_manager_get(fixture.daemon->agents, "worker");
	clawt_agent_deliver_turn(worker, "dm:chief:worker", 1, TRUE, "chief",
				 child_id);
	clawt_agent_note_typing(worker, "dm:chief:worker", TRUE);
	label = daemon_label(&fixture, "worker", "dm:chief:worker", "clawtilla");
	g_assert_cmpstr(label, ==, "routine:morning");
	g_free(label);

	daemon_teardown(&fixture);
}

/* `usage.ledger` over the wire: grouped, filtered, and strict. */
static void
test_daemon_answers_usage_ledger(void)
{
	DaemonFixture fixture = { 0 };
	g_autofree gchar *chief_dir = NULL;
	g_autofree gchar *worker_dir = NULL;
	g_autoptr(JsonNode) by_origin = NULL;
	g_autoptr(JsonNode) one_agent = NULL;
	g_autoptr(JsonNode) bad_by = NULL;
	g_autoptr(JsonNode) bad_agent = NULL;
	JsonObject *reply;
	gint64 row;

	daemon_setup(&fixture);
	chief_dir = clawt_config_agent_state_dir(fixture.daemon->config, "chief");
	worker_dir = clawt_config_agent_state_dir(fixture.daemon->config, "worker");
	g_assert_cmpint(g_mkdir_with_parents(chief_dir, 0700), ==, 0);
	g_assert_cmpint(g_mkdir_with_parents(worker_dir, 0700), ==, 0);
	{
		g_autofree gchar *s1 = g_build_filename(chief_dir, "sessions", NULL);
		g_autofree gchar *s2 = g_build_filename(worker_dir, "sessions", NULL);

		g_assert_cmpint(g_mkdir_with_parents(s1, 0700), ==, 0);
		g_assert_cmpint(g_mkdir_with_parents(s2, 0700), ==, 0);
	}

	row = add_row(chief_dir, "r", "clawtilla", "sonnet", 1, 1, 3000, 100);
	tag_row(chief_dir, row, 100, CLAWT_USAGE_ORIGIN_ROUTINE, "morning");
	row = add_row(worker_dir, "r", "clawtilla", "opus", 1, 1, 4000, 100);
	tag_row(worker_dir, row, 100, CLAWT_USAGE_ORIGIN_ROUTINE, "morning");
	add_row(worker_dir, "r", "clawtilla", "opus", 1, 1, -1, 100);

	by_origin = daemon_request(&fixture, "usage.ledger", "{\"by\":\"origin\"}");
	g_assert_false(clawt_ipc_frame_is_error(by_origin));
	reply = clawt_ipc_frame_get_payload(by_origin);
	g_assert_cmpstr(json_object_get_string_member(reply, "by"), ==, "origin");
	g_assert_cmpint(int_of(group_named(reply, "routine:morning"),
			       "cost_micros"), ==, 7000);
	g_assert_cmpint(int_of(json_object_get_object_member(reply, "total"),
			       "unpriced_turns"), ==, 1);

	one_agent = daemon_request(&fixture, "usage.ledger",
				   "{\"by\":\"model\",\"agent\":\"chief\"}");
	reply = clawt_ipc_frame_get_payload(one_agent);
	g_assert_cmpint(int_of(json_object_get_object_member(reply, "total"),
			       "turns"), ==, 1);
	g_assert_nonnull(group_named(reply, "sonnet"));
	g_assert_null(group_named(reply, "opus"));

	/* refused, rather than drawn under the wrong heading */
	bad_by = daemon_request(&fixture, "usage.ledger", "{\"by\":\"provider\"}");
	g_assert_true(clawt_ipc_frame_is_error(bad_by));

	/* the Spend page's trend: by day and a second dimension (0.86.0) */
	{
		g_autoptr(JsonNode) by_day_tag = daemon_request(&fixture,
			"usage.ledger", "{\"by\":\"day,tag\"}");
		g_autoptr(JsonNode) by_day_agent = daemon_request(&fixture,
			"usage.ledger", "{\"by\":\"day,agent\"}");
		g_autoptr(JsonNode) by_day_model = daemon_request(&fixture,
			"usage.ledger", "{\"by\":\"day,model\"}");
		JsonArray *days;
		JsonObject *day;

		g_assert_false(clawt_ipc_frame_is_error(by_day_tag));
		reply = clawt_ipc_frame_get_payload(by_day_tag);
		g_assert_cmpstr(json_object_get_string_member(reply, "by"), ==,
				"day,tag");
		g_assert_true(json_object_has_member(reply, "now"));
		g_assert_true(json_object_has_member(reply, "media"));
		days = json_object_get_array_member(reply, "days");
		g_assert_cmpuint(json_array_get_length(days), ==, 1);
		day = json_array_get_object_element(days, 0);
		g_assert_cmpint(int_of(json_object_get_object_member(day, "total"),
				       "cost_micros"), ==, 7000);
		g_assert_cmpint(int_of(json_object_get_object_member(day, "total"),
				       "turns"), ==, 3);

		g_assert_false(clawt_ipc_frame_is_error(by_day_agent));
		reply = clawt_ipc_frame_get_payload(by_day_agent);
		g_assert_cmpint(int_of(group_named(reply, "worker"), "cost_micros"),
				==, 4000);
		g_assert_cmpint(int_of(group_named(reply, "chief"), "cost_micros"),
				==, 3000);

		/* not a grouping, so refused: a client then asks by day alone */
		g_assert_true(clawt_ipc_frame_is_error(by_day_model));
	}
	bad_agent = daemon_request(&fixture, "usage.ledger",
				   "{\"agent\":\"nobody\"}");
	g_assert_true(clawt_ipc_frame_is_error(bad_agent));

	daemon_teardown(&fixture);
}

static void
test_daemon_tags_tasks_and_their_turns(void)
{
	DaemonFixture fixture = { 0 };
	g_autofree gchar *worker_dir = NULL;
	g_autofree gchar *ledger_path = NULL;
	g_autoptr(JsonNode) created = NULL;
	g_autoptr(JsonNode) refused = NULL;
	g_autoptr(JsonNode) shown = NULL;
	g_autoptr(JsonNode) by_tag = NULL;
	g_autoptr(ClawtUsageOrigin) origin = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *parent_id = NULL;
	g_autofree gchar *child_tags = NULL;
	g_autofree gchar *turn_tags = NULL;
	ClawtAgent *worker;
	ClawtTask *parent;
	ClawtTask *child;
	JsonObject *reply;
	gint64 row;
	const gchar *given;

	daemon_setup(&fixture);
	worker = clawt_agent_manager_get(fixture.daemon->agents, "worker");
	worker_dir = clawt_config_agent_state_dir(fixture.daemon->config, "worker");
	{
		g_autofree gchar *sessions = g_build_filename(worker_dir, "sessions",
							      NULL);

		g_assert_cmpint(g_mkdir_with_parents(sessions, 0700), ==, 0);
	}
	ledger_path = clawt_usage_ledger_path(worker_dir);

	given = "task.create with the tags verification and fix";
	created = daemon_request(&fixture, "task.create",
				 "{\"prompt\":\"fix the drain\","
				 "\"tags\":[\"verification\",\"fix\"]}");
	expect_int(given, "make the task", FALSE,
		   clawt_ipc_frame_is_error(created));
	parent_id = g_strdup(json_object_get_string_member(
		json_object_get_object_member(
			clawt_ipc_frame_get_payload(created), "task"), "id"));
	parent = clawt_task_manager_get(fixture.daemon->tasks, parent_id);
	{
		g_autofree gchar *tags = g_strjoinv(",",
			(gchar **)clawt_task_get_tags(parent));

		expect_str(given, "hold both, sorted", "fix,verification", tags);
	}

	given = "task.create with the tag fixes, which cost.tags has not";
	refused = daemon_request(&fixture, "task.create",
				 "{\"prompt\":\"x\",\"tags\":[\"fixes\"]}");
	expect_int(given, "refuse it", TRUE, clawt_ipc_frame_is_error(refused));
	{
		g_autoptr(GError) why = clawt_ipc_frame_to_error(refused);

		expect_str(given, "name the tag and list the known ones",
			   "unknown tag 'fixes'; cost.tags has: feature, fix, "
			   "verification, review, ops, research, chat, routine",
			   why != NULL ? why->message : NULL);
	}

	given = "task.show on the tagged task";
	{
		g_autofree gchar *payload = g_strdup_printf("{\"task\":\"%s\"}",
							    parent_id);
		JsonArray *tags;

		shown = daemon_request(&fixture, "task.show", payload);
		tags = json_object_get_array_member(
			json_object_get_object_member(
				clawt_ipc_frame_get_payload(shown), "task"), "tags");
		expect_int(given, "carry its two tags", 2,
			   tags != NULL ? json_array_get_length(tags) : 0);
	}

	given = "a child task of the tagged task, made with no tags";
	child = clawt_task_manager_create(fixture.daemon->tasks, "chief", "worker",
					  "check the fix", parent_id, &error);
	g_assert_no_error(error);
	child_tags = g_strjoinv(",", (gchar **)clawt_task_get_tags(child));
	expect_str(given, "take its parent's", "fix,verification", child_tags);

	given = "the worker's turn on the child task";
	clawt_agent_deliver_turn(worker, "dm:chief:worker", 1, TRUE, "chief",
				 clawt_task_get_id(child));
	clawt_agent_note_typing(worker, "dm:chief:worker", TRUE);
	origin = clawt_daemon_usage_origin(fixture.daemon, "worker",
					   "dm:chief:worker", "clawtilla");
	turn_tags = g_strjoinv(",", origin->tags);
	expect_str(given, "carry the task's tags", "fix,verification", turn_tags);

	row = add_row(worker_dir, "dm:chief:worker", "clawtilla", "opus",
		      10, 100, 1234567, 100);
	g_assert_true(clawt_usage_ledger_record(ledger_path, row, 100, NULL,
						origin, &error));
	g_assert_no_error(error);
	row = add_row(worker_dir, "trigger:forge-pr-opened", "clawtilla", "opus",
		      10, 100, 410009, 101);
	tag_row(worker_dir, row, 101, CLAWT_USAGE_ORIGIN_TRIGGER,
		"forge-pr-opened");
	add_row(worker_dir, "nowhere", "clawtilla", "opus", 1, 1, 77777, 102);

	given = "usage.ledger by tag over those three turns";
	by_tag = daemon_request(&fixture, "usage.ledger", "{\"by\":\"tag\"}");
	expect_int(given, "answer", FALSE, clawt_ipc_frame_is_error(by_tag));
	reply = clawt_ipc_frame_get_payload(by_tag);
	expect_int(given, "count the tagged turn in its region", 1234567,
		   int_of(row_named(reply, "groups", "fix+verification"),
			  "cost_micros"));
	expect_int(given, "tag the trigger turn review by cost.tag_rules", 410009,
		   int_of(row_named(reply, "groups", "review"), "cost_micros"));
	expect_int(given, "count the other as untagged", 77777,
		   int_of(row_named(reply, "groups", CLAWT_USAGE_UNTAGGED),
			  "cost_micros"));
	expect_int(given, "add its regions up to the total",
		   int_of(json_object_get_object_member(reply, "total"),
			  "cost_micros"),
		   sum_of(reply, "groups", "cost_micros"));

	daemon_teardown(&fixture);
}

static void
record_full(
	const gchar         *state_dir,
	gint64               usage_id,
	gint64               recorded_at,
	const gchar         *room,
	ClawtUsageOriginKind kind,
	const gchar         *origin_id,
	const gchar         *task_id,
	const gchar         *turn_id,
	const gchar *const  *tags
){
	g_autofree gchar *path = clawt_usage_ledger_path(state_dir);
	g_autoptr(ClawtUsageOrigin) origin = clawt_usage_origin_new(kind,
								    origin_id);
	g_autoptr(GError) error = NULL;

	origin->task_id = g_strdup(task_id);
	origin->turn = g_strdup(turn_id);
	origin->tags = g_strdupv((gchar **)tags);
	g_assert_true(clawt_usage_ledger_record(path, usage_id, recorded_at, room,
						origin, &error));
	g_assert_no_error(error);
}

static void
write_steps(
	const gchar *path,
	const gchar *rows_sql
){
	sqlite3 *db = NULL;

	g_assert_cmpint(sqlite3_open(path, &db), ==, SQLITE_OK);
	g_assert_cmpint(sqlite3_exec(db,
				     "CREATE TABLE steps ("
				     " id INTEGER PRIMARY KEY,"
				     " turn TEXT, task TEXT, path TEXT)",
				     NULL, NULL, NULL), ==, SQLITE_OK);
	if (rows_sql != NULL)
		g_assert_cmpint(sqlite3_exec(db, rows_sql, NULL, NULL, NULL), ==,
				SQLITE_OK);
	sqlite3_close(db);
}

static void
test_work_phrases_and_parent(void)
{
	ClawtUsageWork work = { 0 };
	g_auto(GStrv) tags = NULL;
	g_autofree gchar *label = NULL;
	const gchar *given = "a task titled feat: lights";

	work.has_task = TRUE;
	work.title = "feat: lights";
	tags = clawt_usage_work_tags(&work);
	label = clawt_usage_tag_set_label((const gchar *const *)tags);
	expect_str(given, "tag it feature", "feature", label);

	given = "a title that says fix and verify";
	g_clear_pointer(&tags, g_strfreev);
	g_clear_pointer(&label, g_free);
	work.title = "fix the regression and verify coverage";
	tags = clawt_usage_work_tags(&work);
	label = clawt_usage_tag_set_label((const gchar *const *)tags);
	expect_str(given, "be one region", "fix+verification", label);

	given = "a trigger turn with no task";
	g_clear_pointer(&tags, g_strfreev);
	g_clear_pointer(&label, g_free);
	work.has_task = FALSE;
	work.title = NULL;
	work.origin_label = "trigger:forge-pr-opened";
	work.room = "dm:chief:user";
	tags = clawt_usage_work_tags(&work);
	label = clawt_usage_tag_set_label((const gchar *const *)tags);
	expect_str(given, "be review and not chat", "review", label);

	given = "an operator turn with no task";
	g_clear_pointer(&tags, g_strfreev);
	g_clear_pointer(&label, g_free);
	work.origin_label = "operator";
	work.room = "dm:chief:user";
	tags = clawt_usage_work_tags(&work);
	label = clawt_usage_tag_set_label((const gchar *const *)tags);
	expect_str(given, "be chat", "chat", label);

	given = "a child whose parent title says transplant";
	g_clear_pointer(&tags, g_strfreev);
	g_clear_pointer(&label, g_free);
	work.has_task = TRUE;
	work.title = "note the numbers";
	work.origin_label = NULL;
	work.room = NULL;
	work.parent_title = "transplant the ledger";
	tags = clawt_usage_work_tags(&work);
	label = clawt_usage_tag_set_label((const gchar *const *)tags);
	expect_str(given, "inherit feature", "feature", label);
}

static void
test_goal_keeps_the_title(void)
{
	ClawtUsageWork work = { 0 };
	g_auto(GStrv) tags = NULL;
	g_autofree gchar *label = NULL;
	const gchar *given =
		"a title feat: lights and a Goal line that says verify";

	work.has_task = TRUE;
	work.title = "feat: lights";
	work.prompt = "Goal: verify coverage\n"
		      "Steps: restart the fleet\n"
		      "Done when: the chart is right";
	tags = clawt_usage_work_tags(&work);
	label = clawt_usage_tag_set_label((const gchar *const *)tags);
	expect_str(given, "keep the title and the Goal line",
		   "feature+verification", label);

	given = "a title that is only the worker.md line";
	g_clear_pointer(&tags, g_strfreev);
	g_clear_pointer(&label, g_free);
	work.title = "Read /tmp/worker.md before anything else.";
	work.prompt = "Goal: verify coverage\nSteps: feat: lights";
	tags = clawt_usage_work_tags(&work);
	label = clawt_usage_tag_set_label((const gchar *const *)tags);
	expect_str(given, "ignore that title and stop before Steps",
		   "verification", label);
}

static void
test_provenance_join_and_chart(void)
{
	Scratch scratch = { 0 };
	g_autofree gchar *state_dir = NULL;
	g_autofree gchar *provenance = NULL;
	g_autofree gchar *missing = NULL;
	g_autoptr(ClawtUsageLedger) ledger = NULL;
	g_autoptr(JsonNode) node = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *chart = NULL;
	JsonObject *reply;
	gint64 row;
	gint64 cost = 0;
	gint64 turns = 0;
	gboolean found = FALSE;
	const gchar *fix_only[] = { "fix", NULL };
	const gchar *given = "one provenance task titled feat: ship";

	scratch_setup(&scratch);
	state_dir = make_state_dir(scratch.dir, "chief");
	provenance = g_build_filename(scratch.dir, "provenance.db", NULL);
	write_steps(provenance,
		    "INSERT INTO steps (turn, task, path) VALUES "
		    "('turn-one', 'task-a', 'src/a.c'),"
		    "('turn-one', 'task-a', 'src/a.c'),"
		    "('turn-two', 'task-a', 'src/b.c'),"
		    "('turn-two', 'task-b', 'src/c.c');");

	row = add_row(state_dir, "dm:chief:user", "clawtilla", "opus",
		      10, 10, 1000000, 10);
	record_full(state_dir, row, 10, "dm:chief:user", CLAWT_USAGE_ORIGIN_AGENT,
		    "chief", NULL, "turn-one", NULL);
	row = add_row(state_dir, "dm:chief:user", "clawtilla", "opus",
		      10, 10, 500000, 11);
	record_full(state_dir, row, 11, "dm:chief:user", CLAWT_USAGE_ORIGIN_OPERATOR,
		    NULL, NULL, "turn-two", NULL);
	row = add_row(state_dir, "dm:chief:user", "clawtilla", "opus",
		      10, 10, 250000, 12);
	record_full(state_dir, row, 12, "dm:chief:user", CLAWT_USAGE_ORIGIN_AGENT,
		    "chief", "task-stored", NULL, fix_only);

	ledger = clawt_usage_ledger_new("tag");
	clawt_usage_ledger_set_work_rules(ledger, TRUE);
	clawt_usage_ledger_set_provenance(ledger, provenance);
	clawt_usage_ledger_note_task(ledger, "task-a", "feat: ship", NULL, NULL,
				     NULL, NULL, NULL);
	clawt_usage_ledger_note_task(ledger, "task-stored", "feat: ignored", NULL,
				     NULL, NULL, NULL, NULL);
	g_assert_true(clawt_usage_ledger_add_agent(ledger, "chief", state_dir, 0,
						   &error));
	g_assert_no_error(error);

	node = clawt_usage_ledger_to_json(ledger);
	reply = json_node_get_object(node);
	expect_int(given, "count the one task under feature", 1000000,
		   int_of(row_named(reply, "groups", "feature"), "cost_micros"));
	expect_int(given, "leave two tasks on one turn untagged", 500000,
		   int_of(row_named(reply, "groups", CLAWT_USAGE_UNTAGGED),
			  "cost_micros"));
	expect_int(given, "keep the stored fix tag", 250000,
		   int_of(row_named(reply, "groups", "fix"), "cost_micros"));

	chart = clawt_usage_ledger_chart(reply);
	expect_int(given, "name feature on the chart", TRUE,
		   strstr(chart, "feature") != NULL);
	expect_int(given, "name untagged on the chart", TRUE,
		   strstr(chart, "untagged") != NULL);
	expect_int(given, "show the overlap dollars", TRUE,
		   strstr(chart, "$1.00") != NULL && strstr(chart, "$0.50") != NULL);
	expect_int(given, "name the bot under the chart", TRUE,
		   strstr(chart, "bots") != NULL && strstr(chart, "chief") != NULL);

	{
		g_autoptr(ClawtUsageLedger) again = clawt_usage_ledger_new("tag");

		missing = g_build_filename(scratch.dir, "no-such-provenance.db",
					   NULL);
		clawt_usage_ledger_set_provenance(again, missing);
		g_assert_true(clawt_usage_ledger_add_agent(again, "chief",
							   state_dir, 0, &error));
		g_assert_no_error(error);
	}

	{
		g_autofree gchar *ledger_path = clawt_usage_ledger_path(state_dir);
		g_autofree gchar *db_path = clawt_usage_database_path(state_dir);
		g_auto(GStrv) paths = NULL;

		g_assert_true(clawt_usage_turn_cost(ledger_path, db_path,
						    "turn-one", &cost, &found,
						    NULL, &error));
		g_assert_no_error(error);
		expect_int(given, "sum only that turn", 1000000, cost);
		expect_int(given, "find the turn", TRUE, found);

		g_assert_true(clawt_usage_task_totals(ledger_path, db_path,
						      provenance, "task-stored",
						      &cost, &turns, &error));
		g_assert_no_error(error);
		expect_int(given, "sum the stored task", 250000, cost);
		expect_int(given, "count its priced turn", 1, turns);

		paths = clawt_usage_provenance_paths(provenance, "task-a", &error);
		g_assert_no_error(error);
		expect_str(given, "list the file that task wrote", "src/a.c",
			   paths[0]);
		expect_str(given, "list the second file once", "src/b.c", paths[1]);
		g_assert_null(paths[2]);
	}

	/*
	 * A provenance file that is there but cannot be read is not "no
	 * task".  The report would otherwise count the turn as untagged
	 * and exit as if that were the answer.
	 */
	{
		g_autoptr(ClawtUsageLedger) broken = clawt_usage_ledger_new("tag");
		g_autofree gchar *empty = g_build_filename(scratch.dir,
							   "empty-provenance.db",
							   NULL);
		sqlite3 *db = NULL;

		g_assert_cmpint(sqlite3_open(empty, &db), ==, SQLITE_OK);
		sqlite3_close(db);
		clawt_usage_ledger_set_work_rules(broken, TRUE);
		clawt_usage_ledger_set_provenance(broken, empty);
		g_assert_false(clawt_usage_ledger_add_agent(broken, "chief",
							    state_dir, 0, &error));
		g_assert_nonnull(error);
		g_clear_error(&error);
		{
			g_autoptr(JsonNode) report =
				clawt_usage_ledger_to_json(broken);
			JsonObject *total = json_object_get_object_member(
				json_node_get_object(report), "total");

			/* a failed read adds none of that agent's turns */
			g_assert_cmpint(json_object_get_int_member(total, "turns"),
					==, 0);
		}
	}

	scratch_teardown(&scratch);
}

static void
test_task_tags_win_over_the_title(void)
{
	Scratch scratch = { 0 };
	g_autofree gchar *state_dir = NULL;
	g_autoptr(ClawtUsageLedger) ledger = NULL;
	g_autoptr(JsonNode) node = NULL;
	g_autoptr(GError) error = NULL;
	JsonObject *reply;
	gint64 row;
	const gchar *review[] = { "review", NULL };
	const gchar *given = "a task stored as review whose title says feat";

	scratch_setup(&scratch);
	state_dir = make_state_dir(scratch.dir, "chief");
	row = add_row(state_dir, "room", "clawtilla", "opus", 1, 1, 42, 10);
	record_full(state_dir, row, 10, "room", CLAWT_USAGE_ORIGIN_TASK, "task-r",
		    "task-r", NULL, NULL);

	ledger = clawt_usage_ledger_new("tag");
	clawt_usage_ledger_set_work_rules(ledger, TRUE);
	clawt_usage_ledger_note_task(ledger, "task-r", "feat: lights", NULL, NULL,
				     NULL, NULL, review);
	g_assert_true(clawt_usage_ledger_add_agent(ledger, "chief", state_dir, 0,
						   &error));
	g_assert_no_error(error);
	node = clawt_usage_ledger_to_json(ledger);
	reply = json_node_get_object(node);
	expect_int(given, "count it as review", 42,
		   int_of(row_named(reply, "groups", "review"), "cost_micros"));
	g_assert_null(row_named(reply, "groups", "feature"));

	scratch_teardown(&scratch);
}

static void
test_spend_by_bot(void)
{
	const gchar *both[] = { "feature", "review", NULL };
	const gchar *feature[] = { "feature", NULL };
	const gchar *given = "two bots, one shared tag and one untagged turn";
	g_autoptr(ClawtUsageLedger) ledger = clawt_usage_ledger_new("agent,tag");
	g_autoptr(JsonNode) node = NULL;
	g_autofree gchar *chart = NULL;
	g_autofree gchar *table = NULL;
	g_autofree gchar *csv = NULL;
	JsonObject *reply;
	JsonObject *chief;
	JsonObject *worker;
	JsonArray *agents;
	gint64 sum = 0;
	guint i;

	g_assert_cmpstr(clawt_usage_ledger_get_by(ledger), ==, "agent,tag");
	g_assert_cmpint(clawt_usage_group_index("agent,tag"), ==, -1);
	g_assert_cmpuint(clawt_usage_group_count(), ==, 5);

	clawt_usage_ledger_add_turn(ledger, "chief", 1, "opus", "operator",
				    both, 1, 1, 100);
	clawt_usage_ledger_add_turn(ledger, "chief", 1, "opus", "operator",
				    NULL, 1, 1, 40);
	clawt_usage_ledger_add_turn(ledger, "worker", 1, "opus", "agent:chief",
				    feature, 1, 1, 50);

	node = clawt_usage_ledger_to_json(ledger);
	reply = json_node_get_object(node);
	chief = row_named(reply, "agents", "chief");
	worker = row_named(reply, "agents", "worker");
	expect_int(given, "count chief once", 140, int_of(chief, "cost_micros"));
	expect_int(given, "count the shared tag on chief", 100,
		   int_of(row_named(chief, "tags", "feature"), "cost_micros"));
	expect_int(given, "count review on chief", 100,
		   int_of(row_named(chief, "tags", "review"), "cost_micros"));
	expect_int(given, "count chief's untagged turn", 40,
		   int_of(row_named(chief, "tags", CLAWT_USAGE_UNTAGGED),
			  "cost_micros"));
	expect_int(given, "count worker once", 50, int_of(worker, "cost_micros"));
	expect_int(given, "count feature on worker", 50,
		   int_of(row_named(worker, "tags", "feature"), "cost_micros"));
	g_assert_null(row_named(worker, "tags", CLAWT_USAGE_UNTAGGED));

	agents = json_object_get_array_member(reply, "agents");
	for (i = 0; i < json_array_get_length(agents); i++)
		sum += int_of(json_array_get_object_element(agents, i), "cost_micros");
	expect_int(given, "add the bots up to the fleet", 
		   int_of(json_object_get_object_member(reply, "total"),
			  "cost_micros"),
		   sum);
	expect_int(given, "keep the exact set", 100,
		   int_of(row_named(reply, "groups", "feature+review"),
			  "cost_micros"));

	chart = clawt_usage_ledger_chart(reply);
	expect_int(given, "head the bot section", TRUE, strstr(chart, "bots") != NULL);
	expect_int(given, "name both bots", TRUE,
		   strstr(chart, "chief") != NULL && strstr(chart, "worker") != NULL);

	table = clawt_usage_ledger_table(reply);
	expect_int(given, "head the table with the bot", TRUE,
		   strstr(table, "BOT") != NULL);
	expect_int(given, "indent a tag under the bot", TRUE,
		   strstr(table, "  feature") != NULL);

	csv = clawt_usage_ledger_csv(reply);
	expect_int(given, "head the csv with bot and tag", TRUE,
		   g_str_has_prefix(csv, "bot,tag,"));
	expect_int(given, "write chief's feature cell", TRUE,
		   strstr(csv, "chief,feature,") != NULL);
	expect_int(given, "write worker's feature cell", TRUE,
		   strstr(csv, "worker,feature,") != NULL);

	{
		Scratch scratch = { 0 };
		g_autofree gchar *state_dir = NULL;
		g_autofree gchar *provenance = NULL;
		g_autoptr(ClawtUsageLedger) joined = NULL;
		g_autoptr(JsonNode) joined_node = NULL;
		g_autoptr(GError) error = NULL;
		JsonObject *joined_reply;
		JsonObject *bot;
		gint64 row;

		scratch_setup(&scratch);
		state_dir = make_state_dir(scratch.dir, "chief");
		provenance = g_build_filename(scratch.dir, "provenance.db", NULL);
		write_steps(provenance,
			    "INSERT INTO steps (turn, task, path) VALUES "
			    "('turn-one', 'task-a', 'src/a.c');");
		row = add_row(state_dir, "dm:chief:user", "clawtilla", "opus",
			      1, 1, 70, 10);
		record_full(state_dir, row, 10, "dm:chief:user",
			    CLAWT_USAGE_ORIGIN_AGENT, "chief", NULL, "turn-one",
			    NULL);

		joined = clawt_usage_ledger_new("agent,tag");
		clawt_usage_ledger_set_work_rules(joined, TRUE);
		clawt_usage_ledger_set_provenance(joined, provenance);
		clawt_usage_ledger_note_task(joined, "task-a", "feat: ship", NULL,
					     NULL, NULL, NULL, NULL);
		g_assert_true(clawt_usage_ledger_add_agent(joined, "chief",
							   state_dir, 0, &error));
		g_assert_no_error(error);
		joined_node = clawt_usage_ledger_to_json(joined);
		joined_reply = json_node_get_object(joined_node);
		bot = row_named(joined_reply, "agents", "chief");
		expect_int(given, "count the provenance task under the bot", 70,
			   int_of(row_named(bot, "tags", "feature"), "cost_micros"));
		scratch_teardown(&scratch);
	}
}

static void
test_unpriced_turn_is_not_a_zero_cost(void)
{
	Scratch scratch = { 0 };
	g_autofree gchar *state_dir = NULL;
	g_autofree gchar *ledger_path = NULL;
	g_autofree gchar *db_path = NULL;
	gint64 cost = 0;
	gboolean found = FALSE;
	gboolean unpriced = FALSE;
	const gchar *given = "an unpriced turn and a free turn";

	scratch_setup(&scratch);
	state_dir = make_state_dir(scratch.dir, "chief");
	ledger_path = clawt_usage_ledger_path(state_dir);
	db_path = clawt_usage_database_path(state_dir);

	record_full(state_dir,
		    add_row(state_dir, "room", "clawtilla", "opus", 0, 0, 0, 10),
		    10, "room", CLAWT_USAGE_ORIGIN_AGENT, "chief", NULL, "free",
		    NULL);
	record_full(state_dir,
		    add_row(state_dir, "room", "clawtilla", "opus", 10, 4, 0, 11),
		    11, "room", CLAWT_USAGE_ORIGIN_AGENT, "chief", NULL, "zero",
		    NULL);
	record_full(state_dir,
		    add_row(state_dir, "room", "clawtilla", "opus", 3, 3, -1, 12),
		    12, "room", CLAWT_USAGE_ORIGIN_AGENT, "chief", NULL, "neg",
		    NULL);

	{
		g_autoptr(GError) error = NULL;
		g_autofree gchar *line = NULL;

		g_assert_true(clawt_usage_turn_cost(ledger_path, db_path, "free",
						    &cost, &found, &unpriced,
						    &error));
		g_assert_no_error(error);
		expect_int(given, "find a free turn", TRUE, found);
		expect_int(given, "price a free turn at zero", 0, cost);
		expect_int(given, "not call a free turn unpriced", FALSE, unpriced);
		line = clawt_usage_why_cost_line(cost, found, unpriced);
		expect_str(given, "say the free price", "This turn cost $0.00.",
			   line);
	}
	{
		g_autoptr(GError) error = NULL;
		g_autofree gchar *line = NULL;

		cost = 99;
		found = TRUE;
		unpriced = FALSE;
		g_assert_true(clawt_usage_turn_cost(ledger_path, db_path, "zero",
						    &cost, &found, &unpriced,
						    &error));
		g_assert_no_error(error);
		expect_int(given, "leave a zero-with-tokens turn unfound", FALSE,
			   found);
		expect_int(given, "add nothing for that turn", 0, cost);
		expect_int(given, "mark a zero-with-tokens turn unpriced", TRUE,
			   unpriced);
		line = clawt_usage_why_cost_line(cost, found, unpriced);
		expect_str(given, "say the turn has no price",
			   "This turn has no price.", line);
	}
	{
		g_autoptr(GError) error = NULL;
		g_autofree gchar *line = NULL;

		cost = 99;
		found = TRUE;
		unpriced = FALSE;
		g_assert_true(clawt_usage_turn_cost(ledger_path, db_path, "neg",
						    &cost, &found, &unpriced,
						    &error));
		g_assert_no_error(error);
		expect_int(given, "leave a negative cost unfound", FALSE, found);
		expect_int(given, "add nothing for a negative cost", 0, cost);
		expect_int(given, "mark a negative cost unpriced", TRUE, unpriced);
		line = clawt_usage_why_cost_line(cost, found, unpriced);
		expect_str(given, "say a negative cost has no price",
			   "This turn has no price.", line);
	}
	{
		g_autoptr(GError) error = NULL;
		g_autofree gchar *line = NULL;

		cost = 99;
		found = TRUE;
		unpriced = TRUE;
		g_assert_true(clawt_usage_turn_cost(ledger_path, db_path, "missing",
						    &cost, &found, &unpriced,
						    &error));
		g_assert_no_error(error);
		expect_int(given, "miss a turn that has no row", FALSE, found);
		expect_int(given, "add nothing for a missing turn", 0, cost);
		expect_int(given, "not call a missing turn unpriced", FALSE,
			   unpriced);
		line = clawt_usage_why_cost_line(cost, found, unpriced);
		expect_str(given, "say nothing when the turn has no row", NULL,
			   line);
	}

	scratch_teardown(&scratch);
}

static guint
user_tables(
	const gchar *path
){
	sqlite3 *db = NULL;
	sqlite3_stmt *stmt = NULL;
	guint n = 0;

	g_assert_cmpint(sqlite3_open_v2(path, &db, SQLITE_OPEN_READONLY, NULL),
			==, SQLITE_OK);
	g_assert_cmpint(sqlite3_prepare_v2(db,
					   "SELECT name FROM sqlite_master "
					   "WHERE type = 'table'",
					   -1, &stmt, NULL), ==, SQLITE_OK);
	while (sqlite3_step(stmt) == SQLITE_ROW) {
		const gchar *name = (const gchar *)sqlite3_column_text(stmt, 0);

		g_assert_cmpstr(name, ==, "token_usage");
		n++;
	}
	sqlite3_finalize(stmt);
	sqlite3_close(db);
	return n;
}

static void
write_token_usage_only(
	const gchar *path
){
	sqlite3 *db = NULL;

	g_assert_cmpint(sqlite3_open(path, &db), ==, SQLITE_OK);
	g_assert_cmpint(sqlite3_exec(db,
				     "CREATE TABLE token_usage ("
				     " id INTEGER PRIMARY KEY,"
				     " recorded_at INTEGER NOT NULL,"
				     " session_key TEXT, channel TEXT, room TEXT,"
				     " provider TEXT, model TEXT,"
				     " input_tokens INTEGER NOT NULL,"
				     " output_tokens INTEGER NOT NULL,"
				     " cost_usd_micros INTEGER NOT NULL);"
				     "INSERT INTO token_usage (id, recorded_at,"
				     " room, model, input_tokens, output_tokens,"
				     " cost_usd_micros) VALUES"
				     " (1, 10, 'room', 'opus', 1, 1, 111),"
				     " (2, 90, 'room', 'opus', 1, 1, 222);",
				     NULL, NULL, NULL), ==, SQLITE_OK);
	sqlite3_close(db);
}

static void
test_chart_read_does_not_write_the_session_db(void)
{
	Scratch scratch = { 0 };
	g_autofree gchar *state_dir = NULL;
	g_autofree gchar *db_path = NULL;
	g_autoptr(ClawtUsageLedger) by_tag = NULL;
	g_autoptr(ClawtUsageLedger) by_bot = NULL;
	g_autoptr(JsonNode) node = NULL;
	g_autoptr(GError) error = NULL;
	const gchar *given = "a session database with no token_usage table";

	scratch_setup(&scratch);
	state_dir = make_state_dir(scratch.dir, "chief");
	db_path = clawt_usage_database_path(state_dir);
	{
		sqlite3 *db = NULL;

		g_assert_cmpint(sqlite3_open(db_path, &db), ==, SQLITE_OK);
		sqlite3_close(db);
	}

	by_tag = clawt_usage_ledger_new("tag");
	g_assert_true(clawt_usage_ledger_add_agent(by_tag, "chief", state_dir, 50,
						   &error));
	g_assert_no_error(error);
	node = clawt_usage_ledger_to_json(by_tag);
	expect_int(given, "count nothing when the table is absent", 0,
		   int_of(json_object_get_object_member(json_node_get_object(node),
							"total"),
			  "cost_micros"));
	expect_int(given, "not create a table to say so", 0,
		   user_tables(db_path));
	g_clear_object(&by_tag);
	g_clear_pointer(&node, json_node_unref);

	given = "a session database that holds only token_usage";
	write_token_usage_only(db_path);

	by_tag = clawt_usage_ledger_new("tag");
	g_assert_true(clawt_usage_ledger_add_agent(by_tag, "chief", state_dir, 50,
						   &error));
	g_assert_no_error(error);
	node = clawt_usage_ledger_to_json(by_tag);
	expect_int(given, "count the row inside the window", 222,
		   int_of(json_object_get_object_member(json_node_get_object(node),
							"total"),
			  "cost_micros"));
	expect_int(given, "leave the session database with one table", 1,
		   user_tables(db_path));

	by_bot = clawt_usage_ledger_new("agent,tag");
	g_assert_true(clawt_usage_ledger_add_agent(by_bot, "chief", state_dir, 50,
						   &error));
	g_assert_no_error(error);
	expect_int(given, "leave that table after an agent,tag read", 1,
		   user_tables(db_path));

	scratch_teardown(&scratch);
}

static void
test_ledger_file_is_wal(void)
{
	Scratch scratch = { 0 };
	g_autofree gchar *state_dir = NULL;
	g_autofree gchar *ledger_path = NULL;
	sqlite3 *db = NULL;
	sqlite3_stmt *stmt = NULL;
	const gchar *mode = NULL;
	const gchar *given = "a ledger file after one tag is written";

	scratch_setup(&scratch);
	state_dir = make_state_dir(scratch.dir, "chief");
	record_full(state_dir, 1, 10, "room", CLAWT_USAGE_ORIGIN_AGENT, "chief",
		    NULL, NULL, NULL);
	ledger_path = clawt_usage_ledger_path(state_dir);
	g_assert_cmpint(sqlite3_open_v2(ledger_path, &db, SQLITE_OPEN_READONLY,
					NULL), ==, SQLITE_OK);
	g_assert_cmpint(sqlite3_prepare_v2(db, "PRAGMA journal_mode", -1, &stmt,
					   NULL), ==, SQLITE_OK);
	g_assert_cmpint(sqlite3_step(stmt), ==, SQLITE_ROW);
	mode = (const gchar *)sqlite3_column_text(stmt, 0);
	expect_str(given, "use WAL", "wal", mode);
	sqlite3_finalize(stmt);
	sqlite3_close(db);
	scratch_teardown(&scratch);
}

static void
test_task_total_counts_a_provenance_turn(void)
{
	Scratch scratch = { 0 };
	g_autofree gchar *state_dir = NULL;
	g_autofree gchar *ledger_path = NULL;
	g_autofree gchar *db_path = NULL;
	g_autofree gchar *provenance = NULL;
	g_autofree gchar *missing = NULL;
	g_autofree gchar *broken = NULL;
	gint64 cost = 0;
	gint64 turns = 0;
	const gchar *given =
		"turns stored with no task, and turns that already name one";

	scratch_setup(&scratch);
	state_dir = make_state_dir(scratch.dir, "chief");
	ledger_path = clawt_usage_ledger_path(state_dir);
	db_path = clawt_usage_database_path(state_dir);
	provenance = g_build_filename(scratch.dir, "provenance.db", NULL);
	missing = g_build_filename(scratch.dir, "missing-provenance.db", NULL);
	broken = g_build_filename(scratch.dir, "broken-provenance.db", NULL);

	record_full(state_dir,
		    add_row(state_dir, "room", "clawtilla", "opus", 1, 1, 400, 10),
		    10, "room", CLAWT_USAGE_ORIGIN_AGENT, "chief", NULL, "prov-a",
		    NULL);
	record_full(state_dir,
		    add_row(state_dir, "room", "clawtilla", "opus", 1, 1, 70, 11),
		    11, "room", CLAWT_USAGE_ORIGIN_AGENT, "chief", "task-a",
		    "stored-a", NULL);
	record_full(state_dir,
		    add_row(state_dir, "room", "clawtilla", "opus", 1, 1, 900, 12),
		    12, "room", CLAWT_USAGE_ORIGIN_AGENT, "chief", "task-b",
		    "stored-b", NULL);
	record_full(state_dir,
		    add_row(state_dir, "room", "clawtilla", "opus", 1, 1, 50, 13),
		    13, "room", CLAWT_USAGE_ORIGIN_AGENT, "chief", NULL, "mix",
		    NULL);
	write_steps(provenance,
		    "INSERT INTO steps (turn, task, path) VALUES "
		    "('prov-a', 'task-a', 'src/a.c'),"
		    "('prov-a', 'task-a', 'src/b.c'),"
		    "('stored-a', 'task-b', 'src/c.c'),"
		    "('stored-b', 'task-a', 'src/d.c'),"
		    "('mix', 'task-a', 'src/e.c'),"
		    "('mix', 'task-b', 'src/f.c');");

	{
		g_autoptr(GError) error = NULL;

		g_assert_true(clawt_usage_task_totals(ledger_path, db_path,
						      provenance, "task-a",
						      &cost, &turns, &error));
		g_assert_no_error(error);
		expect_int(given, "sum the empty row and the stored row", 470,
			   cost);
		expect_int(given, "count those two turns", 2, turns);
	}
	{
		g_autoptr(GError) error = NULL;

		g_assert_true(clawt_usage_task_totals(ledger_path, db_path,
						      provenance, "task-b",
						      &cost, &turns, &error));
		g_assert_no_error(error);
		expect_int(given, "keep a stored task id as the one count", 900,
			   cost);
		expect_int(given, "not count the ambiguous turn", 1, turns);
	}
	{
		g_autoptr(GError) error = NULL;

		g_assert_true(clawt_usage_task_totals(ledger_path, db_path,
						      missing, "task-a",
						      &cost, &turns, &error));
		g_assert_no_error(error);
		expect_int(given, "count only the stored row when provenance is missing",
			   70, cost);
		expect_int(given, "count that one stored turn", 1, turns);
	}
	{
		sqlite3 *db = NULL;
		g_autoptr(GError) error = NULL;

		g_assert_cmpint(sqlite3_open(broken, &db), ==, SQLITE_OK);
		sqlite3_close(db);
		g_assert_false(clawt_usage_task_totals(ledger_path, db_path,
						       broken, "task-a",
						       &cost, &turns, &error));
		g_assert_nonnull(error);
	}

	scratch_teardown(&scratch);
}

int
main(
	int   argc,
	char *argv[]
){
	clawt_test_init(&argc, &argv);

	g_test_add_func("/usage-ledger/origin-kinds",
			test_each_origin_kind_is_classified);
	g_test_add_func("/usage-ledger/origin-nicks",
			test_origin_kind_nicks_round_trip);
	g_test_add_func("/usage-ledger/unpriced", test_unpriced_turns_are_recognised);
	g_test_add_func("/usage-ledger/group-enumeration", test_group_enumeration);
	g_test_add_func("/usage-ledger/grouping",
			test_grouping_and_unpriced_handling);
	g_test_add_func("/usage-ledger/row-wording", test_row_wording);
	g_test_add_func("/usage-ledger/join", test_add_agent_joins_tags_to_rows);
	g_test_add_func("/usage-ledger/migrate", test_ledger_migrates_additively);
	g_test_add_func("/usage-ledger/drain-tags", test_drain_tags_new_turns_only);
	g_test_add_func("/usage-ledger/queued-tags-do-not-block",
	                test_queued_tags_do_not_block_and_keep_order);
	g_test_add_func("/usage-ledger/csv-cells",
			test_csv_cells_are_quoted_and_neutralised);
	g_test_add_func("/usage-ledger/csv-document", test_csv_document);
	g_test_add_func("/usage-ledger/payload", test_ledger_payload);
	g_test_add_func("/usage-ledger/day-tag/reply", test_day_tag_reply);
	g_test_add_func("/usage-ledger/day-agent/reply", test_day_agent_reply);
	g_test_add_func("/usage-ledger/by-values", test_by_values);
	g_test_add_func("/usage-ledger/daemon-origins",
			test_daemon_tags_each_origin_from_turn_state);
	g_test_add_func("/usage-ledger/daemon/keeps-a-run-across-a-restart",
			test_daemon_keeps_a_run_across_a_restart);
	g_test_add_func("/usage-ledger/tag/overlap",
			test_tag_turn_counts_in_each_tag_and_once_in_its_region);
	g_test_add_func("/usage-ledger/tag/regions-sum",
			test_tag_regions_add_up_to_the_total);
	g_test_add_func("/usage-ledger/tag/origin-rule",
			test_tag_rule_tags_a_trigger_turn);
	g_test_add_func("/usage-ledger/tag/untagged",
			test_tag_untagged_is_shown_and_last);
	g_test_add_func("/usage-ledger/tag/table-and-csv", test_tag_table_and_csv);
	g_test_add_func("/usage-ledger/tag/spelling", test_tag_set_spelling);
	g_test_add_func("/usage-ledger/tag/written-with-the-turn",
			test_tag_written_with_the_turn);
	g_test_add_func("/usage-ledger/daemon/tags-tasks-and-turns",
			test_daemon_tags_tasks_and_their_turns);
	g_test_add_func("/usage-ledger/daemon-ledger",
			test_daemon_answers_usage_ledger);
	g_test_add_func("/usage-ledger/work-phrases", test_work_phrases_and_parent);
	g_test_add_func("/usage-ledger/goal-keeps-the-title",
			test_goal_keeps_the_title);
	g_test_add_func("/usage-ledger/unpriced-turn-is-not-a-zero-cost",
			test_unpriced_turn_is_not_a_zero_cost);
	g_test_add_func("/usage-ledger/chart-read-does-not-write",
			test_chart_read_does_not_write_the_session_db);
	g_test_add_func("/usage-ledger/ledger-file-is-wal",
			test_ledger_file_is_wal);
	g_test_add_func("/usage-ledger/task-total-counts-a-provenance-turn",
			test_task_total_counts_a_provenance_turn);
	g_test_add_func("/usage-ledger/provenance-join",
			test_provenance_join_and_chart);
	g_test_add_func("/usage-ledger/task-tags-win",
			test_task_tags_win_over_the_title);
	g_test_add_func("/usage-ledger/bots", test_spend_by_bot);

	return g_test_run();
}
