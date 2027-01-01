/*
 * clawt-agent.h - One agent in the fleet
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * Ties together the four things an agent is made of: its configuration, the
 * runtime hosting its libreclaw instance, its mailbox, and its link to the
 * daemon once it connects.
 */

#pragma once

#if !defined(CLAWT_INSIDE) && !defined(CLAWT_COMPILATION)
#error "Only <clawtilla.h> can be included directly."
#endif

#include <glib-object.h>
#include <json-glib/json-glib.h>

#include "clawt-enums.h"
#include "clawt-types.h"
#include "agent/clawt-agent-runtime.h"
#include "config/clawt-config.h"
#include "link/clawt-link.h"
#include "mailbox/clawt-mailbox.h"
#include "memory/clawt-memory-store.h"

G_BEGIN_DECLS

#define CLAWT_TYPE_AGENT (clawt_agent_get_type())

G_DECLARE_FINAL_TYPE(ClawtAgent, clawt_agent, CLAWT, AGENT, GObject)

/**
 * clawt_agent_new:
 * @config: (transfer none): the agent's configuration
 * @mailbox: (transfer none) (nullable): its queue
 *
 * Creates an agent in the stopped state, or shadow if its configuration
 * could not be understood.
 *
 * Returns: (transfer full): a new #ClawtAgent
 */
ClawtAgent *clawt_agent_new(ClawtAgentConfig *config,
                            ClawtMailbox     *mailbox);

const gchar      *clawt_agent_get_id(ClawtAgent *self);
const gchar      *clawt_agent_get_name(ClawtAgent *self);
const gchar      *clawt_agent_get_description(ClawtAgent *self);
ClawtAgentState   clawt_agent_get_state(ClawtAgent *self);
ClawtAgentCaps    clawt_agent_get_caps(ClawtAgent *self);

/**
 * clawt_agent_get_config:
 * @self: a #ClawtAgent
 *
 * Returns: (transfer none): the agent's configuration
 */
ClawtAgentConfig *clawt_agent_get_config(ClawtAgent *self);

/**
 * clawt_agent_set_config:
 * @self: a #ClawtAgent
 * @config: (transfer none): the agent's configuration
 *
 * Replaces the agent's configuration and recomputes its capabilities.
 *
 * Used when the fleet configuration is reloaded: the agent keeps running,
 * with its runtime, computer and link intact, but its settings come from
 * the newly parsed file.  The old configuration belongs to a #ClawtConfig
 * that is about to be freed, so holding on to it is not an option.
 *
 * Changes that only take effect at start -- the model, the computer type
 * -- apply on the agent's next restart, which is deliberate: a reload
 * that restarted every agent mid-turn would make editing one description
 * cost the whole fleet's work.
 */
void clawt_agent_set_config(ClawtAgent *self, ClawtAgentConfig *config);

void clawt_agent_revalidate(ClawtAgent *self);

/**
 * clawt_agent_get_mailbox:
 * @self: a #ClawtAgent
 *
 * Returns: (transfer none) (nullable): the agent's queue, or %NULL if it
 *   could not be opened
 */
ClawtMailbox     *clawt_agent_get_mailbox(ClawtAgent *self);

/**
 * clawt_agent_set_memory:
 * @self: a #ClawtAgent
 * @memory: (nullable): the agent's memory store
 *
 * Gives the agent somewhere to remember things.
 */
void              clawt_agent_set_memory(ClawtAgent       *self,
                                         ClawtMemoryStore *memory);

/**
 * clawt_agent_get_memory:
 * @self: a #ClawtAgent
 *
 * The agent's own memory store, and only its own.
 *
 * Returns: (transfer none) (nullable): the store, or %NULL when memory
 *   is turned off for this agent
 */
ClawtMemoryStore *clawt_agent_get_memory(ClawtAgent *self);

/**
 * clawt_agent_set_activity:
 * @self: a #ClawtAgent
 * @busy: whether a turn is in progress
 * @peer: (nullable): who the turn is for, or %NULL for the operator
 *
 * Records what the agent is doing at this moment.
 *
 * libreclaw raises its typing indicator for the whole turn, which is
 * what @busy follows. @peer is who the message being answered came
 * from, which is the part a person cannot otherwise see: an agent can
 * be busy for minutes on something another agent asked it, and from
 * outside that is indistinguishable from being busy for you.
 */
void              clawt_agent_set_activity(ClawtAgent  *self,
                                           gboolean     busy,
                                           const gchar *peer);

/**
 * clawt_agent_get_busy:
 * @self: a #ClawtAgent
 *
 * Returns: %TRUE while a turn is in progress
 */
gboolean          clawt_agent_get_busy(ClawtAgent *self);

/**
 * clawt_agent_set_failover:
 * @self: a #ClawtAgent
 * @failover: (nullable) (transfer none): what libreclaw reported in its
 *   last `agent.failover` frame, or %NULL when nothing is known
 *
 * Records which backend the agent is running on.  The object is kept as
 * reported (`state`, `primary`, `active`, `reason`, `reset_at`,
 * `retry_at`, `context_lost`) with `since` added, in microseconds, the
 * first time it says `fallback`.  A report that the agent is back on its
 * primary clears it: there is nothing left to show.
 *
 * State about a process, so it is cleared with the process's link -- the
 * agent repeats it after every reconnect while it is still on a
 * fallback, and a restarted agent starts on its primary.
 */
void              clawt_agent_set_failover(ClawtAgent *self,
                                           JsonObject *failover);

/**
 * CLAWT_AGENT_HELD_PROBE_SECONDS:
 *
 * How long a held agent whose refusal named no reset is left unfed
 * before one delivery is let through to see whether it still is.
 */
#define CLAWT_AGENT_HELD_PROBE_SECONDS (15 * 60)

/**
 * CLAWT_AGENT_HELD_ELAPSED_PROBE_SECONDS:
 *
 * How long a held agent is left unfed when the reset its refusal named
 * has already passed: a few seconds, then one delivery goes through.  A
 * held frame repeated on reconnect after the account recovered carries
 * a reset in the past, and that is the account saying it is back, not
 * that it is gone for %CLAWT_AGENT_HELD_PROBE_SECONDS.
 */
#define CLAWT_AGENT_HELD_ELAPSED_PROBE_SECONDS (5)

/**
 * CLAWT_AGENT_HELD_MAX_SECONDS:
 *
 * The longest a hold is believed: thirty days.  A `retry_at` further out
 * than that is read as thirty days from now.  No usage window an
 * account has resets further out, so a larger figure is a frame that is
 * wrong (milliseconds sent as seconds, say), and believing it would
 * leave the agent unfed for years.  At the end of the thirty days one
 * delivery goes through as a probe, which renews the hold if it is still
 * real.
 */
#define CLAWT_AGENT_HELD_MAX_SECONDS (30 * 24 * 60 * 60)

/**
 * clawt_agent_is_turn_held:
 * @self: a #ClawtAgent
 * @now: Unix seconds
 *
 * Whether the agent said it is held (agent.failover, state "held") and
 * the hold has not run out: until the reset the refusal named, but no
 * more than %CLAWT_AGENT_HELD_MAX_SECONDS from when it was said; for
 * %CLAWT_AGENT_HELD_ELAPSED_PROBE_SECONDS when that reset has already
 * passed; or for %CLAWT_AGENT_HELD_PROBE_SECONDS when it named none.  The
 * router does not feed a held agent.
 *
 * Returns: %TRUE while held
 */
gboolean          clawt_agent_is_turn_held(ClawtAgent *self, gint64 now);

/**
 * clawt_agent_is_withheld:
 * @self: a #ClawtAgent
 * @now: Unix seconds
 *
 * Whether the agent can take no work now: its runtime is held by an
 * operator (clawt_agent_runtime_is_held()), paused for its account's
 * session allowance (clawt_agent_runtime_is_paused()), or it said it
 * is held (clawt_agent_is_turn_held()).
 *
 * Returns: %TRUE while nothing would be delivered to it
 */
