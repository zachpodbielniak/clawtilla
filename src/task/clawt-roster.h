/*
 * clawt-roster.h - What a sidebar row says an agent is doing
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * The roster -- the GTK and libregnum sidebars, the web sidebar, the
 * office view, `clawtilla agent list` -- marks each agent as taking a
 * turn, waiting, or idle (VENTURE #198, #306).  The rule, the words and
 * the animation's frames live here once, so no client grows its own:
 *
 *  - clawt_roster_activity() is the daemon's rule, from in-memory facts;
 *  - clawt_roster_agent_activity() and clawt_roster_agent_tip() read it
 *    back from an `agent.list` object;
 *  - clawt_roster_dots_frame() and #ClawtRosterTicker are the waiting
 *    mark's animation, one ticker per client for every row;
 *  - clawt_roster_team_tally() and clawt_roster_team_text() are a team
 *    header's count.
 */

#ifndef CLAWT_ROSTER_H
#define CLAWT_ROSTER_H

#include <glib-object.h>
#include <json-glib/json-glib.h>

#include "clawt-enums.h"

G_BEGIN_DECLS

/**
 * CLAWT_ROSTER_DOTS_FRAMES:
 *
 * How many frames the waiting mark cycles through: ``, `.`, `..`, `...`,
 * `....`, then back to the empty one.
 */
#define CLAWT_ROSTER_DOTS_FRAMES (5)

/**
 * CLAWT_ROSTER_DOTS_WIDTH:
 *
 * The widest frame, in characters.  A label is given this width so the
 * row does not move as the dots grow and shrink.
 */
#define CLAWT_ROSTER_DOTS_WIDTH (4)

/**
 * CLAWT_ROSTER_DOTS_INTERVAL_MS:
 *
 * How long one frame of the waiting mark shows, in milliseconds.
 */
#define CLAWT_ROSTER_DOTS_INTERVAL_MS (300)

/**
 * clawt_roster_activity:
 * @turn_running: whether the agent is in a turn
 * @waits_pending: how many clawtilla waits it has pending
 * @tasks_open: how many tasks assigned to it are running, or blocked on
 *   a wait of its own (clawtilla_task_progress `waiting_on`)
 *
 * The roster's rule: a turn first, then waiting, then idle.  A running
 * turn is %CLAWT_AGENT_ACTIVITY_WORKING whatever is pending, so working
 * and waiting are never both true.  Not in a turn, a pending wait or an
 * open task is %CLAWT_AGENT_ACTIVITY_WAITING -- the agent has work in
 * flight and went quiet on purpose.  With none of them it is
 * %CLAWT_AGENT_ACTIVITY_IDLE.
 *
 * clawt_board_agent_activity() is this with @tasks_open 0, and is what
 * the stuck watch keeps reading: an open task with nothing pending and
 * no turn is the orphaned case it looks for, and would never be found if
 * the task alone made the agent waiting there.
 *
 * Returns: the activity
 */
ClawtAgentActivity clawt_roster_activity(gboolean turn_running,
                                         guint    waits_pending,
                                         guint    tasks_open);

/**
 * clawt_roster_waiting_reason:
 * @waits_pending: how many waits are pending
 * @wait_label: (nullable): the newest pending wait's job, else its label
 * @task_id: (nullable): the open task it holds, when it holds one
 *
 * Why a waiting agent is waiting, in a few words: `wait: gate int6` when
 * a wait is pending (the wait is the agent's own account of what it is
 * waiting for, so it beats a task), else `task: <id>`.
 *
 * Returns: (transfer full) (nullable): the reason, or %NULL when there
 *   is neither
 */
gchar *clawt_roster_waiting_reason(guint        waits_pending,
                                   const gchar *wait_label,
                                   const gchar *task_id);

/**
 * clawt_roster_agent_activity:
 * @agent: (nullable): one agent object from `agent.list`
 *
 * The roster's rule read back from an agent object: `busy` true or
 * `activity` `working` is working; otherwise `waiting` true is waiting;
 * with no `waiting` member (a daemon from before #198), `activity`
 * `waiting` with `waits_pending` above 0, or with no `waits_pending` at
 * all, is; otherwise idle.  A turn wins here
 * too, so an object that somehow says both is drawn as a turn.
 *
 * Returns: the activity, %CLAWT_AGENT_ACTIVITY_IDLE for %NULL
 */
ClawtAgentActivity clawt_roster_agent_activity(JsonObject *agent);

/**
 * clawt_roster_agent_reason:
 * @agent: (nullable): one agent object from `agent.list`
 *
 * The object's `waiting_reason`, or for a daemon that predates it,
 * `wait: <wait_label>` when a wait is pending.
 *
 * Returns: (transfer full) (nullable): the reason
 */
gchar *clawt_roster_agent_reason(JsonObject *agent);

/**
 * clawt_roster_waiting_tip:
 * @reason: (nullable): clawt_roster_waiting_reason()
 * @since: when it began waiting, a Unix time in seconds, or 0
 * @now: the clock, a Unix time in seconds
 *
 * The tooltip of a waiting row: `waiting 12m: wait: gate int6`.  The
 * age is left off when @since is 0, and the reason when it is %NULL.
 *
 * Returns: (transfer full): the text
 */
gchar *clawt_roster_waiting_tip(const gchar *reason,
                                gint64       since,
                                gint64       now);

