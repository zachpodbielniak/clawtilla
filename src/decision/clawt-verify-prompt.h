/*
 * clawt-verify-prompt.h - A Matrix verification card as every client prompts it
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 */

#pragma once

#if !defined(CLAWT_INSIDE) && !defined(CLAWT_COMPILATION)
#error "Only <clawtilla.h> can be included directly."
#endif

#include <glib-object.h>
#include <json-glib/json-glib.h>

G_BEGIN_DECLS

/**
 * CLAWT_VERIFY_KIND:
 *
 * The `kind` member of a Matrix verification card on the wire.
 */
#define CLAWT_VERIFY_KIND "matrix_verification"

/**
 * CLAWT_VERIFY_DECISION_PREFIX:
 *
 * Every verification card's decision id starts with this, so a client
 * can tell from a `decision.asked` event alone whether to look.
 */
#define CLAWT_VERIFY_DECISION_PREFIX "mxv-"

/**
 * CLAWT_VERIFY_EMOJI_COUNT:
 *
 * How many emoji a short authentication string has.  A set of any other
 * size is not one to compare.
 */
#define CLAWT_VERIFY_EMOJI_COUNT (7)

/**
 * ClawtVerifyStage:
 * @CLAWT_VERIFY_STAGE_REQUESTED: somebody asks to verify this device;
 *   Accept or Cancel
 * @CLAWT_VERIFY_STAGE_WAITING: under way, nothing to compare yet (asked,
 *   ready, started, or matched here and waiting for the other side)
 * @CLAWT_VERIFY_STAGE_COMPARE: the seven emoji are here to compare
 * @CLAWT_VERIFY_STAGE_INCOMPLETE: the agent sent no complete set of
 *   emoji; the only way on is Cancel
 *
 * What a prompt draws, decided once from the flow's state.
 */
typedef enum {
	CLAWT_VERIFY_STAGE_REQUESTED,
	CLAWT_VERIFY_STAGE_WAITING,
	CLAWT_VERIFY_STAGE_COMPARE,
	CLAWT_VERIFY_STAGE_INCOMPLETE
} ClawtVerifyStage;

/**
 * ClawtVerifyOutcome:
 * @CLAWT_VERIFY_OUTCOME_VERIFIED: both sides matched; the device is
 *   verified
 * @CLAWT_VERIFY_OUTCOME_CANCELLED: cancelled, from either side
 * @CLAWT_VERIFY_OUTCOME_MISMATCH: the emoji did not match
 * @CLAWT_VERIFY_OUTCOME_TIMED_OUT: nobody finished in time
 * @CLAWT_VERIFY_OUTCOME_ENDED: it ended another way (the agent stopped,
 *   a refusal, the card went without a word)
 *
 * How a verification ended, as a prompt says it.
 */
typedef enum {
	CLAWT_VERIFY_OUTCOME_VERIFIED,
	CLAWT_VERIFY_OUTCOME_CANCELLED,
	CLAWT_VERIFY_OUTCOME_MISMATCH,
	CLAWT_VERIFY_OUTCOME_TIMED_OUT,
	CLAWT_VERIFY_OUTCOME_ENDED
} ClawtVerifyOutcome;

/**
 * ClawtVerifyPrompt:
 *
 * One verification card, read once: the stage, the people, the seven
 * emoji with their names, the three numbers and the answers on offer.
 * Every client draws its prompt from this, so the rules -- a complete
 * set of seven or none, one emoji per slot, which answers a stage
 * offers -- are not written four times.  Every string in it is the
 * daemon's display-safe copy and is still to be drawn as text: never as
 * Pango markup, never as HTML.
 */
typedef struct _ClawtVerifyPrompt ClawtVerifyPrompt;

GType clawt_verify_prompt_get_type(void) G_GNUC_CONST;
#define CLAWT_TYPE_VERIFY_PROMPT (clawt_verify_prompt_get_type())

/**
 * clawt_verify_decision_id_is_one:
 * @decision_id: (nullable): a decision id
 *
 * Whether @decision_id names a Matrix verification card.
 *
 * Returns: %TRUE for an `mxv-` id
 */
gboolean clawt_verify_decision_id_is_one(const gchar *decision_id);

/**
 * clawt_verify_prompt_new_from_card:
 * @card: (nullable): one decision as `decision.list` puts it on the wire
 *
 * Reads a verification card.  Anything that is not one -- another kind,
 * no id, no `verification` snapshot -- is %NULL, so a client can hand
 * this every decision it lists.  An emoji set that is not exactly seven
 * single-emoji slots with names is dropped whole, and so are numbers
 * that are not three.
 *
 * Returns: (transfer full) (nullable): the prompt, or %NULL
 */
ClawtVerifyPrompt *clawt_verify_prompt_new_from_card(JsonObject *card);

