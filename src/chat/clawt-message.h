/*
 * clawt-message.h - One message in a room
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

#include "clawt-enums.h"
#include "clawt-types.h"

G_BEGIN_DECLS

/**
 * CLAWT_SYSTEM_SENDER:
 *
 * The sender id of clawtilla's own messages -- a task settling, an
 * exchange being ended, an interrupt being noted.  A message from this
 * sender never invites a reply and closes the exchange it lands in: the
 * system is a notifier, and there is nowhere for an answer to go.  The
 * name is reserved -- clawt_agent_id_is_reserved() refuses it as an
 * agent id -- because the routing rules that key on it must never be
 * claimable by configuration.
 */
#define CLAWT_SYSTEM_SENDER "clawtilla"

#define CLAWT_TYPE_MESSAGE (clawt_message_get_type())

GType clawt_message_get_type(void) G_GNUC_CONST;

/**
 * clawt_message_new:
 * @room_id: where it is being said; an agent id is accepted and resolves
 *   to the direct room between sender and recipient
 * @sender_id: who is saying it, or "user" for a person
 * @body: what is said
 *
 * The id and timestamp are generated here, so two messages created in
 * the same microsecond still sort deterministically.
 *
 * Returns: (transfer full): a new #ClawtMessage
 */
ClawtMessage *clawt_message_new(const gchar *room_id,
                                const gchar *sender_id,
                                const gchar *body);

/**
 * clawt_message_copy:
 * @self: a #ClawtMessage
 *
 * Returns: (transfer full): a copy
 */
ClawtMessage *clawt_message_copy(ClawtMessage *self);
void          clawt_message_free(ClawtMessage *self);

/**
 * clawt_message_get_id:
 * @self: a #ClawtMessage
 *
 * The accessors below read what clawt_message_new() and the setters put
 * there.  Documented as a group rather than one line each; the fields
 * are described on #ClawtMessage.
 *
 * String getters are (transfer none).  Task id, parent id and sender
 * name are (nullable) -- a message from a person has no sender name, and
 * one that is not part of delegated work has no task.
 *
 * Returns: (transfer none): the message's identifier
 */
const gchar *clawt_message_get_id(ClawtMessage *self);
const gchar *clawt_message_get_room_id(ClawtMessage *self);
const gchar *clawt_message_get_sender_id(ClawtMessage *self);
const gchar *clawt_message_get_sender_name(ClawtMessage *self);
const gchar *clawt_message_get_body(ClawtMessage *self);
const gchar *clawt_message_get_task_id(ClawtMessage *self);
gint64       clawt_message_get_timestamp(ClawtMessage *self);
gint         clawt_message_get_depth(ClawtMessage *self);

/**
 * clawt_message_get_priority:
 * @self: a #ClawtMessage
 *
 * The delivery band this message asked for.
 *
 * A message is the only thing that travels from a sender to a mailbox,
 * so it is the only place a band can be carried.  Without this field
 * every #ClawtMailboxItem the router ever queued was built at the
 * constructor's %CLAWT_PRIORITY_NORMAL -- the mailbox leased by band,
 * `drop-oldest` shed by band, the docs described the bands and
 * `clawtilla_message_agent` promised that urgent jumps the queue, and
 * nothing outside a test had ever set one.
 *
 * Returns: the band, %CLAWT_PRIORITY_NORMAL unless a sender named one
 */
ClawtPriority clawt_message_get_priority(ClawtMessage *self);

/**
 * clawt_message_get_parent_id:
 * @self: a #ClawtMessage
 *
 * The message this one replaces or replies to.
 *
 * Editing forks rather than overwrites: two messages sharing a parent are
 * two versions of the same thing, and the earlier one is still there.  An
 * edit that destroyed the original would also destroy whatever an agent
 * had already reasoned from.
 *
 * Returns: (transfer none) (nullable): the parent's id
 */
const gchar *clawt_message_get_parent_id(ClawtMessage *self);

/**
 * clawt_message_set_id:
 * @self: a #ClawtMessage
 * @id: the identifier
 *
 * The setters below exist for reading a message back off disk or off the
 * wire, where the values are already decided.  A message built in code
 * gets its id and timestamp from clawt_message_new().
 */
void clawt_message_set_id(ClawtMessage *self, const gchar *id);
void clawt_message_set_sender_name(ClawtMessage *self, const gchar *name);
void clawt_message_set_task_id(ClawtMessage *self, const gchar *task_id);
void clawt_message_set_parent_id(ClawtMessage *self, const gchar *parent_id);
void clawt_message_set_timestamp(ClawtMessage *self, gint64 timestamp);
void clawt_message_set_depth(ClawtMessage *self, gint depth);

/**
 * clawt_message_set_model:
 * @self: a #ClawtMessage
 * @model: (nullable): a model for the turn this message starts, or %NULL
 *   for the agent's own
 *
 * A routine's or a delegated task's model.  It is carried onto every
 * mailbox item the message produces and sent with the delivery, and
 * libreclaw (0.28.0 and later) runs that one turn on it and puts the
 * agent's own model back afterwards.
 */
void clawt_message_set_model(ClawtMessage *self, const gchar *model);

/**
 * clawt_message_get_model:
 * @self: a #ClawtMessage
 *
 * Returns: (transfer none) (nullable): the per-turn model, or %NULL
 */
const gchar *clawt_message_get_model(ClawtMessage *self);

/**
 * clawt_message_set_room_id:
 * @self: a #ClawtMessage
 * @room_id: the resolved destination room
 *
 * Sets the conversation used for routing and loop accounting. The router
 * applies this to a copy, preserving the caller's original address while
 * giving every spelling of one conversation the same guard identity.
 */
void clawt_message_set_room_id(ClawtMessage *self, const gchar *room_id);

/**
 * clawt_message_set_sender_id:
 * @self: a #ClawtMessage
 * @sender_id: who said it
 *
 * Replaces who the message is from.  For an agent that was renamed: what
 * it said is said by its new id.
 */
void clawt_message_set_sender_id(ClawtMessage *self, const gchar *sender_id);

/**
 * clawt_message_set_request_context:
 * @self: a #ClawtMessage
 * @room: (nullable): the conversation in which the request was made
 * @origin: (nullable): who asked the requester to do the work
 * @task_id: (nullable): the requester's enclosing task
 *
 * Records daemon-owned return context for a direct peer question. A reply
 * echoes this snapshot, so concurrent requests cannot exchange origins.
 */
void clawt_message_set_request_context(ClawtMessage *self, const gchar *room,
	const gchar *origin, const gchar *task_id);

/**
 * clawt_message_get_request_room:
 * @self: a #ClawtMessage
 * Returns: (transfer none) (nullable): the originating conversation
 */
