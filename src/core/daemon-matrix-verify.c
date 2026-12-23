/*
 * daemon-matrix-verify.c - Matrix device verification as decision cards
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * VENTURE #476, the clawtilla half of libreclaw 0.42.0's device
 * verification (libreclaw docs/bridge.org, "Matrix device verification").
 *
 * An agent running the encrypted matrix-glib channel reports each of its
 * device verifications over the link as matrix.verification, and answers
 * every matrix.verify with one matrix.verify_result.  Here:
 *
 *   - every open flow is a card in the Decisions inbox, keyed by agent
 *     and flow id: who is on the other side, the state, at `sas` the
 *     seven emoji with their names and the three numbers, and the
 *     plaintext-refused hint when there is one;
 *   - the operator answers Accept, Match, Does not match or Cancel; the
 *     answer goes back as matrix.verify `decide` to that agent and no
 *     other;
 *   - the card moves with every frame and closes when the flow ends, when
 *     the agent's link goes, or when the agent says the flow is gone;
 *   - the operator starts a verification (matrix.verify.start) and
 *     bootstraps cross-signing (matrix.verify.bootstrap) from the
 *     integration page; matrix.verify.status says whether the agent can,
 *     and where its recovery key file is.
 *
 * Cards are memory, never the decision store.  The store is SQLite
 * written on the main loop, and a card changes several times a minute
 * while two people compare emoji -- each change would have been a
 * synchronous write on the daemon's loop.  Nothing is lost by it: the
 * agent sends every open flow again after each hello, so a restarted
 * daemon draws them again, and a flow outlives neither end.
 *
 * What nobody but the operator may do: answer a card.  An agent socket
 * never reaches decision.answer (daemon-agent-socket.c lists it as
 * refused), and clawtilla_decision_answer answers only decisions in the
 * store routed to the asking agent -- a card is in neither.  A card has
 * no default and no deadline, so it never settles by itself.
 *
 * Secrets.  A card carries only what the short authentication string
 * shows.  Every string the other side chose arrives escaped from
 * libreclaw and is shown as it arrived -- never unescaped -- after one
 * more pass here that escapes anything still able to break a line or
 * reorder text (clawt_matrix_verify_display_text()).  The bootstrap's
 * password is wiped from the request and the frame once sent, and never
 * logged.  The recovery key crosses the IPC socket once, in the
 * bootstrap's own answer; it is written 0600 under
 * secrets.dir/matrix/<agent>/ by a worker thread, and matrix.verify.status
 * gives only its path afterwards.
 *
 * Nothing here touches a file, a socket or a database on the main loop
 * but the link's own frame write, which is how every frame to an agent
 * goes (ClawtLink writes synchronously; see the hand-back of #476).
 */

#include "clawtilla.h"

#include <glib/gstdio.h>
#include <string.h>

#include "core/daemon-matrix-verify.h"

/* The longest flow id accepted: libreclaw's are UUIDs. */
#define FLOW_ID_MAX (128)

/* The longest peer string shown, in characters. */
#define DISPLAY_MAX (256)

/* The longest password passed on, in bytes. */
#define PASSWORD_MAX (1024)

/*
 * A worker's GTask, its completion bound to the daemon's context: the
 * context pushed around g_task_new(), which reads the thread-default.
 */
static GTask *
matrix_verify_task_new(ClawtDaemon *self, GAsyncReadyCallback callback)
{
	GMainContext *context = self->main_context;
	GTask *task;

	if (context != NULL)
		g_main_context_push_thread_default(context);
	task = g_task_new(NULL, NULL, callback, NULL);
	if (context != NULL)
		g_main_context_pop_thread_default(context);

	return task;
}

/* ── State ───────────────────────────────────────────────────────── */

typedef struct {
	gchar      *decision_id;   /* "mxv-" + a UUID */
	gchar      *agent_id;
	gchar      *flow_id;
	JsonObject *flow;          /* the last snapshot, made safe to show */
	gchar      *sent;          /* a decision on its way, or NULL */
	gchar      *note;          /* why the last answer did nothing, or NULL */
	gint64      created_at;
} VerifyCard;

typedef enum {
	REQUEST_DECIDE,
	REQUEST_START,
	REQUEST_BOOTSTRAP
} RequestKind;

typedef struct {
	ClawtDaemon     *daemon;       /* borrowed: requests die with it */
	RequestKind      kind;
	gchar           *envelope_id;
	gchar           *agent_id;
	gchar           *decision_id;  /* REQUEST_DECIDE */
	gchar           *decision;     /* REQUEST_DECIDE */
	ClawtIpcPending *pending;      /* START / BOOTSTRAP, owned */
	GSource         *timeout;      /* owned */
} VerifyRequest;

struct _ClawtMatrixVerify {
	GHashTable *cards;      /* decision id -> VerifyCard (owned) */
	GHashTable *by_flow;    /* "agent\x1f" "flow" -> VerifyCard (borrowed) */
	GHashTable *requests;   /* envelope id -> VerifyRequest (owned) */
	GHashTable *expired;    /* envelope id -> ExpiredBootstrap (owned) */
	GHashTable *generation; /* agent -> how many keys written, as a pointer */
	GHashTable *late_saved; /* agent -> when a late key was written (gint64*) */
	guint64     serial;

	/* How long answers may take, in milliseconds (a test shortens them). */
	guint       decide_ms;
	guint       request_ms;
	guint       late_ms;
};

/*
 * A bootstrap whose answer did not come in time.  The agent may still
 * have made the keys -- a slow user-interactive auth is the usual cause
 * -- and its answer then carries the only recovery key there will ever
 * be, so it is waited for a while longer and written if it comes.
 */
typedef struct {
	gchar   *agent_id;
	GSource *timer;          /* owned: forgets the record */
	guint    generation;     /* the agent's key generation when it expired */
	gboolean abandoned;      /* the operator bootstrapped again regardless */
	gboolean refusal_said;   /* a late refusal was published; still waiting */
	guint    ignored;        /* late frames not taken, the first logged */
} ExpiredBootstrap;

static void
expired_bootstrap_free(gpointer data)
{
	ExpiredBootstrap *expired = data;

	/*
	 * The rest of the ignored frames, counted rather than logged one by
	 * one: an agent repeating junk wrote a log line per frame for as
	 * long as the slot lived.
	 */
	if (expired->ignored > 1)
		g_message("matrix verify: %u more late bootstrap answers from %s "
		          "were ignored", expired->ignored - 1, expired->agent_id);

	if (expired->timer != NULL) {
		g_source_destroy(expired->timer);
		g_source_unref(expired->timer);
	}
	g_free(expired->agent_id);
	g_free(expired);
}

static void
verify_card_free(gpointer data)
{
	VerifyCard *card = data;

	g_free(card->decision_id);
	g_free(card->agent_id);
	g_free(card->flow_id);
	g_clear_pointer(&card->flow, json_object_unref);
	g_free(card->sent);
	g_free(card->note);
	g_free(card);
}

/*
 * A request is freed with its pending still held only when the daemon
 * goes: it is answered as failed then, so no client waits on nothing.
 */
static void
verify_request_free(gpointer data)
{
	VerifyRequest *request = data;

	if (request->timeout != NULL) {
		g_source_destroy(request->timeout);
		g_source_unref(request->timeout);
	}

	if (request->pending != NULL)
		clawt_ipc_pending_respond(request->pending,
			clawt_ipc_error_new(
				clawt_ipc_pending_get_request(request->pending),
				CLAWT_ERROR_CANCELLED, "the daemon is stopping"));

	g_free(request->envelope_id);
	g_free(request->agent_id);
	g_free(request->decision_id);
	g_free(request->decision);
	g_free(request);
}

/* Defined with the late answers, used by the key writer before them. */
static guint key_generation(struct _ClawtMatrixVerify *state,
                            const gchar               *agent_id);
static void  publish_late(ClawtDaemon *self, const gchar *kind,
                          const gchar *agent_id, const gchar *message);

static gchar *
flow_key(const gchar *agent_id, const gchar *flow_id)
{
	return g_strconcat(agent_id, "\x1f", flow_id, NULL);
}

void
clawt_daemon_matrix_verify_setup(ClawtDaemon *self)
{
	struct _ClawtMatrixVerify *state;

	g_return_if_fail(CLAWT_IS_DAEMON(self));

	if (self->matrix_verify != NULL)
		return;

	state = g_new0(struct _ClawtMatrixVerify, 1);
	state->cards = g_hash_table_new_full(g_str_hash, g_str_equal, NULL,
	                                     verify_card_free);
	state->by_flow = g_hash_table_new_full(g_str_hash, g_str_equal,
	                                       g_free, NULL);
	state->requests = g_hash_table_new_full(g_str_hash, g_str_equal,
	                                        NULL, verify_request_free);
	state->expired = g_hash_table_new_full(g_str_hash, g_str_equal,
	                                       g_free, expired_bootstrap_free);
	state->generation = g_hash_table_new_full(g_str_hash, g_str_equal,
	                                          g_free, NULL);
	state->late_saved = g_hash_table_new_full(g_str_hash, g_str_equal,
	                                          g_free, g_free);
	state->decide_ms = CLAWT_MATRIX_VERIFY_DECIDE_SECONDS * 1000;
	state->request_ms = CLAWT_MATRIX_VERIFY_REQUEST_SECONDS * 1000;
	state->late_ms = CLAWT_MATRIX_VERIFY_LATE_SECONDS * 1000;
	self->matrix_verify = state;
}

void
clawt_daemon_matrix_verify_teardown(ClawtDaemon *self)
{
	struct _ClawtMatrixVerify *state;

	g_return_if_fail(CLAWT_IS_DAEMON(self));

	state = self->matrix_verify;
	if (state == NULL)
		return;

	self->matrix_verify = NULL;

	/* Requests first: each may still answer a client. */
	g_hash_table_destroy(state->requests);
	g_hash_table_destroy(state->expired);
	g_hash_table_destroy(state->generation);
	g_hash_table_destroy(state->late_saved);
	g_hash_table_destroy(state->by_flow);
	g_hash_table_destroy(state->cards);
	g_free(state);
}

/* ── Showing what the other side chose ───────────────────────────── */

