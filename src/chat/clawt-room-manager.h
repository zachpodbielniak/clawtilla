/*
 * clawt-room-manager.h - The fleet's rooms and their transcripts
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

#include "clawt-types.h"
#include "chat/clawt-room.h"
#include "config/clawt-config.h"

G_BEGIN_DECLS

#define CLAWT_TYPE_ROOM_MANAGER (clawt_room_manager_get_type())

G_DECLARE_FINAL_TYPE(ClawtRoomManager, clawt_room_manager, CLAWT,
                     ROOM_MANAGER, GObject)

/**
 * clawt_room_manager_new:
 * @transcript_dir: (nullable): where to persist transcripts, or %NULL to
 *   keep them in memory only
 *
 * Returns: (transfer full): a new #ClawtRoomManager
 */
ClawtRoomManager *clawt_room_manager_new(const gchar *transcript_dir);

/**
 * clawt_room_manager_load:
 * @self: a #ClawtRoomManager
 * @config: the fleet configuration
 *
 * Creates the rooms declared in `rooms:` and reloads their transcripts.
 *
 * Returns: how many rooms were created
 */
guint clawt_room_manager_load(ClawtRoomManager *self, ClawtConfig *config);

/**
 * clawt_room_manager_set_agents:
 * @self: a #ClawtRoomManager
 * @agents: (transfer none) (nullable): the fleet
 *
 * Lets room creation refuse a name an agent already has.
 *
 * Every resolver in the tree tries a room first and falls back to
 * treating the id as an agent, which is what lets a client ask for a
 * conversation by naming the agent -- so a room called `oryx` would
 * hide the direct conversation with `oryx`, and the symptom is a chat
 * opening on the wrong transcript rather than anything that looks like
 * a collision.  Checked in the manager rather than at the two creation
 * sites, because a third one would not know to ask.
 *
 * Borrowed rather than referenced: the daemon owns both and outlives
 * this, and a reference would close a cycle through the router.
 */
void clawt_room_manager_set_agents(ClawtRoomManager  *self,
                                   ClawtAgentManager *agents);

/**
 * clawt_room_manager_create:
 * @self: a #ClawtRoomManager
 * @room_id: the id
 * @name: (nullable): display name
 * @error: (out) (optional): return location for a #GError
 *
 * Returns: (transfer none) (nullable): the new room, or %NULL if the id
 *   is taken or invalid
 */
ClawtRoom *clawt_room_manager_create(ClawtRoomManager  *self,
                                     const gchar       *room_id,
                                     const gchar       *name,
                                     GError           **error);

/**
 * clawt_room_manager_get:
 * @self: a #ClawtRoomManager
 * @room_id: the id
 *
 * Returns: (transfer none) (nullable): the room, or %NULL
 */
ClawtRoom *clawt_room_manager_get(ClawtRoomManager *self,
                                  const gchar      *room_id);

/**
 * clawt_room_manager_direct_id:
 * @a: one member
 * @b: the other
 *
 * The id a direct room between @a and @b has, without making one.
 *
 * A client cannot work this out for itself -- how a direct room is named
 * is the daemon's business, and a client that takes "dm:a:b" apart is a
 * client that breaks when that changes.  So the daemon reports it, and
 * both the reporting and the creation ask this rather than each
 * spelling the format out.
 *
 * Returns: (transfer full): the id
 */
gchar *clawt_room_manager_direct_id(const gchar *a, const gchar *b);

/**
 * clawt_room_id_rename_agent:
 * @room_id: a room id
 * @from: an agent's id now
 * @to: the id it is to have
 *
 * The id @room_id has once agent @from is called @to, for the rooms
 * whose id carries the agent: a direct room (`dm:<a>:<b>`, sorted again;
 * the other side may be an external bot or another fleet's agent, whose
 * own name is left alone), a named session (`session:<agent>:<sid>`) and an inbox's room
 * (`inbox:<agent>:<label>`).  A conversation with another fleet keeps
 * its id: both fleets key it, so it stays the record of what was said
 * under the old id.
 *
 * Returns: (transfer full) (nullable): the new id, or %NULL when @room_id
 *   does not change
 *
 * Since: 0.92.0
 */
gchar *clawt_room_id_rename_agent(const gchar *room_id,
                                  const gchar *from,
                                  const gchar *to);