const gchar *clawt_message_get_request_room(ClawtMessage *self);

/**
 * clawt_message_get_request_origin:
 * @self: a #ClawtMessage
 * Returns: (transfer none) (nullable): who requested the enclosing work
 */
const gchar *clawt_message_get_request_origin(ClawtMessage *self);

/**
 * clawt_message_get_request_task:
 * @self: a #ClawtMessage
 * Returns: (transfer none) (nullable): the enclosing task's identifier
 */
const gchar *clawt_message_get_request_task(ClawtMessage *self);

/**
 * clawt_message_set_reply_to:
 * @self: a #ClawtMessage
 * @item_id: (nullable): the mailbox delivery this answer came from
 *
 * Marks an actual answer. This is separate from parent_id, which controls
 * transcript branches rather than request correlation.
 */
void clawt_message_set_reply_to(ClawtMessage *self, const gchar *item_id);

/**
 * clawt_message_get_reply_to:
 * @self: a #ClawtMessage
 * Returns: (transfer none) (nullable): the answered delivery's identifier
 */
const gchar *clawt_message_get_reply_to(ClawtMessage *self);

/**
 * clawt_message_get_only_for:
 * @self: a #ClawtMessage
 *
 * The one member this message is addressed to, or %NULL for everyone in
 * the room.  A settle notice lands in the room the delegation lived in
 * -- the transcript is the record -- but only its delegator's mailbox
 * takes it: delivering "your task ended" to the agent whose turn just
 * ended it would cost a model turn to read a fact it already knows.
 *
 * Returns: (transfer none) (nullable): the addressee
 */
const gchar *clawt_message_get_only_for(ClawtMessage *self);

/**
 * clawt_message_set_only_for:
 * @self: a #ClawtMessage
 * @agent_id: (nullable): the one member whose mailbox may take this, or
 *   several, comma-separated (0.72.0: another fleet's mention of a few)
 *
 * In-memory only, deliberately: delivery happens in the same breath as
 * routing, and by the time a mailbox holds the item the addressing has
 * already been decided.
 */
void clawt_message_set_only_for(ClawtMessage *self, const gchar *agent_id);

/**
 * clawt_message_is_from_system:
 * @self: a #ClawtMessage
 *
 * Whether clawtilla itself wrote this -- see %CLAWT_SYSTEM_SENDER.  The
 * loop guard passes such a message unmeasured (it is bounded by what
 * produces it, not by hop or budget arithmetic, and a settle notice
 * refused for a spent task budget would hide the very fact that the
 * task ended), and the router delivers it with the exchange closed.
 *
 * Returns: %TRUE when the sender is clawtilla itself
 */
gboolean clawt_message_is_from_system(ClawtMessage *self);

/**
 * clawt_message_get_invites_reply:
 * @self: a #ClawtMessage
 *
 * Whether the recipient's ordinary turn output should be sent back.
 *
 * Returns: %TRUE unless the sender cleared it
 */
gboolean clawt_message_get_invites_reply(ClawtMessage *self);

/**
 * clawt_message_set_invites_reply:
 * @self: a #ClawtMessage
 * @invites: %TRUE if an answer is wanted
 *
 * Says whether the agent this reaches should answer it by ordinary
 * reply.  %TRUE by default; the daemon clears it on the message an
 * agent's own reply produces, which is what makes a peer exchange end.
 *
 * An AI CLI answers whatever it is handed -- the text it writes at the
 * end of a turn *is* the reply, and there is no way for it to write
 * nothing.  So two agents each replying politely could only be stopped
 * by `orchestration.max_hops`, eight turns later, and a one-line
 * greeting cost eight.  Clearing this on a reply means a deliberate
 * message earns exactly one answer and the exchange stops there;
 * anything further has to be another deliberate call, which is the
 * difference between a conversation and a loop.
 */
void clawt_message_set_invites_reply(ClawtMessage *self, gboolean invites);

/**
 * clawt_message_get_by_hand:
 * @self: a #ClawtMessage
 *
 * Whether a person's explicit action sent this -- see
 * clawt_message_set_by_hand().
 *
 * Returns: %TRUE when somebody pressed something to send it
 */
gboolean clawt_message_get_by_hand(ClawtMessage *self);

/**
 * clawt_message_set_by_hand:
 * @self: a #ClawtMessage
 * @by_hand: %TRUE when a person's explicit action sent it
 *
 * Marks a message that exists because a person pressed something for
 * it -- a routine's Run now -- rather than because a conversation
 * produced it.
 *
 * The loop guard's cycle detector does not measure such a message.  It
 * exists to stop two agents alternating the same text; a routine's
 * prompt is the same text by construction, so a second Run now inside
 * `orchestration.cycle_seconds` was refused as "going in circles" and
 * filed as a broken run.  A person repeating an action is not a loop.
 * Every other limit -- hops, budgets, the rate, a stalled room -- still
 * applies.  Not stored: the mark is about the send, not the transcript.
 */
void clawt_message_set_by_hand(ClawtMessage *self, gboolean by_hand);

/**
 * clawt_message_get_composed:
 * @self: a #ClawtMessage
 *
 * Whether the daemon assembled this body itself, escaping whatever it
 * quoted -- see clawt_message_set_composed().
 *
 * Returns: %TRUE for a body the daemon composed
 */
gboolean clawt_message_get_composed(ClawtMessage *self);

/**
 * clawt_message_set_composed:
 * @self: a #ClawtMessage
 * @composed: %TRUE when the daemon wrote this body
 *
 * Marks a body the daemon wrote under somebody else's name -- a
 * delegation's assignment, a handoff -- whose own [clawtilla] lines are
 * genuine and whose quoted parts were already passed through
 * clawt_preamble_escape() by whoever composed it.  The router delivers
 * every other body from an agent, a bot or a webhook escaped as a
 * whole; this is how the daemon's own sentences inside such a body
 * survive that.  Never set it on text an agent supplied.
 */
void clawt_message_set_composed(ClawtMessage *self, gboolean composed);

/**
 * clawt_message_get_redelivery:
 * @self: a #ClawtMessage
 *
 * Whether the daemon is handing back work already given -- see
 * clawt_message_set_redelivery().
 *
 * Returns: %TRUE for a redelivery the daemon made
 */
gboolean clawt_message_get_redelivery(ClawtMessage *self);

/**
 * clawt_message_set_redelivery:
 * @self: a #ClawtMessage
 * @redelivery: %TRUE when the daemon is handing back work it already
 *   delivered once
 *
 * Marks a message the daemon sends under the original sender's name to
 * give back work that sender already handed out -- a stopped agent's
 * tasks, re-queued.  The loop guard and the pair budget measure what a
 * sender does; this is not something the sender did, so it passes them
 * unmeasured, as the daemon's own notices do.  Eight agents stopped at
 * once failed every task past the delegator's sixth on its per-minute
 * rate limit (VENTURE #437).  Held in memory only: never serialised,
 * never set on anything an agent or a client sent.
 */