/*
 * One more escape over a string libreclaw already escaped
 * (lc_verification_escape()): anything that could start a new line,
 * reorder the text around it or hide in it is written as \uXXXX, the
 * bytes that are not UTF-8 are replaced, and the length is bounded.
 * Nothing is ever unescaped: a backslash stays a backslash, so a string
 * libreclaw escaped reads exactly as it did.  Emoji -- their joiners and
 * variation selectors included -- pass through.
 *
 * Returns: (transfer full) (nullable): the text to show, or %NULL for
 *   %NULL
 */
/*
 * Whether @c is escaped rather than drawn.  By Unicode class, not by a
 * list (VENTURE #476 round 3): every control, format, private-use,
 * unassigned and separator character -- zero width spaces and joiners,
 * bidi overrides and isolates, the soft hyphen, the tag characters --
 * plus what draws nothing although its class says otherwise: the Hangul
 * fillers, the combining grapheme joiner, the Mongolian vowel separator
 * and every variation selector.
 *
 * @emoji: the one exception, for an emoji slot's symbol: U+FE0F, the
 *   emoji presentation selector, which libreclaw's SAS table carries on
 *   several symbols.  Peer strings (user, device, room, hint, reason)
 *   never get it.
 */
static gboolean
must_escape(gunichar c, gboolean emoji)
{
	if (emoji && c == 0xfe0f)
		return FALSE;

	switch (g_unichar_type(c)) {
	case G_UNICODE_CONTROL:
	case G_UNICODE_FORMAT:
	case G_UNICODE_UNASSIGNED:
	case G_UNICODE_PRIVATE_USE:
	case G_UNICODE_SURROGATE:
	case G_UNICODE_LINE_SEPARATOR:
	case G_UNICODE_PARAGRAPH_SEPARATOR:
		return TRUE;
	default:
		break;
	}

	/* Hangul fillers: letters by class, blank on screen */
	if (c == 0x115f || c == 0x1160 || c == 0x3164 || c == 0xffa0)
		return TRUE;

	/* variation selectors, both blocks */
	if ((c >= 0xfe00 && c <= 0xfe0f) || (c >= 0xe0100 && c <= 0xe01ef))
		return TRUE;

	/* combining grapheme joiner; Mongolian vowel separator */
	if (c == 0x034f || c == 0x180e)
		return TRUE;

	return FALSE;
}

/*
 * One more escape over a string libreclaw already escaped
 * (lc_verification_escape()): anything that could start a new line,
 * reorder the text around it, hide in it or join it to its neighbour
 * (must_escape()) is written as \uXXXX, the bytes that are not UTF-8 are
 * replaced, and the length is bounded.  Nothing is ever unescaped: a
 * backslash stays a backslash, so a string libreclaw escaped reads
 * exactly as it did.
 *
 * Returns: (transfer full) (nullable): the text to show, or %NULL for
 *   %NULL
 */
static gchar *
display_text_full(const gchar *text, gboolean emoji)
{
	g_autofree gchar *valid = NULL;
	GString *out;
	const gchar *p;
	gsize count = 0;

	if (text == NULL)
		return NULL;

	valid = g_utf8_make_valid(text, -1);
	out = g_string_new(NULL);

	for (p = valid; *p != '\0' && count < DISPLAY_MAX;
	     p = g_utf8_next_char(p), count++) {
		gunichar c = g_utf8_get_char(p);

		if (must_escape(c, emoji))
			g_string_append_printf(out, "\\u%04x", (guint)c);
		else
			g_string_append_unichar(out, c);
	}

	if (*p != '\0')
		g_string_append(out, "\342\200\246");

	return g_string_free(out, FALSE);
}

/* A peer string, made safe to show. */
static gchar *
display_text(const gchar *text)
{
	return display_text_full(text, FALSE);
}

/*
 * An emoji slot's symbol: one emoji, optionally with U+FE0F after it,
 * and nothing else.  Anything longer -- two emoji, or two joined by a
 * ZWJ into what draws as one glyph -- is not a slot, and the set it is
 * in is not shown at all.
 */
static gboolean
emoji_symbol_is_one(const gchar *symbol)
{
	glong length;
	gunichar first;

	if (symbol == NULL || !g_utf8_validate(symbol, -1, NULL))
		return FALSE;

	length = g_utf8_strlen(symbol, -1);
	if (length < 1 || length > 2)
		return FALSE;

	first = g_utf8_get_char(symbol);
	if (must_escape(first, FALSE))
		return FALSE;

	return length == 1 ||
	       g_utf8_get_char(g_utf8_next_char(symbol)) == 0xfe0f;
}

/* A string member, or %NULL when absent or not a string. */
static const gchar *
member_string(JsonObject *object, const gchar *member)
{
	JsonNode *node;

	if (object == NULL || !json_object_has_member(object, member))
		return NULL;

	node = json_object_get_member(object, member);
	if (!JSON_NODE_HOLDS_VALUE(node) ||
	    json_node_get_value_type(node) != G_TYPE_STRING)
		return NULL;

	return json_node_get_string(node);
}

static void
set_display_member(JsonObject *into, JsonObject *from, const gchar *member)
{
	g_autofree gchar *shown = display_text(member_string(from, member));

	if (shown != NULL && *shown != '\0')
		json_object_set_string_member(into, member, shown);
}

/* A flow id the daemon will send back: libreclaw's are UUIDs. */
static gboolean
flow_id_is_valid(const gchar *id)
{
	const gchar *p;

	if (id == NULL || *id == '\0' || strlen(id) > FLOW_ID_MAX)
		return FALSE;

	for (p = id; *p != '\0'; p++) {
		if (!g_ascii_isalnum(*p) && *p != '-' && *p != '_' && *p != '.')
			return FALSE;
	}

	return TRUE;
}

/*
 * The snapshot as a card shows it: the members libreclaw documents,
 * each made safe to show, and nothing else.  The emoji are kept only as
 * a complete set of seven and the numbers only as three, each in the
 * range a short authentication string gives (1000 to 9191): half a set
 * is not something anybody should compare.
 *
 * Returns: (transfer full) (nullable): the snapshot, or %NULL when the
 *   payload names no flow the daemon can answer
 */
static JsonObject *
safe_flow(JsonObject *payload)
{
	g_autoptr(JsonObject) flow = NULL;
	const gchar *id = member_string(payload, "id");
	const gchar *state = member_string(payload, "state");

	if (!flow_id_is_valid(id) || state == NULL)
		return NULL;

	flow = json_object_new();
	json_object_set_string_member(flow, "id", id);
	set_display_member(flow, payload, "state");
	set_display_member(flow, payload, "other_user");
	set_display_member(flow, payload, "other_device");
	set_display_member(flow, payload, "room_id");
	set_display_member(flow, payload, "cancel_code");
	set_display_member(flow, payload, "cancel_reason");
	set_display_member(flow, payload, "hint");
	json_object_set_boolean_member(flow, "we_started",
		json_object_get_boolean_member_with_default(payload,
			"we_started", FALSE));

	if (json_object_has_member(payload, "emoji") &&
	    JSON_NODE_HOLDS_ARRAY(json_object_get_member(payload, "emoji"))) {
		JsonArray *emoji = json_object_get_array_member(payload, "emoji");
		g_autoptr(JsonArray) kept = json_array_new();
		guint i;

		for (i = 0; i < json_array_get_length(emoji); i++) {
			JsonNode *node = json_array_get_element(emoji, i);
			JsonObject *one;
			g_autofree gchar *symbol = NULL;
			g_autofree gchar *name = NULL;
			JsonObject *safe;

			if (!JSON_NODE_HOLDS_OBJECT(node))
				break;

			one = json_node_get_object(node);
			if (!emoji_symbol_is_one(member_string(one, "symbol")))
				break;
			symbol = display_text_full(member_string(one, "symbol"), TRUE);
			name = display_text(member_string(one, "name"));
			if (symbol == NULL || *symbol == '\0' || name == NULL)
				break;

			safe = json_object_new();
			json_object_set_string_member(safe, "symbol", symbol);
			json_object_set_string_member(safe, "name", name);
			json_array_add_object_element(kept, safe);
		}

		if (i == 7 && json_array_get_length(emoji) == 7)
			json_object_set_array_member(flow, "emoji",
				json_array_ref(kept));
	}

	if (json_object_has_member(payload, "decimals") &&
	    JSON_NODE_HOLDS_ARRAY(json_object_get_member(payload,
	                                                 "decimals"))) {
		JsonArray *decimals = json_object_get_array_member(payload,
		                                                   "decimals");
		g_autoptr(JsonArray) kept = json_array_new();
		guint i;

		for (i = 0; i < json_array_get_length(decimals); i++) {
			JsonNode *node = json_array_get_element(decimals, i);
			gint64 value;

			if (!JSON_NODE_HOLDS_VALUE(node) ||
			    json_node_get_value_type(node) != G_TYPE_INT64)
				break;

			value = json_node_get_int(node);
			if (value < 1000 || value > 9191)
				break;

			json_array_add_int_element(kept, value);
		}

		if (i == 3 && json_array_get_length(decimals) == 3)
			json_object_set_array_member(flow, "decimals",
				json_array_ref(kept));
	}

	return g_steal_pointer(&flow);
}

static const gchar *
flow_state(VerifyCard *card)
{
	return member_string(card->flow, "state");
}

static gboolean
state_is_final(const gchar *state)
{
	return g_strcmp0(state, "done") == 0 ||
	       g_strcmp0(state, "cancelled") == 0;
}

/* ── Answers ─────────────────────────────────────────────────────── */

/*
 * The four answers, as a person reads them and as libreclaw takes them.
 * The label is what the card offers; the wire word is what `decide`
 * carries.  Either is accepted back, in any case, so the CLI's
 * `decision answer <id> match` works as the button does.
 */
static const struct {
	const gchar *label;
	const gchar *wire;
} ANSWERS[] = {
	{ "Accept",         "accept" },
	{ "Match",          "match" },
	{ "Does not match", "mismatch" },
	{ "Cancel",         "cancel" },
};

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

static const gchar *
answer_label(const gchar *wire)
{
	guint i;

	for (i = 0; i < G_N_ELEMENTS(ANSWERS); i++) {
		if (g_strcmp0(wire, ANSWERS[i].wire) == 0)
			return ANSWERS[i].label;
	}

	return wire;
}