/**
 * clawt_room_id_is_of_agent:
 * @room_id: (nullable): a room id
 * @agent_id: an agent of this fleet
 *
 * Whether @room_id is one of @agent_id's own conversations: a direct
 * room it is either side of, a named session or an inbox of its own, or
 * a conversation it has with another fleet's agent.  Another fleet's
 * alias or agent that happens to have the same name is not it.
 *
 * Returns: %TRUE if the conversation goes with the agent
 *
 * Since: 0.102.0
 */
gboolean clawt_room_id_is_of_agent(const gchar *room_id,
                                   const gchar *agent_id);

/**
 * clawt_room_manager_get_transcript_path:
 * @self: a #ClawtRoomManager
 * @room_id: a room id
 *
 * Where @room_id's transcript is, whether or not the file exists.
 *
 * Returns: (transfer full) (nullable): the path, or %NULL when the
 *   manager keeps no transcripts
 *
 * Since: 0.92.0
 */
gchar *clawt_room_manager_get_transcript_path(ClawtRoomManager *self,
                                              const gchar      *room_id);

/**
 * clawt_room_manager_rename_agent:
 * @self: a #ClawtRoomManager
 * @from: an agent's id now
 * @to: the id it is to have
 *
 * Re-keys the rooms for agent @from being called @to, in memory: a room
 * whose id carries the agent (clawt_room_id_rename_agent()) is dropped
 * and made again under its new id, reading the transcript found there,
 * so the caller moves the files first; in every other room @from is
 * replaced by @to among the members.
 *
 * Returns: how many rooms changed
 *
 * Since: 0.92.0
 */
guint clawt_room_manager_rename_agent(ClawtRoomManager *self,
                                      const gchar      *from,
                                      const gchar      *to);

/**
 * clawt_room_manager_get_direct:
 * @self: a #ClawtRoomManager
 * @a: one agent id
 * @b: the other
 *
 * The two-member room for a direct exchange, created if it does not
 * exist.  The id does not depend on which way round the pair is given,
 * so a reply lands in the same room as the message it answers rather than
 * starting a parallel one.
 *
 * Returns: (transfer none): the room
 */
ClawtRoom *clawt_room_manager_get_direct(ClawtRoomManager *self,
                                         const gchar      *a,
                                         const gchar      *b);

/**
 * clawt_room_manager_get_fed:
 * @self: a #ClawtRoomManager
 * @alias: the linked fleet
 * @local: our side, an agent id or `user`
 * @remote: their agent, or `user`
 *
 * The room a conversation with another fleet's agent happens in
 * (clawt_fed_room_id()), created if it does not exist.  Its members are
 * @local and the remote sender `fleet:ALIAS:REMOTE`, so a message from
 * that sender reaches @local and nobody else, and @local's answer stays
 * in the room it was asked in.
 *
 * Returns: (transfer none) (nullable): the room, or %NULL when an id is
 *   not one
 */
ClawtRoom *clawt_room_manager_get_fed(ClawtRoomManager *self,
                                      const gchar      *alias,
                                      const gchar      *local,
                                      const gchar      *remote);

/**
 * clawt_room_manager_get_shared:
 * @self: a #ClawtRoomManager
 * @host: the fleet that shares the room
 * @room: its id there
 *
 * This fleet's mirror of a room another fleet shares with it
 * (clawt_fed_shared_room_id()), made if it is not there yet, with the
 * operator as its member.
 *
 * Returns: (transfer none) (nullable): the room, or %NULL when an id is
 *   not one
 */
ClawtRoom *clawt_room_manager_get_shared(ClawtRoomManager *self,
                                         const gchar      *host,
                                         const gchar      *room);

/**
 * clawt_room_manager_get_routine:
 * @self: a #ClawtRoomManager
 * @routine_id: which routine
 * @agent_id: the agent it runs against
 *
 * The room an isolated routine's runs happen in, making it if it is not
 * there.
 *
 * libreclaw keys a session on channel, room and sender, so a room of its
 * own with a sender of its own is a *session* of its own: a run no
 * longer inherits the last conversation's context, nor waits behind it.
 * Without one a routine is sent from `user` to the agent and lands in
 * the operator's room, from the operator's sender.
 *
 * The id is `routine:<id>`, with a colon for the same reason a direct
 * room's is: an agent or room id cannot contain one, so a room the
 * daemon owns can never collide with one somebody created.  That is also
 * why this exists rather than callers building the id and calling
 * clawt_room_manager_create(), which refuses a colon.
 *
 * One room per routine rather than per run.  A room per run would be
 * perfect isolation and no continuity at all, and continuity between a
 * routine's own runs is the thing worth having.
 *
 * Returns: (transfer none): the room
 */