void clawt_message_set_redelivery(ClawtMessage *self, gboolean redelivery);

/**
 * clawt_message_get_hand_over:
 * @self: a #ClawtMessage
 *
 * Whether the daemon is sending on what it had held -- see
 * clawt_message_set_hand_over().
 *
 * Returns: %TRUE for one
 *
 * Since: 0.103.0
 */
gboolean clawt_message_get_hand_over(ClawtMessage *self);

/**
 * clawt_message_set_hand_over:
 * @self: a #ClawtMessage
 * @hand_over: %TRUE when the daemon held this delegation and is sending
 *   it on now
 *
 * Marks a delegation the daemon kept back -- for its blockers, or for its
 * sender's rate limit -- and now sends under that sender's name.  It is the
 * sender's and is measured as theirs.  What it is not is an agent that can
 * be told to try again: refused, its task fails, so the loop guard lets it
 * be queued while a restart is still reading back what the task has spent,
 * and it is checked against the figure when it is delivered.  Held in
 * memory only.
 *
 * Since: 0.103.0
 */
void clawt_message_set_hand_over(ClawtMessage *self, gboolean hand_over);

/**
 * clawt_message_get_wait_question:
 * @self: a #ClawtMessage
 *
 * Whether this is the daemon asking somebody a blocked task waits on --
 * see clawt_message_set_wait_question().
 *
 * Returns: %TRUE for the daemon's own waiting question
 */
gboolean clawt_message_get_wait_question(ClawtMessage *self);

/**
 * clawt_message_set_wait_question:
 * @self: a #ClawtMessage
 * @wait_question: %TRUE when the daemon composed this to ask the party a
 *   task's assignee named with `waiting_on`
 *
 * Marks the one message clawtilla writes itself in an agent's name to
 * put a waiting question.  Its fixed wording is clawtilla's, so it is
 * never compared with what the agent said or remembered as its words
 * (VENTURE #916), and it may pass the hop limit while the wait it asks
 * for is recorded (VENTURE #931).  The rate, tree and pair budgets count
 * it like any request.  Held in memory only: never serialised, never
 * set on anything an agent or a client sent.
 */
void clawt_message_set_wait_question(ClawtMessage *self,
                                     gboolean      wait_question);

/**
 * clawt_message_get_operator_typed:
 * @self: a #ClawtMessage
 *
 * Whether a person typed this message into a client (~msg.send~ on the
 * operator socket), as opposed to the daemon sending it in the
 * operator's name for a trigger, a routine or a notice.
 *
 * Returns: %TRUE for the operator's own words
 */
gboolean clawt_message_get_operator_typed(ClawtMessage *self);

/**
 * clawt_message_set_operator_typed:
 * @self: a #ClawtMessage
 * @operator_typed: %TRUE when a person typed it
 *
 * Marks the operator's own words.  Only such a delivery may carry a
 * `$OVERRIDE(...)` libreclaw obeys (VENTURE #180): a trigger, a routine
 * or a notice is also sent as `user`, and quotes text an outsider wrote.
 * Not stored in the transcript; the router carries it onto the mailbox
 * item.
 */
void clawt_message_set_operator_typed(ClawtMessage *self,
                                      gboolean      operator_typed);

/**
 * clawt_message_get_stuck_since:
 * @self: a #ClawtMessage
 *
 * The stall this message reports, when it is a stuck notice: the
 * `stuck_since` mark (Unix seconds) its task carried when it was sent.
 *
 * Returns: the mark, or 0 for any other message
 *
 * Since: 0.94.0
 */
gint64 clawt_message_get_stuck_since(ClawtMessage *self);

/**
 * clawt_message_set_stuck_since:
 * @self: a #ClawtMessage
 * @stuck_since: the task's `stuck_since` mark, or 0
 *
 * Makes the message's delivery conditional on its task still being
 * stuck since @stuck_since (VENTURE #457).  The router carries it onto
 * the mailbox item, and the drain drops an item whose task has finished
 * or whose mark has moved since, rather than telling a delegator about
 * a stall that is over.  Not stored in the transcript.
 *
 * Since: 0.94.0
 */
void clawt_message_set_stuck_since(ClawtMessage *self, gint64 stuck_since);

/**
 * clawt_message_get_brief:
 * @self: a #ClawtMessage
 *
 * Whether this is a task's brief -- the work itself, handed to whoever is
 * to do it -- and which one: the task's clawt_task_get_owner_round() it
 * was written for.
 *
 * Returns: the round, or 0 for anything else
 *
 * Since: 0.106.0
 */
guint clawt_message_get_brief(ClawtMessage *self);

/**
 * clawt_message_set_brief:
 * @self: a #ClawtMessage
 * @brief: the round, or 0
 *
 * Marks the message as its task's brief.  The router carries it onto the
 * mailbox item, so a brief that waits is taken back when the task is given
 * to somebody else or ends, whatever its text says (VENTURE #1033).
 *
 * Since: 0.106.0
 */
void clawt_message_set_brief(ClawtMessage *self, guint brief);

/**
 * clawt_message_get_work:
 * @self: a #ClawtMessage
 *
 * Returns: whether clawt_message_set_work() marked the message
 */
gboolean clawt_message_get_work(ClawtMessage *self);

/**
 * clawt_message_set_work:
 * @self: a #ClawtMessage, a notice of the daemon's that names a task
 * @work: whether it tells the task's assignee to go on with the task
 *
 * Marks a notice that is work on its task, as the brief is, and not news of
 * it: changes asked for, a wait that is over, a nudge.  The router carries
 * it onto the mailbox item, so a turn on it that is cut is not run again
 * once the task has ended (VENTURE #1155).
 */
void clawt_message_set_work(ClawtMessage *self, gboolean work);

/**
 * clawt_message_get_once_key:
 * @self: a #ClawtMessage
 *
 * Returns: (transfer none) (nullable): the key set with
 *   clawt_message_set_once_key()
 *
 * Since: 0.111.2
 */
const gchar *clawt_message_get_once_key(ClawtMessage *self);

/**
 * clawt_message_set_once_key:
 * @self: a #ClawtMessage
 * @once_key: (nullable): what the message says, as a key, or %NULL
 *
 * Has each mailbox take the message once.  The router puts the key on the
 * mailbox item (clawt_mailbox_item_set_idempotency_key()), so a second
 * message with it queues nothing for as long as the mailbox has the first,
 * and that is so after a restart as well.  The room records both.  Not
 * stored in the transcript.
 *
 * Since: 0.111.2
 */
