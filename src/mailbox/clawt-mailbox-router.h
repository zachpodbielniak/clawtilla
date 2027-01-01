/*
 * clawt-mailbox-router.h - Getting a message to the right mailboxes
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
#include "agent/clawt-agent-manager.h"
#include "chat/clawt-loop-guard.h"
#include "chat/clawt-message.h"
#include "chat/clawt-room-manager.h"
#include "core/clawt-event-bus.h"
#include "link/clawt-link.h"
#include "mailbox/clawt-mailbox-item.h"
#include "memory/clawt-transcript-index.h"

G_BEGIN_DECLS

#define CLAWT_TYPE_MAILBOX_ROUTER (clawt_mailbox_router_get_type())

G_DECLARE_FINAL_TYPE(ClawtMailboxRouter, clawt_mailbox_router, CLAWT,
                     MAILBOX_ROUTER, GObject)

/**
 * clawt_mailbox_router_check_daily_budget:
 * @self: a #ClawtMailboxRouter
 * @agent_id: recipient whose next delivery is being admitted
 * @now: current Unix seconds (converted to the local calendar day)
 * @error: (out) (optional): refusal or accounting error
 *
 * Checks persisted usage, including reset archives, by reading every
 * figure from the ledgers on the calling thread. A failed read refuses.
 * Already admitted requests reserve no estimated cost and may overshoot.
 * Publishes spending.limit-reached once per scope/day per router.
 *
 * Synchronous: it reads the ledgers on the calling thread. For tests and
 * tools only -- never call it from the daemon's main context. Nothing in
 * the daemon does: the router's own sends and deliveries answer from
 * figures read on a worker once the daemon tracks the day's spend
 * (clawt_mailbox_router_track_daily_spend()). The read here fills the
 * same in-memory figures and is judged by the same code those use, so
 * a call is a direct test of the tracked path's rule.
 *
 * Returns: %TRUE when both the fleet and recipient are below their caps
 */
gboolean clawt_mailbox_router_check_daily_budget(ClawtMailboxRouter *self,
                                                const gchar *agent_id,
                                                gint64 now,
                                                GError **error);

/**
 * clawt_mailbox_router_spend_since: (skip)
 * @config: the fleet configuration
 * @agent_id: whose spending
 * @since: Unix seconds to count from
 * @out_micros: (out): what it spent since then, in micro-dollars
 * @error: (out) (optional): why it could not be read
 *
 * The figure clawt_mailbox_router_check_daily_budget() holds an agent
 * to: its recorded turns, its conversation-reset archives and its paid
 * media, from @since.  The usage condition leaf reads the same number,
 * so "the fleet spent more than $X today" and the daily cap agree.  A
 * database that cannot be read is an error, not zero.
 *
 * Returns: %TRUE with @out_micros set
 */
gboolean clawt_mailbox_router_spend_since(ClawtConfig  *config,
                                          const gchar  *agent_id,
                                          gint64        since,
                                          gint64       *out_micros,
                                          GError      **error);

/**
 * clawt_mailbox_router_spend_since_dir: (skip)
 * @state_dir: (nullable): the agent's state directory
 * @since: Unix seconds to count from
 * @credit_micros: what one Meshy credit costs
 *   (`orchestration.meshy_credit_micros`)
 * @out_micros: (out): what it spent since then, in micro-dollars
 * @error: (out) (optional): why it could not be read
 *
 * clawt_mailbox_router_spend_since() with the configuration already
 * looked up, so it can run on a worker thread: it reads the disk and
 * nothing else.  A %NULL @state_dir is an error.
 *
 * Returns: %TRUE with @out_micros set
 *
 * Since: 0.86.0
 */
gboolean clawt_mailbox_router_spend_since_dir(const gchar  *state_dir,
                                              gint64        since,
                                              gint64        credit_micros,
                                              gint64       *out_micros,
                                              GError      **error);

/**
 * clawt_mailbox_router_track_daily_spend:
 * @self: a #ClawtMailboxRouter
 * @context: (nullable): where the reads land, or %NULL for the
 *   thread-default context of the caller
 *
 * Holds the daily caps to figures kept in memory instead of reading the
 * ledgers on every send and delivery.  Each agent's spend today is read
 * on a worker -- at once for every agent when a cap is set, and again
 * after clawt_mailbox_router_note_spend(), at local midnight, and when a
 * check finds a figure missing or failed -- and lands on @context.
 *
 * Until an agent's figure has landed, and while a newer read of it is
 * out, a message to it is admitted (queued) but not delivered: the
 * drain holds it, and the read's landing drains it again.  A cap the
 * figures already reach refuses at once, since a read can only raise
 * them.  A read that failed refuses, as a failed direct read does.  So
 * the cap refuses at exactly the totals a direct read would, and nothing
 * is delivered on a figure that might be short.
 *
 * Since: 0.86.0
 */
void clawt_mailbox_router_track_daily_spend(ClawtMailboxRouter *self,
                                            GMainContext       *context);

