/*
 * clawt-fed-view.h - How a linked fleet is worded, in every client
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * The GTK, web and libregnum clients each draw the Federation page from
 * the same `federation.peer.list` reply.  The line under a peer's name,
 * an audit row and the health dot's character are made here, once, so
 * the three say the same thing.
 */

#pragma once

#if !defined(CLAWT_INSIDE) && !defined(CLAWT_COMPILATION)
#error "Only <clawtilla.h> can be included directly."
#endif

#include <glib.h>
#include <json-glib/json-glib.h>

#include "agent/clawt-agent-manager.h"
#include "task/clawt-task.h"

G_BEGIN_DECLS

/**
 * clawt_fed_peer_summary:
 * @peer: (nullable): one entry of `federation.peer.list`
 *
 * Returns: (transfer full): e.g. "Trusted · Alice · #lab #gpu · live ·
 *   12 ms", or "Waiting for your approval" for a pending one
 */
gchar *clawt_fed_peer_summary(JsonObject *peer);

/**
 * clawt_fed_peer_title:
 * @peer: (nullable): one entry of `federation.peer.list`
 *
 * Returns: (transfer full): the label, and the alias when it differs
 */
gchar *clawt_fed_peer_title(JsonObject *peer);

/**
 * clawt_fed_health_glyph:
 * @health: (nullable): a health nick
 *
 * Returns: (transfer none): ● live, ◐ degraded or connecting, ○ offline,
 *   ✕ revoked, ◌ anything else
 */
const gchar *clawt_fed_health_glyph(const gchar *health);

/**
 * clawt_fed_audit_line:
 * @entry: (nullable): one entry of `federation.audit`
 * @now: unix seconds
 *
 * Returns: (transfer full): e.g. "12:04 in lab hello ok"
 */
gchar *clawt_fed_audit_line(JsonObject *entry,
                            gint64      now);

/**
 * clawt_fed_rules_occurrence:
 * @rules: the rules as a page draws them
 * @index: a rule's place in @rules
 *
 * Which of the rules that read exactly the same the one at @index is.  A
 * row keeps this beside its text: two that match differ in what they
 * decide, since the last rule to match a fleet has the final word.
 *
 * Returns: 0 for the first of them
 *
 * Since: 0.106.0
 */
guint clawt_fed_rules_occurrence(JsonArray *rules,
                                 guint      index);

/**
 * clawt_fed_rules_change:
 * @reply: (nullable): the answer to `federation.rules` sent with nothing,
 *   read for this change
 * @drop: (nullable): the rule to take out, as its row showed it
 * @occurrence: which of the rules that read like @drop, from
 *   clawt_fed_rules_occurrence()
 * @added: (nullable): the rule to put at the end
 * @error: return location for a #GError
 *
 * The list a client sends to change one rule.  The daemon replaces the
 * rules whole, so a change is made to the ones it holds now -- and a rule
 * is named by its text, never by its place: another client or an edit of
 * clawtilla.yaml moves the places, and Remove then took out the rule that
 * had moved into the one on screen.  Only among rules that read alike is
 * its place asked, counted among those; with fewer of them left than
 * @occurrence says, somebody else has removed one and nothing is written.
 *
 * Returns: (transfer full) (nullable): the `federation.rules` payload, or
 *   %NULL with @error set when @reply has no rules to change or @drop is
 *   not among them, and then nothing is to be sent
 *
 * Since: 0.106.0
 */
JsonNode *clawt_fed_rules_change(JsonNode     *reply,
                                 const gchar  *drop,
                                 guint         occurrence,
                                 const gchar  *added,
                                 GError      **error);

/**
 * ClawtFedChip:
 * @kind: `tier`, `owner`, `tag` or `online`
 * @label: what the chip says
 * @term: the selector term it stands for (`tier:trusted`, `tag:gpu`,
 *   `owner:Alice`, `online`)
 *
 * One filter chip above the linked fleets in a sidebar.
 */
typedef struct {
    gchar *kind;
    gchar *label;
    gchar *term;
} ClawtFedChip;

/**
 * clawt_fed_chip_free:
 * @chip: (transfer full) (nullable): a #ClawtFedChip
 */
void clawt_fed_chip_free(ClawtFedChip *chip);

/**
 * clawt_fed_filter_chips:
 * @fleets: (nullable): `agent.list`'s `fleets`
 *
 * The chips worth offering for these fleets, in one order every client
 * draws: `online`, then each tier present (most trusted first, walked
 * from the enum), each owner, each tag -- never a chip that would match
 * nothing.
 *
 * Returns: (transfer full) (element-type ClawtFedChip): the chips
 */