void clawt_message_set_once_key(ClawtMessage *self, const gchar *once_key);

/**
 * clawt_message_get_review_of:
 * @self: a #ClawtMessage
 *
 * Which result this message asks a reviewer to judge, when it is a review
 * request: one more than the task's `review_round` when it was sent.
 *
 * Returns: the mark, or 0 for any other message
 *
 * Since: 0.99.0
 */
guint clawt_message_get_review_of(ClawtMessage *self);

/**
 * clawt_message_set_review_of:
 * @self: a #ClawtMessage
 * @review_of: one more than the task's `review_round`, or 0
 *
 * Makes the message's delivery conditional on its task still waiting for
 * that review (VENTURE #943).  The router carries it onto the mailbox
 * item, and the drain drops an item whose task has left `review` or gone
 * into a later round, rather than asking for a verdict already given.
 * Not stored in the transcript.
 *
 * Since: 0.99.0
 */
void clawt_message_set_review_of(ClawtMessage *self, guint review_of);

/**
 * clawt_message_get_one_way:
 * @self: a #ClawtMessage
 *
 * Whether the sender asked for no answer (`reply: none` on
 * clawtilla_message_agent or clawtilla_post_room).
 *
 * Returns: %TRUE for a one-way notice
 */
gboolean clawt_message_get_one_way(ClawtMessage *self);

/**
 * clawt_message_set_one_way:
 * @self: a #ClawtMessage
 * @one_way: %TRUE when no answer is wanted
 *
 * Marks a message as a one-way notice: "deployed", "your PR is merged".
 * Setting it also clears clawt_message_set_invites_reply(), so the
 * recipient's turn is a closed exchange from the start and its closing
 * text goes nowhere -- the answer an FYI would otherwise earn is what
 * cost the *sender* a whole turn to read "noted".  The router carries
 * it onto the mailbox item, so the preamble can say "they asked for no
 * answer" rather than "this is somebody answering you".
 */
void clawt_message_set_one_way(ClawtMessage *self, gboolean one_way);

/**
 * clawt_message_get_acknowledged:
 * @self: a #ClawtMessage
 *
 * Whether this answer was judged a bare acknowledgement and recorded
 * without waking the agent it answers (`orchestration.ack_check_model`).
 *
 * Returns: %TRUE for an answer that woke nobody
 */
gboolean clawt_message_get_acknowledged(ClawtMessage *self);

/**
 * clawt_message_set_acknowledged:
 * @self: a #ClawtMessage
 * @acknowledged: %TRUE when the answer was recorded and not delivered
 *
 * Set by the daemon on an answer it records instead of routing.  Kept
 * in the transcript and sent to clients, which draw
 * clawt_message_ack_label() beside it: an answer in the room that its
 * addressee never took a turn on has to say so, or it reads as having
 * been ignored.
 */
void clawt_message_set_acknowledged(ClawtMessage *self,
                                    gboolean      acknowledged);

/**
 * clawt_message_get_merged:
 * @self: a #ClawtMessage
 *
 * How many results this note says were delivered together as one turn,
 * or 0 for an ordinary message.  The body is sectioned by
 * clawt_merge_append_section() and read back with clawt_merge_split().
 *
 * Returns: the number of parts, or 0
 */
guint clawt_message_get_merged(ClawtMessage *self);

/**
 * clawt_message_set_merged:
 * @self: a #ClawtMessage
 * @parts: how many results the note covers
 *
 * Marks the router's note of a merged delivery.
 */
void clawt_message_set_merged(ClawtMessage *self, guint parts);

/**
 * clawt_message_get_interrupted:
 * @self: a #ClawtMessage
 *
 * Whether this is the daemon's notice that a turn was cut short and
 * will not be resumed -- by a restart after it had already acted
 * outside the fleet, by a second restart, or by a stop somebody asked
 * for.  Every client draws it apart from ordinary talk, because it says
 * the request above it was not finished.
 *
 * Returns: %TRUE for an interrupted-turn notice
 */
gboolean clawt_message_get_interrupted(ClawtMessage *self);

/**
 * clawt_message_set_interrupted:
 * @self: a #ClawtMessage
 * @interrupted: %TRUE for an interrupted-turn notice
 *
 * Marks the daemon's notice of an interrupted turn.
 */
void clawt_message_set_interrupted(ClawtMessage *self,
                                   gboolean      interrupted);

/**
 * clawt_message_get_steered:
 * @self: a #ClawtMessage
 *
 * Whether the message was steered into the turn its recipient was
 * already running, rather than waiting to become a turn of its own:
 * libreclaw's outcome, "delivered" or "indeterminate" (which counts as
 * delivered).  The clients draw it with clawt_message_steered_label().
 *
 * Returns: (transfer none) (nullable): the outcome, or %NULL when the
 *   message was not steered
 *
 * Since: 0.28.0
 */
const gchar *clawt_message_get_steered(ClawtMessage *self);

/**
 * clawt_message_set_steered:
 * @self: a #ClawtMessage
 * @outcome: (nullable): "delivered", "indeterminate", or %NULL
 *
 * Since: 0.28.0
 */
void clawt_message_set_steered(ClawtMessage *self,
                               const gchar  *outcome);

/**
 * clawt_message_get_reactions:
 * @self: a #ClawtMessage
 *
 * The emoji reactions on the message, oldest first: at most one per
 * sender and emoji.  Learnt after the message was written, so they live
 * in the transcript as annotation lines (clawt_room_react()).
 *
 * Returns: (transfer none) (nullable) (element-type ClawtReaction): the
 *   reactions, or %NULL when there are none
 *
 * Since: 0.83.0
 */
GPtrArray *clawt_message_get_reactions(ClawtMessage *self);

/**
 * clawt_message_has_reaction:
 * @self: a #ClawtMessage
 * @sender_id: who
 * @emoji: which reaction
 *
 * Returns: %TRUE when @sender_id has reacted with @emoji
 *
 * Since: 0.83.0
 */
gboolean clawt_message_has_reaction(ClawtMessage *self,
                                    const gchar  *sender_id,
                                    const gchar  *emoji);

/**
 * clawt_message_add_reaction:
 * @self: a #ClawtMessage
 * @reaction: the reaction (copied)
 *
 * Returns: %TRUE when it was added; %FALSE when the sender already has
 *   that reaction on the message
 *
 * Since: 0.83.0
 */
gboolean clawt_message_add_reaction(ClawtMessage        *self,
                                    const ClawtReaction *reaction);

/**
 * clawt_message_remove_reaction:
 * @self: a #ClawtMessage
 * @sender_id: who
 * @emoji: which reaction
 *
 * Returns: %TRUE when it was there and is now gone
 *
 * Since: 0.83.0
 */