gboolean          clawt_agent_is_withheld(ClawtAgent *self, gint64 now);

/**
 * clawt_agent_get_held_until:
 * @self: a #ClawtAgent
 *
 * Returns: when the hold runs out, in Unix seconds, or 0 when not held
 */
gint64            clawt_agent_get_held_until(ClawtAgent *self);

/**
 * clawt_agent_note_channel_turn:
 * @self: a #ClawtAgent
 * @turn_id: the agent's own name for the turn
 * @room_id: (nullable): the room it runs in, or %NULL when it is over
 *
 * Records that a turn a person started on another channel of the agent's,
 * such as Matrix, began or ended (libreclaw's `chat.turn`).  Kept apart
 * from the turns clawt_agent_note_typing() counts: the daemon delivered
 * nothing for one of these, so it has no depth, no task and nobody
 * waiting in the fleet, and what it does not have is what a call made
 * from it must be judged by (VENTURE #1017).
 *
 * Since: 0.110.4
 */
void              clawt_agent_note_channel_turn(ClawtAgent  *self,
                                                const gchar *turn_id,
                                                const gchar *room_id);

/**
 * clawt_agent_has_channel_turn:
 * @self: a #ClawtAgent
 * @room_id: (nullable): a room, or %NULL for any
 *
 * Returns: whether a turn clawt_agent_note_channel_turn() was told of is
 *   running, in @room_id when that is given
 *
 * Since: 0.110.4
 */
gboolean          clawt_agent_has_channel_turn(ClawtAgent  *self,
                                               const gchar *room_id);

/**
 * clawt_agent_note_channel_busy:
 * @self: a #ClawtAgent
 * @turn_id: the agent's own name for the turn, or for the message
 *
 * Records something on another channel of the agent's that its session
 * must be kept for and that is no person's turn: a message whose turn
 * has not begun, or a turn another agent of the fleet started there.
 * clawt_agent_has_channel_turn() does not answer for it, so it changes
 * nothing about hops; clawt_agent_is_channel_busy() does.
 * clawt_agent_note_channel_turn() with the same @turn_id takes its
 * place, or ends it with no room.
 *
 * Since: 0.111.0
 */
void              clawt_agent_note_channel_busy(ClawtAgent  *self,
                                                const gchar *turn_id);

/**
 * clawt_agent_is_channel_busy:
 * @self: a #ClawtAgent
 *
 * Returns: whether anything runs or waits on another channel of the
 *   agent's, whoever started it: stopping the agent, or dropping its
 *   session, would lose it
 *
 * Since: 0.111.0
 */
gboolean          clawt_agent_is_channel_busy(ClawtAgent *self);

/**
 * clawt_agent_describe_channel_busy:
 * @self: a #ClawtAgent
 *
 * Names what clawt_agent_is_channel_busy() answers for, for a log line:
 * one turn, a person's with its room if there is one, and how many more
 * there are.
 *
 * Returns: (transfer full) (nullable): the text, or %NULL when nothing
 *   runs or waits there
 *
 * Since: 0.111.0
 */
gchar            *clawt_agent_describe_channel_busy(ClawtAgent *self);

/**
 * clawt_agent_forget_channel_turns:
 * @self: a #ClawtAgent
 *
 * Forgets everything clawt_agent_note_channel_turn() and
 * clawt_agent_note_channel_busy() were told of, when the link that told
 * of it is gone.  An agent that only lost its link tells of what is
 * still there again.
 *
 * Since: 0.110.4
 */
void              clawt_agent_forget_channel_turns(ClawtAgent *self);

/**
 * clawt_agent_get_failover:
 * @self: a #ClawtAgent
 *
 * Returns: (transfer none) (nullable): the agent's failover state while
 *   it is on a fallback, %NULL while it is on its own backend
 */
JsonObject       *clawt_agent_get_failover(ClawtAgent *self);

/**
 * clawt_agent_get_activity_peer:
 * @self: a #ClawtAgent
 *
 * Returns: (transfer none) (nullable): who the current or last turn was
 *   for, or %NULL when it was the operator
 */
const gchar      *clawt_agent_get_activity_peer(ClawtAgent *self);

/**
 * clawt_agent_activity_label:
 * @busy: whether a turn is in progress
 * @peer: (nullable): who that turn is for, or %NULL for the operator
 *
 * What an agent is doing right now, in the one spelling every surface
 * uses.
 *
 * `running` is a fact about a process; it is the same word for an agent
 * thinking for four minutes and an agent idle for four hours.  This is
 * the other half, and it was reported by the daemon and rendered three
 * different ways: the GTK sidebar built its own sentence, the web client
 * drew a bare "busy" badge and dropped @peer entirely, and the CLI --
 * the one used over ssh, from scripts and by an agent introspecting the
 * fleet -- read neither field at all.
 *
 * "user" is treated as no peer.  It arrives on the wire as a real value
 * and means the operator, so a caller that passed it through would
 * render "working for user" at the person reading it.
 *
 * Returns: (transfer full) (nullable): a short phrase, or %NULL when the
 *   agent is not working -- so an idle agent costs a caller no row, no
 *   badge and no column text rather than being labelled with a word for
 *   nothing happening
 */
gchar            *clawt_agent_activity_label(gboolean     busy,
                                             const gchar *peer);

/**
 * clawt_agent_is_chief_of_staff:
 * @self: a #ClawtAgent
 *
 * Returns: %TRUE if work addressed to the fleet comes here
 */
gboolean clawt_agent_is_chief_of_staff(ClawtAgent *self);

/**
 * clawt_agent_get_status_detail:
 * @self: a #ClawtAgent
 *
 * A sentence explaining the current state: why it is a shadow, why it
 * stopped, or what it is waiting for.
 *
 * Returns: (transfer none) (nullable): the explanation
 */
const gchar *clawt_agent_get_status_detail(ClawtAgent *self);

/**
 * clawt_agent_set_runtime:
 * @self: a #ClawtAgent
 * @runtime: (transfer none) (nullable): how to host it
 *
 * Attaches the runtime.  Capabilities are recomputed, since what an agent
 * can do depends partly on how it is hosted.
 */
void clawt_agent_set_runtime(ClawtAgent        *self,
                             ClawtAgentRuntime *runtime);

/**
 * clawt_agent_get_runtime:
 * @self: a #ClawtAgent
 *
 * Returns: (transfer none) (nullable): the runtime
 */
ClawtAgentRuntime *clawt_agent_get_runtime(ClawtAgent *self);

/**
 * clawt_agent_set_computer:
 * @self: a #ClawtAgent
 * @computer: (transfer none) (nullable): what it can run commands on
 *
 * Attaches the computer and recomputes capabilities.
 */
void clawt_agent_set_computer(ClawtAgent    *self,
                              ClawtComputer *computer);

/**
 * clawt_agent_get_computer:
 * @self: a #ClawtAgent
 *
 * Returns: (transfer none) (nullable): the computer
 */
ClawtComputer *clawt_agent_get_computer(ClawtAgent *self);

/**
 * clawt_agent_computer_is_stale:
 * @self: a #ClawtAgent
 *
 * Whether the computer the agent is holding was built from a
 * configuration that has since been replaced or edited.
 *
 * A computer is derived entirely from the agent's configuration and is
 * built at its first start.  Nothing rebuilt it afterwards, so a mount
 * corrected in clawtilla.yaml and reloaded was still refused at every
 * later start by the object built before the correction -- with `agent
 * mount list` reporting the corrected list, since that reads the
 * config.  Only restarting the daemon cleared it.
 *
 * Set whenever the configuration is replaced or revalidated, whatever
 * the agent's state, and cleared by clawt_agent_set_computer().  A
 * running agent keeps the machine it has; the flag is what makes its
 * next start build a new one.
 *
 * Returns: %TRUE when the next start must rebuild the computer
 */