/*
 * What a card offers now, by the flow's state: an incoming request is
 * accepted or cancelled, the emoji are matched or not, and anything
 * else open can only be cancelled.  Accept is never offered on a flow
 * the agent started -- libreclaw would refuse it as wrong_state.
 */
static GPtrArray *
card_options(VerifyCard *card)
{
	GPtrArray *options = g_ptr_array_new();
	const gchar *state = flow_state(card);
	gboolean we_started = json_object_get_boolean_member_with_default(
		card->flow, "we_started", FALSE);

	if (g_strcmp0(state, "requested") == 0 && !we_started)
		g_ptr_array_add(options, (gpointer)"Accept");

	if (g_strcmp0(state, "sas") == 0 &&
	    json_object_has_member(card->flow, "emoji")) {
		g_ptr_array_add(options, (gpointer)"Match");
		g_ptr_array_add(options, (gpointer)"Does not match");
	}

	g_ptr_array_add(options, (gpointer)"Cancel");
	g_ptr_array_add(options, NULL);

	return options;
}

static gboolean
card_offers(VerifyCard *card, const gchar *wire)
{
	g_autoptr(GPtrArray) options = card_options(card);
	guint i;

	for (i = 0; g_ptr_array_index(options, i) != NULL; i++) {
		if (g_strcmp0(answer_wire(g_ptr_array_index(options, i)),
		              wire) == 0)
			return TRUE;
	}

	return FALSE;
}

/* ── The card's text ─────────────────────────────────────────────── */

static const gchar *
state_words(VerifyCard *card)
{
	const gchar *state = flow_state(card);
	gboolean we_started = json_object_get_boolean_member_with_default(
		card->flow, "we_started", FALSE);

	if (g_strcmp0(state, "requested") == 0)
		return we_started
			? "Asked; waiting for them to accept."
			: "They ask to verify this device. Accept to go on, or Cancel.";
	if (g_strcmp0(state, "ready") == 0)
		return "Both sides are ready; waiting for the emoji.";
	if (g_strcmp0(state, "started") == 0)
		return "Started; waiting for the emoji.";
	if (g_strcmp0(state, "sas") == 0)
		return json_object_has_member(card->flow, "emoji")
			? "Compare these emoji with the ones on their screen, in "
			  "order. Match only if every one is the same; anything "
			  "else is Does not match."
			: "The agent sent no complete set of emoji to compare: "
			  "Cancel and start again.";
	if (g_strcmp0(state, "confirmed") == 0)
		return "You said they match; waiting for the other side.";

	return NULL;
}

/*
 * The question a card asks, from its snapshot.  Every peer string in it
 * was made safe to show by safe_flow(); the agent id is the daemon's own.
 */
static gchar *
card_question(VerifyCard *card)
{
	GString *text = g_string_new(NULL);
	const gchar *user = member_string(card->flow, "other_user");
	const gchar *device = member_string(card->flow, "other_device");
	const gchar *room = member_string(card->flow, "room_id");
	const gchar *state = flow_state(card);
	const gchar *words = state_words(card);
	const gchar *hint = member_string(card->flow, "hint");

	g_string_append_printf(text, "Matrix device verification for %s with %s",
	                       card->agent_id,
	                       user != NULL ? user : "(somebody not named yet)");
	if (device != NULL)
		g_string_append_printf(text, ", device %s", device);
	if (room != NULL)
		g_string_append_printf(text, ", in room %s", room);
	g_string_append(text, ".\n");

	if (words != NULL)
		g_string_append_printf(text, "%s\n", words);
	else
		g_string_append_printf(text, "State: %s.\n",
		                       state != NULL ? state : "?");

	if (g_strcmp0(state, "sas") == 0 &&
	    json_object_has_member(card->flow, "emoji")) {
		JsonArray *emoji = json_object_get_array_member(card->flow,
		                                                "emoji");
		guint i;

		for (i = 0; i < json_array_get_length(emoji); i++) {
			JsonObject *one = json_array_get_object_element(emoji, i);

			g_string_append_printf(text, "%s%s %s",
			                       i > 0 ? "   " : "",
			                       member_string(one, "symbol"),
			                       member_string(one, "name"));
		}
		g_string_append_c(text, '\n');
	}

	if (g_strcmp0(state, "sas") == 0 &&
	    json_object_has_member(card->flow, "decimals")) {
		JsonArray *decimals = json_object_get_array_member(card->flow,
		                                                   "decimals");

		g_string_append_printf(text,
			"Or compare the numbers: %" G_GINT64_FORMAT " %"
			G_GINT64_FORMAT " %" G_GINT64_FORMAT "\n",
			json_array_get_int_element(decimals, 0),
			json_array_get_int_element(decimals, 1),
			json_array_get_int_element(decimals, 2));
	}

	if (hint != NULL)
		g_string_append_printf(text, "Note: %s\n", hint);

	if (card->sent != NULL)
		g_string_append_printf(text, "Sent \"%s\" to %s; waiting for it to "
		                       "answer.\n", answer_label(card->sent),
		                       card->agent_id);

	if (card->note != NULL)
		g_string_append_printf(text, "%s\n", card->note);

	/* No trailing newline: clients draw the text as it is. */
	if (text->len > 0 && text->str[text->len - 1] == '\n')
		g_string_truncate(text, text->len - 1);

	return g_string_free(text, FALSE);
}

/*
 * The card as a #ClawtDecision, for the helpers every other decision
 * goes through.  It has no default and no deadline: it never settles
 * by itself.
 */
static ClawtDecision *
card_decision(VerifyCard *card)
{
	g_autofree gchar *question = card_question(card);
	g_autoptr(GPtrArray) options = card_options(card);
	ClawtDecision *decision;

	decision = clawt_decision_new(card->decision_id, card->agent_id,
	                              question);
	clawt_decision_set_options(decision,
		(const gchar * const *)options->pdata);
	clawt_decision_set_created_at(decision, card->created_at);

	return decision;
}

/*
 * The card on the wire: the decision object every client already draws,
 * with `kind` (so a client can offer only the buttons) and the snapshot
 * as `verification` (so one can draw the emoji on its own).  `urgent`
 * is true: a short authentication string times out in minutes.
 */
static JsonNode *
card_node(VerifyCard *card, gint64 now)
{
	g_autoptr(ClawtDecision) decision = card_decision(card);
	g_autoptr(JsonBuilder) builder = json_builder_new();
	JsonNode *node;
	JsonObject *object;

	clawt_daemon_add_decision_object(builder, decision, now);
	node = json_builder_get_root(builder);
	object = json_node_get_object(node);

	json_object_set_string_member(object, "kind", CLAWT_MATRIX_VERIFY_KIND);
	json_object_set_boolean_member(object, "urgent", TRUE);
	json_object_set_object_member(object, "verification",
	                              json_object_ref(card->flow));
	if (card->sent != NULL)
		json_object_set_string_member(object, "sent", card->sent);

	return node;
}

/* ── Publishing ──────────────────────────────────────────────────── */

/* Every client redraws its inbox: a card was made or moved on. */
static void
publish_changed(ClawtDaemon *self, VerifyCard *card)
{
	g_autoptr(ClawtDecision) decision = card_decision(card);

	clawt_daemon_publish_decision_asked(self, decision);
}

/*
 * Closes a card: gone from the inbox, and said so.  @answer is what
 * became of it ("verified", "cancelled ...", "the agent stopped").
 */
static void
close_card(ClawtDaemon *self, VerifyCard *card, const gchar *answer,
           gboolean verified)
{
	struct _ClawtMatrixVerify *state = self->matrix_verify;
	g_autoptr(ClawtDecision) decision = card_decision(card);
	g_autofree gchar *key = flow_key(card->agent_id, card->flow_id);
	gint64 now = g_get_real_time() / G_USEC_PER_SEC;

	clawt_decision_answer(decision, answer, now);
	if (!verified)
		clawt_decision_set_state(decision, CLAWT_DECISION_DISMISSED);

	g_hash_table_remove(state->by_flow, key);
	g_hash_table_remove(state->cards, card->decision_id);

	clawt_daemon_publish_decision_settled(self, decision,
	                                      verified ? "answered" : "dismissed");
}

/* ── The agent's frames ──────────────────────────────────────────── */

/*
 * One matrix.verification: makes the flow's card, moves it on, or closes
 * it.  Also how a start's answer is drawn, since it carries the new
 * flow in the same shape.
 */
static void
take_flow(ClawtDaemon *self, const gchar *agent_id, JsonObject *payload)
{
	struct _ClawtMatrixVerify *state = self->matrix_verify;
	g_autoptr(JsonObject) flow = safe_flow(payload);
	g_autofree gchar *key = NULL;
	VerifyCard *card;
	const gchar *now_state;
	guint held = 0;
	GHashTableIter iter;
	gpointer value;

	if (state == NULL || agent_id == NULL)
		return;

	if (flow == NULL) {
		g_message("matrix verify: %s sent a flow with no usable id or "
		          "state; ignored", agent_id);
		return;
	}

	key = flow_key(agent_id, member_string(flow, "id"));
	card = g_hash_table_lookup(state->by_flow, key);
	now_state = member_string(flow, "state");

	/* An ended flow closes its card, and makes none. */
	if (state_is_final(now_state)) {
		g_autofree gchar *how = NULL;

		if (card == NULL)
			return;

		if (g_strcmp0(now_state, "done") == 0) {
			close_card(self, card, "verified", TRUE);
			return;
		}

		how = g_strdup_printf("cancelled%s%s",
			member_string(flow, "cancel_code") != NULL ? ": " : "",
			member_string(flow, "cancel_code") != NULL
				? member_string(flow, "cancel_code") : "");
		close_card(self, card, how, FALSE);
		return;
	}

	if (card == NULL) {
		g_autofree gchar *uuid = g_uuid_string_random();

		/* Bounded, so one agent cannot fill the inbox. */
		g_hash_table_iter_init(&iter, state->cards);
		while (g_hash_table_iter_next(&iter, NULL, &value)) {
			if (g_strcmp0(((VerifyCard *)value)->agent_id, agent_id) == 0)
				held++;
		}

		if (held >= CLAWT_MATRIX_VERIFY_MAX_CARDS) {
			g_message("matrix verify: %s has %u open verifications "
			          "already; another one is not shown", agent_id, held);
			return;
		}

		card = g_new0(VerifyCard, 1);
		card->decision_id = g_strconcat(CLAWT_MATRIX_VERIFY_DECISION_PREFIX,
		                                uuid, NULL);
		card->agent_id = g_strdup(agent_id);
		card->flow_id = g_strdup(member_string(flow, "id"));
		card->created_at = g_get_real_time() / G_USEC_PER_SEC;
		g_hash_table_insert(state->cards, card->decision_id, card);
		g_hash_table_insert(state->by_flow, g_steal_pointer(&key), card);
	} else if (g_strcmp0(flow_state(card), now_state) != 0) {
		/* The flow moved on: an answer sent before is spent. */
		g_clear_pointer(&card->sent, g_free);
		g_clear_pointer(&card->note, g_free);
	}

	g_clear_pointer(&card->flow, json_object_unref);
	card->flow = g_steal_pointer(&flow);

	publish_changed(self, card);
}