gboolean clawt_message_remove_reaction(ClawtMessage *self,
                                       const gchar  *sender_id,
                                       const gchar  *emoji);

/**
 * clawt_message_get_change:
 * @self: a #ClawtMessage
 *
 * What a change note is about, as a #ClawtChangeKind nick
 * ("routine", "setting"...): set only on the daemon's own notes in an
 * agent's chat saying its configuration was changed by somebody else.
 * Every client draws such a message as one compact row, with
 * clawt_change_kind_icon() before the body.
 *
 * Returns: (transfer none) (nullable): the kind, or %NULL when the
 *   message is not a change note
 *
 * Since: 0.74.0
 */
const gchar *clawt_message_get_change(ClawtMessage *self);

/**
 * clawt_message_get_change_actor:
 * @self: a #ClawtMessage
 *
 * Who made the change a note is about: an agent id, `user`, `system`
 * or `fleet:ALIAS:AGENT`; empty when nobody said.
 *
 * Returns: (transfer none) (nullable): the actor, or %NULL when the
 *   message is not a change note
 *
 * Since: 0.74.0
 */
const gchar *clawt_message_get_change_actor(ClawtMessage *self);

/**
 * clawt_message_set_change:
 * @self: a #ClawtMessage
 * @kind: (nullable): a #ClawtChangeKind nick, or %NULL to clear
 * @actor: (nullable): who made the change
 *
 * Marks @self as a change note.
 *
 * Since: 0.74.0
 */
void clawt_message_set_change(ClawtMessage *self,
                              const gchar  *kind,
                              const gchar  *actor);

/**
 * clawt_message_get_crosstalk_rooms:
 * @self: a #ClawtMessage
 *
 * The Flow conversations a cross-talk summary is about, space-separated
 * -- one per exchange the note summarises, in the order its sections
 * are numbered.  Set only on the daemon's own summary notes
 * (`orchestration.crosstalk_summary`); every client draws a "View in
 * Flow" action per room (clawt_crosstalk_flow_label()).
 *
 * Returns: (transfer none) (nullable): the rooms, or %NULL when the
 *   message is not a cross-talk summary
 *
 * Since: 0.30.0
 */
const gchar *clawt_message_get_crosstalk_rooms(ClawtMessage *self);

/**
 * clawt_message_get_crosstalk_messages:
 * @self: a #ClawtMessage
 *
 * The first message of each exchange clawt_message_get_crosstalk_rooms()
 * names, space-separated and paired with it by position: where in the
 * room the exchange began.
 *
 * Returns: (transfer none) (nullable): the message ids, or %NULL when
 *   the message is not a cross-talk summary
 *
 * Since: 0.30.0
 */
const gchar *clawt_message_get_crosstalk_messages(ClawtMessage *self);

/**
 * clawt_message_set_crosstalk:
 * @self: a #ClawtMessage
 * @rooms: (nullable): space-separated room ids, or %NULL to clear
 * @messages: (nullable): space-separated message ids, paired with @rooms
 *
 * Marks @self as a cross-talk summary with its jump targets.  Both
 * lists are set or neither is.
 *
 * Since: 0.30.0
 */
void clawt_message_set_crosstalk(ClawtMessage *self,
                                 const gchar  *rooms,
                                 const gchar  *messages);

/**
 * clawt_message_interrupted_label:
 *
 * What every client draws on an interrupted-turn notice
 * (clawt_message_get_interrupted()), from one place so three clients
 * cannot word it three ways.
 *
 * Returns: (transfer none): the label
 */
const gchar *clawt_message_interrupted_label(void);

/**
 * clawt_message_interrupted_tooltip:
 *
 * Returns: (transfer none): the explanation beside
 *   clawt_message_interrupted_label()
 */
const gchar *clawt_message_interrupted_tooltip(void);

/**
 * clawt_message_get_round:
 * @self: a #ClawtMessage
 *
 * Which round of a group room this message belongs to, or 0 outside
 * one.  A round starts at a message from a person, a routine or a
 * trigger (`rooms.max_chain`); the router numbers it.
 *
 * Returns: the round, from 1, or 0
 */
guint clawt_message_get_round(ClawtMessage *self);

/**
 * clawt_message_set_round:
 * @self: a #ClawtMessage
 * @round: the round, or 0 for none
 *
 * Set by the router when the message enters a group room, and read back
 * from the transcript.
 */
void clawt_message_set_round(ClawtMessage *self, guint round);

/**
 * clawt_message_get_chain:
 * @self: a #ClawtMessage
 *
 * The thread of replies this message is part of: every member that has
 * answered in it, this message's sender included, comma-separated in
 * the order they answered (see clawt_round_chain_has()).
 *
 * Returns: (transfer none) (nullable): the chain, or %NULL for a
 *   message that opens a round or is in none
 */
const gchar *clawt_message_get_chain(ClawtMessage *self);

/**
 * clawt_message_set_chain:
 * @self: a #ClawtMessage
 * @chain: (nullable): the chain, or %NULL / "" for none
 */
void clawt_message_set_chain(ClawtMessage *self, const gchar *chain);

/**
 * clawt_message_get_skipped:
 * @self: a #ClawtMessage
 *
 * The members this message named and was not delivered to, because
 * they had already answered in its thread or the thread had reached
 * `rooms.max_chain`.  Comma-separated; the message itself is in the
 * room for everyone either way.
 *
 * Returns: (transfer none) (nullable): the members, or %NULL
 */
const gchar *clawt_message_get_skipped(ClawtMessage *self);

/**
 * clawt_message_get_skip_reason:
 * @self: a #ClawtMessage
 *
 * Why clawt_message_get_skipped() were not reached, in a sentence a
 * person reads under the message (clawt_round_skip_note()).
 *
 * Returns: (transfer none) (nullable): the reason, or %NULL
 */
const gchar *clawt_message_get_skip_reason(ClawtMessage *self);

/**
 * clawt_message_set_skipped:
 * @self: a #ClawtMessage
 * @skipped: (nullable): the members not reached, comma-separated, or
 *   %NULL / "" for none
 * @reason: (nullable): why
 *
 * Records which mentions the router withheld, and why.  Both are
 * cleared together when @skipped is empty.
 */
void clawt_message_set_skipped(ClawtMessage *self,
                               const gchar  *skipped,
                               const gchar  *reason);