/**
 * clawt_verify_prompt_ref:
 * @self: a #ClawtVerifyPrompt
 *
 * Returns: (transfer full): @self
 */
ClawtVerifyPrompt *clawt_verify_prompt_ref(ClawtVerifyPrompt *self);

/**
 * clawt_verify_prompt_unref:
 * @self: (transfer full): a #ClawtVerifyPrompt
 *
 * Drops a reference.
 */
void clawt_verify_prompt_unref(ClawtVerifyPrompt *self);

G_DEFINE_AUTOPTR_CLEANUP_FUNC(ClawtVerifyPrompt, clawt_verify_prompt_unref)

/**
 * clawt_verify_prompt_get_decision_id:
 * @self: a #ClawtVerifyPrompt
 *
 * Returns: (transfer none): the card's decision id, what an answer names
 */
const gchar *clawt_verify_prompt_get_decision_id(ClawtVerifyPrompt *self);

/**
 * clawt_verify_prompt_get_flow_id:
 * @self: a #ClawtVerifyPrompt
 *
 * The flow's own id, as `matrix.verify.start` returns it in its
 * `verification` -- how the CLI knows which card is the one it started.
 *
 * Returns: (transfer none) (nullable): the flow id
 */
const gchar *clawt_verify_prompt_get_flow_id(ClawtVerifyPrompt *self);

/**
 * clawt_verify_prompt_get_agent:
 * @self: a #ClawtVerifyPrompt
 *
 * Returns: (transfer none): the agent whose device is being verified
 */
const gchar *clawt_verify_prompt_get_agent(ClawtVerifyPrompt *self);

/**
 * clawt_verify_prompt_get_other_user:
 * @self: a #ClawtVerifyPrompt
 *
 * Returns: (transfer none) (nullable): who it is with, when known
 */
const gchar *clawt_verify_prompt_get_other_user(ClawtVerifyPrompt *self);

/**
 * clawt_verify_prompt_get_other_device:
 * @self: a #ClawtVerifyPrompt
 *
 * Returns: (transfer none) (nullable): their device, when known
 */
const gchar *clawt_verify_prompt_get_other_device(ClawtVerifyPrompt *self);

/**
 * clawt_verify_prompt_get_state:
 * @self: a #ClawtVerifyPrompt
 *
 * Returns: (transfer none) (nullable): the flow's state word as the
 *   agent sent it (`requested`, `ready`, `started`, `sas`, `confirmed`)
 */
const gchar *clawt_verify_prompt_get_state(ClawtVerifyPrompt *self);

/**
 * clawt_verify_prompt_get_hint:
 * @self: a #ClawtVerifyPrompt
 *
 * Returns: (transfer none) (nullable): the agent's note on the flow
 */
const gchar *clawt_verify_prompt_get_hint(ClawtVerifyPrompt *self);

/**
 * clawt_verify_prompt_get_sent:
 * @self: a #ClawtVerifyPrompt
 *
 * The answer already sent to the agent and not yet acknowledged, as its
 * wire word, or %NULL.  A card that has one is not prompted afresh.
 *
 * Returns: (transfer none) (nullable): the wire word
 */
const gchar *clawt_verify_prompt_get_sent(ClawtVerifyPrompt *self);

/**
 * clawt_verify_prompt_get_stage:
 * @self: a #ClawtVerifyPrompt
 *
 * Returns: what to draw
 */
ClawtVerifyStage clawt_verify_prompt_get_stage(ClawtVerifyPrompt *self);

/**
 * clawt_verify_prompt_get_emoji_count:
 * @self: a #ClawtVerifyPrompt
 *
 * Returns: %CLAWT_VERIFY_EMOJI_COUNT when the set is complete, else 0
 */
guint clawt_verify_prompt_get_emoji_count(ClawtVerifyPrompt *self);

/**
 * clawt_verify_prompt_get_emoji_symbol:
 * @self: a #ClawtVerifyPrompt
 * @index: 0 to clawt_verify_prompt_get_emoji_count() - 1
 *
 * Returns: (transfer none) (nullable): the emoji, one per slot
 */
const gchar *clawt_verify_prompt_get_emoji_symbol(ClawtVerifyPrompt *self,
                                                  guint              index);

/**
 * clawt_verify_prompt_get_emoji_name:
 * @self: a #ClawtVerifyPrompt
 * @index: 0 to clawt_verify_prompt_get_emoji_count() - 1
 *
 * Returns: (transfer none) (nullable): its name ("Dog", "Rocket")
 */
const gchar *clawt_verify_prompt_get_emoji_name(ClawtVerifyPrompt *self,
                                                guint              index);

/**
 * clawt_verify_prompt_get_decimals:
 * @self: a #ClawtVerifyPrompt
 * @out: (out caller-allocates) (array fixed-size=3): the three numbers
 *
 * The numbers to compare when emoji cannot be.
 *
 * Returns: %TRUE when there are three
 */
