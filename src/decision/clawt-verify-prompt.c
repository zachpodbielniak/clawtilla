/*
 * clawt-verify-prompt.c - A Matrix verification card as every client prompts it
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * VENTURE #716.  The daemon sends each verification card with its whole
 * snapshot as `verification`, so a client can draw the seven emoji on
 * their own.  For a release nobody did: every client drew the card's
 * question text in its Decisions list, where the emoji were one line in
 * a paragraph, on a page the person had not opened, for a string that
 * times out in minutes.  GTK, lrg, the web client and the CLI now each
 * prompt it -- and what a prompt shows, which answers it offers and when
 * it opens or closes are decided here, once, where a test reaches them
 * without a window, so the four cannot come to disagree.
 */

#include "clawtilla.h"
#include "decision/clawt-verify-prompt.h"

#include <string.h>

struct _ClawtVerifyPrompt {
	gatomicrefcount   refs;
	gchar            *decision_id;
	gchar            *flow_id;
	gchar            *agent;
	gchar            *other_user;
	gchar            *other_device;
	gchar            *state;
	gchar            *hint;
	gchar            *sent;
	gboolean          we_started;
	ClawtVerifyStage  stage;
	guint             emoji_count;
	gchar            *symbols[CLAWT_VERIFY_EMOJI_COUNT];
	gchar            *names[CLAWT_VERIFY_EMOJI_COUNT];
	gboolean          have_decimals;
	gint              decimals[3];
	GStrv             answers;   /* wire words, in the card's order */
};

G_DEFINE_BOXED_TYPE(ClawtVerifyPrompt, clawt_verify_prompt,
                    clawt_verify_prompt_ref, clawt_verify_prompt_unref)

/* The four answers, as a button says them and as the daemon takes them. */
static const struct {
	const gchar *label;
	const gchar *wire;
} ANSWERS[] = {
	{ "Accept",         "accept" },
	{ "Match",          "match" },
	{ "Does not match", "mismatch" },
	{ "Cancel",         "cancel" },
};

gboolean
clawt_verify_decision_id_is_one(
	const gchar *decision_id
){
	return decision_id != NULL &&
	       g_str_has_prefix(decision_id, CLAWT_VERIFY_DECISION_PREFIX);
}

/* A string member, or %NULL for anything else -- an empty one too. */
static const gchar *
member_text(JsonObject *object, const gchar *name)
{
	JsonNode *node;
	const gchar *text;

	if (object == NULL || !json_object_has_member(object, name))
		return NULL;

	node = json_object_get_member(object, name);

	if (!JSON_NODE_HOLDS_VALUE(node) ||
	    json_node_get_value_type(node) != G_TYPE_STRING)
		return NULL;

	text = json_node_get_string(node);

	return (text != NULL && text[0] != '\0') ? text : NULL;
}

/* The wire word for a label or a wire word, any case; %NULL otherwise. */
static const gchar *
answer_wire(const gchar *answer)
{
	g_autofree gchar *trimmed = NULL;
	guint i;

	if (answer == NULL)
		return NULL;

	trimmed = g_strstrip(g_strdup(answer));

	for (i = 0; i < G_N_ELEMENTS(ANSWERS); i++) {
		if (g_ascii_strcasecmp(trimmed, ANSWERS[i].label) == 0 ||
		    g_ascii_strcasecmp(trimmed, ANSWERS[i].wire) == 0)
			return ANSWERS[i].wire;
	}

	return NULL;
}

/*
 * One emoji per slot.  The daemon refuses a slot of two joined glyphs
 * already; this is the client's half of the same rule, so a card from a
 * daemon that did not (or a fixture) still cannot put a phrase in a
 * slot.  One base character, optionally a variation selector or a skin
 * tone; a keycap or flag pair is not in the SAS table.
 */
static gboolean
symbol_is_one(const gchar *symbol)
{
	const gchar *p;
	guint bases = 0;

	if (symbol == NULL || !g_utf8_validate(symbol, -1, NULL))
		return FALSE;

	for (p = symbol; *p != '\0'; p = g_utf8_next_char(p)) {
		gunichar c = g_utf8_get_char(p);

		if (c == 0xFE0F || c == 0xFE0E || (c >= 0x1F3FB && c <= 0x1F3FF))
			continue;

		if (c == 0x200D || g_unichar_iscntrl(c) || g_unichar_isspace(c))
			return FALSE;

		bases++;
	}

	return bases == 1;
}