/**
 * clawt_mailbox_router_note_spend:
 * @self: a #ClawtMailboxRouter
 * @agent_id: (nullable): an agent that may have spent something
 *
 * Says @agent_id may have spent something -- a turn was drained, a media
 * job recorded -- so its figure is read again on a worker (when a daily
 * cap is set; otherwise it is only marked stale).  Nothing on an
 * untracked router.
 *
 * Since: 0.86.0
 */
void clawt_mailbox_router_note_spend(ClawtMailboxRouter *self,
                                     const gchar        *agent_id);

/**
 * clawt_mailbox_router_note_removed:
 * @self: a #ClawtMailboxRouter
 *
 * Says the files of an agent no longer in the fleet have moved or gone, so
 * what agents that are gone spent today is read again.  It counts towards
 * the fleet's daily cap: a helper that was removed has still been paid
 * for.
 */
void clawt_mailbox_router_note_removed(ClawtMailboxRouter *self);

/**
 * clawt_mailbox_router_get_daily_spend:
 * @self: a #ClawtMailboxRouter
 * @agent_id: an agent
 * @out_micros: (out) (optional): its spend today, in micro-dollars
 *
 * The figure the daily caps hold @agent_id to, from memory.
 *
 * Returns: %TRUE when there is one and no newer read is out
 *
 * Since: 0.86.0
 */
gboolean clawt_mailbox_router_get_daily_spend(ClawtMailboxRouter *self,
                                              const gchar        *agent_id,
                                              gint64             *out_micros);

/**
 * clawt_mailbox_router_new:
 * @agents: (transfer none): the fleet
 * @rooms: (transfer none): the rooms
 * @guard: (transfer none) (nullable): loop safety, or %NULL for none
 *
 * Returns: (transfer full): a new #ClawtMailboxRouter
 */
ClawtMailboxRouter *clawt_mailbox_router_new(ClawtAgentManager *agents,
                                             ClawtRoomManager  *rooms,
                                             ClawtLoopGuard    *guard);

/**
 * clawt_mailbox_router_set_event_bus:
 * @self: a #ClawtMailboxRouter
 * @bus: (transfer none) (nullable): where to publish delivery events
 */
void clawt_mailbox_router_set_event_bus(ClawtMailboxRouter *self,
                                        ClawtEventBus      *bus);

/**
 * clawt_mailbox_router_set_task_manager:
 * @self: a #ClawtMailboxRouter
 * @tasks: (nullable) (transfer none): the fleet's tasks
 *
 * Lets the steer policy ask who delegated the task a running turn is on
 * (see clawt_steer_decide()).  Without it a delivery steers under
 * `delegator` only when its sender is the agent the turn is answering.
 *
 * Since: 0.28.0
 */
void clawt_mailbox_router_set_task_manager(ClawtMailboxRouter *self,
                                           ClawtTaskManager   *tasks);

/**
 * ClawtMailboxRouterClockFunc:
 * @user_data: what was passed with the function
 *
 * Returns: the time now, as a Unix time in seconds
 */
typedef gint64 (*ClawtMailboxRouterClockFunc)(gpointer user_data);

/**
 * clawt_mailbox_router_set_clock:
 * @self: a #ClawtMailboxRouter
 * @func: (nullable) (scope forever): the clock, or %NULL for the real one
 * @user_data: passed to @func
 *
 * The clock the notice digest reads (`mailbox.digest_seconds`), the
 * fresh session's minimum gap (`session.fresh_min_seconds`), its wait for a
 * busy channel, and the day a notice about expired messages is of.  For tests;
 * the daemon leaves the real one.
 */
void clawt_mailbox_router_set_clock(ClawtMailboxRouter          *self,
                                    ClawtMailboxRouterClockFunc  func,
                                    gpointer                     user_data);

/**
 * ClawtMailboxRouterFreshSessionFunc:
 * @router: the router
 * @agent_id: the agent whose session is to be dropped
 * @user_data: what was passed with the function
 *
 * Drops @agent_id's session and starts the agent again with none.  Call
 * clawt_mailbox_router_fresh_session_done() when that is over, whether
 * or not it worked: until then nothing is delivered to the agent.
 */
typedef void (*ClawtMailboxRouterFreshSessionFunc)(ClawtMailboxRouter *router,
                                                   const gchar        *agent_id,
                                                   gpointer            user_data);

/**
 * clawt_mailbox_router_set_fresh_session_func:
 * @self: a #ClawtMailboxRouter
 * @func: (nullable) (scope forever): what drops a session, or %NULL for never
 * @user_data: passed to @func
 *
 * How an agent with `session.fresh_on_task` gets a fresh session when a
 * new task reaches it.  The router decides when; @func does it.  Without
 * one a new task goes to the session there is.
 */
void clawt_mailbox_router_set_fresh_session_func(
	ClawtMailboxRouter                 *self,
	ClawtMailboxRouterFreshSessionFunc  func,
	gpointer                            user_data);

/**
 * ClawtMailboxRouterPrefaceFunc:
 * @router: the router
 * @agent_id: the agent a delivery is going to
 * @room_id: the room it belongs to
 * @consume: %FALSE to ask for the preface, %TRUE to say it was delivered
 * @user_data: what was passed with the function
 *
 * A one-off block of text to put in front of the next delivery into
 * @room_id -- a forked session's replayed history (VENTURE #152).  The
 * router asks with @consume %FALSE while it builds the delivery, and
 * calls again with %TRUE once the link took it, so a delivery the link
 * refused carries the preface again when it is retried.
 *
 * Returns: (transfer full) (nullable): the preface, or %NULL for none;
 *   ignored when @consume is %TRUE
 *
 * Since: 0.82.0
 */