gboolean clawt_agent_computer_is_stale(ClawtAgent *self);

/**
 * clawt_agent_set_desktop:
 * @self: a #ClawtAgent
 * @desktop: (nullable) (transfer none): the desktop it may drive
 *
 * Kept beside the computer rather than inside it, because a desktop is an
 * add-on: an agent can have one alongside whichever computer it was given,
 * and an agent with no computer at all can still be pointed at the host's
 * screen.
 */
void clawt_agent_set_desktop(ClawtAgent   *self,
                             ClawtDesktop *desktop);

/**
 * clawt_agent_get_desktop:
 * @self: a #ClawtAgent
 *
 * Returns: (transfer none) (nullable): the desktop, or %NULL
 */
ClawtDesktop *clawt_agent_get_desktop(ClawtAgent *self);

/**
 * clawt_agent_describe_computer:
 * @self: a #ClawtAgent
 *
 * What this agent has to work with, for its own prompt: the computer and
 * the desktop together.
 *
 * The two are described in one place because they are separate objects
 * and the agent does not experience them separately.  A desktop is an
 * add-on the computer has never heard of, so asking the computer alone
 * produced a description that never mentioned the screen the agent had
 * just been handed the tools to drive.
 *
 * Returns: (transfer full): the description
 */
gchar *clawt_agent_describe_computer(ClawtAgent *self);

/**
 * clawt_agent_describe_computer_probed:
 * @self: a #ClawtAgent
 * @desktop_backend: what clawt_desktop_probe_backend() answered for the
 *   agent's desktop; ignored when it has none
 *
 * clawt_agent_describe_computer() with the desktop's backend already
 * probed, so describing does no I/O: an agent start probes on a worker
 * and describes on the main context.
 *
 * Returns: (transfer full): the description
 */
gchar *clawt_agent_describe_computer_probed(
    ClawtAgent          *self,
    ClawtDesktopBackend  desktop_backend);

/**
 * clawt_agent_computer_text_for_operator:
 * @computer_type: (nullable): the agent's `computer` as agent.list and
 *   agent.show report it -- "none" when it has none
 * @detail: (nullable): agent.show's `computer_detail`, which is
 *   clawt_agent_describe_computer(): written *to the agent*
 * @out_caption: (out) (optional) (transfer none) (nullable): what the
 *   returned text is, for the heading over it; %NULL when the text is
 *   addressed to the operator and needs no introduction
 *
 * What an agent's page says about its computer, to the person reading
 * it, in every client.
 *
 * The description an agent is given is in the second person -- "You have
 * no computer. You cannot run commands..." -- and the clients printed it
 * as it was, so the agent's page addressed the operator as the agent.
 * For an agent with no computer that is the whole of what there is to
 * say, so it is said to the operator instead.  For an agent with one the
 * agent's own words are still worth showing as written (they decide
 * whether it goes looking for a tool it does not have), and
 * @out_caption says whose words they are.
 *
 * Returns: (transfer none) (nullable): the text to show, or %NULL when
 *   there is nothing to show
 */
const gchar *clawt_agent_computer_text_for_operator(const gchar  *computer_type,
                                                    const gchar  *detail,
                                                    const gchar **out_caption);

/**
 * clawt_agent_set_link:
 * @self: a #ClawtAgent
 * @link_: (transfer none) (nullable): the connection, or %NULL when it goes
 *
 * Attaches or clears the link.  An agent whose runtime is up but which has
 * not connected is degraded, not running -- it cannot be reached.
 */
void clawt_agent_set_link(ClawtAgent *self,
                          ClawtLink  *link_);

/**
 * clawt_agent_get_link:
 * @self: a #ClawtAgent
 *
 * Returns: (transfer none) (nullable): the link
 */
ClawtLink *clawt_agent_get_link(ClawtAgent *self);

/**
 * clawt_agent_get_hop_depth:
 * @self: a #ClawtAgent
 *
 * How far the message this agent is currently handling had already
 * travelled.
 *
 * Anything the agent sends in response is one hop further on.  Without
 * this the depth had to be guessed, and the guess was always 1 -- which
 * made max_hops unreachable no matter how long the chain got, since every
 * message looked like the first.
 *
 * Returns: the depth of the message last delivered to this agent
 */
gint clawt_agent_get_hop_depth(ClawtAgent *self);

/**
 * clawt_agent_set_hop_depth:
 * @self: a #ClawtAgent
 * @depth: the depth of the message being delivered
 *
 * Recorded by the router as it hands a message over.
 */
void clawt_agent_set_hop_depth(ClawtAgent *self, gint depth);

/**
 * clawt_agent_get_turn_serial:
 * @self: a #ClawtAgent
 *
 * How many turns this agent has begun since the daemon started.  It
 * names a turn for `orchestration.pair_message_budget`, which counts
 * every request one agent sends another from the same turn as one
 * round.  An agent running turns in two rooms at once moves it twice,
 * which can only count a round the more.
 *
 * Returns: the count, or 0 before the first turn
 *
 * Since: 0.34
 */
guint64 clawt_agent_get_turn_serial(ClawtAgent *self);

/**
 * clawt_agent_deliver_turn:
 * @self: a #ClawtAgent
 * @room_id: (nullable): the room the message was delivered into
 * @depth: how far the message being delivered had already travelled
 * @replies: %TRUE if the turn's closing text should be delivered
 * @from: (nullable): who the message came from
 * @task_id: (nullable): the task the message belongs to, if any
 *
 * Records one delivery, and the turn it will set up.
 *
 * The router calls this once per message it hands over.  One call is one
 * entry, and clawt_agent_begin_turn() takes one entry per turn, because
 * libreclaw runs one turn per message: a drain that hands over five
 * messages produces five turns and each has to know what it is
 * answering.
 *
 * Tagged with the room, because an agent runs a turn per *session* and a
 * session is a room -- so it can have several running at once.  The turn
 * that starts in a room takes the oldest delivery waiting for that room;
 * without the tag, a burst across two rooms was drained in arrival order
 * and each turn was described by the other room's message.  A delivery
 * with no room named may be taken by any room's next turn.
 *
 * Distinct from the four setters below, which amend the delivery
 * already at the tail rather than starting another.  Those exist for a
 * caller describing a single delivery a field at a time; describing
 * several that way would produce one entry for all of them, since there
 * is no end-of-delivery edge for them to find.
 */
void clawt_agent_deliver_turn(ClawtAgent  *self,
                              const gchar *room_id,
                              gint         depth,
                              gboolean     replies,
                              const gchar *from,
                              const gchar *task_id);

/**
 * clawt_agent_deliver_item:
 * @self: a #ClawtAgent
 * @item: (transfer none): the exact mailbox delivery
 * @replies: whether this turn's closing text may be delivered
 *
 * Queues a turn with a copy of its input. Correlated answers restore the
 * requester's original origin and enclosing task without reopening the
 * exchange. Ordinary peer messages retain their sender as origin.
 */
void clawt_agent_deliver_item(ClawtAgent *self, ClawtMailboxItem *item,
	gboolean replies);

/**
 * clawt_agent_deliver_merged:
 * @self: a #ClawtAgent
 * @delivered: (transfer none): the one item the agent is handed, whose
 *   body holds every part
 * @items: (element-type ClawtMailboxItem) (transfer none): the parts, in
 *   the order they were queued
 * @replies: (array): per part, whether its turn's closing text could
 *   have been delivered (the router's own rule, applied to each)
 * @peers: (array): per part, whether it came from another agent
 *
 * Queues one turn for several deliveries the router merged into one,
 * folding their turn state in the safe direction: the deepest depth,
 * replies %TRUE if any part's is, a task only when every part agrees,
 * and any peer's origin.  The arrays are as long as @items.
 */