GPtrArray *clawt_fed_filter_chips(JsonArray *fleets);

/**
 * clawt_fed_filter_matches:
 * @fleet: one entry of `fleets`
 * @terms: (array zero-terminated=1) (nullable): the chips switched on
 * @show_hidden: whether hidden fleets are drawn
 *
 * Chips of one kind are alternatives, kinds combine: `tier:trusted`,
 * `tier:owned` and `tag:gpu` is a trusted-or-owned fleet tagged gpu.  No
 * chips matches every fleet that is not hidden.
 *
 * Returns: %TRUE if the fleet is drawn
 */
gboolean clawt_fed_filter_matches(JsonObject  *fleet,
                                  gchar      **terms,
                                  gboolean     show_hidden);

/**
 * clawt_fed_agent_presence:
 * @agent: one remote agent from a fleet's `agents`
 * @out_tone: (out) (optional) (transfer none): `success`, `accent` or
 *   `neutral`
 *
 * Returns: (transfer none): `working`, `idle`, `stopped` or `unknown`
 */
const gchar *clawt_fed_agent_presence(JsonObject   *agent,
                                      const gchar **out_tone);

/**
 * clawt_fed_badge_tone:
 * @tone: (nullable): a tone the federation code gives (`success`,
 *   `accent`, `warning`, `error`, `neutral`)
 *
 * The same tone in the badge vocabulary the web and lrg clients draw
 * with, so neither keeps its own translation of the library's words.
 * The GTK client uses @tone as it is: those are libadwaita's classes.
 *
 * Returns: (transfer none): `good`, `info`, `warn`, `bad` or `neutral`
 */
const gchar *clawt_fed_badge_tone(const gchar *tone);

/**
 * clawt_fed_ref_parse:
 * @ref: `AGENT@ALIAS`, how a person writes another fleet's agent
 * @out_agent: (out) (optional) (transfer full): the agent id
 * @out_alias: (out) (optional) (transfer full): the linked fleet's alias
 *
 * Both halves must be ids as clawtilla spells one (clawt_is_valid_id()),
 * so `zach@bob.com` is not a ref.  `user@ALIAS` is that fleet's operator.
 *
 * Returns: %TRUE if @ref is one
 */
gboolean clawt_fed_ref_parse(const gchar  *ref,
                             gchar       **out_agent,
                             gchar       **out_alias);

/**
 * clawt_fed_sender_id:
 * @alias: the linked fleet, as known here
 * @agent: its agent (or `user`)
 *
 * Returns: (transfer full): `fleet:ALIAS:AGENT`, the sender id a remote
 *   agent's messages carry here -- a #CLAWT_SENDER_REMOTE
 */
gchar *clawt_fed_sender_id(const gchar *alias,
                           const gchar *agent);

/**
 * clawt_fed_sender_parse:
 * @sender: a sender id
 * @out_alias: (out) (optional) (transfer full): the fleet's alias
 * @out_agent: (out) (optional) (transfer full): its agent
 *
 * Returns: %TRUE if @sender is `fleet:ALIAS:AGENT`
 */
gboolean clawt_fed_sender_parse(const gchar  *sender,
                                gchar       **out_alias,
                                gchar       **out_agent);

/**
 * clawt_fed_sender_label:
 * @sender: (nullable): a message's sender id
 *
 * What a chat calls a sender: another fleet's agent `fleet:lab:atlas` is
 * `atlas@lab`, the way it is written everywhere else; anything else is
 * itself.  One function so the three clients cannot drift.
 *
 * Returns: (transfer full) (nullable): the label, or %NULL for %NULL
 */
gchar *clawt_fed_sender_label(const gchar *sender);

/**
 * clawt_fed_room_id:
 * @alias: the linked fleet
 * @local: our side: an agent id or `user`
 * @remote: their agent (or `user`)
 *
 * The room a conversation with another fleet's agent happens in.  A colon
 * marks it derived (clawt_room_is_declared()), so it can never collide
 * with a room somebody named.
 *
 * Returns: (transfer full): `fed:ALIAS:LOCAL:REMOTE`
 */
gchar *clawt_fed_room_id(const gchar *alias,
                         const gchar *local,
                         const gchar *remote);

/**
 * clawt_fed_room_parse:
 * @room_id: a room id
 * @out_alias: (out) (optional) (transfer full): the linked fleet
 * @out_local: (out) (optional) (transfer full): our side
 * @out_remote: (out) (optional) (transfer full): their agent
 *
 * Returns: %TRUE if @room_id is a `fed:` room with three valid ids
 */