/**
 * clawt_message_set_delivered_body:
 * @self: a #ClawtMessage
 * @text: (nullable): what the recipient's mailbox item says instead of
 *   the body, or %NULL for the body itself
 *
 * What the *recipient* is handed, when that differs from what the room
 * records.  A notice of the daemon's is two things at once: a line in a
 * transcript somebody reads, and a delivery that tells an agent what the
 * turn it starts is for and which tools to reach for.  The room keeps
 * the first -- the body -- and each mailbox item takes this.  In memory
 * only, as clawt_message_set_only_for() is: the item is what persists.
 *
 * Since: 0.34.2
 */
void clawt_message_set_delivered_body(ClawtMessage *self,
                                      const gchar  *text);

/**
 * clawt_message_get_delivered_body:
 * @self: a #ClawtMessage
 *
 * Returns: (transfer none) (nullable): the text for the recipient, or
 *   %NULL when the body is delivered as it is
 *
 * Since: 0.34.2
 */
const gchar *clawt_message_get_delivered_body(ClawtMessage *self);

/**
 * clawt_message_set_answer_from:
 * @self: a #ClawtMessage
 * @agent_id: (nullable): the agent whose answer this notice hands back
 *
 * Marks the daemon's notice that hands a teammate's answer back to the
 * conversation that asked for it (`orchestration.answer_in_request_room`).
 * Kept in the transcript and sent to clients as `answer_from`, which
 * draw clawt_message_answer_label() on it in place of the cross-talk
 * summary's label: its link into Flow opens the exchange the answer
 * came out of.
 *
 * Since: 0.34.2
 */
void clawt_message_set_answer_from(ClawtMessage *self,
                                   const gchar  *agent_id);

/**
 * clawt_message_get_answer_from:
 * @self: a #ClawtMessage
 *
 * Returns: (transfer none) (nullable): the answering agent, or %NULL
 *
 * Since: 0.34.2
 */
const gchar *clawt_message_get_answer_from(ClawtMessage *self);

/**
 * clawt_message_set_forked_from:
 * @self: a #ClawtMessage
 * @message_id: (nullable): the id of the message this one is a copy of
 *
 * Marks a line a fork copied into a new session (VENTURE #152).  The
 * copy has an id of its own; this keeps the original's, so whatever
 * looks for the turn a message came from can still find it.  Kept in
 * the transcript and sent to clients as `forked_from`.
 *
 * Since: 0.82.0
 */
void clawt_message_set_forked_from(ClawtMessage *self,
                                   const gchar  *message_id);

/**
 * clawt_message_get_forked_from:
 * @self: a #ClawtMessage
 *
 * Returns: (transfer none) (nullable): the original message's id, or
 *   %NULL for a message that was not copied by a fork
 *
 * Since: 0.82.0
 */
const gchar *clawt_message_get_forked_from(ClawtMessage *self);

/**
 * clawt_message_set_waiting_on:
 * @self: a #ClawtMessage
 * @agent_id: (nullable): the agent the turn that wrote this asked
 *
 * Marks what an agent wrote at the end of a turn that asked a teammate
 * something.  An AI CLI cannot end a turn without writing, so every
 * such turn leaves a line -- "I have asked, waiting" -- in front of the
 * person it will shortly be superseded for.  Kept in the transcript and
 * sent to clients as `waiting_on`, which draw the message quietly with
 * clawt_message_waiting_note() under it.
 *
 * Since: 0.34.2
 */
void clawt_message_set_waiting_on(ClawtMessage *self,
                                  const gchar  *agent_id);

/**
 * clawt_message_get_waiting_on:
 * @self: a #ClawtMessage
 *
 * Returns: (transfer none) (nullable): who the turn was waiting on
 *
 * Since: 0.34.2
 */
const gchar *clawt_message_get_waiting_on(ClawtMessage *self);

/**
 * clawt_message_answer_label:
 * @answer_from: (nullable): the answering agent, as `answer_from` carries
 *
 * The mark on a handed-back answer, from one place so the three clients
 * word it alike.
 *
 * Returns: (transfer full): "Answer from <agent>"
 *
 * Since: 0.34.2
 */
gchar *clawt_message_answer_label(const gchar *answer_from);

/**
 * clawt_message_waiting_note:
 * @waiting_on: (nullable): the agent asked, as `waiting_on` carries
 *
 * The line under a message written by a turn that asked a teammate.
 *
 * Returns: (transfer full): the line
 *
 * Since: 0.34.2
 */
gchar *clawt_message_waiting_note(const gchar *waiting_on);

/**
 * clawt_message_waiting_tooltip:
 *
 * Returns: what clawt_message_waiting_note() means, for a tooltip
 *
 * Since: 0.34.2
 */
const gchar *clawt_message_waiting_tooltip(void);

/**
 * clawt_message_ack_label:
 *
 * What every client draws beside an acknowledged answer, from one
 * place so three clients cannot word it three ways.
 *
 * Returns: (transfer none): the label
 */
const gchar *clawt_message_ack_label(void);

/**
 * clawt_message_ack_tooltip:
 *
 * The longer explanation behind clawt_message_ack_label().
 *
 * Returns: (transfer none): the explanation
 */
const gchar *clawt_message_ack_tooltip(void);

/**
 * ClawtConsultRole:
 * @CLAWT_CONSULT_NONE: an ordinary message
 * @CLAWT_CONSULT_ASKED: a consultation: a question (clawtilla_ask_agent
 *   with `consult: true`) or a task (clawtilla_delegate with `mode:
 *   consult`) whose turn is offered no tool that acts
 * @CLAWT_CONSULT_ANSWERED: the answer a consultation's turn wrote
 *
 * Which part of a consultation a message is, if any.  Only
 * %CLAWT_CONSULT_ASKED changes anything: the router carries it onto the
 * mailbox item, and the turn that item starts is a consult turn.  The
 * answer is marked for the clients alone, so a consultation reads as
 * one in the room from both ends -- and so that answering one can never
 * make the asker's own next turn a consultation.
 */
typedef enum {
	CLAWT_CONSULT_NONE = 0,
	CLAWT_CONSULT_ASKED,
	CLAWT_CONSULT_ANSWERED
} ClawtConsultRole;

/**
 * clawt_message_get_consult:
 * @self: a #ClawtMessage
 *
 * Returns: which part of a consultation this message is
 */
ClawtConsultRole clawt_message_get_consult(ClawtMessage *self);

/**
 * clawt_message_set_consult:
 * @self: a #ClawtMessage
 * @role: which part of a consultation it is
 *
 * Marks a consultation's question or its answer.  Setting
 * %CLAWT_CONSULT_ANSWERED is display only; see #ClawtConsultRole.
 */
void clawt_message_set_consult(ClawtMessage *self, ClawtConsultRole role);

/**
 * clawt_message_consult_label:
 * @role: which part of a consultation a message is
 *
 * What every client draws beside a consultation's question and its
 * answer, from one place so three clients cannot word it three ways.
 *
 * Returns: (transfer none) (nullable): the label, or %NULL for
 *   %CLAWT_CONSULT_NONE and any value that is not a role
 */