ClawtRoom *clawt_room_manager_get_routine(ClawtRoomManager *self,
                                          const gchar      *routine_id,
                                          const gchar      *agent_id);

/**
 * clawt_room_manager_get_trigger:
 * @self: a #ClawtRoomManager
 * @trigger_id: which trigger
 * @agent_id: who runs it
 *
 * The room an isolated trigger's runs happen in.
 *
 * The same shape as clawt_room_manager_get_routine(), under a namespace
 * of its own: `trigger:<id>`. A shared prefix would put a trigger and a
 * routine of the same name in one room, and the symptom would be one
 * of them apparently answering the other's work.
 *
 * Returns: (transfer none): the room
 */
ClawtRoom *clawt_room_manager_get_trigger(ClawtRoomManager *self,
                                          const gchar      *trigger_id,
                                          const gchar      *agent_id);

/**
 * clawt_room_manager_get_inbox:
 * @self: a #ClawtRoomManager
 * @owner: `<agent>:<label>`, the inbox the room is for
 * @agent_id: whose inbox
 *
 * The room an inbox's wakes are delivered in: `inbox:<agent>:<label>`, a
 * session of its own, so mail neither lands in the operator's
 * conversation nor inherits it (since 0.79.0).  The sender is `inbox`,
 * a member, like a trigger's.
 *
 * Returns: (transfer none): the room
 */
ClawtRoom *clawt_room_manager_get_inbox(ClawtRoomManager *self,
                                        const gchar      *owner,
                                        const gchar      *agent_id);

/**
 * clawt_room_manager_get_rehearsal:
 * @self: a #ClawtRoomManager
 * @rehearsal_id: the rehearsal
 * @agent_id: the copy the work is given to
 *
 * The room a rehearsal's work is handed over in: `rehearsal:<id>`, whose
 * members are `rehearsal` -- the sender -- and the copy.  Nobody from
 * the live fleet is in it, so nothing said there reaches anybody but
 * the copy (VENTURE #148).
 *
 * Returns: (transfer none): the room
 *
 * Since: 0.82.0
 */
ClawtRoom *clawt_room_manager_get_rehearsal(ClawtRoomManager *self,
                                            const gchar      *rehearsal_id,
                                            const gchar      *agent_id);

/**
 * clawt_room_manager_get_skill_test:
 * @self: a #ClawtRoomManager
 * @skill: which skill is under test
 * @agent_id: who runs the test
 *
 * The room a skill's tests run in: `skill-test:<skill>`, a session of
 * its own, so a test neither inherits the operator's conversation nor
 * leaves its input in it (since 0.41.0).
 *
 * Returns: (transfer none): the room
 */
ClawtRoom *clawt_room_manager_get_skill_test(ClawtRoomManager *self,
                                             const gchar      *skill,
                                             const gchar      *agent_id);

/**
 * clawt_room_manager_task_room_id:
 * @task_id: a task id
 *
 * The id a task's own room has (`task:<id>`), without making one.  The
 * same reason clawt_room_manager_direct_id() exists: a client that
 * builds the id itself breaks when the format changes.
 *
 * Returns: (transfer full): the id
 */
gchar *clawt_room_manager_task_room_id(const gchar *task_id);

/**
 * clawt_room_manager_get_task:
 * @self: a #ClawtRoomManager
 * @task_id: which task
 * @delegator: who handed the work over
 * @assignee: who does it
 *
 * The room a task delegated with `thread: new` runs in, making it if it
 * is not there.  Its members are these two afterwards, whoever they were:
 * a task handed on takes its room along.
 *
 * libreclaw keys a session on channel, room and sender, so a room of
 * its own is a session of its own: the work does not inherit whatever
 * the pair last talked about, and does not queue behind it.  The sender
 * stays the delegator -- it is a peer's work, and the assignee is told
 * so -- and both are members, so the assignee's answer lands where the
 * delegator can read it and a reply delivered there reaches the one
 * agent waiting on it.
 *
 * Not a group (two members), owned by the daemon (`task:` holds a colon,
 * which no id somebody creates can), and held in memory like the
 * routine and trigger rooms: it lives as long as the daemon, as the task
 * itself does, and its transcript stays on disk after both are gone.
 *
 * Returns: (transfer none): the room
 */