/* All seven, each a single emoji with a name, or none at all. */
static void
read_emoji(ClawtVerifyPrompt *self, JsonObject *flow)
{
	JsonArray *emoji;
	guint i;

	if (!json_object_has_member(flow, "emoji") ||
	    !JSON_NODE_HOLDS_ARRAY(json_object_get_member(flow, "emoji")))
		return;

	emoji = json_object_get_array_member(flow, "emoji");

	if (json_array_get_length(emoji) != CLAWT_VERIFY_EMOJI_COUNT)
		return;

	for (i = 0; i < CLAWT_VERIFY_EMOJI_COUNT; i++) {
		JsonNode *node = json_array_get_element(emoji, i);
		JsonObject *one;

		if (!JSON_NODE_HOLDS_OBJECT(node))
			break;

		one = json_node_get_object(node);

		if (!symbol_is_one(member_text(one, "symbol")) ||
		    member_text(one, "name") == NULL)
			break;
	}

	/* A partial set is no set: comparing four of seven is not a check. */
	if (i != CLAWT_VERIFY_EMOJI_COUNT)
		return;

	for (i = 0; i < CLAWT_VERIFY_EMOJI_COUNT; i++) {
		JsonObject *one = json_array_get_object_element(emoji, i);

		self->symbols[i] = g_strdup(member_text(one, "symbol"));
		self->names[i] = g_strdup(member_text(one, "name"));
	}

	self->emoji_count = CLAWT_VERIFY_EMOJI_COUNT;
}

static void
read_decimals(ClawtVerifyPrompt *self, JsonObject *flow)
{
	JsonArray *decimals;
	gint values[3];
	guint i;

	if (!json_object_has_member(flow, "decimals") ||
	    !JSON_NODE_HOLDS_ARRAY(json_object_get_member(flow, "decimals")))
		return;

	decimals = json_object_get_array_member(flow, "decimals");

	if (json_array_get_length(decimals) != 3)
		return;

	for (i = 0; i < 3; i++) {
		JsonNode *node = json_array_get_element(decimals, i);
		gint64 value;

		if (!JSON_NODE_HOLDS_VALUE(node) ||
		    json_node_get_value_type(node) != G_TYPE_INT64)
			return;

		value = json_node_get_int(node);

		/* The SAS decimal range; anything else did not come from one. */
		if (value < 1000 || value > 9191)
			return;

		values[i] = (gint)value;
	}

	memcpy(self->decimals, values, sizeof(values));
	self->have_decimals = TRUE;
}

/* The card's own options, as wire words, in the order it lists them. */
static void
read_answers(ClawtVerifyPrompt *self, JsonObject *card)
{
	GPtrArray *words = g_ptr_array_new();
	JsonArray *options = NULL;
	guint i;

	if (json_object_has_member(card, "options") &&
	    JSON_NODE_HOLDS_ARRAY(json_object_get_member(card, "options")))
		options = json_object_get_array_member(card, "options");

	for (i = 0; options != NULL && i < json_array_get_length(options); i++) {
		JsonNode *node = json_array_get_element(options, i);
		const gchar *wire;

		if (!JSON_NODE_HOLDS_VALUE(node) ||
		    json_node_get_value_type(node) != G_TYPE_STRING)
			continue;

		wire = answer_wire(json_node_get_string(node));

		if (wire != NULL)
			g_ptr_array_add(words, g_strdup(wire));
	}

	g_ptr_array_add(words, NULL);
	self->answers = (GStrv)g_ptr_array_free(words, FALSE);
}

static ClawtVerifyStage
stage_for(ClawtVerifyPrompt *self)
{
	if (g_strcmp0(self->state, "requested") == 0 && !self->we_started)
		return CLAWT_VERIFY_STAGE_REQUESTED;

	if (g_strcmp0(self->state, "sas") == 0)
		return (self->emoji_count == CLAWT_VERIFY_EMOJI_COUNT)
			? CLAWT_VERIFY_STAGE_COMPARE
			: CLAWT_VERIFY_STAGE_INCOMPLETE;

	return CLAWT_VERIFY_STAGE_WAITING;
}