/**
 * clawt_roster_agent_tip:
 * @agent: (nullable): one agent object from `agent.list`
 * @now: the clock, a Unix time in seconds
 *
 * The tooltip of the row's mark: `taking a turn`, or
 * clawt_roster_waiting_tip() of its reason and `waiting_since`.
 *
 * Returns: (transfer full) (nullable): the text, or %NULL when idle
 */
gchar *clawt_roster_agent_tip(JsonObject *agent, gint64 now);

/**
 * clawt_roster_agent_waiting_label:
 * @agent: (nullable): one agent object from `agent.list`
 * @now: the clock, a Unix time in seconds
 *
 * The Fleet line and the CLI's line under a waiting row, in #71's
 * spelling (clawt_board_waiting_label()): `waiting: gate int6 (12m) +1`
 * while waits are pending -- the newest one's label, and how many more
 * sit behind it -- else `waiting: task: <id> (12m)`.
 *
 * Returns: (transfer full) (nullable): the line, or %NULL unless the
 *   agent is waiting by clawt_roster_agent_activity()
 */
gchar *clawt_roster_agent_waiting_label(JsonObject *agent, gint64 now);

/**
 * clawt_roster_dots_frame:
 * @tick: a frame counter; any value, taken modulo
 *   %CLAWT_ROSTER_DOTS_FRAMES
 *
 * Returns: (transfer none): the frame: ``, `.`, `..`, `...` or `....`
 */
const gchar *clawt_roster_dots_frame(guint tick);

/**
 * clawt_roster_any_waiting:
 * @agents: (nullable): the `agents` array of `agent.list`
 *
 * Whether any row draws the waiting dots, which is when a client's
 * #ClawtRosterTicker is wanted.  A turn keeps its own spinner, which
 * animates itself, so only waiting rows count.
 *
 * Returns: %TRUE when an agent is waiting
 */
gboolean clawt_roster_any_waiting(JsonArray *agents);

/**
 * clawt_roster_team_tally:
 * @agents: (nullable): the `agents` array of `agent.list`
 * @team_id: (nullable): the team, or %NULL / `""` for agents in none
 * @working: (out): how many are taking a turn
 * @waiting: (out): how many are waiting
 *
 * The team header's two counts, by clawt_roster_agent_activity(), with
 * the team matched the way clawt_team_tally() matches it.
 */
void clawt_roster_team_tally(JsonArray   *agents,
                             const gchar *team_id,
                             guint       *working,
                             guint       *waiting);

/**
 * clawt_roster_team_text:
 * @working: how many are taking a turn
 * @waiting: how many are waiting
 *
 * The header's words: `2 working, 3 waiting`, `2 working`, `3 waiting`.
 *
 * Returns: (transfer full) (nullable): the text, or %NULL when both are 0
 */
gchar *clawt_roster_team_text(guint working, guint waiting);

/* ── The ticker ───────────────────────────────────────────────────── */

#define CLAWT_TYPE_ROSTER_TICKER (clawt_roster_ticker_get_type())

G_DECLARE_FINAL_TYPE(ClawtRosterTicker, clawt_roster_ticker,
                     CLAWT, ROSTER_TICKER, GObject)

/**
 * clawt_roster_ticker_new:
 * @context: (nullable): the client's UI context, or %NULL for the
 *   thread-default context at the time the timeout starts
 * @interval_ms: how long a frame shows; 0 for
 *   %CLAWT_ROSTER_DOTS_INTERVAL_MS
 *
 * One ticker per client drives every row's dots: a single timeout on
 * @context while any row wants it, none otherwise.
 * It only counts frames and emits #ClawtRosterTicker::tick; it reads
 * nothing and asks the daemon nothing, so redrawing a label is all its
 * handlers should do.
 *
 * Returns: (transfer full): a new ticker, stopped
 */
ClawtRosterTicker *clawt_roster_ticker_new(GMainContext *context,
                                           guint         interval_ms);

/**
 * clawt_roster_ticker_set_wanted:
 * @self: a #ClawtRosterTicker
 * @wanted: whether any row is busy or waiting
 *
 * Starts the timeout when @wanted and it is not running; removes it when
 * not @wanted.  Call after every redraw of the rows with whether any of
 * them shows a mark.  The frame restarts at 0 each time it starts.
 */
void clawt_roster_ticker_set_wanted(ClawtRosterTicker *self,
                                    gboolean           wanted);

/**
 * clawt_roster_ticker_is_running:
 * @self: a #ClawtRosterTicker
 *
 * Returns: whether the timeout is installed
 */
gboolean clawt_roster_ticker_is_running(ClawtRosterTicker *self);

/**
 * clawt_roster_ticker_get_frame:
 * @self: a #ClawtRosterTicker
 *
 * Returns: the current frame, 0 to %CLAWT_ROSTER_DOTS_FRAMES - 1
 */
guint clawt_roster_ticker_get_frame(ClawtRosterTicker *self);

/**
 * clawt_roster_ticker_get_text:
 * @self: a #ClawtRosterTicker
 *
 * Returns: (transfer none): clawt_roster_dots_frame() of the current
 *   frame
 */
const gchar *clawt_roster_ticker_get_text(ClawtRosterTicker *self);

G_END_DECLS

#endif /* CLAWT_ROSTER_H */