void
clawt_daemon_on_matrix_verification(ClawtLinkServer *server,
                                    const gchar     *agent_id,
                                    JsonObject      *payload,
                                    gpointer         user_data)
{
	(void)server;

	take_flow(CLAWT_DAEMON(user_data), agent_id, payload);
}

/* libreclaw's `reason` as the daemon's error code. */
static gint
reason_code(const gchar *reason)
{
	if (g_strcmp0(reason, "unsupported") == 0)
		return CLAWT_ERROR_NOT_SUPPORTED;
	if (g_strcmp0(reason, "invalid") == 0)
		return CLAWT_ERROR_INVALID_ARGUMENT;
	if (g_strcmp0(reason, "not_connected") == 0)
		return CLAWT_ERROR_NOT_CONNECTED;
	if (g_strcmp0(reason, "not_found") == 0)
		return CLAWT_ERROR_NOT_FOUND;
	if (g_strcmp0(reason, "wrong_state") == 0)
		return CLAWT_ERROR_AGENT_STATE;
	if (g_strcmp0(reason, "exists") == 0)
		return CLAWT_ERROR_ALREADY_EXISTS;
	if (g_strcmp0(reason, "plaintext_refused") == 0)
		return CLAWT_ERROR_PERMISSION_DENIED;

	return CLAWT_ERROR_FAILED;
}

/* A refusal in words: the agent's own, made safe, or its reason. */
static gchar *
refusal_words(const gchar *agent_id, JsonObject *payload)
{
	g_autofree gchar *reason = display_text(member_string(payload, "reason"));
	g_autofree gchar *words = display_text(member_string(payload, "error"));

	if (g_strcmp0(member_string(payload, "reason"), "exists") == 0)
		return g_strdup_printf(
			"%s's Matrix account already has cross-signing keys. "
			"Bootstrap again with reset to replace them: everyone who "
			"verified it then sees its identity reset.", agent_id);

	return g_strdup_printf("%s refused it (%s)%s%s", agent_id,
	                       reason != NULL ? reason : "failed",
	                       words != NULL ? ": " : "",
	                       words != NULL ? words : "");
}

/* ── The recovery key's file ─────────────────────────────────────── */

/* secrets.dir/matrix/<agent>/recovery-key, or %NULL with no secrets.dir. */
static gchar *
recovery_key_path(ClawtDaemon *self, const gchar *agent_id)
{
	g_autofree gchar *secrets = clawt_config_get_path_value(self->config,
	                                                        "secrets.dir");

	if (secrets == NULL || !clawt_is_valid_id(agent_id))
		return NULL;

	return g_build_filename(secrets, "matrix", agent_id, "recovery-key",
	                        NULL);
}

typedef struct {
	ClawtDaemon     *daemon;    /* borrowed: a write ends before it does */
	gchar           *path;
	gchar           *key;       /* wiped before it is freed */
	gchar           *agent_id;
	gboolean         cross_signing;
	ClawtIpcPending *pending;   /* owned until answered */
	GError          *error;     /* the write's, if it failed */
} KeyWrite;

static void
key_write_free(gpointer data)
{
	KeyWrite *write = data;

	if (write->key != NULL) {
		explicit_bzero(write->key, strlen(write->key));
		g_free(write->key);
	}

	if (write->pending != NULL)
		clawt_ipc_pending_respond(write->pending,
			clawt_ipc_error_new(
				clawt_ipc_pending_get_request(write->pending),
				CLAWT_ERROR_CANCELLED, "the daemon is stopping"));

	g_clear_error(&write->error);
	g_free(write->path);
	g_free(write->agent_id);
	g_free(write);
}

/*
 * On a worker: the directories 0700, the file 0600, written whole or
 * not at all.  The key is the operator's to keep; this copy is where
 * they find it again, and the only place it is kept.
 */
static void
key_write_thread(GTask        *task,
                 gpointer      source,
                 gpointer      task_data,
                 GCancellable *cancellable)
{
	KeyWrite *write = task_data;
	g_autofree gchar *dir = NULL;
	g_autofree gchar *line = NULL;

	(void)source;
	(void)cancellable;

	if (write->path == NULL) {
		g_set_error_literal(&write->error, CLAWT_ERROR,
		                    CLAWT_ERROR_CONFIG_INVALID,
		                    "there is no secrets.dir to keep it in");
		g_task_return_boolean(task, TRUE);
		return;
	}

	dir = g_path_get_dirname(write->path);
	{
		g_autofree gchar *parent = g_path_get_dirname(dir);

		if (!clawt_ensure_dir(parent, 0700, &write->error) ||
		    !clawt_ensure_dir(dir, 0700, &write->error)) {
			g_task_return_boolean(task, TRUE);
			return;
		}
	}

	line = g_strconcat(write->key, "\n", NULL);
	clawt_write_file_atomic(write->path, line, -1, 0600, FALSE,
	                        &write->error);
	explicit_bzero(line, strlen(line));

	g_task_return_boolean(task, TRUE);
}

/* Back on the loop: the bootstrap's one answer, with the key in it. */
static void
on_key_written(GObject      *source,
               GAsyncResult *result,
               gpointer      user_data)
{
	KeyWrite *write = g_task_get_task_data(G_TASK(result));
	g_autoptr(JsonBuilder) builder = json_builder_new();
	ClawtIpcPending *pending;

	(void)source;
	(void)user_data;

	if (write->error != NULL)
		g_message("matrix verify: %s's recovery key was not written: %s",
		          write->agent_id, write->error->message);

	/*
	 * A late answer has nobody waiting for it: the key is only where it
	 * was written, and the log says where (never the key).
	 */
	if (write->pending == NULL) {
		g_autofree gchar *said = NULL;

		if (write->error == NULL) {
			struct _ClawtMatrixVerify *state = write->daemon->matrix_verify;
			gint64 *when = g_new(gint64, 1);

			*when = g_get_real_time() / G_USEC_PER_SEC;
			if (state != NULL)
				g_hash_table_replace(state->late_saved,
				                     g_strdup(write->agent_id), when);
			else
				g_free(when);

			said = g_strdup_printf(
				"%s's recovery key arrived late, after its bootstrap was "
				"reported timed out. Cross-signing is set up, and the key "
				"was written to %s; read it from there.",
				write->agent_id, write->path);
			g_message("matrix verify: %s", said);
			publish_late(write->daemon, "matrix.verify.late_key",
			             write->agent_id, said);
		} else {
			said = g_strdup_printf(
				"%s's recovery key arrived late, after its bootstrap was "
				"reported timed out, and could not be written: %s. "
				"Cross-signing may be set up; the agent keeps its own copy "
				"under its state directory.",
				write->agent_id, write->error->message);
			publish_late(write->daemon, "matrix.verify.late_refused",
			             write->agent_id, said);
		}
		return;
	}

	/*
	 * A bootstrap answered in time, and its key is on disk: whatever a
	 * late one wrote before is no longer the key there, and status kept
	 * saying late_key_saved for ever after.
	 */
	if (write->error == NULL && write->daemon->matrix_verify != NULL)
		g_hash_table_remove(write->daemon->matrix_verify->late_saved,
		                    write->agent_id);

	json_builder_begin_object(builder);
	json_builder_set_member_name(builder, "agent");
	json_builder_add_string_value(builder, write->agent_id);
	json_builder_set_member_name(builder, "cross_signing");
	json_builder_add_boolean_value(builder, write->cross_signing);
	json_builder_set_member_name(builder, "recovery_key");
	json_builder_add_string_value(builder, write->key);
	json_builder_set_member_name(builder, "secret_shown_once");
	json_builder_add_boolean_value(builder, TRUE);

	if (write->error == NULL) {
		json_builder_set_member_name(builder, "recovery_key_file");
		json_builder_add_string_value(builder, write->path);
	} else {
		json_builder_set_member_name(builder, "recovery_key_file_error");
		json_builder_add_string_value(builder, write->error->message);
	}

	json_builder_end_object(builder);

	pending = g_steal_pointer(&write->pending);

	/*
	 * The reply's own copy is overwritten once the server has written it
	 * out -- after the reply gate, if the gate holds it.  The server's
	 * write buffer is beyond reach (docs/ipc-protocol.org).
	 */
	clawt_ipc_pending_set_secret_member(pending, "recovery_key");
	clawt_ipc_pending_respond(pending,
		clawt_ipc_response_new(clawt_ipc_pending_get_request(pending),
		                       json_builder_get_root(builder)));
}

/* ── Answers from the agent ──────────────────────────────────────── */