ClawtVerifyPrompt *
clawt_verify_prompt_new_from_card(
	JsonObject *card
){
	g_autoptr(ClawtVerifyPrompt) self = NULL;
	JsonObject *flow;
	const gchar *id;

	if (card == NULL || g_strcmp0(member_text(card, "kind"),
	                              CLAWT_VERIFY_KIND) != 0)
		return NULL;

	id = member_text(card, "id");

	if (!clawt_verify_decision_id_is_one(id) ||
	    !json_object_has_member(card, "verification") ||
	    !JSON_NODE_HOLDS_OBJECT(json_object_get_member(card, "verification")))
		return NULL;

	flow = json_object_get_object_member(card, "verification");

	self = g_new0(ClawtVerifyPrompt, 1);
	g_atomic_ref_count_init(&self->refs);
	self->decision_id = g_strdup(id);
	self->flow_id = g_strdup(member_text(flow, "id"));
	self->agent = g_strdup(member_text(card, "agent"));
	self->other_user = g_strdup(member_text(flow, "other_user"));
	self->other_device = g_strdup(member_text(flow, "other_device"));
	self->state = g_strdup(member_text(flow, "state"));
	self->hint = g_strdup(member_text(flow, "hint"));
	self->sent = g_strdup(answer_wire(member_text(card, "sent")));
	self->we_started = json_object_get_boolean_member_with_default(
		flow, "we_started", FALSE);

	read_emoji(self, flow);
	read_decimals(self, flow);
	read_answers(self, card);
	self->stage = stage_for(self);

	return g_steal_pointer(&self);
}

ClawtVerifyPrompt *
clawt_verify_prompt_ref(
	ClawtVerifyPrompt *self
){
	g_return_val_if_fail(self != NULL, NULL);

	g_atomic_ref_count_inc(&self->refs);

	return self;
}

void
clawt_verify_prompt_unref(
	ClawtVerifyPrompt *self
){
	guint i;

	if (self == NULL || !g_atomic_ref_count_dec(&self->refs))
		return;

	for (i = 0; i < CLAWT_VERIFY_EMOJI_COUNT; i++) {
		g_free(self->symbols[i]);
		g_free(self->names[i]);
	}

	g_free(self->decision_id);
	g_free(self->flow_id);
	g_free(self->agent);
	g_free(self->other_user);
	g_free(self->other_device);
	g_free(self->state);
	g_free(self->hint);
	g_free(self->sent);
	g_strfreev(self->answers);
	g_free(self);
}

const gchar *
clawt_verify_prompt_get_decision_id(
	ClawtVerifyPrompt *self
){
	g_return_val_if_fail(self != NULL, NULL);

	return self->decision_id;
}

const gchar *
clawt_verify_prompt_get_flow_id(
	ClawtVerifyPrompt *self
){
	g_return_val_if_fail(self != NULL, NULL);

	return self->flow_id;
}

const gchar *
clawt_verify_prompt_get_agent(
	ClawtVerifyPrompt *self
){
	g_return_val_if_fail(self != NULL, NULL);

	return self->agent;
}

const gchar *
clawt_verify_prompt_get_other_user(
	ClawtVerifyPrompt *self
){
	g_return_val_if_fail(self != NULL, NULL);

	return self->other_user;
}

const gchar *
clawt_verify_prompt_get_other_device(
	ClawtVerifyPrompt *self
){
	g_return_val_if_fail(self != NULL, NULL);

	return self->other_device;
}

const gchar *
clawt_verify_prompt_get_state(
	ClawtVerifyPrompt *self
){
	g_return_val_if_fail(self != NULL, NULL);

	return self->state;
}

const gchar *
clawt_verify_prompt_get_hint(
	ClawtVerifyPrompt *self
){
	g_return_val_if_fail(self != NULL, NULL);

	return self->hint;
}

const gchar *
clawt_verify_prompt_get_sent(
	ClawtVerifyPrompt *self
){
	g_return_val_if_fail(self != NULL, NULL);

	return self->sent;
}