typedef gchar *(*ClawtMailboxRouterPrefaceFunc)(ClawtMailboxRouter *router,
                                                const gchar        *agent_id,
                                                const gchar        *room_id,
                                                gboolean            consume,
                                                gpointer            user_data);

/**
 * clawt_mailbox_router_set_preface_func:
 * @self: a #ClawtMailboxRouter
 * @func: (nullable) (scope forever): the preface source, or %NULL for none
 * @user_data: passed to @func
 *
 * Since: 0.82.0
 */
void clawt_mailbox_router_set_preface_func(
	ClawtMailboxRouter            *self,
	ClawtMailboxRouterPrefaceFunc  func,
	gpointer                       user_data);

/**
 * ClawtMailboxRouterTaskFunc:
 * @router: the router
 * @task_id: a task
 * @user_data: what was passed with the function
 *
 * A yes-or-no question about @task_id.
 *
 * Returns: %TRUE for yes
 */
typedef gboolean (*ClawtMailboxRouterTaskFunc)(ClawtMailboxRouter *router,
                                               const gchar        *task_id,
                                               gpointer            user_data);

/**
 * clawt_mailbox_router_set_scheduled_task_func:
 * @self: a #ClawtMailboxRouter
 * @func: (nullable) (scope forever): whether a task is a routine or
 *   trigger run, or %NULL to treat every task as asked for
 * @user_data: passed to @func
 *
 * Tells the router which tasks a routine or a trigger made.  Such a task
 * never gives its assignee a fresh session (`session.fresh_on_task`): a
 * routine on a five-minute schedule would otherwise drop the session
 * every five minutes.  The task is delivered as any other.
 */
void clawt_mailbox_router_set_scheduled_task_func(
	ClawtMailboxRouter         *self,
	ClawtMailboxRouterTaskFunc  func,
	gpointer                    user_data);

/**
 * ClawtMailboxRouterTaskScopeFunc:
 * @router: the router
 * @agent_id: the agent the turn is delivered to
 * @task_id: the agent's own task, not finished, that the turn belongs to
 * @user_data: what was passed with the function
 *
 * The cgroup @task_id's turns are to start their AI CLI in, made if it
 * does not exist yet.  Asked only for an agent whose link said it starts
 * a turn there (clawt_link_get_can_task_scope()).
 *
 * Returns: (transfer full) (nullable): the cgroup directory, or %NULL to
 *   run the turn where the agent is.  A func that calls
 *   clawt_mailbox_router_defer_scope() and returns %NULL holds this
 *   delivery until the directory exists or has failed.  The router
 *   puts the leased item back and does not acknowledge it.
 *
 * Since: 0.84.0
 */
typedef gchar *(*ClawtMailboxRouterTaskScopeFunc)(ClawtMailboxRouter *router,
                                                  const gchar        *agent_id,
                                                  const gchar        *task_id,
                                                  gpointer            user_data);

/**
 * clawt_mailbox_router_set_task_scope_func:
 * @self: a #ClawtMailboxRouter
 * @func: (nullable) (scope forever): the cgroup a task's turns start
 *   in, or %NULL to start every turn where the agent is
 * @user_data: passed to @func
 *
 * A delivery that starts a turn of the recipient's own task -- the task
 * exists, the recipient is its assignee and it has not finished -- names
 * the task on the wire, and the agent runs the turn with
 * `CLAWTILLA_TASK_ID` set to it.  With @func it also names the cgroup the
 * turn starts in.  Every other delivery names neither: a result notice
 * about a task the recipient delegated is the delegator's turn, not the
 * task's.
 *
 * Since: 0.84.0
 */
void clawt_mailbox_router_set_task_scope_func(
	ClawtMailboxRouter              *self,
	ClawtMailboxRouterTaskScopeFunc  func,
	gpointer                         user_data);

/**
 * clawt_mailbox_router_defer_scope:
 * @self: a #ClawtMailboxRouter
 *
 * Holds the delivery whose scope func is running.  The func returns
 * %NULL.  The router does not acknowledge the item.  When the room's
 * directory is also still being made, the lease stays in the held
 * table.  Otherwise the lease goes back to the mailbox, and a held
 * copy of that agent is dropped so the mailbox's redelivery is the
 * only one.  The drain stops.  The func's later callback drains again.
 *
 * Since: 0.86.1
 */
void clawt_mailbox_router_defer_scope(ClawtMailboxRouter *self);

/**
 * CLAWT_MAILBOX_ROUTER_HOLD_SECONDS:
 *
 * How long the router holds a leased item whose room's directory is
 * still being made -- well inside the mailbox's lease (300 s by
 * default), so the item is never handed over twice.
 *
 * Since: 0.86.0
 */
#define CLAWT_MAILBOX_ROUTER_HOLD_SECONDS (60)