static void
finish_decide(ClawtDaemon *self, VerifyRequest *request, JsonObject *payload)
{
	struct _ClawtMatrixVerify *state = self->matrix_verify;
	VerifyCard *card = g_hash_table_lookup(state->cards,
	                                       request->decision_id);
	const gchar *reason;

	/* The card went meanwhile: nothing left to tell. */
	if (card == NULL)
		return;

	if (payload == NULL) {
		g_clear_pointer(&card->sent, g_free);
		g_free(card->note);
		card->note = g_strdup_printf("%s did not answer \"%s\" in time; "
		                             "try again.", card->agent_id,
		                             answer_label(request->decision));
		publish_changed(self, card);
		return;
	}

	if (json_object_get_boolean_member_with_default(payload, "ok", FALSE)) {
		/* A cancel that worked ends the flow: no frame need follow. */
		if (g_strcmp0(request->decision, "cancel") == 0)
			close_card(self, card, "cancelled", FALSE);
		return;
	}

	reason = member_string(payload, "reason");

	/* The agent no longer has the flow, or refuses it for good. */
	if (g_strcmp0(reason, "not_found") == 0 ||
	    g_strcmp0(reason, "plaintext_refused") == 0) {
		g_autofree gchar *how = refusal_words(card->agent_id, payload);

		close_card(self, card, how, FALSE);
		return;
	}

	g_clear_pointer(&card->sent, g_free);
	g_free(card->note);
	{
		g_autofree gchar *words = refusal_words(card->agent_id, payload);

		card->note = g_strdup_printf("\"%s\" did nothing: %s.",
		                             answer_label(request->decision), words);
	}
	publish_changed(self, card);
}

static void
finish_start(ClawtDaemon *self, VerifyRequest *request, JsonObject *payload)
{
	ClawtIpcPending *pending = g_steal_pointer(&request->pending);
	JsonNode *frame = clawt_ipc_pending_get_request(pending);
	g_autoptr(JsonBuilder) builder = NULL;
	g_autoptr(JsonObject) flow = NULL;

	if (payload == NULL) {
		clawt_ipc_pending_respond(pending, clawt_ipc_error_new(frame,
			CLAWT_ERROR_TIMEOUT, "the agent did not answer in time"));
		return;
	}

	if (!json_object_get_boolean_member_with_default(payload, "ok", FALSE)) {
		g_autofree gchar *words = refusal_words(request->agent_id, payload);

		clawt_ipc_pending_respond(pending, clawt_ipc_error_new(frame,
			reason_code(member_string(payload, "reason")), words));
		return;
	}

	/* The new flow, drawn now in case its own frame comes later. */
	if (json_object_has_member(payload, "verification") &&
	    JSON_NODE_HOLDS_OBJECT(json_object_get_member(payload,
	                                                  "verification"))) {
		JsonObject *raw = json_object_get_object_member(payload,
		                                                "verification");

		take_flow(self, request->agent_id, raw);
		flow = safe_flow(raw);
	}

	builder = json_builder_new();
	json_builder_begin_object(builder);
	json_builder_set_member_name(builder, "agent");
	json_builder_add_string_value(builder, request->agent_id);
	if (flow != NULL) {
		JsonNode *node = json_node_new(JSON_NODE_OBJECT);

		json_node_set_object(node, flow);
		json_builder_set_member_name(builder, "verification");
		json_builder_add_value(builder, node);
	}
	json_builder_end_object(builder);

	clawt_ipc_pending_respond(pending, clawt_ipc_response_new(frame,
		json_builder_get_root(builder)));
}

/*
 * What a recovery key looks like: base58 (no 0, O, I or l) in groups
 * separated by single spaces, bounded.  libreclaw's are twelve groups of
 * four; anything else is not one.
 */
static gboolean
recovery_key_is_valid(const gchar *key)
{
	static const gchar BASE58[] =
		"123456789ABCDEFGHJKLMNPQRSTUVWXYZabcdefghijkmnopqrstuvwxyz";
	const gchar *p;
	gsize length;

	if (key == NULL)
		return FALSE;

	length = strlen(key);
	if (length == 0 || length > 256 || key[0] == ' ' ||
	    key[length - 1] == ' ')
		return FALSE;

	for (p = key; *p != '\0'; p++) {
		if (*p == ' ') {
			if (p[1] == ' ')
				return FALSE;
			continue;
		}
		if (strchr(BASE58, *p) == NULL)
			return FALSE;
	}

	return TRUE;
}

/*
 * Writes @key on a worker and then answers @pending with it -- or, for a
 * late answer (@pending %NULL), only writes it and says so in the log.
 */
static void
write_key(ClawtDaemon     *self,
          const gchar     *agent_id,
          JsonObject      *payload,
          const gchar     *key,
          ClawtIpcPending *pending)
{
	g_autoptr(GTask) task = NULL;
	KeyWrite *write;

	/*
	 * A bootstrap answered in time is a newer key than any late one still
	 * on its way: the generation moves, and a late answer that finds it
	 * moved never overwrites this file.
	 */
	if (pending != NULL) {
		struct _ClawtMatrixVerify *state = self->matrix_verify;

		g_hash_table_replace(state->generation, g_strdup(agent_id),
			GUINT_TO_POINTER(key_generation(state, agent_id) + 1));
	}

	/*
	 * The one copy the daemon keeps, until the answer is written: the
	 * link wipes the frame's own once this handler returns.
	 */
	write = g_new0(KeyWrite, 1);
	write->daemon = self;
	write->key = g_strdup(key);
	write->agent_id = g_strdup(agent_id);
	write->path = recovery_key_path(self, agent_id);
	write->cross_signing = json_object_get_boolean_member_with_default(
		payload, "cross_signing", TRUE);
	write->pending = pending;

	/*
	 * Made under the daemon's context: g_task_new() takes the ambient
	 * one, and an embedded daemon's thread-default is a loop nobody
	 * runs -- the bootstrap answer never arrived and the recovery key sat
	 * in a task that never completed (VENTURE #774).
	 */
	task = matrix_verify_task_new(self, on_key_written);
	g_task_set_source_tag(task, write_key);
	g_task_set_task_data(task, write, key_write_free);
	g_task_run_in_thread(task, key_write_thread);
}

/* "3 minutes", "15 minutes", "2 seconds": a wait, in words. */
static gchar *
wait_words(guint ms)
{
	if (ms >= 60000)
		return g_strdup_printf("%u minute%s", ms / 60000,
		                       ms / 60000 == 1 ? "" : "s");

	return g_strdup_printf("%u second%s", MAX(ms / 1000, 1),
	                       MAX(ms / 1000, 1) == 1 ? "" : "s");
}

/*
 * What a timed-out bootstrap says, in every client: the daemon's own
 * error, so the warning not to try again is not one page's alone.
 */
static gchar *
bootstrap_timeout_words(ClawtDaemon *self, const gchar *agent_id)
{
	g_autofree gchar *waited = wait_words(self->matrix_verify->request_ms);
	g_autofree gchar *late = wait_words(self->matrix_verify->late_ms);

	return g_strdup_printf(
		"%s did not answer its bootstrap within %s. It may still finish: "
		"do not bootstrap again (and do not reset) until it answers or %s "
		"pass. A recovery key that arrives late is still written, and "
		"`clawtilla matrix status %s` shows it.",
		agent_id, waited, late, agent_id);
}

/* The agent's key generation: how many keys have been written for it. */
static guint
key_generation(struct _ClawtMatrixVerify *state, const gchar *agent_id)
{
	return GPOINTER_TO_UINT(g_hash_table_lookup(state->generation, agent_id));
}

/*
 * Says, in Decisions and the notification list, what became of a late
 * bootstrap answer.  Never the key: the agent, the file and what was
 * done with it.
 */
static void
publish_late(ClawtDaemon *self, const gchar *kind, const gchar *agent_id,
             const gchar *message)
{
	g_autoptr(ClawtEvent) event = NULL;

	if (self->bus == NULL)
		return;

	event = clawt_event_new(kind, agent_id);
	clawt_event_set_detail(event, "agent", agent_id);
	clawt_event_set_detail(event, "message", message);
	clawt_event_bus_publish(self->bus, event);
}

static void
finish_bootstrap(ClawtDaemon *self, VerifyRequest *request,
                 JsonObject *payload)
{
	ClawtIpcPending *pending = g_steal_pointer(&request->pending);
	JsonNode *frame = clawt_ipc_pending_get_request(pending);
	const gchar *key;

	if (payload == NULL) {
		g_autofree gchar *words = bootstrap_timeout_words(self,
		                                                  request->agent_id);

		clawt_ipc_pending_respond(pending, clawt_ipc_error_new(frame,
			CLAWT_ERROR_TIMEOUT, words));
		return;
	}

	if (!json_object_get_boolean_member_with_default(payload, "ok", FALSE)) {
		g_autofree gchar *words = refusal_words(request->agent_id, payload);

		clawt_ipc_pending_respond(pending, clawt_ipc_error_new(frame,
			reason_code(member_string(payload, "reason")), words));
		return;
	}

	key = member_string(payload, "recovery_key");
	if (key == NULL || *key == '\0') {
		clawt_ipc_pending_respond(pending, clawt_ipc_error_new(frame,
			CLAWT_ERROR_PROTOCOL,
			"the agent made cross-signing keys but sent no recovery key"));
		return;
	}

	/*
	 * The agent chose these bytes, and they go to a terminal, a dialog
	 * and a file: anything that is not a recovery key's alphabet -- an
	 * escape sequence, a newline -- is refused, and nothing is written.
	 * The refusal does not quote it.
	 */
	if (!recovery_key_is_valid(key)) {
		g_message("matrix verify: %s sent a recovery key that is not "
		          "one; refused, nothing written", request->agent_id);
		clawt_ipc_pending_respond(pending, clawt_ipc_error_new(frame,
			CLAWT_ERROR_PROTOCOL,
			"the agent sent a recovery key that is not one (base58 "
			"groups); nothing was written. Cross-signing may be set up: "
			"check the agent's own copy under its state directory"));
		return;
	}

	write_key(self, request->agent_id, payload, key, pending);
}

static void
finish_request(ClawtDaemon *self, VerifyRequest *request, JsonObject *payload)
{
	switch (request->kind) {
	case REQUEST_DECIDE:
		finish_decide(self, request, payload);
		break;
	case REQUEST_START:
		finish_start(self, request, payload);
		break;
	case REQUEST_BOOTSTRAP:
		finish_bootstrap(self, request, payload);
		break;
	default:
		break;
	}
}

/*
 * A late frame that is not taken.  The first is logged; the rest are
 * counted and the count is logged when the slot settles or lapses
 * (expired_bootstrap_free()).
 */
static void
late_ignored(ExpiredBootstrap *expired, const gchar *what)
{
	if (expired->ignored++ == 0)
		g_message("matrix verify: %s sent a late bootstrap answer %s; "
		          "ignored, still waiting", expired->agent_id, what);
}