gboolean clawt_verify_prompt_get_decimals(ClawtVerifyPrompt *self,
                                          gint               out[3]);

/**
 * clawt_verify_prompt_get_answers:
 * @self: a #ClawtVerifyPrompt
 *
 * The answers this stage offers, as wire words in the order to draw
 * them (`accept`, `match`, `mismatch`, `cancel`).  Taken from the
 * card's own options, so a prompt never offers what the daemon would
 * refuse.
 *
 * Returns: (transfer none) (array zero-terminated=1): the wire words
 */
const gchar * const *clawt_verify_prompt_get_answers(ClawtVerifyPrompt *self);

/**
 * clawt_verify_prompt_offers:
 * @self: a #ClawtVerifyPrompt
 * @wire: (nullable): an answer's wire word or label, any case
 *
 * Returns: %TRUE if @wire is on offer now
 */
gboolean clawt_verify_prompt_offers(ClawtVerifyPrompt *self,
                                    const gchar       *wire);

/**
 * clawt_verify_answer_label:
 * @wire: (nullable): an answer's wire word
 *
 * Returns: (transfer none) (nullable): the button's label ("Does not
 *   match" for `mismatch`), or %NULL for a word that is not an answer
 */
const gchar *clawt_verify_answer_label(const gchar *wire);

/**
 * clawt_verify_answer_from_reply:
 * @reply: (nullable): what a person typed at a prompt
 *
 * The CLI's y/n/c, and the words themselves: `y`/`yes`/`match` is
 * `match`, `n`/`no`/`mismatch` is `mismatch`, `c`/`cancel` is `cancel`,
 * `a`/`accept` is `accept`.
 *
 * Returns: (transfer none) (nullable): the wire word, or %NULL
 */
const gchar *clawt_verify_answer_from_reply(const gchar *reply);

/**
 * clawt_verify_prompt_heading:
 * @self: a #ClawtVerifyPrompt
 *
 * "Verify chief with @zach:example.org, device ABCDEF".
 *
 * Returns: (transfer full): the heading, plain text
 */
gchar *clawt_verify_prompt_heading(ClawtVerifyPrompt *self);

/**
 * clawt_verify_prompt_status:
 * @self: a #ClawtVerifyPrompt
 *
 * One sentence about where the flow is and what to do.
 *
 * Returns: (transfer none): the sentence
 */
const gchar *clawt_verify_prompt_status(ClawtVerifyPrompt *self);

/**
 * clawt_verify_prompt_emoji_line:
 * @self: a #ClawtVerifyPrompt
 *
 * The seven emoji with their names on one line, for a terminal:
 * "🐶 Dog   🚀 Rocket   ...".
 *
 * Returns: (transfer full) (nullable): the line, or %NULL without a
 *   complete set
 */
gchar *clawt_verify_prompt_emoji_line(ClawtVerifyPrompt *self);

/**
 * clawt_verify_prompt_decimals_line:
 * @self: a #ClawtVerifyPrompt
 *
 * Returns: (transfer full) (nullable): "Or compare the numbers: 1234
 *   5678 9012", or %NULL without them
 */
gchar *clawt_verify_prompt_decimals_line(ClawtVerifyPrompt *self);

/**
 * clawt_verify_prompt_equal:
 * @a: (nullable): a #ClawtVerifyPrompt
 * @b: (nullable): another
 *
 * Whether a redraw would change anything: same card, stage, people,
 * emoji, numbers, hint, answers and sent.
 *
 * Returns: %TRUE if they draw the same
 */
gboolean clawt_verify_prompt_equal(ClawtVerifyPrompt *a,
                                   ClawtVerifyPrompt *b);

/**
 * clawt_verify_outcome_from_answer:
 * @answer: (nullable): the `answer` of a `decision.settled` about a card
 *
 * `verified`, `cancelled: m.timeout`, `cancelled: m.mismatched_sas`,
 * `cancelled`... read as one of #ClawtVerifyOutcome.
 *
 * Returns: the outcome
 */
ClawtVerifyOutcome clawt_verify_outcome_from_answer(const gchar *answer);

/**
 * clawt_verify_outcome_text:
 * @outcome: a #ClawtVerifyOutcome
 * @answer: (nullable): the daemon's own words, said after an ENDED
 *
 * What a closing prompt says: "Verified.", "Cancelled.", "The emoji did
 * not match.", "Timed out.", or "Ended: <answer>".
 *
 * Returns: (transfer full): the sentence
 */
gchar *clawt_verify_outcome_text(ClawtVerifyOutcome  outcome,
                                 const gchar        *answer);