/**
 * ClawtMailboxRouterSessionDirFunc:
 * @router: the router
 * @agent_id: the agent the turn is delivered to
 * @room_id: the room the turn is in
 * @out_pending: (out): set to %TRUE when the directory is still being
 *   made, and the delivery must wait for it
 * @user_data: what was passed with the function
 *
 * @room_id's own directory for @agent_id (VENTURE #213), asked before
 * each turn is delivered.  The function never touches the disk: it
 * answers from what it knows, and when it does not know yet it starts
 * the work elsewhere, says @out_pending, and drains @agent_id again
 * (clawt_mailbox_router_drain()) once the answer is in.
 *
 * Returns: (transfer full) (nullable): the directory, or %NULL for a turn
 *   with none -- the feature is off, or the directory could not be made
 *
 * Since: 0.86.0
 */
typedef gchar *(*ClawtMailboxRouterSessionDirFunc)(ClawtMailboxRouter *router,
                                                   const gchar        *agent_id,
                                                   const gchar        *room_id,
                                                   gboolean           *out_pending,
                                                   gpointer            user_data);

/**
 * ClawtMailboxRouterShapeFunc:
 * @router: the router
 * @agent_id: whose turn it will be
 * @room_id: the room it is in
 * @item: (nullable): the delivery, or %NULL for several folded into one
 * @user_data: data given with the function
 *
 * Returns: (transfer full) (nullable): how the turn is to be run, or
 *   %NULL for as any other
 *
 * Since: 0.107.0
 */
typedef ClawtTurnShape *(*ClawtMailboxRouterShapeFunc)(ClawtMailboxRouter *router,
                                                       const gchar        *agent_id,
                                                       const gchar        *room_id,
                                                       ClawtMailboxItem   *item,
                                                       gpointer            user_data);

/**
 * clawt_mailbox_router_set_shape_func:
 * @self: a #ClawtMailboxRouter
 * @func: (nullable) (scope forever): asked before each delivery how its
 *   turn is to be run
 * @user_data: passed to @func
 *
 * Asked at the delivery and kept nowhere: a call's words delivered after
 * the call has ended are an ordinary message.
 *
 * Since: 0.107.0
 */
void clawt_mailbox_router_set_shape_func(ClawtMailboxRouter          *self,
                                         ClawtMailboxRouterShapeFunc  func,
                                         gpointer                     user_data);

/**
 * clawt_mailbox_router_set_session_dir_func:
 * @self: a #ClawtMailboxRouter
 * @func: (nullable) (scope forever): the room's directory, or %NULL for
 *   deliveries that name none
 * @user_data: passed to @func
 *
 * With @func, every delivery names its room's directory on the wire, and
 * a turn whose directory is still being made waits for it: the item is
 * leased and held by the router, nothing more is delivered to that
 * agent, and the drain @func asks for when the directory is there hands
 * it over first.  A held item whose link has changed since, or that was
 * held for longer than %CLAWT_MAILBOX_ROUTER_HOLD_SECONDS, is let go
 * instead: its lease runs out and the mailbox hands it over again.
 *
 * Since: 0.86.0
 */
void clawt_mailbox_router_set_session_dir_func(
	ClawtMailboxRouter               *self,
	ClawtMailboxRouterSessionDirFunc  func,
	gpointer                          user_data);

/**
 * ClawtMailboxRouterFenceFunc:
 * @router: the router
 * @sender: (nullable): who sends: an agent id, `user`, the daemon's
 *   own sender, or %NULL
 * @recipient: the agent the message would be queued for
 * @task_id: (nullable): the task the message is about, if it names one
 * @user_data: what was passed with the function
 *
 * Whether @recipient may be handed a message from @sender about
 * @task_id.  The daemon's answer for a rehearsal's edge (VENTURE #148):
 * a copy's message never reaches a live agent, and a live agent's never
 * reaches a copy.
 *
 * Returns: (transfer full) (nullable): why it may not, or %NULL when
 *   it may
 */
typedef gchar *(*ClawtMailboxRouterFenceFunc)(ClawtMailboxRouter *router,
                                              const gchar        *sender,
                                              const gchar        *recipient,
                                              const gchar        *task_id,
                                              gpointer            user_data);

/**
 * clawt_mailbox_router_set_fence_func:
 * @self: a #ClawtMailboxRouter
 * @func: (nullable) (scope forever): the fence, or %NULL for none
 * @user_data: passed to @func
 *
 * One test every recipient of every message passes before anything of
 * it is written.  A recipient @func refuses is skipped and the rest of
 * the room still hears it; when that leaves nobody, the whole send is
 * refused with %CLAWT_ERROR_PERMISSION_DENIED and nothing is recorded or
 * queued.
 * Every message an agent receives goes through clawt_mailbox_router_send(),
 * so this is the one door a send the daemon makes on somebody's behalf
 * -- a question for the party a task waits on, a notice, an answer --
 * cannot go round.
 */
void clawt_mailbox_router_set_fence_func(
	ClawtMailboxRouter          *self,
	ClawtMailboxRouterFenceFunc  func,
	gpointer                     user_data);