void clawt_agent_deliver_merged(ClawtAgent       *self,
                                ClawtMailboxItem *delivered,
                                GPtrArray        *items,
                                const gboolean   *replies,
                                const gboolean   *peers);

/**
 * clawt_agent_mark_outward:
 * @self: a #ClawtAgent
 * @room_id: (nullable): the turn's room, when the call named one
 * @what: a short label for what the turn did outside the fleet
 *
 * Marks the mailbox's record of a running turn as having acted outward,
 * so a restart that cuts it ends it as interrupted rather than rerunning
 * it and doing the thing twice.  The turn in @room_id when one is
 * running there; otherwise every running turn, because a call that
 * cannot say which turn it belongs to must count against all of them.
 *
 * Returns: how many records were marked
 */
guint clawt_agent_mark_outward(ClawtAgent  *self,
                               const gchar *room_id,
                               const gchar *what);

/**
 * clawt_agent_note_turn_tool:
 * @self: a #ClawtAgent
 * @room_id: (nullable): the turn's room, or %NULL for a call that names
 *   none, which counts against every running turn
 *
 * Counts a tool call against the turn in @room_id: a streamed tool
 * step, or a clawtilla tool call.  Read back by
 * clawt_agent_get_turn_tool_calls_in() when the turn's answer arrives,
 * to decide whether the answer could be a bare acknowledgement.
 */
void clawt_agent_note_turn_tool(ClawtAgent *self, const gchar *room_id);

/**
 * clawt_agent_get_turn_tool_calls_in:
 * @self: a #ClawtAgent
 * @room_id: (nullable): the turn's room
 *
 * Returns: how many tool calls the turn in @room_id made, or %G_MAXUINT
 *   when no turn is on record there -- unknown, which must not read as
 *   none
 */
guint clawt_agent_get_turn_tool_calls_in(ClawtAgent  *self,
                                         const gchar *room_id);

/**
 * ClawtSteerSettle:
 * @CLAWT_STEER_SETTLE_UNKNOWN: no delivery was waiting under that id
 * @CLAWT_STEER_SETTLE_QUEUED: refused; the delivery waits for its own turn
 * @CLAWT_STEER_SETTLE_JOINED: delivered or indeterminate; its description
 *   was folded into the turn it joined
 *
 * What clawt_agent_settle_steer() did with a steer's answer.
 *
 * Since: 0.28.0
 */
typedef enum {
	CLAWT_STEER_SETTLE_UNKNOWN = 0,
	CLAWT_STEER_SETTLE_QUEUED,
	CLAWT_STEER_SETTLE_JOINED
} ClawtSteerSettle;

/**
 * clawt_agent_await_steer:
 * @self: a #ClawtAgent
 * @item_id: the mailbox item just delivered with a steer request
 *
 * Marks the waiting delivery for @item_id as asked to steer: no turn
 * takes it until clawt_agent_settle_steer() hears the answer.  Call it
 * after clawt_agent_deliver_item(), for the item just handed over.
 *
 * Returns: %TRUE if such a delivery was waiting
 *
 * Since: 0.28.0
 */
gboolean clawt_agent_await_steer(ClawtAgent  *self,
				 const gchar *item_id);

/**
 * clawt_agent_settle_steer:
 * @self: a #ClawtAgent
 * @room_id: (nullable): the room libreclaw says the message was for
 * @item_id: the mailbox item the answer names
 * @outcome: "delivered", "indeterminate" or "refused"
 * @asked: whether the running turn's engine was asked (libreclaw's
 *   `asked`); decides where a refused delivery now stands
 *
 * Applies libreclaw's chat.steered.  A refused delivery is released to
 * be taken by its own turn.  A delivered or indeterminate one is taken
 * out of the waiting list and folded into the turn running in its room
 * -- deepest depth, replies if either, a peer's origin, the task only
 * if they agree, a consultation if either -- and its mailbox turn
 * record joins that turn's.  Nothing waits for it to start a turn,
 * because it never will.
 *
 * Returns: what was done
 *
 * Since: 0.28.0
 */
ClawtSteerSettle clawt_agent_settle_steer(ClawtAgent  *self,
					  const gchar *room_id,
					  const gchar *item_id,
					  const gchar *outcome,
					  gboolean     asked);

/**
 * clawt_agent_get_turn_record_in:
 * @self: a #ClawtAgent
 * @room_id: the room
 *
 * The mailbox turn record of the turn running in @room_id -- the one a
 * steered delivery's record joins (clawt_mailbox_turn_join()).  Asked by
 * id rather than as "the newest open record in the room", because a
 * delivery waiting to hear whether it was steered has an open record of
 * its own that is newer than the running turn's.
 *
 * Returns: the record id, or 0 when no turn runs there or it has none
 *
 * Since: 0.28.0
 */
gint64 clawt_agent_get_turn_record_in(ClawtAgent  *self,
				      const gchar *room_id);

/**
 * clawt_agent_get_turn_steer_facts:
 * @self: a #ClawtAgent
 * @room_id: the room
 * @origin: (out) (transfer none) (optional) (nullable): who the running
 *   turn is answering
 * @task_id: (out) (transfer none) (optional) (nullable): the task it is on
 * @consult: (out) (optional): whether it is a consultation
 *
 * What the steer policy needs of the turn running in @room_id.
 *
 * Returns: %TRUE only while a turn is running in @room_id
 *
 * Since: 0.28.0
 */
gboolean clawt_agent_get_turn_steer_facts(ClawtAgent   *self,
					  const gchar  *room_id,
					  const gchar **origin,
					  const gchar **task_id,
					  gboolean     *consult);

/**
 * clawt_agent_get_turn_consult_in:
 * @self: a #ClawtAgent
 * @room_id: (nullable): the turn's room, or %NULL for a caller that
 *   cannot name one
 *
 * Whether the turn in @room_id is a consultation, which is offered no
 * tool that acts (clawt_mcp_tools_turn_is_consult()).
 *
 * A room with no turn running answers from the delivery its next turn
 * will take, because a CLI can ask for its tool list before the typing
 * frame that begins the turn arrives.  With no room, or nothing on
 * record for it, any running consultation counts -- the direction that
 * withholds.  A finished turn never does.
 *
 * Returns: %TRUE when that turn is a consultation
 */
gboolean clawt_agent_get_turn_consult_in(ClawtAgent  *self,
                                         const gchar *room_id);

/**
 * clawt_agent_note_turn_work:
 * @self: a #ClawtAgent
 * @room_id: (nullable): the turn's room, or %NULL to charge every
 *   running turn
 * @ok: %TRUE for a tool call that succeeded and was more than a
 *   progress note; %FALSE for a failure or a progress note
 * @error: (nullable): what a failed call said; %NULL for a progress
 *   note, which is evidence that the turn was observed and nothing more
 *
 * Records evidence of work for the task progress guard
 * (clawt_task_manager_note_continuation()): a successful call counts, a
 * failure is remembered by its text, and either says the turn was
 * observed at all.
 */
void clawt_agent_note_turn_work(ClawtAgent  *self,
                                const gchar *room_id,
                                gboolean     ok,
                                const gchar *error);

/**
 * clawt_agent_get_turn_evidence_in:
 * @self: a #ClawtAgent
 * @room_id: (nullable): the turn's room
 * @work_calls: (out) (optional): successful calls the turn made
 * @last_error: (out) (optional) (transfer none) (nullable): the text of
 *   its last failure
 *
 * Returns: %TRUE when there is evidence either way; %FALSE means the
 *   turn was not observed and must not read as one that did nothing
 */