/*
 * A bootstrap answered after its client was told it timed out.
 *
 * Only a valid recovery key settles the record, whatever its ok says.
 * A refusal with a reason is published once and the record waits on:
 * removing it there let a refusal burn the slot, and a real key the
 * agent sent after it was then ignored -- the only recovery key there
 * would ever be.  Junk is ignored.  A key is written only if no newer one
 * was meant to be (the operator bootstrapped again, abandoning this one,
 * or a key was written since): otherwise it is refused, and said so.
 * Whatever happens is said in the notification list, never silently.
 */
static void
take_late_answer(ClawtDaemon      *self,
                 const gchar      *envelope_id,
                 ExpiredBootstrap *expired,
                 JsonObject       *payload)
{
	struct _ClawtMatrixVerify *state = self->matrix_verify;
	g_autofree gchar *agent_id = g_strdup(expired->agent_id);
	const gchar *key;
	JsonNode *ok_node;

	ok_node = (payload != NULL && json_object_has_member(payload, "ok"))
		? json_object_get_member(payload, "ok") : NULL;

	if (ok_node == NULL || !JSON_NODE_HOLDS_VALUE(ok_node) ||
	    json_node_get_value_type(ok_node) != G_TYPE_BOOLEAN) {
		late_ignored(expired, "with no ok");
		return;
	}

	key = member_string(payload, "recovery_key");

	/* A refusal that carries a valid key made keys: the key is taken. */
	if (!json_node_get_boolean(ok_node) && !recovery_key_is_valid(key)) {
		g_autofree gchar *words = NULL;
		g_autofree gchar *said = NULL;

		if (member_string(payload, "reason") == NULL) {
			late_ignored(expired, "refusing with no reason");
			return;
		}

		if (expired->refusal_said) {
			late_ignored(expired, "refusing again");
			return;
		}

		words = refusal_words(agent_id, payload);
		said = g_strdup_printf("%s's bootstrap, reported timed out, ended "
		                       "later without keys: %s", agent_id, words);
		publish_late(self, "matrix.verify.late_refused", agent_id, said);
		expired->refusal_said = TRUE;
		return;
	}

	if (!recovery_key_is_valid(key)) {
		late_ignored(expired, "with a recovery key that is not one");
		return;
	}

	if (expired->abandoned ||
	    key_generation(state, agent_id) != expired->generation) {
		g_autofree gchar *said = NULL;

		/*
		 * "The key you were shown" is true only when a newer key was
		 * written.  Abandoned with nothing written since, nobody was
		 * shown one; the file is whatever it held before.
		 */
		if (key_generation(state, agent_id) != expired->generation) {
			said = g_strdup_printf(
				"%s's recovery key from a bootstrap reported timed out "
				"arrived late, after %s. It was not written, so the key "
				"you were shown stays the one on disk; but the agent may "
				"have made new cross-signing keys with it -- check its "
				"device in Matrix, and bootstrap with reset if they "
				"disagree.", agent_id,
				expired->abandoned ? "you bootstrapped again"
				                   : "a newer key was written");
		} else {
			g_autofree gchar *path = recovery_key_path(self, agent_id);

			said = g_strdup_printf(
				"%s's recovery key from a bootstrap reported timed out "
				"arrived late, after you bootstrapped again. It was not "
				"written, so %s's recovery_key_file (%s) holds what it held "
				"before; but the agent may have made new cross-signing keys "
				"with it -- check its device in Matrix, and bootstrap with "
				"reset if they disagree.", agent_id, agent_id,
				path != NULL ? path : "no secrets.dir");
		}

		g_message("matrix verify: %s", said);
		publish_late(self, "matrix.verify.late_refused", agent_id, said);
		g_hash_table_remove(state->expired, envelope_id);
		return;
	}

	write_key(self, agent_id, payload, key, NULL);
	g_hash_table_remove(state->expired, envelope_id);
}

void
clawt_daemon_on_matrix_verify_result(ClawtLinkServer *server,
                                     const gchar     *agent_id,
                                     const gchar     *envelope_id,
                                     JsonObject      *payload,
                                     gpointer         user_data)
{
	ClawtDaemon *self = CLAWT_DAEMON(user_data);
	struct _ClawtMatrixVerify *state = self->matrix_verify;
	VerifyRequest *request;

	(void)server;

	if (state == NULL || envelope_id == NULL)
		return;

	request = g_hash_table_lookup(state->requests, envelope_id);

	/*
	 * A bootstrap answered after its client was told it timed out: the
	 * keys exist now, and this answer has the only recovery key there
	 * will be.  From the agent it was sent to, it is still written.
	 */
	if (request == NULL) {
		ExpiredBootstrap *expired = g_hash_table_lookup(state->expired,
		                                                envelope_id);

		if (expired != NULL &&
		    g_strcmp0(expired->agent_id, agent_id) == 0) {
			take_late_answer(self, envelope_id, expired, payload);
			return;
		}
	}

	/*
	 * Only the agent asked can answer: an envelope id is not a secret,
	 * and another agent echoing one must not settle what it was not
	 * sent.
	 */
	if (request == NULL || g_strcmp0(request->agent_id, agent_id) != 0) {
		g_message("matrix verify: %s answered a request it was not sent; "
		          "ignored", agent_id != NULL ? agent_id : "(nobody)");
		return;
	}

	g_hash_table_steal(state->requests, envelope_id);
	finish_request(self, request, payload);
	verify_request_free(request);
}

typedef struct {
	ClawtDaemon *daemon;
	gchar       *envelope_id;
} ExpiredRef;

static void
expired_ref_free(gpointer data)
{
	ExpiredRef *ref = data;

	g_free(ref->envelope_id);
	g_free(ref);
}

static gboolean
on_expired_forgotten(gpointer user_data)
{
	ExpiredRef *ref = user_data;
	struct _ClawtMatrixVerify *state = ref->daemon->matrix_verify;
	ExpiredBootstrap *expired = (state != NULL)
		? g_hash_table_lookup(state->expired, ref->envelope_id) : NULL;

	/* The source is going by itself: not destroyed twice. */
	if (expired != NULL) {
		g_clear_pointer(&expired->timer, g_source_unref);
		g_hash_table_remove(state->expired, ref->envelope_id);
	}

	return G_SOURCE_REMOVE;
}

/* A timed-out bootstrap, kept a while for a late answer. */
static void
remember_expired(ClawtDaemon *self, VerifyRequest *request)
{
	struct _ClawtMatrixVerify *state = self->matrix_verify;
	ExpiredBootstrap *expired = g_new0(ExpiredBootstrap, 1);
	ExpiredRef *ref = g_new0(ExpiredRef, 1);

	ref->daemon = self;
	ref->envelope_id = g_strdup(request->envelope_id);
	expired->agent_id = g_strdup(request->agent_id);
	expired->generation = key_generation(state, request->agent_id);
	expired->timer = g_timeout_source_new(state->late_ms);
	g_source_set_callback(expired->timer, on_expired_forgotten, ref,
	                      expired_ref_free);
	g_source_attach(expired->timer, self->main_context);
	g_hash_table_replace(state->expired, g_strdup(request->envelope_id),
	                     expired);
}

static gboolean
on_request_timeout(gpointer user_data)
{
	VerifyRequest *request = user_data;
	ClawtDaemon *self = request->daemon;
	struct _ClawtMatrixVerify *state = self->matrix_verify;

	g_source_unref(request->timeout);
	request->timeout = NULL;

	if (state != NULL &&
	    g_hash_table_steal(state->requests, request->envelope_id)) {
		if (request->kind == REQUEST_BOOTSTRAP)
			remember_expired(self, request);
		finish_request(self, request, NULL);
		verify_request_free(request);
	}

	return G_SOURCE_REMOVE;
}

/*
 * A request that never left: a client waiting on it is answered with
 * @error now, and the request is freed.
 */
static void
fail_unsent(VerifyRequest *request, const GError *error)
{
	if (request->pending != NULL) {
		ClawtIpcPending *pending = g_steal_pointer(&request->pending);

		clawt_ipc_pending_respond(pending, clawt_ipc_error_new(
			clawt_ipc_pending_get_request(pending), error->code,
			error->message));
	}

	verify_request_free(request);
}

/*
 * Sends one matrix.verify to @agent_id and records what answers it.
 * @request is consumed either way: when it cannot be sent, a client
 * waiting on it is answered with the error here, and @error is set too
 * for a caller that answers in its own reply.
 */
static gboolean
send_request(ClawtDaemon    *self,
             VerifyRequest  *request,
             JsonObject     *frame,
             gboolean        secret,
             guint           wait_ms,
             GError        **error)
{
	struct _ClawtMatrixVerify *state = self->matrix_verify;
	ClawtLink *link = (self->link_server != NULL)
		? clawt_link_server_get_link(self->link_server, request->agent_id)
		: NULL;

	if (link == NULL || !clawt_link_is_open(link)) {
		g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_NOT_CONNECTED,
		            "%s is not running, or its link is down",
		            request->agent_id);
		fail_unsent(request, *error);
		return FALSE;
	}

	request->daemon = self;
	request->envelope_id = g_strdup_printf("mxv-%" G_GUINT64_FORMAT,
	                                       ++state->serial);

	if (!clawt_link_matrix_verify(link, request->envelope_id, frame, secret,
	                              error)) {
		fail_unsent(request, *error);
		return FALSE;
	}

	request->timeout = g_timeout_source_new(wait_ms);
	g_source_set_callback(request->timeout, on_request_timeout, request,
	                      NULL);
	g_source_attach(request->timeout, self->main_context);
	g_hash_table_insert(state->requests, request->envelope_id, request);

	return TRUE;
}