/**
 * ClawtMailboxRouterRoomFenceFunc:
 * @router: the router
 * @sender: (nullable): who sends: an agent id, `user`, the daemon's
 *   own sender, or %NULL
 * @room: the room the message resolved to
 * @user_data: what was passed with the function
 *
 * Whether a message from @sender may be recorded in @room at all.  The
 * per-recipient fence keeps a message from being *queued* for somebody;
 * a room's history is read by every member in its catch-up whether a
 * message was queued for them or not, and outlives whatever sent it.
 * The daemon's answer for a rehearsal (VENTURE #148, round 3): a copy's
 * post is never recorded in a room a live agent is a member of.
 *
 * Returns: (transfer full) (nullable): why it may not, or %NULL when
 *   it may
 */
typedef gchar *(*ClawtMailboxRouterRoomFenceFunc)(ClawtMailboxRouter *router,
                                                  const gchar        *sender,
                                                  ClawtRoom          *room,
                                                  gpointer            user_data);

/**
 * clawt_mailbox_router_set_room_fence_func:
 * @self: a #ClawtMailboxRouter
 * @func: (nullable) (scope forever): the room fence, or %NULL for none
 * @user_data: passed to @func
 *
 * Asked once per message, after the per-recipient fence and before
 * anything is recorded, charged or queued.  A refusal refuses the whole
 * send with %CLAWT_ERROR_PERMISSION_DENIED: nothing is written to the
 * room, whoever it would have reached.
 */
void clawt_mailbox_router_set_room_fence_func(
	ClawtMailboxRouter              *self,
	ClawtMailboxRouterRoomFenceFunc  func,
	gpointer                         user_data);

/**
 * clawt_mailbox_router_get_seen_task_count:
 * @self: a #ClawtMailboxRouter
 * @agent_id: an agent
 *
 * How many of @agent_id's tasks the router remembers having delivered,
 * for the fresh session's "new task" test.  Finished tasks are dropped
 * as new ones arrive, so this stays near the agent's open tasks.  For
 * tests.
 *
 * Returns: the count
 */
guint clawt_mailbox_router_get_seen_task_count(ClawtMailboxRouter *self,
                                               const gchar        *agent_id);

/**
 * clawt_mailbox_router_fresh_session_done:
 * @self: a #ClawtMailboxRouter
 * @agent_id: the agent whose session was dropped
 *
 * Ends the hold a fresh session put on @agent_id's deliveries and drains
 * its mailbox.  The first delivery after it opens with the session brief
 * (clawt_session_brief_compose()).
 */
void clawt_mailbox_router_fresh_session_done(ClawtMailboxRouter *self,
                                             const gchar        *agent_id);

/**
 * ClawtMailboxRouterSessionStartFunc:
 * @router: the router
 * @agent_id: the agent whose session just had its first turn
 * @started_at: when, as a Unix time on the router's clock
 * @generation: the agent's session generation it belongs to
 *   (clawt_mailbox_router_get_session_generation())
 * @user_data: what was passed with the function
 *
 * Told once per session, when the first delivery of a session reaches
 * the agent: the moment its age (`session.max_age_minutes`) is counted
 * from.  Called on the router's thread; whoever keeps the time on disk
 * must do the write somewhere else, and hands back what it kept with
 * clawt_mailbox_router_restore_session_started().
 *
 * Since: 0.86.0
 */
typedef void (*ClawtMailboxRouterSessionStartFunc)(ClawtMailboxRouter *router,
                                                   const gchar        *agent_id,
                                                   gint64              started_at,
                                                   guint               generation,
                                                   gpointer            user_data);

/**
 * clawt_mailbox_router_set_session_start_func:
 * @self: a #ClawtMailboxRouter
 * @func: (nullable) (scope forever): told when a session has its first
 *   turn, or %NULL to tell nobody
 * @user_data: passed to @func
 *
 * How the daemon learns when each agent's session started, so that the
 * age survives a restart (VENTURE #225).
 *
 * Since: 0.86.0
 */
void clawt_mailbox_router_set_session_start_func(
	ClawtMailboxRouter                 *self,
	ClawtMailboxRouterSessionStartFunc  func,
	gpointer                            user_data);

/**
 * clawt_mailbox_router_get_session_started:
 * @self: a #ClawtMailboxRouter
 * @agent_id: an agent
 *
 * When @agent_id's current session had its first turn, as the router
 * knows it: recorded at that delivery, or restored from the disk after a
 * restart.  0 when it has had no turn since its last fresh session, or
 * the router has not heard yet.
 *
 * Returns: a Unix time, or 0
 *
 * Since: 0.86.0
 */
gint64 clawt_mailbox_router_get_session_started(ClawtMailboxRouter *self,
                                                const gchar        *agent_id);

/**
 * clawt_mailbox_router_get_session_generation:
 * @self: a #ClawtMailboxRouter
 * @agent_id: an agent
 *
 * A count of @agent_id's fresh sessions since this router was made,
 * whatever asked for them.  A start time read from the disk is taken
 * only for the generation it was asked for: one that lands after a
 * fresh session belongs to the session that was dropped.
 *
 * Returns: the generation, 0 before the first fresh session
 *
 * Since: 0.86.0
 */