gboolean clawt_agent_get_turn_evidence_in(ClawtAgent   *self,
                                          const gchar  *room_id,
                                          guint        *work_calls,
                                          const gchar **last_error);

/**
 * clawt_agent_describe_turn_in:
 * @self: a #ClawtAgent
 * @room_id: (nullable): the room libreclaw recorded the turn in
 * @origin: (out) (transfer none) (optional) (nullable): who the
 *   delivery that set the turn up came from
 * @task_id: (out) (transfer none) (optional) (nullable): the task it
 *   was about
 * @model: (out) (transfer none) (optional) (nullable): the model the
 *   delivery asked for, if any
 *
 * The turn state of exactly one room, with no fallback.
 *
 * The other `_in` getters fold across the agent's turns when the room
 * has none, which is the safe answer for a guard and the wrong one for
 * a ledger: it would charge a turn nothing described to whichever room
 * ran last.  Here a room with no turn on record is a %FALSE, so the
 * caller can say "untagged" instead.
 *
 * Returns: %TRUE when a turn in @room_id is on record
 */
gboolean clawt_agent_describe_turn_in(ClawtAgent   *self,
				      const gchar  *room_id,
				      const gchar **origin,
				      const gchar **task_id,
				      const gchar **model);

/**
 * clawt_agent_get_turn_input_in:
 * @self: a #ClawtAgent
 * @room_id: (nullable): the replying room, or the latest turn if unnamed
 *
 * Returns: (transfer none) (nullable): the delivery this turn is answering
 */
ClawtMailboxItem *clawt_agent_get_turn_input_in(ClawtAgent *self,
	const gchar *room_id);

/**
 * clawt_agent_set_turn_origin:
 * @self: a #ClawtAgent
 * @from: (nullable): who the message being delivered came from
 *
 * Records who started the turn about to run.
 *
 * Set at delivery beside the hop depth, and spent by the same
 * clawt_agent_begin_turn() -- the two answer the same question one field
 * apart, and setting them together is what keeps them from disagreeing
 * about which turn they describe.  They land in one queued entry per
 * delivery, so a burst describes each of its turns rather than only the
 * first.
 *
 * Distinct from clawt_agent_get_activity_peer(), which is kept after the
 * turn ends so a stopped agent can still say who its last one was for.
 * This one is only true of the turn actually running.
 */
void clawt_agent_set_turn_origin(ClawtAgent *self, const gchar *from);

/**
 * clawt_agent_get_turn_origin:
 * @self: a #ClawtAgent
 *
 * Returns: (transfer none) (nullable): who started this turn, or %NULL
 *   when nothing the daemon can see did
 */
const gchar *clawt_agent_get_turn_origin(ClawtAgent *self);

/**
 * clawt_agent_set_turn_task_id:
 * @self: a #ClawtAgent
 * @task_id: (nullable): the task the message being delivered belongs to
 *
 * Records which delegated task the turn about to run is working on.
 *
 * Set at delivery beside the hop depth and the turn origin, from
 * clawt_mailbox_item_get_task_id(), and spent by the same
 * clawt_agent_begin_turn().
 *
 * This is what makes the task tree a tree.  clawtilla_delegate passes it
 * as the parent of whatever the agent hands on, so a chief's task that
 * reaches a worker that fans out to two specialists is three levels
 * deep and records itself that way.  Before it existed every
 * agent-delegated task was created parentless: clawt_task_manager_create()
 * therefore measured depth 0 for all of them and its limit could not
 * trip however long the chain got, and clawt_task_manager_cancel() --
 * whose tool says it cancels "everything it spawned" -- found no
 * children to cascade to.  Both were correct code reaching nobody.
 */
void clawt_agent_set_turn_task_id(ClawtAgent *self, const gchar *task_id);

/**
 * clawt_agent_set_turn_scope_task:
 * @self: a #ClawtAgent
 * @task_id: (nullable): the task whose cgroup the delivery was sent with
 *
 * Records which task's cgroup the turn about to run will run in: the
 * task the router passed to clawt_link_deliver_task() with a cgroup,
 * or %NULL when it passed none.  Set right after the
 * clawt_agent_deliver_item() or clawt_agent_deliver_merged() it
 * describes, and read by clawt_agent_has_turn_for_task().
 *
 * Since: 0.84.0
 */
void clawt_agent_set_turn_scope_task(ClawtAgent  *self,
                                     const gchar *task_id);

/**
 * clawt_agent_get_turn_task_id:
 * @self: a #ClawtAgent
 *
 * Returns: (transfer none) (nullable): the task this turn is working on,
 *   or %NULL when the turn was not started by a task delivery
 */
const gchar *clawt_agent_get_turn_task_id(ClawtAgent *self);

/**
 * clawt_agent_set_turn_replies:
 * @self: a #ClawtAgent
 * @replies: %TRUE if this turn's ordinary output should be delivered
 *
 * Says whether the text this turn ends with is a message to send.
 *
 * Set at delivery beside the hop depth and the turn origin, from
 * clawt_mailbox_item_get_invites_reply(), and spent by the same
 * clawt_agent_begin_turn().  Per delivery, not per drain: libreclaw runs
 * one turn per message, so an acknowledgement queued behind a question
 * gets its own turn and its own answer to this.
 *
 * A turn cannot decline to produce text: an AI CLI answers whatever it
 * is handed, so "reply only if you have something to say" was advice no
 * agent could follow, and two of them acknowledging each other ran until
 * `orchestration.max_hops` cut it off eight turns later.  This is the
 * mechanism behind that advice -- a reply earns no reply, so an exchange
 * settles at one -- and the delivery preamble says so, because an agent
 * whose closing text goes nowhere has to be told to use
 * clawtilla_message_agent when it genuinely does need to reach somebody.
 */
void clawt_agent_set_turn_replies(ClawtAgent *self, gboolean replies);

/**
 * clawt_agent_get_turn_replies:
 * @self: a #ClawtAgent
 *
 * Returns: %TRUE if the daemon should route what this turn says
 */
gboolean clawt_agent_get_turn_replies(ClawtAgent *self);

/**
 * ClawtTypingEdge:
 * @CLAWT_TYPING_EDGE_NONE: the frame changed nothing
 * @CLAWT_TYPING_EDGE_AGENT: the agent went from idle to busy, or back
 * @CLAWT_TYPING_EDGE_ROOM: this room's turn began, or ended
 *
 * What one typing frame changed.  Flags rather than a single answer
 * because an agent can be mid-turn in several rooms at once: a frame
 * that starts a second room is a room edge and not an agent one.
 */
typedef enum {
    CLAWT_TYPING_EDGE_NONE  = 0,
    CLAWT_TYPING_EDGE_AGENT = 1 << 0,
    CLAWT_TYPING_EDGE_ROOM  = 1 << 1
} ClawtTypingEdge;

/**
 * clawt_agent_note_typing:
 * @self: a #ClawtAgent
 * @room_id: (nullable): the room the frame came from
 * @typing: what the frame said
 *
 * Records one typing frame and says whether it changed anything.
 *
 * The runtime's typing indicator is a *level*, not an edge: libreclaw
 * raises it for the whole of a turn, from pickup to reply, and re-sends
 * the same %TRUE every 25 seconds so that Matrix does not drop it.  An
 * agent talking in three rooms sends three independent streams of them.
 *
 * Treating each %TRUE as a turn start is what clawt_agent_begin_turn()
 * must not do: a turn longer than the refresh interval then restarts
 * repeatedly, resetting the hop depth so `orchestration.max_hops` cannot
 * climb, re-opening a closed exchange, clearing the origin that gates
 * clawtilla_message_user, and dropping the task a delegation would be
 * parented on.  A live fleet produced 11,869 frames against 549 turns.
 *
 * Held as a set of rooms, not a counter: the frames are neither unique
 * nor guaranteed to pair, so a counter drifts where a set is idempotent.
 *
 * %CLAWT_TYPING_EDGE_AGENT gates the per-agent turn state, and a second
 * room opening while the first runs is deliberately not one -- that turn
 * inherits the running description rather than resetting it, which it
 * must, because a tool call arrives on a per-agent link carrying no
 * room.  %CLAWT_TYPING_EDGE_ROOM gates what is per room:
 * `rooms.turn_timeout_seconds` and who holds a room's turn.  Reporting
 * only the agent edge left every room after an agent's first
 * unregistered -- no budget, no holder -- so the room timeout reached
 * whichever room an idle agent happened to enter first.
 *
 * Returns: which edges this frame produced
 */