ClawtRoom *clawt_room_manager_get_task(ClawtRoomManager *self,
                                       const gchar      *task_id,
                                       const gchar      *delegator,
                                       const gchar      *assignee);

/**
 * clawt_room_manager_get_incidents:
 * @self: a #ClawtRoomManager
 * @team: (nullable): the team, or %NULL for agents on no team
 * @recipient: (nullable): the agent reports in it go to, added as a
 *   member if it is not one already
 *
 * A team's "Problems to look at" room, making it if it is not there.
 *
 * The same shape as clawt_room_manager_get_routine(), under the
 * `incidents:` namespace (clawt_incident_room_id()), with the team set
 * so a client draws it under that team's heading.  The recipient is a
 * member because a report delivered into a room the reader is not in is
 * one its own tools cannot read back.
 *
 * Returns: (transfer none): the room
 */
ClawtRoom *clawt_room_manager_get_incidents(ClawtRoomManager *self,
                                            const gchar      *team,
                                            const gchar      *recipient);

/**
 * clawt_room_manager_list:
 * @self: a #ClawtRoomManager
 *
 * Returns: (transfer container) (element-type ClawtRoom): every room
 */
GPtrArray *clawt_room_manager_list(ClawtRoomManager *self);

/**
 * clawt_room_manager_remove:
 * @self: a #ClawtRoomManager
 * @room_id: the id
 *
 * Returns: %TRUE if a room was removed
 */
gboolean clawt_room_manager_remove(ClawtRoomManager *self,
                                   const gchar      *room_id);

/**
 * clawt_room_manager_rooms_for:
 * @self: a #ClawtRoomManager
 * @agent_id: an agent
 *
 * Returns: (transfer container) (element-type ClawtRoom): the rooms this
 *   agent is a member of
 */
GPtrArray *clawt_room_manager_rooms_for(ClawtRoomManager *self,
                                        const gchar      *agent_id);

/**
 * clawt_room_manager_load_direct:
 * @self: a #ClawtRoomManager
 *
 * Re-creates the direct rooms that have a transcript on disk.
 *
 * A direct room is made on demand by clawt_room_manager_get_direct(),
 * so after a restart one exists only once somebody sends a message
 * through it again -- which meant every conversation two agents had
 * ever had was missing from a listing until they spoke once more. The
 * transcripts were there the whole time; nothing had asked for them.
 *
 * Returns: how many were restored
 */
/**
 * clawt_room_manager_get_session:
 * @self: a #ClawtRoomManager
 * @agent: the agent the session is with
 * @sid: the session id, from clawt_generate_id()
 * @name: (nullable): the name, or %NULL for "New session"
 *
 * The room `session:<agent>:<sid>`, created if it does not exist.
 * Members are the operator (`user`) and @agent.  clawt_is_valid_id()
 * rejects a colon, so clawt_room_manager_create() cannot make one of
 * these; this is the path that does.
 *
 * Returns: (transfer none) (nullable): the room, or %NULL when @agent
 *   or @sid is empty or contains a colon
 *
 * Since: 0.82.0
 */
ClawtRoom *clawt_room_manager_get_session(ClawtRoomManager *self,
                                          const gchar      *agent,
                                          const gchar      *sid,
                                          const gchar      *name);

/**
 * clawt_room_manager_forget:
 * @self: a #ClawtRoomManager
 * @room_id: the room
 *
 * clawt_room_manager_remove() and then the transcript file.  For a
 * session the operator deleted.  A missing file is not an error.
 *
 * Returns: %TRUE if the room was in the manager
 *
 * Since: 0.82.0
 */
gboolean clawt_room_manager_forget(ClawtRoomManager *self,
                                   const gchar      *room_id);

guint clawt_room_manager_load_direct(ClawtRoomManager *self);

/**
 * clawt_room_manager_flush:
 * @self: a #ClawtRoomManager
 *
 * Waits until every transcript line already appended is on disk: lines
 * are appended on the store writer (VENTURE #416).  Blocks; for teardown
 * and tests.
 *
 * Returns: how many rooms had to be rewritten -- always 0
 */
guint clawt_room_manager_flush(ClawtRoomManager *self);

G_END_DECLS