const gchar *clawt_message_consult_label(gint role);

/**
 * clawt_message_consult_tooltip:
 *
 * The longer explanation behind clawt_message_consult_label().
 *
 * Returns: (transfer none): the explanation
 */
const gchar *clawt_message_consult_tooltip(void);

/**
 * clawt_message_set_priority:
 * @self: a #ClawtMessage
 * @priority: the band to queue at
 *
 * Sets the delivery band, which the router copies onto every mailbox
 * item the message produces.
 *
 * Separate from the depth beside it on purpose.  The two are adjacent
 * small integers with nothing in the type system between them, and the
 * `0` a caller passes for depth has already once been read as a
 * priority -- which, since %CLAWT_PRIORITY_LOW is 0, would silently
 * post at the band `drop-oldest` sheds first.
 */
void clawt_message_set_priority(ClawtMessage *self, ClawtPriority priority);

/**
 * clawt_message_priority_from_nick:
 * @nick: (nullable): the band a sender named, or %NULL if they named none
 * @out_priority: (out): return location for the band
 * @out_refusal: (out) (optional) (nullable): return location for what to
 *   tell the sender when @nick is not a band
 *
 * Turns the band a sender wrote into a #ClawtPriority, or refuses.
 *
 * Every surface that lets somebody name a band goes through this -- the
 * `priority` argument of `clawtilla_message_agent` and the `priority`
 * parameter of a pod's `message_agent` -- so the vocabulary is one
 * answer rather than one per caller, and the two cannot come to differ
 * on what "urgent" means or on what happens to "P1".
 *
 * Absent is %CLAWT_PRIORITY_NORMAL: a sender who did not mention a band
 * did not ask for anything.
 *
 * An unrecognised nickname is a **refusal**, never a fallback, and that
 * is the whole decision here.  %CLAWT_PRIORITY_LOW is 0, so falling
 * through to a zeroed value turns a mistyped `urgent` into the band
 * `drop-oldest` sheds *first* -- the exact opposite of what was asked
 * for, invisible from both ends, and the same silence that once let an
 * agent asking for `block-sender` get `reject`.  A refusal naming the
 * bands costs the sender one turn and is the only answer it can act on.
 *
 * The bands come from %CLAWT_TYPE_PRIORITY rather than from a list of
 * strings here, so a band added to the enum needs no edit in this file
 * and the refusal cannot name a set that has stopped being true.
 *
 * Returns: %TRUE if @nick names a band, or names nothing
 */
gboolean clawt_message_priority_from_nick(const gchar    *nick,
                                          ClawtPriority  *out_priority,
                                          gchar         **out_refusal);

/**
 * clawt_message_body_fingerprint:
 * @self: a #ClawtMessage
 *
 * A hash of sender, room, task and body, used to notice a message
 * repeating.  The same words about another task are another message.
 *
 * This is what catches the loop the hop limit does not: two agents
 * alternating the same two replies, each one a fresh chain with a depth of
 * one.
 *
 * Returns: (transfer full): the fingerprint
 */
gchar *clawt_message_body_fingerprint(ClawtMessage *self);

G_DEFINE_AUTOPTR_CLEANUP_FUNC(ClawtMessage, clawt_message_free)

/**
 * clawt_unread_should_count:
 * @room_id: (nullable): the room the message arrived in
 * @viewing_room: (nullable): the room on screen, or %NULL
 * @from: (nullable): who sent it
 * @event_ts: when it happened, in microseconds
 * @connected_at: when this client connected, in microseconds
 * @rows: (nullable) (element-type utf8 gpointer): the rooms this client
 *   draws a row for -- every agent's conversation with the operator, and
 *   every declared room in the sidebar
 *
 * Whether an arriving message counts as unread.
 *
 * Four conditions, and every one of them was a bug waiting to happen:
 *
 * - **Not your own.**  A message from `user` is one the operator sent.
 * - **Not the room on screen.**  A conversation being read never accrues
 *   a count whatever the scroll position -- that case belongs to the
 *   transcript's "New messages" rule, which deliberately carries no
 *   number.  The two must never fire for the same message.
 * - **Not a replay.**  A client subscribes from cursor 0 and the daemon
 *   replays its recent events, so the first thing a fresh window
 *   receives is everything that just happened -- possibly read in the
 *   previous session.  Counting those opens a window already showing a
 *   number for a conversation nobody has touched, and makes the count
 *   depend on whether the replay beat the first fleet listing.
 * - **A room somebody can open.**  @rows is the set the sidebar draws,
 *   so peer traffic in `dm:chief:researcher` and every `routine:` and
 *   `trigger:` room is not counted: there is no row to click to clear
 *   it, and a number that cannot be cleared is one people stop reading.
 *   This condition used to live in each client as a lookup that
 *   resolved the room to an agent -- which is why extending the counts
 *   to group rooms silently dropped it, since a group resolves to no
 *   agent.  An empty or %NULL @rows counts nothing, deliberately: a
 *   client that has not listed the fleet yet knows of no conversation,
 *   and "unknown" must not read as "everything".
 *
 * Here rather than in either client because both apply it, and two
 * implementations of one rule differ exactly once -- on the case nobody
 * looked at.  Pure, so the four conditions can be exercised without a
 * window, a browser or a daemon.
 *
 * Returns: %TRUE if the message should increment an unread count
 */
gboolean clawt_unread_should_count(const gchar *room_id,
                                   const gchar *viewing_room,
                                   const gchar *from,
                                   gint64       event_ts,
                                   gint64       connected_at,
                                   GHashTable  *rows);

/**
 * clawt_unread_should_count_message:
 * @room_id: (nullable): the room the message arrived in
 * @viewing_room: (nullable): the room on screen, or %NULL
 * @from: (nullable): who sent it
 * @change: (nullable): the message's `change` member: set on a change
 *   note, %NULL on anything else
 * @event_ts: when it happened, in microseconds
 * @connected_at: when this client connected, in microseconds
 * @rows: (nullable) (element-type utf8 gpointer): the rooms this client
 *   draws a row for
 *
 * clawt_unread_should_count(), and one more condition: a change note
 * (an agent's configuration changed by somebody else) never counts.  It
 * is a record of what happened to the agent, not something the agent
 * said, and a badge that lights because a teammate turned a routine off
 * reads as the agent asking for attention.  The daemon's seeded count
 * (clawt_room_count_unread()) leaves them out the same way.
 *
 * Returns: %TRUE if the message should increment an unread count
 *
 * Since: 0.74.0
 */