ClawtTypingEdge clawt_agent_note_typing(ClawtAgent  *self,
                                        const gchar *room_id,
                                        gboolean     typing);

/**
 * clawt_agent_get_typing_rooms:
 * @self: a #ClawtAgent
 *
 * Returns: how many rooms this agent is currently typing in
 */
guint clawt_agent_get_typing_rooms(ClawtAgent *self);

/**
 * clawt_agent_dup_running_rooms:
 * @self: a #ClawtAgent
 *
 * The rooms this agent has a turn running in right now, oldest turn
 * first -- the same set clawt_agent_get_typing_rooms() counts, so it is
 * cleared wherever a turn can end, including the runtime exiting.
 *
 * Returns: (transfer full) (element-type utf8): the room ids
 */
GPtrArray *clawt_agent_dup_running_rooms(ClawtAgent *self);

/**
 * clawt_agent_return_untaken:
 * @self: a #ClawtAgent
 *
 * Its link has gone (or been replaced): puts every delivery no turn has
 * taken back in the mailbox, so the next link is handed it again
 * (VENTURE #429).  A delivery is acknowledged at the socket and
 * libreclaw has no frame for "received", so a frame written as the link
 * went was otherwise lost while the agent read as working on it.
 *
 * Only when no turn is running: a delivery made mid-turn may be in
 * libreclaw's queue, which survives a link, and would run twice.  A
 * delivery waiting to hear whether it was steered is left too.  Each
 * returned entry's description goes with it, and the agent stops
 * reading as working once nothing it was handed is left.
 *
 * Returns: how many mailbox items went back to the queue
 *
 * Since: 0.88.0
 */
guint clawt_agent_return_untaken(ClawtAgent *self);

/**
 * clawt_agent_take_untaken_overdue:
 * @self: a #ClawtAgent
 * @now: g_get_monotonic_time(), or a test's
 * @budget_usec: how long a delivery may wait for a turn to take it
 * @next_due: (out) (optional): when the next delivery not yet reported
 *   falls due, in the same clock, or 0 when none is waiting
 *
 * The deliveries no turn has taken within @budget_usec of when one
 * could (VENTURE #429): of the delivery itself, or of the end of the
 * turn it queued behind.  Nothing is overdue while a turn is running.
 * Each is returned once; what is returned is marked reported.
 *
 * Returns: (transfer full) (element-type utf8): the rooms of the newly
 *   overdue deliveries, "" for one made with no room
 *
 * Since: 0.88.0
 */
GPtrArray *clawt_agent_take_untaken_overdue(ClawtAgent *self,
                                            gint64      now,
                                            gint64      budget_usec,
                                            gint64     *next_due);

/**
 * clawt_agent_get_turn_began_in:
 * @self: a #ClawtAgent
 * @room_id: a room
 *
 * When the last turn in @room_id began, whether it is still running or
 * has ended: its reply comes after the typing indicator has dropped, and
 * by then clawt_agent_get_turn_started_in() has forgotten.
 *
 * Returns: wall-clock microseconds, or 0 when no turn is known there
 *
 * Since: 0.106.0
 */
gint64 clawt_agent_get_turn_began_in(ClawtAgent *self, const gchar *room_id);

/**
 * clawt_agent_get_turn_started_in:
 * @self: a #ClawtAgent
 * @room_id: (nullable): a room
 *
 * When the turn running in @room_id began, taken on the typing
 * indicator's rising edge and not moved by its keepalives.
 *
 * Returns: wall-clock microseconds, or 0 when no turn is running there
 */
gint64 clawt_agent_get_turn_started_in(ClawtAgent *self, const gchar *room_id);

/**
 * clawt_agent_note_cli_session:
 * @self: a #ClawtAgent
 * @room_id: (nullable): the room the running turn is in
 * @cli_session: the CLI session id the agent said it runs the turn in
 *
 * Records @cli_session on the open turn records of @room_id, so a restart
 * that cuts the turn resumes that session rather than handing the message
 * over again (VENTURE #230).  The link calls this for every typing frame
 * that names one; an id already recorded for the room's running turn is
 * not written again.  The write happens on a worker thread.
 */
void clawt_agent_note_cli_session(ClawtAgent  *self,
                                  const gchar *room_id,
                                  const gchar *cli_session);

/**
 * clawt_agent_clear_typing:
 * @self: a #ClawtAgent
 *
 * Forgets every room this agent was typing in.
 *
 * For whoever ends a turn that the runtime will never close itself --
 * an interrupt, the grace timer, a process that exited mid-turn.  The
 * set has to follow, or the next real frame is not a rising edge and the
 * new turn runs with the abandoned one's description.
 */
void clawt_agent_clear_typing(ClawtAgent *self);

/**
 * clawt_agent_close_running_turns:
 * @self: a #ClawtAgent
 *
 * Closes the mailbox's records of every turn running now, for a turn
 * the daemon ends itself -- an interrupt somebody asked for, a grace
 * timer -- while the process lives on.  Those turns are over, so a
 * later restart must not rerun them.  Deliberately not part of
 * clawt_agent_clear_typing(): a process that *dies* clears its typing
 * set too, and there the open records are exactly what a restart reruns.
 */
void clawt_agent_close_running_turns(ClawtAgent *self);

/**
 * clawt_agent_begin_turn:
 * @self: a #ClawtAgent
 * @room_id: (nullable): the room whose turn is starting
 *
 * Tells the agent a turn is starting in @room_id, so it knows which
 * chain it is on.
 *
 * Called by clawt_agent_note_typing() on a room's rising edge, which is
 * the only thing in production that knows a turn began.  A room already
 * typing is a keepalive and starts nothing.
 *
 * Takes the oldest delivery for that room that has not had a turn yet,
 * or an untagged one, and makes it
 * this turn's: the depth, who asked, and whether the closing text is a
 * message.  One entry, because libreclaw runs one turn per message --
 * LcSession queues them and pops a single entry per turn -- so a drain
 * that hands over five messages produces five turns and each has to know
 * what it is answering.  Taking them all at once, which is what a single
 * "a delivery set this up" flag amounted to, left four turns looking
 * like turns nothing delivered into: depth zero, no origin, and free to
 * reply.
 *
 * A depth set by a delivery is kept for the whole turn -- every message
 * the agent sends counts from the same place, because a turn is not one
 * message.  A turn that no delivery preceded starts from zero rather
 * than inheriting the last one, which is what stops an agent that
 * answers Matrix between two peer messages from running out of hops.
 */
void clawt_agent_begin_turn(ClawtAgent *self, const gchar *room_id);

/**
 * clawt_agent_get_hop_depth_in:
 * @self: a #ClawtAgent
 * @room_id: (nullable): the room being asked about
 *
 * Returns: the depth of the turn in @room_id, or the agent-wide answer
 *   when nothing is known about that room
 */
gint clawt_agent_get_hop_depth_in(ClawtAgent *self, const gchar *room_id);