ClawtVerifyStage
clawt_verify_prompt_get_stage(
	ClawtVerifyPrompt *self
){
	g_return_val_if_fail(self != NULL, CLAWT_VERIFY_STAGE_WAITING);

	return self->stage;
}

guint
clawt_verify_prompt_get_emoji_count(
	ClawtVerifyPrompt *self
){
	g_return_val_if_fail(self != NULL, 0);

	return self->emoji_count;
}

const gchar *
clawt_verify_prompt_get_emoji_symbol(
	ClawtVerifyPrompt *self,
	guint              index
){
	g_return_val_if_fail(self != NULL, NULL);

	return (index < self->emoji_count) ? self->symbols[index] : NULL;
}

const gchar *
clawt_verify_prompt_get_emoji_name(
	ClawtVerifyPrompt *self,
	guint              index
){
	g_return_val_if_fail(self != NULL, NULL);

	return (index < self->emoji_count) ? self->names[index] : NULL;
}

gboolean
clawt_verify_prompt_get_decimals(
	ClawtVerifyPrompt *self,
	gint               out[3]
){
	g_return_val_if_fail(self != NULL, FALSE);

	if (!self->have_decimals)
		return FALSE;

	if (out != NULL)
		memcpy(out, self->decimals, sizeof(self->decimals));

	return TRUE;
}

const gchar * const *
clawt_verify_prompt_get_answers(
	ClawtVerifyPrompt *self
){
	g_return_val_if_fail(self != NULL, NULL);

	return (const gchar * const *)self->answers;
}

gboolean
clawt_verify_prompt_offers(
	ClawtVerifyPrompt *self,
	const gchar       *wire
){
	const gchar *word;

	g_return_val_if_fail(self != NULL, FALSE);

	word = answer_wire(wire);

	return word != NULL &&
	       g_strv_contains((const gchar * const *)self->answers, word);
}

const gchar *
clawt_verify_answer_label(
	const gchar *wire
){
	guint i;

	for (i = 0; i < G_N_ELEMENTS(ANSWERS); i++) {
		if (g_strcmp0(wire, ANSWERS[i].wire) == 0)
			return ANSWERS[i].label;
	}

	return NULL;
}

const gchar *
clawt_verify_answer_from_reply(
	const gchar *reply
){
	static const struct {
		const gchar *typed;
		const gchar *wire;
	} SHORT[] = {
		{ "y", "match" }, { "yes", "match" },
		{ "n", "mismatch" }, { "no", "mismatch" },
		{ "c", "cancel" },
		{ "a", "accept" },
	};
	g_autofree gchar *trimmed = NULL;
	guint i;

	if (reply == NULL)
		return NULL;

	trimmed = g_strstrip(g_strdup(reply));

	for (i = 0; i < G_N_ELEMENTS(SHORT); i++) {
		if (g_ascii_strcasecmp(trimmed, SHORT[i].typed) == 0)
			return SHORT[i].wire;
	}

	return answer_wire(trimmed);
}

gchar *
clawt_verify_prompt_heading(
	ClawtVerifyPrompt *self
){
	GString *text;

	g_return_val_if_fail(self != NULL, NULL);

	text = g_string_new("Verify ");
	g_string_append(text, self->agent != NULL ? self->agent : "an agent");
	g_string_append(text, " with ");
	g_string_append(text, self->other_user != NULL
	                      ? self->other_user : "somebody not named yet");

	if (self->other_device != NULL)
		g_string_append_printf(text, ", device %s", self->other_device);

	return g_string_free(text, FALSE);
}

const gchar *
clawt_verify_prompt_status(
	ClawtVerifyPrompt *self
){
	g_return_val_if_fail(self != NULL, NULL);

	/* An answer already on its way says so before anything else. */
	if (self->sent != NULL) {
		if (g_strcmp0(self->sent, "match") == 0)
			return "You said they match; waiting for the other side.";
		return "Sent; waiting for the agent to answer.";
	}

	switch (self->stage) {
	case CLAWT_VERIFY_STAGE_REQUESTED:
		return "They ask to verify this device. Accept to go on, or "
		       "Cancel.";
	case CLAWT_VERIFY_STAGE_COMPARE:
		return "Compare these emoji with the ones on their screen, in "
		       "order. Match only if every one is the same.";
	case CLAWT_VERIFY_STAGE_INCOMPLETE:
		return "The agent sent no complete set of emoji to compare: "
		       "Cancel and start again.";
	case CLAWT_VERIFY_STAGE_WAITING:
		if (g_strcmp0(self->state, "requested") == 0)
			return "Asked; waiting for them to accept.";
		if (g_strcmp0(self->state, "confirmed") == 0)
			return "You said they match; waiting for the other side.";
		return "Under way; waiting for the emoji.";
	}

	return "Under way.";
}