gboolean clawt_fed_room_parse(const gchar  *room_id,
                              gchar       **out_alias,
                              gchar       **out_local,
                              gchar       **out_remote);

/**
 * clawt_fed_plain_name:
 * @name: (nullable): what another fleet calls itself, its owner or an agent
 * @max: the most characters kept
 *
 * @name as something that can only be read as a name: letters, digits,
 * single spaces and `- _ . , ' & ( ) + # /`, everything else gone.  It is
 * written beside clawtilla's own words -- a list, a note, TOOLS.org -- and
 * a bracket, a quote, a colon or a new line there could make it read as
 * more of them.
 *
 * Returns: (transfer full) (nullable): the name, or %NULL when nothing
 *   of it is left
 *
 * Since: 0.106.0
 */
gchar *clawt_fed_plain_name(const gchar *name,
                            guint        max);

/**
 * clawt_fed_fence:
 * @who: who wrote @text, for the label (`atlas@lab`)
 * @text: another fleet's words
 *
 * @text with any forged `[clawtilla]` marker escaped, inside a backtick
 * fence longer than any backtick run in it -- so nothing it says can
 * close the fence and speak as clawtilla.
 *
 * Returns: (transfer full): the fenced text
 */
gchar *clawt_fed_fence(const gchar *who,
                       const gchar *text);

/**
 * clawt_fed_task_words:
 * @task: a #ClawtTask
 * @text: (nullable): its result, its reason or its progress note
 *
 * What the assignee of @task wrote, ready to be put inside a notice or a
 * tool's answer for an agent here.  For work one of ours does that is
 * @text with any forged `[clawtilla]` marker escaped.  For work another
 * fleet carries (a proxy, whose words came over the link) it is @text in
 * clawt_fed_fence() under a line saying whose it may be: the same words
 * said in a conversation are fenced, and a result was not.
 *
 * Returns: (transfer full) (nullable): the text to show, or %NULL for
 *   no @text
 *
 * Since: 0.106.0
 */
gchar *clawt_fed_task_words(ClawtTask   *task,
                            const gchar *text);

/**
 * clawt_fed_task_asked:
 * @task: a #ClawtTask
 * @text: (nullable): its prompt, or another text its delegator wrote
 *
 * clawt_fed_task_words() for the other side of a task: what whoever asked
 * for @task wrote.  For work another fleet handed us that is @text in
 * clawt_fed_fence() under a line saying whose it is; for any other it is
 * @text with a forged `[clawtilla]` marker escaped.
 *
 * Returns: (transfer full) (nullable): the text to show, or %NULL for
 *   no @text
 *
 * Since: 0.106.0
 */
gchar *clawt_fed_task_asked(ClawtTask   *task,
                            const gchar *text);

/**
 * clawt_fed_task_reason:
 * @task: a #ClawtTask
 *
 * @task's reason, as clawt_fed_task_asked() or clawt_fed_task_words()
 * shows it: its delegator writes it with the work, and whoever ended the
 * task writes over it.
 *
 * Returns: (transfer full) (nullable): the reason, or %NULL for none
 *
 * Since: 0.106.0
 */
gchar *clawt_fed_task_reason(ClawtTask *task);

/**
 * clawt_fed_task_excerpt:
 * @task: a #ClawtTask
 * @text: (nullable): what is to be shown of it
 * @asked: whether its delegator wrote @text, rather than its assignee
 * @max: the most characters of it
 *
 * @text for one line of a listing, where a fence has no room: the letters,
 * digits and plain punctuation of it, and which linked fleet wrote it.
 *
 * Returns: (transfer full) (nullable): the line, or %NULL when nobody in
 *   another fleet wrote @text, or there is none
 *
 * Since: 0.106.0
 */
gchar *clawt_fed_task_excerpt(ClawtTask   *task,
                              const gchar *text,
                              gboolean     asked,
                              guint        max);

/**
 * clawt_fed_task_title:
 * @task: a #ClawtTask
 *
 * @task's title for a notice or a tool's answer: clawt_fed_task_excerpt() for
 * work another fleet handed us, whose title is its prompt's first line,
 * and the title with a forged marker escaped for any other.
 *
 * Returns: (transfer full) (nullable): the title, or %NULL for none
 *
 * Since: 0.106.0
 */
gchar *clawt_fed_task_title(ClawtTask *task);

/**
 * CLAWT_FED_AGAIN_MARK:
 *
 * What the record of work handed over once more ends with, before the
 * number of the attempt: how a conversation such a delivery opened is told
 * from one somebody began.
 *
 * Since: 0.106.0
 */