gboolean clawt_unread_should_count_message(const gchar *room_id,
                                           const gchar *viewing_room,
                                           const gchar *from,
                                           const gchar *change,
                                           gint64       event_ts,
                                           gint64       connected_at,
                                           GHashTable  *rows);

/**
 * clawt_unread_rule_index:
 * @messages: (nullable): a `room.history` reply's `messages`, oldest
 *   first -- objects with at least `id` and `sender`
 * @read_upto: (nullable): the reply's `read_upto`: the id of the last
 *   message the operator read, "" for a room never read, or %NULL when
 *   the daemon did not say
 *
 * Where the "New messages" rule goes when a conversation is opened.
 *
 * Before the first message after the read mark that somebody else
 * sent.  The operator's own messages and change notes (a `change`
 * member) never start the unread run, the
 * same exclusion clawt_room_count_unread() makes, so the rule and the
 * sidebar's count agree on what is new.
 *
 * - @read_upto %NULL is a daemon too old to hold read marks: no rule,
 *   because a rule above the whole transcript says nothing true.
 * - @read_upto "" is a room never read: the rule goes above the first
 *   message from somebody else.
 * - A @read_upto that is not in @messages is older than the window
 *   loaded, or rewritten away.  Ids are time-sortable, so the rule goes
 *   before the first later message by id.
 *
 * Shared by the GTK, lrg and web clients so the rule is in the same
 * place in all three.
 *
 * Returns: the index of the message the rule goes above, or -1 for none
 *
 * Since: 0.52.0
 */
gint clawt_unread_rule_index(JsonArray   *messages,
                             const gchar *read_upto);

/**
 * clawt_unread_seed:
 * @unread: (element-type utf8 guint): room id -> GUINT_TO_POINTER(count),
 *   the table a client draws its pills from
 * @rooms: (nullable): a `room.list` reply's `rooms`
 * @rows: (nullable) (element-type utf8 gpointer): the rooms the client
 *   draws a row for, as clawt_unread_should_count() takes them
 * @viewing_room: (nullable): the room on screen
 *
 * Takes the daemon's counts into a client's table.
 *
 * The daemon holds the read marks, so its `unread` is the count every
 * client should show -- including one that has just connected, or one
 * that missed the events while it was away.  Each listed room the client
 * draws a row for is set to the daemon's number; the room on screen is
 * 0 whatever the daemon says, because a conversation being read never
 * shows a count (the client marks it read as it goes, and its `room.read`
 * may still be on its way).
 *
 * A listing with no `unread` member at all is a daemon too old to hold
 * marks: nothing is changed, and the client keeps counting from events
 * as it always did.
 *
 * Returns: %TRUE if the daemon supplied counts
 *
 * Since: 0.52.0
 */
gboolean clawt_unread_seed(GHashTable  *unread,
                           JsonArray   *rooms,
                           GHashTable  *rows,
                           const gchar *viewing_room);

/**
 * clawt_agent_menu_read_label:
 * @unread: how many messages are waiting in that conversation
 *
 * The words on the agent list's "Mark as read" item.
 *
 * The count is in the label when there is one, so the menu says what
 * the action will clear; with nothing waiting it is the plain words, on
 * an item the client greys out.  One helper so the GTK, lrg and web
 * menus say the same thing.
 *
 * Returns: (transfer full): the label
 *
 * Since: 0.52.0
 */
gchar *clawt_agent_menu_read_label(guint unread);

/**
 * clawt_agent_menu_mute_label:
 * @muted: whether the agent is muted now
 *
 * The words on the agent list's mute item: "Mute notifications" for an
 * agent that is not muted, "Unmute" for one that is.
 *
 * One item that flips rather than two of which one is always greyed: a
 * mute is a state, and the menu reads it back as the thing it offers to
 * undo.  Here rather than in each client so the GTK, lrg and web menus
 * say the same words -- the same reason clawt_agent_menu_read_label()
 * is.
 *
 * Returns: (transfer full): the label
 *
 * Since: 0.52.0
 */
gchar *clawt_agent_menu_mute_label(gboolean muted);

/**
 * clawt_unread_room_agent:
 * @room_id: (nullable): a room id
 *
 * The agent whose conversation with the operator @room_id is, or %NULL
 * for any other room -- a group room, a peer room between two agents,
 * or no room at all.
 *
 * A direct room is `dm:<a>:<b>` with the pair sorted
 * (clawt_room_manager_direct_id()), so the agent is whichever half is
 * not `user`.
 *
 * Returns: (transfer full) (nullable): the agent id
 *
 * Since: 0.52.0
 */
gchar *clawt_unread_room_agent(const gchar *room_id);

/**
 * clawt_unread_total:
 * @unread: (element-type utf8 guint): room id -> GUINT_TO_POINTER(count),
 *   a client's pill table
 * @muted: (nullable) (element-type utf8 gpointer): the muted agents, as
 *   a set keyed on agent id
 *
 * Every pill added up, less the conversations of muted agents.
 *
 * A muted agent's row keeps its pill -- drawn dimmed -- so the operator
 * can still see there is something there; what a mute takes away is the
 * interruption, and a number on a tab or a bell is an interruption.  So
 * every total a client draws goes through here, and the per-row pill
 * does not.
 *
 * Returns: the total
 *
 * Since: 0.52.0
 */
guint clawt_unread_total(GHashTable *unread, GHashTable *muted);

/**
 * CLAWT_TRANSCRIPT_FOLLOW_TOLERANCE:
 *
 * How near the bottom still counts as being at it, in pixels.
 *
 * Not zero, because a scrolled window rarely lands on an exact value and
 * a reader who is one pixel off the end has not chosen to be.  Not large,
 * because every pixel of it is a pixel of message a new arrival can push
 * off the bottom without the client noticing it stopped following.
 */
#define CLAWT_TRANSCRIPT_FOLLOW_TOLERANCE 32.0

/**
 * clawt_transcript_is_at_bottom:
 * @value: the adjustment's value
 * @upper: its upper bound
 * @page_size: the visible height
 *
 * Whether the reader is at the live edge of a transcript.
 *
 * The whole follow behaviour turns on this one predicate: a client
 * refuses to move the view when it is false, which is right, and both
 * unread affordances are driven by the edge where it changes.  It is a
 * pure function so the tolerance can be exercised on both sides and at
 * the boundary without a window -- which is the one thing a test of the
 * follow machinery could not otherwise reach.
 *
 * A transcript shorter than its viewport is at the bottom by definition:
 * @upper less @page_size is zero or negative there, and a reader cannot
 * be anywhere else.
 *
 * Returns: %TRUE if the view is at, or within the tolerance of, the end
 */
gboolean clawt_transcript_is_at_bottom(gdouble value,
                                       gdouble upper,
                                       gdouble page_size);

G_END_DECLS