gchar *
clawt_verify_prompt_emoji_line(
	ClawtVerifyPrompt *self
){
	GString *line;
	guint i;

	g_return_val_if_fail(self != NULL, NULL);

	if (self->emoji_count != CLAWT_VERIFY_EMOJI_COUNT)
		return NULL;

	line = g_string_new(NULL);

	for (i = 0; i < self->emoji_count; i++)
		g_string_append_printf(line, "%s%s %s", i > 0 ? "   " : "",
		                       self->symbols[i], self->names[i]);

	return g_string_free(line, FALSE);
}

gchar *
clawt_verify_prompt_decimals_line(
	ClawtVerifyPrompt *self
){
	g_return_val_if_fail(self != NULL, NULL);

	if (!self->have_decimals)
		return NULL;

	return g_strdup_printf("Or compare the numbers: %d %d %d",
	                       self->decimals[0], self->decimals[1],
	                       self->decimals[2]);
}

gboolean
clawt_verify_prompt_equal(
	ClawtVerifyPrompt *a,
	ClawtVerifyPrompt *b
){
	guint i;

	if (a == b)
		return TRUE;

	if (a == NULL || b == NULL)
		return FALSE;

	if (g_strcmp0(a->decision_id, b->decision_id) != 0 ||
	    a->stage != b->stage ||
	    g_strcmp0(a->state, b->state) != 0 ||
	    g_strcmp0(a->other_user, b->other_user) != 0 ||
	    g_strcmp0(a->other_device, b->other_device) != 0 ||
	    g_strcmp0(a->hint, b->hint) != 0 ||
	    g_strcmp0(a->sent, b->sent) != 0 ||
	    a->emoji_count != b->emoji_count ||
	    a->have_decimals != b->have_decimals ||
	    !g_strv_equal((const gchar * const *)a->answers,
	                  (const gchar * const *)b->answers))
		return FALSE;

	for (i = 0; i < a->emoji_count; i++) {
		if (g_strcmp0(a->symbols[i], b->symbols[i]) != 0 ||
		    g_strcmp0(a->names[i], b->names[i]) != 0)
			return FALSE;
	}

	return !a->have_decimals ||
	       memcmp(a->decimals, b->decimals, sizeof(a->decimals)) == 0;
}

ClawtVerifyOutcome
clawt_verify_outcome_from_answer(
	const gchar *answer
){
	if (g_strcmp0(answer, "verified") == 0)
		return CLAWT_VERIFY_OUTCOME_VERIFIED;

	if (answer != NULL && g_str_has_prefix(answer, "cancelled")) {
		if (strstr(answer, "m.timeout") != NULL)
			return CLAWT_VERIFY_OUTCOME_TIMED_OUT;
		if (strstr(answer, "m.mismatched_sas") != NULL ||
		    strstr(answer, "m.mismatched_commitment") != NULL)
			return CLAWT_VERIFY_OUTCOME_MISMATCH;
		return CLAWT_VERIFY_OUTCOME_CANCELLED;
	}

	return CLAWT_VERIFY_OUTCOME_ENDED;
}

gchar *
clawt_verify_outcome_text(
	ClawtVerifyOutcome  outcome,
	const gchar        *answer
){
	switch (outcome) {
	case CLAWT_VERIFY_OUTCOME_VERIFIED:
		return g_strdup("Verified.");
	case CLAWT_VERIFY_OUTCOME_CANCELLED:
		return g_strdup("Cancelled.");
	case CLAWT_VERIFY_OUTCOME_MISMATCH:
		return g_strdup("The emoji did not match; not verified.");
	case CLAWT_VERIFY_OUTCOME_TIMED_OUT:
		return g_strdup("Timed out; not verified.");
	case CLAWT_VERIFY_OUTCOME_ENDED:
		return (answer != NULL && answer[0] != '\0')
			? g_strdup_printf("Ended: %s", answer)
			: g_strdup("Ended; not verified.");
	}

	return g_strdup("Ended.");
}