guint clawt_mailbox_router_get_session_generation(ClawtMailboxRouter *self,
                                                  const gchar        *agent_id);

/**
 * clawt_mailbox_router_restore_session_started:
 * @self: a #ClawtMailboxRouter
 * @agent_id: an agent
 * @started_at: when its session started, as kept on the disk
 * @generation: the generation the value was read or written for
 *
 * Takes a session's start time back from the disk.  Ignored when
 * @generation is no longer the agent's (a fresh session came between)
 * or @started_at is not positive; otherwise the older of it and the one
 * the router has wins, so a first turn recorded just after a restart,
 * before the disk was read, does not make an old session young again.
 *
 * Returns: %TRUE when the router's time changed
 *
 * Since: 0.86.0
 */
gboolean clawt_mailbox_router_restore_session_started(
	ClawtMailboxRouter *self,
	const gchar        *agent_id,
	gint64              started_at,
	guint               generation);

/**
 * clawt_mailbox_router_set_transcript_index:
 * @self: a #ClawtMailboxRouter
 * @index: (transfer none) (nullable): where to record what was said, or
 *   %NULL to record nothing
 *
 * Gives the router somewhere to index every message it routes.
 *
 * Here rather than at either end of the wire, for the reason the
 * `message` event is published here: this is the only place that knows
 * which *room* a message ended up in.  An index fed from the link
 * handler would file every direct message under the agent id it was
 * addressed to, and a recall filtered by room would then match nothing.
 *
 * A failure to index is a warning, never a failed send.  A full disk
 * should cost the fleet its search, not its conversation.
 */
void clawt_mailbox_router_set_transcript_index(ClawtMailboxRouter   *self,
                                               ClawtTranscriptIndex *index);

/**
 * clawt_mailbox_router_set_max_message_bytes:
 * @self: a #ClawtMailboxRouter
 * @max_bytes: the largest body clawt_mailbox_router_send() accepts, or 0
 *   for no limit
 *
 * orchestration.max_message_bytes, set by the daemon at start and on
 * every reload.
 *
 * Since: 0.92.2
 */
void clawt_mailbox_router_set_max_message_bytes(ClawtMailboxRouter *self,
                                                gsize               max_bytes);

/**
 * clawt_mailbox_router_get_max_message_bytes:
 * @self: a #ClawtMailboxRouter
 *
 * Returns: the largest body clawt_mailbox_router_send() accepts, or 0
 *
 * Since: 0.92.2
 */
gsize clawt_mailbox_router_get_max_message_bytes(ClawtMailboxRouter *self);

/**
 * clawt_mailbox_router_send:
 * @self: a #ClawtMailboxRouter
 * @message: (transfer none): the message; its room id names the destination
 * @error: (out) (optional): return location for a #GError
 *
 * Enqueues @message into every recipient's mailbox.
 *
 * The destination may be a room id or an agent id; an agent id is treated
 * as the direct room between sender and recipient, so there is one path
 * rather than two.
 *
 * Loop safety is applied here, before anything is enqueued.  Refusing at
 * the source is what stops a runaway fan-out: checking at delivery time
 * would already have written the messages.
 *
 * 0 is a success that woke nobody: a remark in a room that wakes only
 * members it mentions, a mention held back by its thread's round, a room
 * with no other agent in it.  A message that was for somebody and that
 * no mailbox took -- full, or its file could not be opened -- is a
 * refusal, whose @error names the agent and the reason; one that some of
 * its recipients took is a success, marked with who did not get it.
 *
 * Returns: how many mailboxes it was queued into, or -1 on refusal
 */
gint clawt_mailbox_router_send(ClawtMailboxRouter  *self,
                               ClawtMessage        *message,
                               GError             **error);

/**
 * clawt_mailbox_router_record:
 * @self: a #ClawtMailboxRouter
 * @message: (transfer none): the message; its room id names the destination
 * @error: (out) (optional): return location for a #GError
 *
 * Puts @message on the record -- the room's transcript, the recall
 * index, and one `message` event -- without queueing it into any
 * mailbox and without starting any turn.  What an assignee's session
 * says mid-turn in a task's thread goes through here: a progress note
 * every few minutes is worth seeing in the room and worth finding
 * later, and it is not worth a model turn from the delegator each time,
 * which is what routing it cost -- four wasted turns over one
 * twenty-minute task.
 *
 * Returns: %TRUE if the message was recorded
 */
gboolean clawt_mailbox_router_record(ClawtMailboxRouter  *self,
                                     ClawtMessage        *message,
                                     GError             **error);

/**
 * clawt_mailbox_router_send_to:
 * @self: a #ClawtMailboxRouter
 * @from: the sending agent, or "user" for a person
 * @target: a room id or an agent id
 * @body: what to say
 * @task_id: (nullable): the task this belongs to
 * @depth: how many hops the message has already travelled
 * @error: (out) (optional): return location for a #GError
 *
 * Convenience wrapper around clawt_mailbox_router_send(), at
 * %CLAWT_PRIORITY_NORMAL.
 *
 * Returns: how many mailboxes it was queued into, or -1 on refusal
 */