#define CLAWT_FED_AGAIN_MARK "(handed over once more, attempt "

/**
 * clawt_fed_assignment_message:
 * @rooms: the room manager
 * @agents: the agent manager
 * @task: a task another fleet handed us (its origin is `fleet:ALIAS:AGENT`)
 * @assignee: the agent of ours that does it
 * @tier: (nullable): the link's tier, when the caller knows it
 * @again: (nullable): why it is handed over once more, for the assignee
 * @error: return location for a #GError
 *
 * The one place that composes the delivery of work from another fleet:
 * from that fleet's agent, in the conversation with it, the work inside a
 * fence under a line saying whose it is, then the contract and @again.
 * The first delivery and every later one (a retry, a restart, a stop) use
 * it.  Each used to compose its own, and the later ones handed the same
 * words over as the operator's, unfenced (VENTURE #1034).
 *
 * That conversation is the one the work came in.  An assignee it was handed
 * on to is given it by the agent of ours that had it before, or by the
 * operator when that one is gone, in their own room, as the handoff was:
 * the fence and the line above it are the same, and no conversation between
 * that assignee and the other fleet comes of it.
 *
 * The room of the other fleet records the work alone: that fleet may read it.
 * The message is one hop deep; a caller that knows better sets it.
 *
 * Returns: (transfer full) (nullable): the message to route, or %NULL
 *
 * Since: 0.106.0
 */
ClawtMessage *clawt_fed_assignment_message(ClawtRoomManager  *rooms,
                                           ClawtAgentManager *agents,
                                           ClawtTask         *task,
                                           const gchar       *assignee,
                                           const gchar       *tier,
                                           const gchar       *again,
                                           GError           **error);

/**
 * clawt_fed_room_title:
 * @room_id: a room id
 *
 * What a conversation with another fleet's agent is called: `atlas@lab`
 * for the operator's, `support ↔ atlas@lab` for an agent's.  The room
 * manager names the room with it, and a client titles the chat with it.
 *
 * A room another fleet shares (`fedroom:`) is `ROOM @ HOST`.
 *
 * Returns: (transfer full) (nullable): the title, or %NULL when @room_id
 *   is not a `fed:` or `fedroom:` room
 */
gchar *clawt_fed_room_title(const gchar *room_id);

/**
 * clawt_fed_room_banner:
 * @room_id: a room id
 * @fleets: (nullable): `agent.list`'s `fleets`
 *
 * The line a chat with another fleet's agent carries under its title, so
 * nobody forgets whom they are writing to: the fleet, its tier, its owner
 * and whether it is reachable now.
 *
 * Returns: (transfer full) (nullable): the line, or %NULL when @room_id
 *   is not a `fed:` room
 */
gchar *clawt_fed_room_banner(const gchar *room_id,
                             JsonArray   *fleets);

/**
 * clawt_fed_shared_room_id:
 * @host: the alias of the fleet that hosts the room
 * @room: its id there
 *
 * The local mirror of a room another fleet shares with this one (0.70.0).
 *
 * Returns: (transfer full): `fedroom:HOST:ROOM`
 */
gchar *clawt_fed_shared_room_id(const gchar *host,
                                const gchar *room);

/**
 * clawt_fed_shared_room_parse:
 * @room_id: a room id
 * @out_host: (out) (optional) (transfer full): the hosting fleet's alias
 * @out_room: (out) (optional) (transfer full): the room's id there
 *
 * Returns: %TRUE if @room_id is a `fedroom:` mirror
 */
gboolean clawt_fed_shared_room_parse(const gchar  *room_id,
                                     gchar       **out_host,
                                     gchar       **out_room);

/**
 * clawt_fed_sparkline:
 * @values: (nullable): numbers, oldest first
 *
 * The numbers as block characters, one each, scaled to their largest.
 *
 * Returns: (transfer full): the line, empty for no values
 */
gchar *clawt_fed_sparkline(JsonArray *values);

/**
 * clawt_fed_weather_line:
 * @fleet: a peer listing or an `agent.list` fleet, with `weather`
 *
 * A link's weather in a line (0.71.0): its traffic over the last hour in
 * five-minute steps, and the latency of its last answers.  Every client
 * draws this, so they agree on what the bars mean.
 *
 * Returns: (transfer full): the line, empty when there is no weather
 */
gchar *clawt_fed_weather_line(JsonObject *fleet);

/**
 * clawt_fed_traffic_spark:
 * @fleet: as for clawt_fed_weather_line()
 *
 * The last twenty minutes' traffic, for a heading that shares its line
 * with the fleet's name; empty when the link was quiet.
 *
 * Returns: (transfer full): the sparkline, or ""
 */