/* ── The prompts one client shows ────────────────────────────────── */

struct _ClawtVerifyPrompts {
	GHashTable *shown;      /* decision id -> ClawtVerifyPrompt (owned) */
	GHashTable *dismissed;  /* decision ids the person closed */
	GHashTable *settled;    /* decision ids that settled: never reopened */
	GHashTable *missing;    /* shown, absent from the last listing */
};

ClawtVerifyPrompts *
clawt_verify_prompts_new(void)
{
	ClawtVerifyPrompts *self = g_new0(ClawtVerifyPrompts, 1);

	self->shown = g_hash_table_new_full(
		g_str_hash, g_str_equal, g_free,
		(GDestroyNotify)clawt_verify_prompt_unref);
	self->dismissed = g_hash_table_new_full(g_str_hash, g_str_equal,
	                                        g_free, NULL);
	self->settled = g_hash_table_new_full(g_str_hash, g_str_equal,
	                                      g_free, NULL);
	self->missing = g_hash_table_new_full(g_str_hash, g_str_equal,
	                                      g_free, NULL);

	return self;
}

void
clawt_verify_prompts_free(
	ClawtVerifyPrompts *self
){
	if (self == NULL)
		return;

	g_hash_table_unref(self->shown);
	g_hash_table_unref(self->dismissed);
	g_hash_table_unref(self->settled);
	g_hash_table_unref(self->missing);
	g_free(self);
}

void
clawt_verify_change_free(
	ClawtVerifyChange *change
){
	if (change == NULL)
		return;

	g_clear_pointer(&change->prompt, clawt_verify_prompt_unref);
	g_free(change->outcome_text);
	g_free(change);
}

static ClawtVerifyChange *
change_new(ClawtVerifyChangeKind kind, ClawtVerifyPrompt *prompt)
{
	ClawtVerifyChange *change = g_new0(ClawtVerifyChange, 1);

	change->kind = kind;
	change->prompt = clawt_verify_prompt_ref(prompt);

	return change;
}