gint clawt_mailbox_router_send_to(ClawtMailboxRouter  *self,
                                  const gchar         *from,
                                  const gchar         *target,
                                  const gchar         *body,
                                  const gchar         *task_id,
                                  gint                 depth,
                                  GError             **error);

/**
 * clawt_mailbox_router_send_brief:
 * @self: a #ClawtMailboxRouter
 * @from: the sender, as for clawt_mailbox_router_send_to()
 * @target: a room id or an agent id
 * @body: the work
 * @task: the task it is the brief of
 * @error: (out) (optional): return location for a #GError
 *
 * clawt_mailbox_router_send_to() at depth 0, for the message that hands
 * @task to its assignee (clawt_message_set_brief()).
 *
 * Returns: how many mailboxes it was queued into, or -1 on refusal
 *
 * Since: 0.106.0
 */
gint clawt_mailbox_router_send_brief(ClawtMailboxRouter  *self,
                                     const gchar         *from,
                                     const gchar         *target,
                                     const gchar         *body,
                                     ClawtTask           *task,
                                     GError             **error);

/**
 * clawt_mailbox_router_send_to_model:
 * @self: a #ClawtMailboxRouter
 * @from: the sender, as for clawt_mailbox_router_send_to()
 * @target: a room id or an agent id
 * @body: what to say
 * @task_id: (nullable): the task this belongs to
 * @model: (nullable): the model the receiving turn runs on, or %NULL
 *   (or "") for the agent's own
 * @error: (out) (optional): return location for a #GError
 *
 * clawt_mailbox_router_send_to() at depth 0 and the normal band, for a
 * routine or a delegation that names a model for its turn.
 *
 * Returns: how many mailboxes it was queued into, or -1 on refusal
 */
gint clawt_mailbox_router_send_to_model(ClawtMailboxRouter  *self,
                                        const gchar         *from,
                                        const gchar         *target,
                                        const gchar         *body,
                                        const gchar         *task_id,
                                        const gchar         *model,
                                        GError             **error);

/**
 * clawt_mailbox_router_send_to_full:
 * @self: a #ClawtMailboxRouter
 * @from: the sending agent, or "user" for a person
 * @target: a room id or an agent id
 * @body: what to say
 * @task_id: (nullable): the task this belongs to
 * @depth: how many hops the message has already travelled
 * @priority: the band to queue at
 * @error: (out) (optional): return location for a #GError
 *
 * clawt_mailbox_router_send_to() with the delivery band named.
 *
 * A separate entry point rather than a seventh argument on the wrapper,
 * because @depth and @priority are adjacent small integers with nothing
 * between them: the literal `0` at one of these call sites has already
 * once been read as a priority when it was a depth, and %CLAWT_PRIORITY_LOW
 * is 0 -- so that misreading posts at the band `drop-oldest` sheds
 * first, which is the opposite of what a sender reaching for a band
 * wants.  A caller that means a band has to say so by name; the seven
 * callers that do not are unchanged and cannot pass one by accident.
 *
 * Returns: how many mailboxes it was queued into, or -1 on refusal
 */
/**
 * clawt_mailbox_router_note:
 * @self: a #ClawtMailboxRouter
 * @target: an agent id, or a room id
 * @body: what to say
 * @error: (out) (optional): return location for a #GError
 *
 * Writes a line into a conversation and delivers it to **nobody**.
 *
 * The daemon has things to say that belong in the transcript and must
 * not cost a turn: that a wedged turn was stopped, that an exchange was
 * ended because it was going in circles. Sending those as ordinary
 * messages would hand the agent a fresh turn -- which for a turn that
 * was just interrupted is the opposite of what was wanted, and for a
 * stalled exchange is the loop starting again.
 *
 * It appends to the room and publishes the same `message` event every
 * other line does, so both clients draw it without knowing it is
 * special, and the sender is `clawtilla` so a reader can see who is
 * speaking.
 *
 * Returns: %TRUE if the note was written
 */
gboolean clawt_mailbox_router_note(ClawtMailboxRouter  *self,
                                   const gchar         *target,
                                   const gchar         *body,
                                   GError             **error);

/**
 * clawt_mailbox_router_supersede_assignment:
 * @self: a #ClawtMailboxRouter
 * @agent_id: the assignee
 * @task: the task it is about to be given again
 *
 * Takes back the deliveries of @task that @agent_id has not been handed
 * yet: its brief, and nothing else that waits about it.  For whoever gives
 * the work again, before it does.
 *
 * Returns: how many were taken back
 *
 * Since: 0.106.0
 */
guint clawt_mailbox_router_supersede_assignment(ClawtMailboxRouter *self,
                                                const gchar        *agent_id,
                                                ClawtTask          *task);

gint clawt_mailbox_router_send_to_full(ClawtMailboxRouter  *self,
                                       const gchar         *from,
                                       const gchar         *target,
                                       const gchar         *body,
                                       const gchar         *task_id,
                                       gint                 depth,
                                       ClawtPriority        priority,
                                       GError             **error);