/**
 * clawt_agent_get_turn_replies_in:
 * @self: a #ClawtAgent
 * @room_id: (nullable): the room being asked about
 *
 * Whether the text a turn in @room_id ends with is a message to send.
 *
 * This is the one that decides routing, and it takes a room because the
 * caller has one: an agent can be mid-turn in several rooms at once, and
 * judging a message in one of them by another's flag either swallows a
 * real answer somebody is waiting for or delivers a sign-off that costs
 * the recipient a whole model turn.
 *
 * Returns: %TRUE if the daemon should route what that turn says
 */
/**
 * clawt_agent_note_channel_room:
 * @self: a #ClawtAgent
 * @room_id: (nullable): a room the agent's runtime named on a tool call
 * @channel: (nullable): the channel of the agent's that room is on
 * @peer: (nullable): who that conversation is with, as the runtime
 *   keyed its session
 *
 * Remembers that @room_id is a conversation on one of the agent's own
 * channels -- a Matrix room -- and whose.  libreclaw says so on every
 * tool call from such a turn (`CLAWTILLA_CHANNEL_ID`,
 * `CLAWTILLA_SESSION_PEER`, 0.30.4), and it is what lets the daemon
 * start a turn in that conversation later
 * (clawt_link_deliver_channel()).  In memory only.
 *
 * Since: 0.34.2
 */
void clawt_agent_note_channel_room(ClawtAgent  *self,
                                   const gchar *room_id,
                                   const gchar *channel,
                                   const gchar *peer);

/**
 * clawt_agent_get_channel_room:
 * @self: a #ClawtAgent
 * @room_id: (nullable): a room
 * @channel: (out) (transfer full) (optional): the channel it is on
 * @peer: (out) (transfer full) (optional) (nullable): who it is with
 *
 * Returns: %TRUE if @room_id is known to be on one of the agent's own
 *   channels
 *
 * Since: 0.34.2
 */
gboolean clawt_agent_get_channel_room(ClawtAgent   *self,
                                      const gchar  *room_id,
                                      gchar       **channel,
                                      gchar       **peer);

/**
 * clawt_agent_note_turn_told_operator:
 * @self: a #ClawtAgent
 * @room_id: (nullable): the room whose running turn told the operator
 *
 * Records that the turn recorded for @room_id has already written to the
 * operator in that room with a tool.  A turn the operator did not ask
 * for -- one a daemon notice started -- then has nothing left for its
 * closing text to say, and the daemon does not route it.  Scoped to the
 * turn that exists now, as clawt_agent_close_turn_exchange() is.
 *
 * Since: 0.34.2
 */
void clawt_agent_note_turn_told_operator(ClawtAgent  *self,
                                         const gchar *room_id);

/**
 * clawt_agent_get_turn_told_operator:
 * @self: a #ClawtAgent
 * @room_id: (nullable): the room being asked about
 *
 * Returns: %TRUE if the turn recorded for @room_id told the operator
 *   with a tool
 *
 * Since: 0.34.2
 */
gboolean clawt_agent_get_turn_told_operator(ClawtAgent  *self,
                                            const gchar *room_id);

/**
 * clawt_agent_note_turn_asked:
 * @self: a #ClawtAgent
 * @room_id: (nullable): the room whose running turn sent the request
 * @peer: (nullable): the agent it asked
 *
 * Records that the turn recorded for @room_id asked @peer something
 * whose answer will come back to that room.  The text such a turn ends
 * with can only say that it asked, and is marked so a client can draw
 * it as the interim line it is.
 *
 * Since: 0.34.2
 */
void clawt_agent_note_turn_asked(ClawtAgent  *self,
                                 const gchar *room_id,
                                 const gchar *peer);

/**
 * clawt_agent_get_turn_asked:
 * @self: a #ClawtAgent
 * @room_id: (nullable): the room being asked about
 *
 * Returns: (transfer none) (nullable): the agent the turn recorded for
 *   @room_id last asked, or %NULL
 *
 * Since: 0.34.2
 */
const gchar *clawt_agent_get_turn_asked(ClawtAgent  *self,
                                        const gchar *room_id);

/**
 * clawt_agent_close_turn_exchange:
 * @self: a #ClawtAgent
 * @room_id: (nullable): the room whose running turn is spoken for
 *
 * Spends the invite of the turn currently recorded for @room_id, so the
 * text that ends it is not routed.  Called when a task settles: the
 * settle notice *is* the answer the delegation invited, and the
 * assignee's sign-off after it is what an AI CLI writes because it
 * cannot end a turn without writing something.  Scoped to the turn that
 * exists now -- the entry is replaced at the room's next rising edge --
 * so an answer to a question asked *after* the settle keeps its own
 * invite.  A %NULL room is a no-op: with no room there is no way to
 * know which turn settled it, and the safe direction is one routed
 * sign-off, which the recipient's own closed exchange then ends.
 */
void clawt_agent_close_turn_exchange(ClawtAgent *self, const gchar *room_id);

gboolean clawt_agent_get_turn_replies_in(ClawtAgent  *self,
                                         const gchar *room_id);

/**
 * clawt_agent_get_turn_origin_in:
 * @self: a #ClawtAgent
 * @room_id: (nullable): the room being asked about
 *
 * Returns: (transfer none) (nullable): who started the turn in @room_id
 */
const gchar *clawt_agent_get_turn_origin_in(ClawtAgent  *self,
                                            const gchar *room_id);

/**
 * clawt_agent_awaits_turn_in:
 * @self: a #ClawtAgent
 * @room_id: (nullable): the room being asked about
 *
 * Whether the agent was handed something in @room_id that no turn has
 * taken yet.  The turn that takes it is one clawtilla started, whatever
 * has become of the room's membership since.
 *
 * Returns: %TRUE when a delivery there waits for its turn
 *
 * Since: 0.106.0
 */
gboolean clawt_agent_awaits_turn_in(ClawtAgent *self, const gchar *room_id);

/**
 * clawt_agent_has_turn_due_in:
 * @self: a #ClawtAgent
 * @room_id: (nullable): the room being asked about, or %NULL for any
 * @now: the monotonic time, in microseconds
 * @patience_usec: how long a delivery may wait for its turn
 *
 * Whether a turn is about to begin in @room_id: the agent was handed
 * something there and has not raised its typing indicator for it yet.
 * A delivery that waits to hear whether it was steered is not counted,
 * since it may start no turn.  Nor is one that an agent with no turn
 * running has left for @patience_usec: nothing says that its turn will
 * ever come, and what waits for it must not wait for good.
 *
 * Returns: %TRUE when a turn there is due
 *
 * Since: 0.110.11
 */
gboolean clawt_agent_has_turn_due_in(ClawtAgent  *self,
                                     const gchar *room_id,
                                     gint64       now,
                                     gint64       patience_usec);

/**
 * clawt_agent_is_typing_in:
 * @self: a #ClawtAgent
 * @room_id: (nullable): the room being asked about
 *
 * Whether a turn is running in @room_id right now.
 *
 * For checking a room somebody *told* us about.  A tool call may carry
 * the room its agent believes it is in, and a claim is worth only as
 * much as it can be checked against: an agent with no turn running in
 * the room it names is either mistaken or trying its luck, and either
 * way the answer is to fall back rather than to believe it.
 *
 * Returns: %TRUE if that room has a turn running
 */
gboolean clawt_agent_is_typing_in(ClawtAgent *self, const gchar *room_id);

/**
 * clawt_agent_get_turn_id_in:
 * @self: a #ClawtAgent
 * @room_id: (nullable): the room being asked about; %NULL for the one
 *   turn running, when exactly one is
 *
 * The durable id of the turn in @room_id, minted by
 * clawt_agent_begin_turn().  It names the turn in the provenance ledger,
 * the task journal, `turn.cost` and a commit's `Clawtilla-Turn` trailer.
 * The latest turn in the room, running or just finished.
 *
 * Returns: (transfer none) (nullable): the id, or %NULL when no turn is
 *   known there (or, for %NULL, when none or several are running)
 *
 * Since: 0.82.0
 */