void
clawt_daemon_matrix_verify_link_lost(ClawtDaemon *self, const gchar *agent_id)
{
	struct _ClawtMatrixVerify *state;
	g_autoptr(GPtrArray) cards = g_ptr_array_new();
	g_autoptr(GPtrArray) requests = g_ptr_array_new();
	GHashTableIter iter;
	gpointer value;
	guint i;

	g_return_if_fail(CLAWT_IS_DAEMON(self));

	state = self->matrix_verify;
	if (state == NULL || agent_id == NULL)
		return;

	g_hash_table_iter_init(&iter, state->requests);
	while (g_hash_table_iter_next(&iter, NULL, &value)) {
		if (g_strcmp0(((VerifyRequest *)value)->agent_id, agent_id) == 0) {
			g_hash_table_iter_steal(&iter);
			g_ptr_array_add(requests, value);
		}
	}

	/* Answered as not answered: the agent that would have is gone. */
	for (i = 0; i < requests->len; i++) {
		VerifyRequest *request = g_ptr_array_index(requests, i);

		if (request->pending != NULL) {
			ClawtIpcPending *pending = g_steal_pointer(&request->pending);

			clawt_ipc_pending_respond(pending, clawt_ipc_error_new(
				clawt_ipc_pending_get_request(pending),
				CLAWT_ERROR_NOT_CONNECTED,
				"the agent's link closed before it answered"));
		}
		verify_request_free(request);
	}

	g_hash_table_iter_init(&iter, state->cards);
	while (g_hash_table_iter_next(&iter, NULL, &value)) {
		if (g_strcmp0(((VerifyCard *)value)->agent_id, agent_id) == 0)
			g_ptr_array_add(cards, value);
	}

	for (i = 0; i < cards->len; i++)
		close_card(self, g_ptr_array_index(cards, i),
		           "closed: the agent stopped", FALSE);
}

/* ── The decision.* verbs on a card ──────────────────────────────── */

gboolean
clawt_daemon_matrix_verify_owns(const gchar *decision_id)
{
	return decision_id != NULL &&
	       g_str_has_prefix(decision_id, CLAWT_MATRIX_VERIFY_DECISION_PREFIX);
}

const gchar *
clawt_daemon_matrix_verify_agent(ClawtDaemon *self, const gchar *decision_id)
{
	struct _ClawtMatrixVerify *state = self->matrix_verify;
	VerifyCard *card = (state != NULL && decision_id != NULL)
		? g_hash_table_lookup(state->cards, decision_id) : NULL;

	return card != NULL ? card->agent_id : NULL;
}

static gint
compare_cards(gconstpointer a, gconstpointer b)
{
	const VerifyCard *left = *(VerifyCard * const *)a;
	const VerifyCard *right = *(VerifyCard * const *)b;

	if (left->created_at != right->created_at)
		return left->created_at < right->created_at ? -1 : 1;

	return g_strcmp0(left->decision_id, right->decision_id);
}

guint
clawt_daemon_matrix_verify_list(ClawtDaemon *self,
                                JsonBuilder *builder,
                                gint64       now)
{
	struct _ClawtMatrixVerify *state;
	g_autoptr(GPtrArray) cards = NULL;
	guint i;

	g_return_val_if_fail(CLAWT_IS_DAEMON(self), 0);

	state = self->matrix_verify;
	if (state == NULL)
		return 0;

	cards = g_hash_table_get_values_as_ptr_array(state->cards);
	g_ptr_array_sort(cards, compare_cards);

	for (i = 0; i < cards->len; i++)
		json_builder_add_value(builder,
		                       card_node(g_ptr_array_index(cards, i), now));

	return cards->len;
}

guint
clawt_daemon_matrix_verify_count_open(ClawtDaemon *self)
{
	g_return_val_if_fail(CLAWT_IS_DAEMON(self), 0);

	return self->matrix_verify != NULL
		? g_hash_table_size(self->matrix_verify->cards) : 0;
}

JsonNode *
clawt_daemon_matrix_verify_answer(ClawtDaemon *self,
                                  JsonNode    *request,
                                  const gchar *decision_id,
                                  const gchar *answer,
                                  const gchar *via)
{
	struct _ClawtMatrixVerify *state = self->matrix_verify;
	VerifyCard *card = (state != NULL)
		? g_hash_table_lookup(state->cards, decision_id) : NULL;
	g_autoptr(JsonObject) frame = NULL;
	g_autoptr(JsonBuilder) builder = NULL;
	g_autoptr(GError) error = NULL;
	VerifyRequest *pending;
	const gchar *wire;

	(void)via;

	if (card == NULL)
		return clawt_ipc_error_new(request, CLAWT_ERROR_NOT_FOUND,
			"that verification is no longer open");

	wire = answer_wire(answer);
	if (wire == NULL || !card_offers(card, wire)) {
		g_autoptr(GPtrArray) options = card_options(card);
		g_autofree gchar *offered = g_strjoinv(", ",
			(gchar **)options->pdata);
		g_autofree gchar *said = g_strdup_printf(
			"a verification is answered with one of its options: %s",
			offered);

		return clawt_ipc_error_new(request, CLAWT_ERROR_INVALID_ARGUMENT,
		                           said);
	}

	if (card->sent != NULL)
		return clawt_ipc_error_new(request, CLAWT_ERROR_MAILBOX_BUSY,
			"an answer to this verification is already on its way");

	frame = json_object_new();
	json_object_set_string_member(frame, "action", "decide");
	json_object_set_string_member(frame, "id", card->flow_id);
	json_object_set_string_member(frame, "decision", wire);

	pending = g_new0(VerifyRequest, 1);
	pending->kind = REQUEST_DECIDE;
	pending->agent_id = g_strdup(card->agent_id);
	pending->decision_id = g_strdup(card->decision_id);
	pending->decision = g_strdup(wire);

	if (!send_request(self, pending, frame, FALSE,
	                  self->matrix_verify->decide_ms, &error))
		return clawt_ipc_error_new(request, error->code, error->message);

	card->sent = g_strdup(wire);
	g_clear_pointer(&card->note, g_free);
	publish_changed(self, card);

	builder = json_builder_new();
	json_builder_begin_object(builder);
	json_builder_set_member_name(builder, "decision");
	json_builder_add_value(builder,
		card_node(card, g_get_real_time() / G_USEC_PER_SEC));
	json_builder_end_object(builder);

	return clawt_ipc_response_new(request, json_builder_get_root(builder));
}

JsonNode *
clawt_daemon_matrix_verify_refuse_close(ClawtDaemon *self,
                                        JsonNode    *request,
                                        const gchar *decision_id)
{
	(void)self;
	(void)decision_id;

	return clawt_ipc_error_new(request, CLAWT_ERROR_INVALID_ARGUMENT,
		"a verification closes by itself when it ends or its agent "
		"stops; answer Cancel to end it now");
}

/* ── The matrix.verify.* verbs ───────────────────────────────────── */

/* The agent a request names, checked; or an error reply. */
static JsonNode *
check_agent(ClawtDaemon *self, JsonNode *request, const gchar *agent_id)
{
	if (agent_id == NULL || !clawt_is_valid_id(agent_id))
		return clawt_ipc_error_new(request, CLAWT_ERROR_INVALID_ARGUMENT,
			"name the agent: \"agent\", its id");

	if (self->agents == NULL ||
	    clawt_agent_manager_get(self->agents, agent_id) == NULL)
		return clawt_ipc_error_new(request, CLAWT_ERROR_NOT_FOUND,
		                           "there is no agent called that");

	return NULL;
}

/* A Matrix user id, roughly: @local:server, printable, bounded. */
static gboolean
user_id_is_plausible(const gchar *user)
{
	const gchar *p;

	if (user == NULL || user[0] != '@' || strchr(user, ':') == NULL ||
	    strlen(user) > 255)
		return FALSE;

	for (p = user; *p != '\0'; p++) {
		if ((guchar)*p <= 0x20 || *p == 0x7f)
			return FALSE;
	}

	return TRUE;
}

static gboolean
device_id_is_plausible(const gchar *device)
{
	const gchar *p;

	if (device == NULL || *device == '\0' || strlen(device) > 128)
		return FALSE;

	for (p = device; *p != '\0'; p++) {
		if ((guchar)*p <= 0x20 || *p == 0x7f)
			return FALSE;
	}

	return TRUE;
}

/*
 * Overwrites a string member in place, for a password read out of a
 * request or a frame: what frees it later frees zeros.
 */
static void
scrub_member(JsonObject *object, const gchar *member)
{
	const gchar *text = member_string(object, member);

	if (text != NULL)
		explicit_bzero((gchar *)text, strlen(text));
}

static JsonNode *
handle_start(ClawtDaemon *self, JsonNode *request, JsonObject *payload)
{
	const gchar *agent_id = clawt_ipc_payload_string(payload, "agent");
	const gchar *user = clawt_ipc_payload_string(payload, "user");
	const gchar *device = clawt_ipc_payload_string(payload, "device");
	g_autoptr(JsonObject) frame = NULL;
	g_autoptr(GError) error = NULL;
	JsonNode *refused;
	VerifyRequest *pending;

	if ((refused = check_agent(self, request, agent_id)) != NULL)
		return refused;

	if (!user_id_is_plausible(user))
		return clawt_ipc_error_new(request, CLAWT_ERROR_INVALID_ARGUMENT,
			"\"user\" is a Matrix user id, like @someone:example.org");

	if (device != NULL && *device == '\0')
		device = NULL;

	if (device != NULL && !device_id_is_plausible(device))
		return clawt_ipc_error_new(request, CLAWT_ERROR_INVALID_ARGUMENT,
			"\"device\" is one of their device ids, like ABCDEFGHIJ");

	if (self->ipc_server == NULL ||
	    !clawt_ipc_server_can_defer(self->ipc_server))
		return clawt_ipc_error_new(request, CLAWT_ERROR_NOT_SUPPORTED,
			"starting a verification is answered later, over a "
			"connection");

	frame = json_object_new();
	json_object_set_string_member(frame, "action", "start");
	json_object_set_string_member(frame, "user", user);
	if (device != NULL)
		json_object_set_string_member(frame, "device", device);

	pending = g_new0(VerifyRequest, 1);
	pending->kind = REQUEST_START;
	pending->agent_id = g_strdup(agent_id);
	pending->pending = clawt_ipc_server_defer(self->ipc_server, request);

	/*
	 * Deferred already, so a refusal goes the deferred way and is
	 * answered by send_request() itself: the handler returns NULL once
	 * it has claimed the answer.
	 */
	send_request(self, pending, frame, FALSE,
	             self->matrix_verify->request_ms, &error);

	return NULL;
}