GPtrArray *
clawt_verify_prompts_take_list(
	ClawtVerifyPrompts *self,
	JsonArray          *decisions,
	const gchar        *agent
){
	GPtrArray *changes;
	g_autoptr(GHashTable) seen = NULL;
	g_autoptr(GPtrArray) gone = NULL;
	GHashTableIter iter;
	gpointer key;
	gpointer value;
	guint i;

	g_return_val_if_fail(self != NULL, NULL);

	changes = g_ptr_array_new_with_free_func(
		(GDestroyNotify)clawt_verify_change_free);
	seen = g_hash_table_new(g_str_hash, g_str_equal);

	for (i = 0; decisions != NULL && i < json_array_get_length(decisions);
	     i++) {
		JsonNode *node = json_array_get_element(decisions, i);
		g_autoptr(ClawtVerifyPrompt) prompt = NULL;
		ClawtVerifyPrompt *was;
		const gchar *id;

		if (!JSON_NODE_HOLDS_OBJECT(node))
			continue;

		prompt = clawt_verify_prompt_new_from_card(json_node_get_object(node));

		if (prompt == NULL ||
		    (agent != NULL && g_strcmp0(prompt->agent, agent) != 0))
			continue;

		id = prompt->decision_id;
		g_hash_table_add(seen, (gpointer)json_object_get_string_member(
			json_node_get_object(node), "id"));
		g_hash_table_remove(self->missing, id);

		/*
		 * Settled already.  A listing read before the card closed can
		 * be handled after the settled event (events reach a client
		 * from an idle, replies do not), and must not open the prompt
		 * again as if it were new.
		 */
		if (g_hash_table_contains(self->settled, id))
			continue;

		was = g_hash_table_lookup(self->shown, id);

		if (was != NULL) {
			if (!clawt_verify_prompt_equal(was, prompt)) {
				g_ptr_array_add(changes,
				                change_new(CLAWT_VERIFY_CHANGE_UPDATE, prompt));
				g_hash_table_replace(self->shown, g_strdup(id),
				                     clawt_verify_prompt_ref(prompt));
			}
			continue;
		}

		/*
		 * Not shown: a card already answered from somewhere is not
		 * prompted afresh, and nor is one the person closed.
		 */
		if (prompt->sent != NULL ||
		    g_hash_table_contains(self->dismissed, id))
			continue;

		g_ptr_array_add(changes, change_new(CLAWT_VERIFY_CHANGE_OPEN, prompt));
		g_hash_table_replace(self->shown, g_strdup(id),
		                     clawt_verify_prompt_ref(prompt));
	}

	/*
	 * Shown, and not listed any more: it went without a settled event
	 * reaching this client -- a reconnect that missed it, or a card the
	 * daemon dropped.  The prompt still closes, and says it ended -- but
	 * only when a second listing agrees.  The first may have been read
	 * just after the card closed and handled before the settled event
	 * saying how, and "Ended" over a verification that worked is wrong.
	 */
	gone = g_ptr_array_new_with_free_func(g_free);
	g_hash_table_iter_init(&iter, self->shown);
	while (g_hash_table_iter_next(&iter, &key, &value)) {
		ClawtVerifyPrompt *prompt = value;

		if (agent != NULL && g_strcmp0(prompt->agent, agent) != 0)
			continue;

		if (g_hash_table_contains(seen, key))
			continue;

		if (g_hash_table_contains(self->missing, key))
			g_ptr_array_add(gone, g_strdup(key));
		else
			g_hash_table_add(self->missing, g_strdup(key));
	}

	for (i = 0; i < gone->len; i++) {
		ClawtVerifyChange *close = clawt_verify_prompts_take_settled(
			self, g_ptr_array_index(gone, i), NULL);

		if (close != NULL)
			g_ptr_array_add(changes, close);
	}

	/*
	 * A dismissed or settled card that is no longer listed is gone for
	 * good (ids are never reused), so it is forgotten.  Only when the
	 * listing covered every agent: one filtered to an agent says
	 * nothing about the others' cards.
	 */
	if (agent == NULL) {
		g_hash_table_iter_init(&iter, self->dismissed);
		while (g_hash_table_iter_next(&iter, &key, NULL)) {
			if (!g_hash_table_contains(seen, key))
				g_hash_table_iter_remove(&iter);
		}

		g_hash_table_iter_init(&iter, self->settled);
		while (g_hash_table_iter_next(&iter, &key, NULL)) {
			if (!g_hash_table_contains(seen, key))
				g_hash_table_iter_remove(&iter);
		}
	}

	return changes;
}

ClawtVerifyChange *
clawt_verify_prompts_take_settled(
	ClawtVerifyPrompts *self,
	const gchar        *decision_id,
	const gchar        *answer
){
	ClawtVerifyPrompt *prompt;
	ClawtVerifyChange *change;

	g_return_val_if_fail(self != NULL, NULL);

	if (decision_id == NULL)
		return NULL;

	g_hash_table_remove(self->dismissed, decision_id);
	g_hash_table_remove(self->missing, decision_id);
	g_hash_table_add(self->settled, g_strdup(decision_id));
	prompt = g_hash_table_lookup(self->shown, decision_id);

	if (prompt == NULL)
		return NULL;

	change = change_new(CLAWT_VERIFY_CHANGE_CLOSE, prompt);
	change->outcome = clawt_verify_outcome_from_answer(answer);
	change->outcome_text = clawt_verify_outcome_text(change->outcome, answer);
	g_hash_table_remove(self->shown, decision_id);

	return change;
}

void
clawt_verify_prompts_dismiss(
	ClawtVerifyPrompts *self,
	const gchar        *decision_id
){
	g_return_if_fail(self != NULL);

	if (decision_id == NULL ||
	    !g_hash_table_remove(self->shown, decision_id))
		return;

	g_hash_table_add(self->dismissed, g_strdup(decision_id));
}

ClawtVerifyPrompt *
clawt_verify_prompts_get(
	ClawtVerifyPrompts *self,
	const gchar        *decision_id
){
	g_return_val_if_fail(self != NULL, NULL);

	return (decision_id != NULL)
		? g_hash_table_lookup(self->shown, decision_id) : NULL;
}