const gchar *clawt_agent_get_turn_id_in(ClawtAgent  *self,
                                        const gchar *room_id);

/**
 * clawt_agent_get_turn_message_id_in:
 * @self: a #ClawtAgent
 * @room_id: (nullable): as for clawt_agent_get_turn_id_in()
 *
 * The room message the turn in @room_id was delivered to answer: what a
 * task delegated from that turn records as its request.
 *
 * Returns: (transfer none) (nullable): the message id, or %NULL for a
 *   turn nothing the daemon delivered started
 *
 * Since: 0.82.0
 */
const gchar *clawt_agent_get_turn_message_id_in(ClawtAgent  *self,
                                                const gchar *room_id);

/**
 * clawt_agent_get_turn_room_of:
 * @self: a #ClawtAgent
 * @turn_id: (nullable): a turn id
 *
 * The room of a turn this agent still remembers -- the latest in each
 * room is kept.
 *
 * Returns: (transfer none) (nullable): the room, or %NULL
 *
 * Since: 0.82.0
 */
const gchar *clawt_agent_get_turn_room_of(ClawtAgent  *self,
                                          const gchar *turn_id);

/**
 * clawt_agent_get_turn_task_id_in:
 * @self: a #ClawtAgent
 * @room_id: (nullable): the room being asked about
 *
 * Returns: (transfer none) (nullable): the task the turn in @room_id is
 *   working on
 */
const gchar *clawt_agent_get_turn_task_id_in(ClawtAgent  *self,
                                             const gchar *room_id);

/**
 * clawt_agent_get_running_task_id_in:
 * @self: a #ClawtAgent
 * @room_id: (nullable): the room the caller's turn runs in
 *
 * The task a turn that is running *now* works on, and nothing else
 * (VENTURE #459).  With @room_id, the turn running in that room; a room
 * with no turn running -- a conversation on one of the agent's own
 * channels, which raises no typing frame here, or a room that has gone
 * quiet -- answers %NULL rather than falling back.  Without, the task
 * every running turn agrees on, and %NULL when none is running.
 *
 * Running means begun by clawt_agent_begin_turn() and not yet ended by
 * its room's falling typing edge (or clawt_agent_clear_typing()), so a
 * turn begun with no room and no typing frame counts as running.
 *
 * Unlike clawt_agent_get_turn_task_id_in() it never answers from the
 * last turn that ran or from a delivery still waiting to start, which
 * belong to other conversations than the caller's.
 *
 * Returns: (transfer none) (nullable): the task id, or %NULL
 *
 * Since: 0.94.0
 */
const gchar *clawt_agent_get_running_task_id_in(ClawtAgent  *self,
                                                const gchar *room_id);

/**
 * clawt_agent_has_turn_for_task:
 * @self: a #ClawtAgent
 * @task_id: a task
 *
 * Whether a turn that runs in @task_id's cgroup is running, or has been
 * delivered and not yet begun (see clawt_agent_set_turn_scope_task()).
 *
 * Returns: %TRUE while such a turn exists
 *
 * Since: 0.84.0
 */
gboolean clawt_agent_has_turn_for_task(ClawtAgent  *self,
                                       const gchar *task_id);

/**
 * clawt_agent_get_last_turn_room:
 * @self: a #ClawtAgent
 *
 * The room the agent's most recent turn began in, or %NULL when no
 * named room has had one.
 *
 * This is the daemon's own record of "whoever the agent last ran a
 * turn for", which is what a reply frame that names no room is
 * answering.  The old fallback for such a frame -- route it at the
 * chief of staff -- was a proxy for the same idea, and it broke on the
 * chief itself: a chief's roomless reply resolved to a direct room
 * between the chief and the chief, one member, zero deliverable
 * recipients, recorded and published and read by nobody.
 *
 * Returns: (transfer none) (nullable): the room id
 */
const gchar *clawt_agent_get_last_turn_room(ClawtAgent *self);

/**
 * clawt_agent_start:
 * @self: a #ClawtAgent
 * @error: (out) (optional): return location for a #GError
 *
 * Starts the agent.  A shadow refuses, explaining why.
 *
 * Returns: %TRUE if it was started
 */
gboolean clawt_agent_start(ClawtAgent  *self,
                           GError     **error);

/**
 * clawt_agent_start_async:
 * @self: a #ClawtAgent
 * @cancellable: (nullable): a #GCancellable
 * @callback: (scope async): called on the caller's thread-default context
 *   once the agent is launched or has failed to
 * @user_data: data for @callback
 *
 * Starts the agent without holding the caller's loop while its process
 * is resolved and forked (VENTURE #599).  The same refusals as
 * clawt_agent_start(), answered through @callback; the agent is
 * STARTING from the call until its link arrives, and ERROR if the
 * runtime refuses -- or STOPPED, when a stop arrived in between.
 *
 * Since: 0.94.0
 */
void clawt_agent_start_async(ClawtAgent          *self,
                             GCancellable        *cancellable,
                             GAsyncReadyCallback  callback,
                             gpointer             user_data);

/**
 * clawt_agent_start_finish:
 * @self: a #ClawtAgent
 * @result: the #GAsyncResult handed to the callback
 * @error: (out) (optional): return location for a #GError
 *
 * Since: 0.94.0
 *
 * Returns: %TRUE if the agent was launched
 */
gboolean clawt_agent_start_finish(ClawtAgent    *self,
                                  GAsyncResult  *result,
                                  GError       **error);

/**
 * clawt_agent_stop:
 * @self: a #ClawtAgent
 *
 * Stops the agent.  Its mailbox is untouched: messages queued for it wait
 * for it to come back, which is the point of having a mailbox.
 */
void clawt_agent_stop(ClawtAgent *self);

/**
 * clawt_agent_stop_begin:
 * @self: a #ClawtAgent
 *
 * Asks the agent to go and does not wait: clawt_agent_stop() does, after
 * every agent of a fleet has been asked.  Its state is
 * %CLAWT_AGENT_STATE_STOPPING until then.
 *
 * Since: 0.105.0
 */
void clawt_agent_stop_begin(ClawtAgent *self);

/**
 * clawt_agent_stop_async:
 * @self: a #ClawtAgent
 * @callback: (scope async) (nullable): called on the caller's thread-default
 *   context once the agent's process has gone
 * @user_data: data for @callback
 *
 * clawt_agent_stop() without waiting on the caller's stack, which is what
 * anything serving a request needs: see clawt_agent_runtime_stop_async().
 *
 * Since: 0.105.0
 */
void clawt_agent_stop_async(ClawtAgent          *self,
                            GAsyncReadyCallback  callback,
                            gpointer             user_data);

/**
 * clawt_agent_stop_finish:
 * @self: a #ClawtAgent
 * @result: the #GAsyncResult handed to the callback
 *
 * Since: 0.105.0
 */
void clawt_agent_stop_finish(ClawtAgent *self, GAsyncResult *result);

/**
 * clawt_agent_mark_shadow:
 * @self: a #ClawtAgent
 * @reason: why it cannot run
 *
 * Puts the agent into shadow state.
 */
void clawt_agent_mark_shadow(ClawtAgent  *self,
                             const gchar *reason);

/**
 * clawt_agent_set_error:
 * @self: a #ClawtAgent
 * @reason: what went wrong
 *
 * Puts the agent into error state.
 *
 * Use this rather than clawt_agent_mark_shadow() for anything that could
 * succeed on a retry -- a container runtime that is down, an image that
 * is not pulled. Shadow means the configuration itself cannot be
 * understood, and it refuses every later start with the reason frozen
 * from the first failure.
 */
void clawt_agent_set_error(ClawtAgent  *self,
                           const gchar *reason);

G_END_DECLS