gchar *clawt_fed_traffic_spark(JsonObject *fleet);

/**
 * clawt_fed_post_text:
 * @room: the shared room's id at its host
 * @id: the post's id where it was written
 * @from: who wrote it, as their own fleet names them (`user`, `atlas`)
 * @body: what they wrote
 *
 * What the author fleet signs for a word in a shared room (0.72.0), so a
 * third fleet can check who wrote it however many hosts relayed it.
 *
 * Returns: (transfer full): the canonical text
 */
gchar *clawt_fed_post_text(const gchar *room,
                           const gchar *id,
                           const gchar *from,
                           const gchar *body);

/**
 * clawt_fed_post_host_text:
 * @host: the fleet id of the fleet whose room it is
 * @room: the shared room's id at its host
 * @id: the post's id where it was written
 * @from: who wrote it, as their own fleet names them
 * @body: what they wrote
 *
 * clawt_fed_post_text() with whose room it was written in, which the
 * author signs as well: two hosts may each share a room called `design`,
 * and a word said in the one is not a word said in the other.  A second
 * signature, because a fleet older than 0.106.0 checks the first.
 *
 * Returns: (transfer full): the canonical text
 *
 * Since: 0.106.0
 */
gchar *clawt_fed_post_host_text(const gchar *host,
                                const gchar *room,
                                const gchar *id,
                                const gchar *from,
                                const gchar *body);

/**
 * clawt_fed_delivery_label:
 * @state: (nullable): a message's delivery state
 *
 * The tick a client draws under a message sent to another fleet (0.73.0):
 * one spelling for the three clients.
 *
 * Returns: (transfer none) (nullable): the label, or %NULL for no tick
 */
const gchar *clawt_fed_delivery_label(const gchar *state);

/**
 * CLAWT_FED_FLEET_TASKS_MAX:
 *
 * The most proxy tasks a client lists under one linked fleet; the daemon
 * sends no more than this either (VENTURE #233).
 */
#define CLAWT_FED_FLEET_TASKS_MAX (20)

/**
 * clawt_fed_team_lead:
 * @fleet: one entry of `agent.list`'s `fleets`
 * @team: (nullable): a team id of that fleet
 *
 * Who leads @team, as the fleet's roster says (VENTURE #233).  Only an
 * owned link (`see_details`) names a lead; any other says nothing.
 *
 * Returns: (transfer none) (nullable): the lead's agent id, or %NULL
 */
const gchar *clawt_fed_team_lead(JsonObject  *fleet,
                                 const gchar *team);

/**
 * clawt_fed_agent_is_lead:
 * @fleet: (nullable): the fleet @agent is listed under
 * @agent: one remote agent from that fleet's `agents`
 *
 * Whether a client draws the lead badge on @agent: its own `role` says
 * lead, or its team names it.  %FALSE when the link shows no details.
 *
 * Returns: %TRUE for a team's lead
 */
gboolean clawt_fed_agent_is_lead(JsonObject *fleet,
                                 JsonObject *agent);

/**
 * clawt_fed_agent_details:
 * @fleet: (nullable): the fleet @agent is listed under
 * @agent: one remote agent from that fleet's `agents`
 *
 * What a client shows on hover or click (VENTURE #233): one line for the
 * team and role, one for model and computer, then the description --
 * each only when the roster carries it.
 *
 * Returns: (transfer full) (nullable): the text, or %NULL when the link
 *   carries no details for @agent
 */
gchar *clawt_fed_agent_details(JsonObject *fleet,
                               JsonObject *agent);

/**
 * clawt_fed_fleet_tasks:
 * @fleet: one entry of `agent.list`'s `fleets`
 *
 * The tasks this fleet handed @fleet that are still open, as a client
 * lists them under its section (VENTURE #233): each an object with a
 * string `id`, newest first, at most %CLAWT_FED_FLEET_TASKS_MAX.  Entries
 * without an id are skipped.  The objects are @fleet's own: keep @fleet
 * while the array is in use.
 *
 * Returns: (transfer container) (element-type Json.Object): the tasks
 */
GPtrArray *clawt_fed_fleet_tasks(JsonObject *fleet);

/**
 * clawt_fed_task_line:
 * @task: one entry of clawt_fed_fleet_tasks()
 *
 * One task as a row: its title, its state and who is doing it.
 *
 * Returns: (transfer full): the line
 */
gchar *clawt_fed_task_line(JsonObject *task);

G_END_DECLS