/**
 * ClawtVerifyChangeKind:
 * @CLAWT_VERIFY_CHANGE_OPEN: draw a prompt for a flow not shown yet
 * @CLAWT_VERIFY_CHANGE_UPDATE: redraw the prompt shown for this flow
 * @CLAWT_VERIFY_CHANGE_CLOSE: close it, saying the outcome
 *
 * What a #ClawtVerifyPrompts tells a client to do.
 */
typedef enum {
	CLAWT_VERIFY_CHANGE_OPEN,
	CLAWT_VERIFY_CHANGE_UPDATE,
	CLAWT_VERIFY_CHANGE_CLOSE
} ClawtVerifyChangeKind;

/**
 * ClawtVerifyChange:
 * @kind: what to do
 * @prompt: the prompt to draw; for a close, the last one drawn
 * @outcome: for a close, how it ended
 * @outcome_text: for a close, what to say (clawt_verify_outcome_text())
 *
 * One thing a client does to its prompts.
 */
typedef struct {
	ClawtVerifyChangeKind  kind;
	ClawtVerifyPrompt     *prompt;
	ClawtVerifyOutcome     outcome;
	gchar                 *outcome_text;
} ClawtVerifyChange;

/**
 * ClawtVerifyPrompts:
 *
 * The prompts one client shows, one per flow, keyed by decision id.  A
 * client feeds it every `decision.list` it reads and every
 * `decision.settled` it hears, and does what it says: open a prompt for
 * a card nobody has answered, redraw on each republish, close with the
 * outcome when the card settles or disappears (cancelled from the other
 * side, the agent gone, timed out).  A prompt the person closed is not
 * opened again for that flow.  Shared by GTK, lrg, the web client and
 * the CLI, so all four behave the same.  A C helper for the clients, so
 * its functions are skipped in the introspection data.
 */
typedef struct _ClawtVerifyPrompts ClawtVerifyPrompts;

/**
 * clawt_verify_prompts_new: (skip)
 *
 * Returns: (transfer full): an empty set
 */
ClawtVerifyPrompts *clawt_verify_prompts_new(void);

/**
 * clawt_verify_prompts_free: (skip)
 * @self: (nullable) (transfer full): a #ClawtVerifyPrompts
 *
 * Frees it.
 */
void clawt_verify_prompts_free(ClawtVerifyPrompts *self);

G_DEFINE_AUTOPTR_CLEANUP_FUNC(ClawtVerifyPrompts, clawt_verify_prompts_free)

/**
 * clawt_verify_change_free: (skip)
 * @change: (nullable) (transfer full): a #ClawtVerifyChange
 *
 * Frees one change.
 */
void clawt_verify_change_free(ClawtVerifyChange *change);

/**
 * clawt_verify_prompts_take_list: (skip)
 * @self: a #ClawtVerifyPrompts
 * @decisions: (nullable): the `decisions` array of a `decision.list`
 *   reply (every open decision)
 * @agent: (nullable): only cards for this agent, or %NULL for all
 *
 * Reads a whole listing.  A card shown before and missing from two
 * listings in a row has gone without a settled event reaching this
 * client, and is closed as ENDED; one missing once waits, because the
 * settled event saying how it ended may still be on its way.  A card
 * that settled is never opened again, whatever a late listing says.
 *
 * Returns: (transfer full) (element-type ClawtVerifyChange): what to do,
 *   in order; empty when nothing changed
 */
GPtrArray *clawt_verify_prompts_take_list(ClawtVerifyPrompts *self,
                                          JsonArray          *decisions,
                                          const gchar        *agent);

/**
 * clawt_verify_prompts_take_settled: (skip)
 * @self: a #ClawtVerifyPrompts
 * @decision_id: (nullable): the `decision` of a `decision.settled`
 * @answer: (nullable): its `answer`
 *
 * A card settled.  Its prompt, if one is shown, closes with the outcome.
 *
 * Returns: (transfer full) (nullable): the close, or %NULL when no
 *   prompt was shown for it
 */
ClawtVerifyChange *clawt_verify_prompts_take_settled(ClawtVerifyPrompts *self,
                                                     const gchar *decision_id,
                                                     const gchar *answer);

/**
 * clawt_verify_prompts_dismiss: (skip)
 * @self: a #ClawtVerifyPrompts
 * @decision_id: (nullable): a prompt the person closed
 *
 * The person closed this prompt without the flow ending.  It is not
 * opened again for this flow; the Decisions card stays.
 */
void clawt_verify_prompts_dismiss(ClawtVerifyPrompts *self,
                                  const gchar        *decision_id);

/**
 * clawt_verify_prompts_get: (skip)
 * @self: a #ClawtVerifyPrompts
 * @decision_id: (nullable): a decision id
 *
 * Returns: (transfer none) (nullable): the prompt shown for it
 */
ClawtVerifyPrompt *clawt_verify_prompts_get(ClawtVerifyPrompts *self,
                                            const gchar        *decision_id);

G_END_DECLS