/**
 * clawt_mailbox_router_drain:
 * @self: a #ClawtMailboxRouter
 * @agent_id: the agent to deliver to
 *
 * Hands as much of an agent's queue as it will take to its link.
 *
 * Stops at the first item that cannot be delivered and leaves the rest
 * pending, so a link that drops halfway through loses nothing and resumes
 * in order rather than skipping ahead.
 *
 * Returns: how many items were delivered
 */
guint clawt_mailbox_router_drain(ClawtMailboxRouter *self,
                                 const gchar        *agent_id);

/**
 * clawt_mailbox_router_turn_acts:
 * @self: a #ClawtMailboxRouter
 * @agent_id: (nullable): the agent whose turn did something
 *
 * Hands over what was said about the agent's task between a delivery and
 * the turn it starts.  Before the turn there is nothing to steer into,
 * and its first moments refuse a steer, so the daemon calls this when a
 * turn first does something.  Cheap when nothing waits for that.
 *
 * Since: 0.111.0
 */
void  clawt_mailbox_router_turn_acts(ClawtMailboxRouter *self,
                                     const gchar        *agent_id);

/**
 * clawt_mailbox_router_add_ack_note:
 * @self: a #ClawtMailboxRouter
 * @agent_id: the agent whose next turn it opens
 * @line: one line, from clawt_ack_check_note()
 *
 * Folds an acknowledgement that was recorded instead of delivered into
 * @agent_id's next delivery, as a line at the top of it.  Never dropped
 * silently: the agent that asked is told on its next turn that the
 * answer came and needed nothing, rather than finding out by reading
 * the room or never.
 */
void clawt_mailbox_router_add_ack_note(ClawtMailboxRouter *self,
                                       const gchar        *agent_id,
                                       const gchar        *line);

/**
 * clawt_mailbox_router_count_ack_notes:
 * @self: a #ClawtMailboxRouter
 * @agent_id: (nullable): an agent
 *
 * Returns: how many acknowledgement notes are waiting for @agent_id's
 *   next delivery
 */
guint clawt_mailbox_router_count_ack_notes(ClawtMailboxRouter *self,
                                           const gchar        *agent_id);

/**
 * clawt_mailbox_router_set_renaming:
 * @self: a #ClawtMailboxRouter
 * @agent_id: an agent, by the id it has now
 * @renaming: %TRUE while it is being renamed
 *
 * While an agent is being renamed, nothing is handed over for a room
 * whose id carries its own: the room is about to have another, and an
 * answer to the old one would reach nobody.  It waits in the mailbox, and
 * every agent is drained when this is over.
 *
 * Since: 0.104.0
 */
void clawt_mailbox_router_set_renaming(ClawtMailboxRouter *self,
                                       const gchar        *agent_id,
                                       gboolean            renaming);

/**
 * clawt_mailbox_router_release_held:
 * @self: a #ClawtMailboxRouter
 *
 * Drains every agent whose deliveries were held -- by a daily cap, by a
 * spend figure still being read, or by a restart's task spend read
 * (clawt_loop_guard_get_spend_pending()) -- now that it may have cleared.
 *
 * Since: 0.86.0
 */
void clawt_mailbox_router_release_held(ClawtMailboxRouter *self);

/**
 * clawt_mailbox_router_drain_all:
 * @self: a #ClawtMailboxRouter
 *
 * Drains every connected agent.
 *
 * Returns: how many items were delivered in total
 */
guint clawt_mailbox_router_drain_all(ClawtMailboxRouter *self);

/**
 * clawt_mailbox_router_item_moved:
 * @item: a message to @agent_id
 * @task: the task it is about
 * @agent_id: whose message it is
 *
 * Whether @item is the work itself, for a time @task was @agent_id's that
 * is over: it was handed on, and has perhaps come back with a brief of its
 * own.  What was said about the work is not, and goes to whoever has it
 * now, at the next drain.
 *
 * Returns: %TRUE when @agent_id is not to be handed @item again
 *
 * Since: 0.106.0
 */
gboolean clawt_mailbox_router_item_moved(ClawtMailboxItem *item,
                                         ClawtTask        *task,
                                         const gchar      *agent_id);

/**
 * clawt_mailbox_router_task_moved:
 * @self: a #ClawtMailboxRouter
 * @task: a task that has just changed hands
 * @from: (nullable): the agent that had it until now
 *
 * Takes what still waits in @from's mailbox as work on @task out of it.
 * The assignment itself is dropped, since the new owner has its own; a
 * correction, a reviewer's notes or an answer goes to the new owner, in
 * the conversation the work is in.
 *
 * Every drain does the same for what comes back to the queue later -- a
 * delivery the link lost, a turn a restart runs again.
 *
 * Returns: how many items were taken out
 *
 * Since: 0.106.0
 */
guint clawt_mailbox_router_task_moved(ClawtMailboxRouter *self,
                                      ClawtTask          *task,
                                      const gchar        *from);

/**
 * clawt_mailbox_router_sweep:
 * @self: a #ClawtMailboxRouter
 *
 * Expires old items and returns abandoned leases to the queue.
 * Retries deliveries previously held by a daily spending limit, allowing
 * midnight or a raised cap to resume pending work without another send.
 *
 * Returns: how many items were affected
 */
guint clawt_mailbox_router_sweep(ClawtMailboxRouter *self);

G_END_DECLS