/*
 * One bootstrap per agent at a time.  One still waiting on the agent is
 * refused outright.  One that timed out may still finish -- its key would
 * then disagree with whatever a second bootstrap shows -- so a second is
 * refused until it answers or its record lapses, unless the operator
 * says to abandon it (`abandon_late`).  An abandoned one's late key is
 * never written, and is said to have come.
 *
 * Returns: (nullable): a refusal, or %NULL to go ahead
 */
static JsonNode *
single_flight(ClawtDaemon *self, JsonNode *request, const gchar *agent_id,
              gboolean abandon)
{
	struct _ClawtMatrixVerify *state = self->matrix_verify;
	g_autoptr(GPtrArray) late = g_ptr_array_new();
	GHashTableIter iter;
	gpointer value;
	guint i;

	g_hash_table_iter_init(&iter, state->requests);
	while (g_hash_table_iter_next(&iter, NULL, &value)) {
		VerifyRequest *waiting = value;

		if (waiting->kind == REQUEST_BOOTSTRAP &&
		    g_strcmp0(waiting->agent_id, agent_id) == 0)
			return clawt_ipc_error_new(request, CLAWT_ERROR_MAILBOX_BUSY,
				"a bootstrap for this agent is already waiting on it");
	}

	g_hash_table_iter_init(&iter, state->expired);
	while (g_hash_table_iter_next(&iter, NULL, &value)) {
		ExpiredBootstrap *expired = value;

		if (!expired->abandoned &&
		    g_strcmp0(expired->agent_id, agent_id) == 0)
			g_ptr_array_add(late, expired);
	}

	if (late->len == 0)
		return NULL;

	if (!abandon) {
		g_autofree gchar *lapse = wait_words(state->late_ms);
		g_autofree gchar *said = g_strdup_printf(
			"%s's last bootstrap timed out and may still finish: a second "
			"one now could leave the key on disk and the key you are shown "
			"disagreeing. Wait for it (up to %s from when it timed out), or "
			"bootstrap with abandon_late (--abandon-late) to give up on it; "
			"a key it sends after that is not written.", agent_id, lapse);

		return clawt_ipc_error_new(request, CLAWT_ERROR_AGENT_STATE, said);
	}

	for (i = 0; i < late->len; i++)
		((ExpiredBootstrap *)g_ptr_array_index(late, i))->abandoned = TRUE;

	return NULL;
}

static JsonNode *
handle_bootstrap(ClawtDaemon *self, JsonNode *request, JsonObject *payload)
{
	const gchar *agent_id = clawt_ipc_payload_string(payload, "agent");
	const gchar *password = member_string(payload, "password");
	gboolean reset = clawt_ipc_payload_boolean(payload, "reset", FALSE);
	gboolean abandon = clawt_ipc_payload_boolean(payload, "abandon_late",
	                                             FALSE);
	g_autoptr(JsonObject) frame = NULL;
	g_autoptr(GError) error = NULL;
	JsonNode *refused = NULL;
	VerifyRequest *pending;

	/*
	 * Every way out of here leaves the request's copy of the password
	 * wiped: a refusal as much as a send.
	 */
	if ((refused = check_agent(self, request, agent_id)) == NULL) {
		if (password == NULL || *password == '\0' ||
		    strlen(password) > PASSWORD_MAX)
			refused = clawt_ipc_error_new(request,
				CLAWT_ERROR_INVALID_ARGUMENT,
				"\"password\" is the agent's Matrix account password, "
				"asked once for this");
		else if (self->ipc_server == NULL ||
		         !clawt_ipc_server_can_defer(self->ipc_server))
			refused = clawt_ipc_error_new(request,
				CLAWT_ERROR_NOT_SUPPORTED,
				"bootstrapping is answered later, over a connection");
		else
			refused = single_flight(self, request, agent_id, abandon);
	}

	if (refused != NULL) {
		scrub_member(payload, "password");
		return refused;
	}

	frame = json_object_new();
	json_object_set_string_member(frame, "action", "bootstrap");
	json_object_set_string_member(frame, "password", password);
	if (reset)
		json_object_set_boolean_member(frame, "reset", TRUE);
	scrub_member(payload, "password");

	pending = g_new0(VerifyRequest, 1);
	pending->kind = REQUEST_BOOTSTRAP;
	pending->agent_id = g_strdup(agent_id);
	pending->pending = clawt_ipc_server_defer(self->ipc_server, request);

	/* A refusal is answered by send_request(), the deferred way. */
	send_request(self, pending, frame, TRUE,
	             self->matrix_verify->request_ms, &error);
	scrub_member(frame, "password");

	return NULL;
}

/* ── matrix.verify.status: can it, and where is its key ──────────── */

typedef struct {
	gchar           *agent_id;
	gchar           *path;
	gboolean         linked;
	gboolean         can_verify;
	gboolean         exists;
	guint            open;
	gint64           late_at;   /* a late key's write, or 0 */
	ClawtIpcPending *pending;
} StatusRead;

static void
status_read_free(gpointer data)
{
	StatusRead *read = data;

	if (read->pending != NULL)
		clawt_ipc_pending_respond(read->pending, clawt_ipc_error_new(
			clawt_ipc_pending_get_request(read->pending),
			CLAWT_ERROR_CANCELLED, "the daemon is stopping"));
	g_free(read->agent_id);
	g_free(read->path);
	g_free(read);
}

/* On a worker: whether the key file is there.  Never its contents. */
static void
status_read_thread(GTask        *task,
                   gpointer      source,
                   gpointer      task_data,
                   GCancellable *cancellable)
{
	StatusRead *read = task_data;

	(void)source;
	(void)cancellable;

	read->exists = read->path != NULL &&
	               g_file_test(read->path, G_FILE_TEST_IS_REGULAR);
	g_task_return_boolean(task, TRUE);
}

static void
on_status_read(GObject *source, GAsyncResult *result, gpointer user_data)
{
	StatusRead *read = g_task_get_task_data(G_TASK(result));
	g_autoptr(JsonBuilder) builder = json_builder_new();
	ClawtIpcPending *pending = g_steal_pointer(&read->pending);

	(void)source;
	(void)user_data;

	json_builder_begin_object(builder);
	json_builder_set_member_name(builder, "agent");
	json_builder_add_string_value(builder, read->agent_id);
	json_builder_set_member_name(builder, "linked");
	json_builder_add_boolean_value(builder, read->linked);
	json_builder_set_member_name(builder, "can_verify");
	json_builder_add_boolean_value(builder, read->can_verify);
	json_builder_set_member_name(builder, "open");
	json_builder_add_int_value(builder, read->open);
	json_builder_set_member_name(builder, "recovery_key_file");
	json_builder_add_string_value(builder, read->path);
	json_builder_set_member_name(builder, "recovery_key_saved");
	json_builder_add_boolean_value(builder, read->exists);
	json_builder_set_member_name(builder, "late_key_saved");
	json_builder_add_boolean_value(builder, read->late_at != 0);
	json_builder_set_member_name(builder, "late_key_saved_at");
	json_builder_add_int_value(builder, read->late_at);
	json_builder_end_object(builder);

	clawt_ipc_pending_respond(pending, clawt_ipc_response_new(
		clawt_ipc_pending_get_request(pending),
		json_builder_get_root(builder)));
}

static JsonNode *
handle_status(ClawtDaemon *self, JsonNode *request, JsonObject *payload)
{
	const gchar *agent_id = clawt_ipc_payload_string(payload, "agent");
	ClawtLink *link;
	g_autoptr(GTask) task = NULL;
	StatusRead *read;
	JsonNode *refused;
	GHashTableIter iter;
	gpointer value;

	if ((refused = check_agent(self, request, agent_id)) != NULL)
		return refused;

	if (self->ipc_server == NULL ||
	    !clawt_ipc_server_can_defer(self->ipc_server))
		return clawt_ipc_error_new(request, CLAWT_ERROR_NOT_SUPPORTED,
			"the status is answered later, over a connection");

	link = (self->link_server != NULL)
		? clawt_link_server_get_link(self->link_server, agent_id) : NULL;

	read = g_new0(StatusRead, 1);
	read->agent_id = g_strdup(agent_id);
	read->path = recovery_key_path(self, agent_id);
	read->linked = link != NULL && clawt_link_is_open(link);
	read->can_verify = read->linked && clawt_link_get_can_matrix_verify(link);
	if (self->matrix_verify != NULL) {
		gint64 *when = g_hash_table_lookup(self->matrix_verify->late_saved,
		                                   agent_id);

		read->late_at = (when != NULL) ? *when : 0;
	}

	if (self->matrix_verify != NULL) {
		g_hash_table_iter_init(&iter, self->matrix_verify->cards);
		while (g_hash_table_iter_next(&iter, NULL, &value)) {
			if (g_strcmp0(((VerifyCard *)value)->agent_id, agent_id) == 0)
				read->open++;
		}
	}

	read->pending = clawt_ipc_server_defer(self->ipc_server, request);

	task = matrix_verify_task_new(self, on_status_read);
	g_task_set_source_tag(task, handle_status);
	g_task_set_task_data(task, read, status_read_free);
	g_task_run_in_thread(task, status_read_thread);

	return NULL;
}

JsonNode *
clawt_daemon_handle_matrix_verify(ClawtDaemon *self,
                                  const gchar *kind,
                                  JsonNode    *request,
                                  JsonObject  *payload,
                                  gboolean    *handled)
{
	*handled = TRUE;

	if (g_strcmp0(kind, "matrix.verify.start") == 0)
		return handle_start(self, request, payload);

	if (g_strcmp0(kind, "matrix.verify.bootstrap") == 0)
		return handle_bootstrap(self, request, payload);

	if (g_strcmp0(kind, "matrix.verify.status") == 0)
		return handle_status(self, request, payload);

	*handled = FALSE;
	return NULL;
}

void
clawt_daemon_matrix_verify_set_timings(ClawtDaemon *self,
                                       guint        decide_ms,
                                       guint        request_ms,
                                       guint        late_ms)
{
	g_return_if_fail(CLAWT_IS_DAEMON(self));
	g_return_if_fail(self->matrix_verify != NULL);

	self->matrix_verify->decide_ms = decide_ms;
	self->matrix_verify->request_ms = request_ms;
	self->matrix_verify->late_ms = late_ms;
}
