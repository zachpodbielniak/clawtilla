/*
 * daemon-turn.c - Ending a turn, and an exchange, that has stopped moving
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * #ClawtLoopGuard had four limits and all four **refused a message**.
 * Refusing is not ending: a stuck pair kept taking turns, each turn
 * produced a message, each message was refused -- and the turn had
 * already been paid for before the refusal arrived.  The limits were
 * being billed for the runaway they existed to prevent.
 *
 * What this file adds is the part that ends things, and it is careful
 * about which things it can honestly claim to end:
 *
 *   **Agent-to-agent ping-pong.**  clawtilla owns the mailbox router, so
 *   this really stops.  The room is stalled, the task moves to stalled,
 *   the pair is told, and one alert names both of them.
 *
 *   **A wedged turn.**  clawtilla owns the runtime, so this really stops
 *   too: the turn is interrupted, the reason goes into the thread, and a
 *   grace timer force-releases the agent if the runtime never reports the
 *   end.  That last part is the lesson `agent.restart` already learned --
 *   a stop that only signals is not a stop, and without it a second turn
 *   overlaps the one being stopped.
 *
 *   **A tool loop inside one turn.**  clawtilla owns *none* of this.  The
 *   loop that decides to call a tool again lives in the model's own CLI
 *   and there is no way to steer it from here.  So this half observes: it
 *   counts, it writes a note into the thread, and at the last threshold
 *   it escalates to the interrupt.  Saying so plainly is not modesty --
 *   a check that implies more reach than it has sends the next reader to
 *   the wrong layer.
 */

#include "clawtilla.h"

#include <string.h>

#include "core/clawt-daemon.h"
#include "core/clawt-daemon-private.h"

/*
 * How often the budgets are checked.
 *
 * Coarse on purpose.  The shortest budget anything here allows is a
 * minute, so five seconds of slop is a twelfth of the smallest thing
 * being measured, and a timer that fires every second on an idle fleet
 * is a daemon that never lets the machine sleep.
 */
#define TURN_SWEEP_INTERVAL_SECONDS (5)

/*
 * How long the daemon waits for a killed turn to report that it ended.
 *
 * An interrupt kills the CLI process running the turn; libreclaw then
 * lowers its typing indicator, which is what settles everything here.
 * When that never arrives -- and it is precisely the interrupt case where
 * it may not, because the code that lowers it was taken out from under
 * the turn -- the agent stays marked busy for ever, the next delivery
 * overlaps a turn nobody is running, and the watch never begins again.
 */
#define TURN_GRACE_SECONDS (15)

typedef struct {
    ClawtDaemon *daemon;   /* not owned: it outlives every grace timer */
    gchar       *agent_id;
} GraceJob;

static void
grace_job_free(gpointer data)
{
    GraceJob *job = data;

    g_free(job->agent_id);
    g_free(job);
}

static void
publish_stall(ClawtDaemon      *self,
              const gchar      *subject,
              const gchar      *kind,
              ClawtStallReason  reason,
              const gchar      *detail)
{
    g_autoptr(ClawtEvent) event = NULL;

    if (self->bus == NULL)
        return;

    event = clawt_event_new(kind, subject);
    clawt_event_set_detail(event, "reason",
                           clawt_enum_to_nick(CLAWT_TYPE_STALL_REASON,
                                              (gint)reason));

    if (detail != NULL)
        clawt_event_set_detail(event, "detail", detail);

    clawt_event_bus_publish(self->bus, event);
}

/* ── The grace timer ─────────────────────────────────────────────── */

static gboolean
on_grace_elapsed(gpointer data)
{
    GraceJob *job = data;
    ClawtDaemon *self = job->daemon;
    ClawtAgent *agent;

    if (self->turn_grace != NULL)
        g_hash_table_remove(self->turn_grace, job->agent_id);

    agent = (self->agents != NULL)
        ? clawt_agent_manager_get(self->agents, job->agent_id) : NULL;

    if (agent != NULL && clawt_agent_get_busy(agent)) {
        /*
         * The runtime never said the turn ended.  Saying so here rather
         * than waiting is the difference between an agent somebody can
         * talk to and one that shows a spinner until the daemon is
         * restarted -- and the next delivery would otherwise begin a
         * second turn on top of the one being stopped.
         */
        g_warning("turn: %s did not report the end of its turn %u seconds "
                  "after being interrupted; releasing it here",
                  job->agent_id, self->turn_grace_seconds);

        clawt_agent_set_activity(agent, FALSE, NULL);
        clawt_daemon_activity_refresh(self, job->agent_id);
        clawt_daemon_turn_settle(self, job->agent_id);
    }

    return G_SOURCE_REMOVE;
}

/*
 * The context is named here, in the function that attaches the source,
 * rather than at any of the three places that end a turn.  Naming it at
 * the call site has failed five times in this tree, and an embedded
 * daemon's timer on the wrong context simply never fires.  The gtk-doc
 * block is in clawt-daemon-private.h.
 */
void
clawt_daemon_turn_arm_grace(ClawtDaemon *self, const gchar *agent_id)
{
    GraceJob *job;
    GSource *source;

    g_return_if_fail(CLAWT_IS_DAEMON(self));

    if (self->turn_grace == NULL || agent_id == NULL)
        return;

    /* Already waiting on this agent; a second timer would fire twice. */
    if (g_hash_table_lookup(self->turn_grace, agent_id) != NULL)
        return;

    job = g_new0(GraceJob, 1);
    job->daemon = self;
    job->agent_id = g_strdup(agent_id);

    source = g_timeout_source_new_seconds(self->turn_grace_seconds);
    g_source_set_callback(source, on_grace_elapsed, job, grace_job_free);
    g_source_attach(source, self->main_context);

    g_hash_table_insert(self->turn_grace, g_strdup(agent_id), source);
}

static void
cancel_grace(ClawtDaemon *self, const gchar *agent_id)
{
    if (self->turn_grace == NULL || agent_id == NULL)
        return;

    g_hash_table_remove(self->turn_grace, agent_id);
}

static void
grace_source_free(gpointer data)
{
    GSource *source = data;

    g_source_destroy(source);
    g_source_unref(source);
}

/* ── Expiry ──────────────────────────────────────────────────────── */

/*
 * Stops one turn that has run out of budget, in the order the failures
 * demand.
 *
 * Counters first: they are keyed by the turn, and an interrupt that
 * settles the agent before they are dropped would leave the next turn
 * inheriting this one's counts and reporting a loop that is not there.
 */
static void
stop_expired_turn(ClawtDaemon      *self,
                  const gchar      *agent_id,
                  ClawtStallReason  reason,
                  const gchar      *message)
{
    g_autoptr(GError) error = NULL;
    g_autoptr(GPtrArray) tasks = NULL;
    guint killed = 0;

    if (self->repeats != NULL)
        clawt_repeat_watch_end_turn(self->repeats, agent_id);

    publish_stall(self, agent_id, "turn.timed_out", reason, message);

    if (!clawt_daemon_interrupt_agent(self, agent_id, &killed, &error)) {
        /*
         * Not a failure worth stopping for.  An agent that was already
         * stopped is an agent whose turn is already over, which is the
         * outcome this was after.
         */
        g_debug("turn: could not interrupt %s: %s", agent_id,
                error != NULL ? error->message : "unknown");
    }

    if (self->router != NULL)
        clawt_mailbox_router_note(self->router, agent_id, message, NULL);

    /*
     * And anything that was waiting on this turn.  A task left running
     * behind a turn that no longer exists is the state a chief of staff
     * reads as "still working" and waits on for ever.
     *
     * The agent's own work only.  What it handed to somebody else is in
     * that agent's turn, which nobody has stopped (VENTURE #918).
     */
    if (self->tasks != NULL) {
        guint i;

        tasks = clawt_task_manager_list(self->tasks, agent_id, FALSE);

        for (i = 0; tasks != NULL && i < tasks->len; i++) {
            ClawtTask *task = g_ptr_array_index(tasks, i);

            /*
             * Only what was with its assignee: a task waiting on its
             * blockers, its reviewer or an owner was not part of the
             * turn that ran out.
             */
            if (!clawt_task_state_is_active(clawt_task_get_state(task)))
                continue;

            clawt_task_manager_stall(self->tasks,
                                     clawt_task_get_id(task), message);
        }
    }

    clawt_daemon_turn_arm_grace(self, agent_id);
}

/*
 * One agent's turn budget.
 *
 * Both the deadline and the message that reports it read this, because
 * they had drifted: the deadline came from the agent's own config and
 * the message from the watch's fleet-wide field, so a stopped agent was
 * handed a figure belonging to whichever agent began a turn last and
 * told it was `agents.runtime.turn_timeout_seconds`.
 */
static guint
agent_turn_budget(ClawtDaemon *self, const gchar *agent_id)
{
    ClawtAgentConfig *config;

    if (self->config == NULL || agent_id == NULL)
        return 0;

    config = clawt_config_get_agent(self->config, agent_id);

    if (config == NULL)
        return (guint)MAX(clawt_config_get_int(
                              self->config,
                              "agents.runtime.turn_timeout_seconds"), 0);

    return (guint)MAX(clawt_agent_config_get_int(
                          config, "runtime.turn_timeout_seconds"), 0);
}

/*
 * One member's hold on one room.
 *
 * The holder table was keyed on the room alone, which is exactly right
 * while a room has two members and one of them is the operator: there
 * is only ever one agent in it, so room and holder are the same fact.
 * A group room breaks that -- mention two agents and both take a turn
 * in the same room -- and a scalar per room then described whichever
 * had started last.  The other member was left unwatched, and either
 * one's falling edge ended the watch for both.
 *
 * The separator is a byte an id cannot contain: clawt_is_valid_id()
 * allows letters, digits, '-' and '_', and a room id additionally has
 * the daemon's own ':' prefixes, none of which is a control character.
 */
#define ROOM_HOLD_SEPARATOR "\x1f"

static gchar *
room_hold_key(const gchar *room_id, const gchar *agent_id)
{
    return g_strconcat(room_id, ROOM_HOLD_SEPARATOR, agent_id, NULL);
}

/*
 * The room half of such a key.
 *
 * Returns: (transfer full): the room id
 */
static gchar *
room_hold_room(const gchar *key)
{
    const gchar *sep = strstr(key, ROOM_HOLD_SEPARATOR);

    return (sep != NULL) ? g_strndup(key, (gsize)(sep - key))
                         : g_strdup(key);
}

/*
 * Ends one hold, by its key.
 *
 * Both settle paths go through here rather than repeating the pair of
 * calls, because they had already diverged once: the agent-wide settle
 * knew about the watch and the holder, and would have known about
 * nothing a later change added to the per-room one.
 */
static void
settle_hold(ClawtDaemon *self, const gchar *key)
{
    clawt_turn_watch_end(self->room_watch, key);

    if (self->room_holder != NULL)
        g_hash_table_remove(self->room_holder, key);
}

static gboolean on_turn_sweep(gpointer data);

/*
 * One sweep, now.
 *
 * For tests: a budget measured in minutes cannot be reached by waiting,
 * and the thing worth testing is what the daemon's handler does with an
 * overrun -- whose turn it stops and whether it ends the room -- not
 * that a timer eventually fires.
 */
void
clawt_daemon_turn_sweep_now(ClawtDaemon *self)
{
    g_return_if_fail(CLAWT_IS_DAEMON(self));

    on_turn_sweep(self);
}

/* ── A busy process tree is working ──────────────────────────────── */

static gint
agent_root_pid(ClawtDaemon *self, const gchar *agent_id)
{
    ClawtAgent *agent;
    ClawtAgentRuntime *runtime;

    if (self->turn_pid_func != NULL)
        return self->turn_pid_func(self, agent_id);

    agent = (self->agents != NULL)
        ? clawt_agent_manager_get(self->agents, agent_id) : NULL;
    runtime = (agent != NULL) ? clawt_agent_get_runtime(agent) : NULL;

    /* Zero for an embedded agent: its tree is the daemon's. */
    return (runtime != NULL) ? (gint)clawt_agent_runtime_get_pid(runtime) : 0;
}

static gint64
agent_runtime_int(ClawtDaemon *self, const gchar *agent_id, const gchar *key)
{
    ClawtAgentConfig *config = (self->config != NULL && agent_id != NULL)
        ? clawt_config_get_agent(self->config, agent_id) : NULL;
    g_autofree gchar *fleet = g_strconcat("agents.", key, NULL);

    if (config == NULL)
        return (self->config != NULL)
            ? clawt_config_get_int(self->config, fleet) : 0;

    return clawt_agent_config_get_int(config, key);
}

void
clawt_daemon_turn_set_pid_func(ClawtDaemon *self,
                               gint (*func)(ClawtDaemon *self,
                                            const gchar *agent_id))
{
    g_return_if_fail(CLAWT_IS_DAEMON(self));

    self->turn_pid_func = func;
}

ClawtBusyWatch *
clawt_daemon_turn_get_busy_watch(ClawtDaemon *self)
{
    g_return_val_if_fail(CLAWT_IS_DAEMON(self), NULL);

    return self->busy_watch;
}

gboolean
clawt_daemon_turn_tree_busy(ClawtDaemon *self, const gchar *key,
                            const gchar *agent_id, gboolean begin)
{
    gint64 threshold;
    gint percent = -1;
    gint pid;

    g_return_val_if_fail(CLAWT_IS_DAEMON(self), FALSE);

    if (self->busy_watch == NULL || key == NULL || agent_id == NULL)
        return FALSE;

    threshold = agent_runtime_int(self, agent_id, "runtime.busy_cpu_percent");
    pid = agent_root_pid(self, agent_id);

    if (threshold <= 0 || pid <= 0) {
        clawt_busy_watch_forget(self->busy_watch, key);
        return FALSE;
    }

    /* a baseline is a first sample: nothing to compare with, never busy */
    if (begin)
        clawt_busy_watch_forget(self->busy_watch, key);

    clawt_busy_watch_refresh(self->busy_watch);

    return clawt_busy_watch_sample(self->busy_watch, key, pid,
                                   g_get_monotonic_time(),
                                   (guint)MIN(threshold, (gint64)G_MAXUINT),
                                   &percent) && !begin;
}

/*
 * Before the sweep collects the expired turns: every watched agent whose
 * process tree has used the CPU since the last sweep is working, and is
 * told so the way a step tells it.
 *
 * Measured on the turn watch's own clock, so the ceiling and the budget
 * are two readings of one time.  The snapshot of /proc is read once per
 * sweep and only when some running turn could use it, since a fleet with
 * the watchdog off has no reason to walk the process table every five
 * seconds.
 */
static void
note_busy_trees(ClawtDaemon *self)
{
    g_autoptr(GPtrArray) keys = NULL;
    gboolean refreshed = FALSE;
    gint64 now;
    guint i;

    if (self->busy_watch == NULL || self->turn_watch == NULL)
        return;

    keys = clawt_turn_watch_dup_keys(self->turn_watch);
    now = clawt_turn_watch_now(self->turn_watch);

    for (i = 0; i < keys->len; i++) {
        const gchar *agent_id = g_ptr_array_index(keys, i);
        gint64 threshold;
        gint64 ceiling;
        gint64 *said;
        gint pid;
        gint percent = -1;

        /* Parked on a person: nothing is expiring, nothing to prove. */
        if (clawt_turn_watch_get_holds(self->turn_watch, agent_id) > 0)
            continue;

        if (clawt_turn_watch_get_budget_for(self->turn_watch, agent_id) == 0)
            continue;

        threshold = agent_runtime_int(self, agent_id,
                                      "runtime.busy_cpu_percent");
        if (threshold <= 0)
            continue;

        pid = agent_root_pid(self, agent_id);
        if (pid <= 0)
            continue;

        /*
         * The ceiling counts from the last thing the turn *said*.  A
         * command looping on the CPU would otherwise hold its turn for
         * ever, which is the wedge the watchdog is for, wearing work's
         * clothes.
         */
        ceiling = agent_runtime_int(self, agent_id,
                                    "runtime.busy_max_seconds");
        said = (self->turn_said != NULL)
            ? g_hash_table_lookup(self->turn_said, agent_id) : NULL;

        if (ceiling > 0 && said != NULL &&
            now - *said >= ceiling * G_USEC_PER_SEC) {
            clawt_busy_watch_forget(self->busy_watch, agent_id);
            continue;
        }

        if (!refreshed) {
            clawt_busy_watch_refresh(self->busy_watch);
            refreshed = TRUE;
        }

        if (clawt_busy_watch_sample(self->busy_watch, agent_id, pid, now,
                                    (guint)MIN(threshold, (gint64)G_MAXUINT),
                                    &percent)) {
            g_debug("%s: silent but its processes used %d%% of a core; "
                    "counted as working", agent_id, percent);
            clawt_turn_watch_note_activity(self->turn_watch, agent_id);
        }
    }
}

static void
note_turn_said(ClawtDaemon *self, const gchar *agent_id)
{
    gint64 *at;

    if (self->turn_said == NULL || self->turn_watch == NULL ||
        agent_id == NULL)
        return;

    at = g_new(gint64, 1);
    *at = clawt_turn_watch_now(self->turn_watch);
    g_hash_table_insert(self->turn_said, g_strdup(agent_id), at);
}

static gboolean
on_turn_sweep(gpointer data)
{
    ClawtDaemon *self = data;
    g_autoptr(GPtrArray) wedged = NULL;
    g_autoptr(GPtrArray) overrun = NULL;
    guint i;

    if (self->turn_watch == NULL || self->room_watch == NULL)
        return G_SOURCE_CONTINUE;

    note_busy_trees(self);

    /* Turns that have shown nothing at all: offered, not stopped. */
    clawt_daemon_rescue_sweep(self);

    wedged = clawt_turn_watch_collect_expired(self->turn_watch);

    for (i = 0; i < wedged->len; i++) {
        const gchar *agent_id = g_ptr_array_index(wedged, i);
        g_autofree gchar *message = NULL;

        message = g_strdup_printf(
            "[clawtilla] This turn produced nothing for %u seconds and was "
            "stopped. That is agents.runtime.turn_timeout_seconds, which "
            "counts activity rather than elapsed time -- a turn may run for "
            "an hour while it is doing things, and while its processes "
            "keep using the CPU (agents.runtime.busy_cpu_percent). "
            "Whatever was in flight is gone; say what you have rather "
            "than starting again.",
            agent_turn_budget(self, agent_id));

        stop_expired_turn(self, agent_id, CLAWT_STALL_TURN_TIMEOUT, message);
    }

    overrun = clawt_turn_watch_collect_expired(self->room_watch);

    for (i = 0; i < overrun->len; i++) {
        const gchar *key = g_ptr_array_index(overrun, i);
        const gchar *holder = (self->room_holder != NULL)
            ? g_hash_table_lookup(self->room_holder, key) : NULL;
        g_autofree gchar *held = g_strdup(holder);
        g_autofree gchar *room_id = room_hold_room(key);
        g_autofree gchar *message = NULL;

        if (self->room_holder != NULL)
            g_hash_table_remove(self->room_holder, key);

        if (held == NULL)
            continue;

        message = g_strdup_printf(
            "[clawtilla] '%s' held its turn in this room for the whole "
            "budget and it has been yielded. That is "
            "rooms.turn_timeout_seconds, counted in work rather than in "
            "wall time -- the clock holds while a turn is waiting on a "
            "person.", held);

        /*
         * The member's turn is always stopped.  Whether the *room* is
         * stalled with it depends on how many other members there are.
         *
         * A pair is an exchange: one member that spent a whole budget
         * without finishing will spend the next one the same way, and
         * ending the exchange is the only thing that stops it.  A group
         * is not -- stalling it refuses every other member's posts and
         * stalls every task they hold, so one slow agent freezes a
         * standup of five, and the notice said it "held this room's
         * turn" when it held only its own.  The hold is keyed per
         * member now; the stall has to be too, and for a group the
         * honest answer is to stop that member and leave the room
         * running.
         */
        {
            ClawtRoom *room = (self->rooms != NULL)
                ? clawt_room_manager_get(self->rooms, room_id) : NULL;
            gboolean is_a_group = room != NULL && clawt_room_is_group(room);

            if (self->guard != NULL && !is_a_group)
                clawt_loop_guard_stall_room(self->guard, room_id,
                                            CLAWT_STALL_ROOM_TIMEOUT,
                                            message);

            if (is_a_group)
                clawt_mailbox_router_note(self->router, room_id, message,
                                          NULL);
        }

        stop_expired_turn(self, held, CLAWT_STALL_ROOM_TIMEOUT, message);
    }

    return G_SOURCE_CONTINUE;
}

/* ── Repeated tool calls ─────────────────────────────────────────── */

/*
 * An agent has made the same call a suspicious number of times.
 *
 * The note goes into the thread rather than into a log, because the
 * agent is the one that can do something about it and the operator is
 * the one who needs to know it happened.  At the last threshold the turn
 * is interrupted, which is the only lever clawtilla has here at all.
 */
static void
on_repeat_threshold(ClawtRepeatWatch *watch,
                    const gchar      *agent_id,
                    const gchar      *key,
                    guint             count,
                    gpointer          user_data)
{
    ClawtDaemon *self = user_data;
    g_autofree gchar *message = NULL;
	g_autofree gchar *quoted = NULL;
    gboolean last = count >= clawt_repeat_watch_get_highest_threshold(watch);

	/*
	 * The call is the agent's own text, inside a note the daemon
	 * signs; a room's catch-up quotes the note to every member.
	 */
	quoted = clawt_preamble_escape(key);

    message = g_strdup_printf(
        "[clawtilla] '%s' has made the same call %u times in this turn: %s\n"
        "%s",
        agent_id, count, quoted != NULL ? quoted : "",
        last
            ? "That is the last threshold, so the turn has been stopped."
            : "Nothing has been stopped; clawtilla cannot steer a turn that "
              "is already running. If the call is not producing a different "
              "answer, try something else.");

    publish_stall(self, agent_id, "turn.repeating",
                  CLAWT_STALL_REPEATED_TOOL_CALL, key);

    if (self->router != NULL)
        clawt_mailbox_router_note(self->router, agent_id, message, NULL);

    if (!last)
        return;

    stop_expired_turn(self, agent_id, CLAWT_STALL_REPEATED_TOOL_CALL,
                      message);
}

/* ── A stalled exchange ──────────────────────────────────────────── */

/*
 * The guard has ended an exchange.
 *
 * One alert, naming both agents and what was going round, because that
 * is the whole content of the report: an alert that says "a loop was
 * stopped" and not which loop sends whoever reads it to the transcripts
 * to work out the rest.
 */
static void
on_guard_stalled(ClawtLoopGuard *guard,
                 const gchar    *room_id,
                 guint           reason,
                 const gchar    *detail,
                 gpointer        user_data)
{
    ClawtDaemon *self = user_data;
    ClawtRoom *room;
    g_autoptr(GString) who = NULL;
    g_autoptr(GString) text = NULL;
    g_autoptr(GPtrArray) bound = NULL;
    g_autofree gchar *message = NULL;
    g_autofree gchar *clipped = NULL;
    guint t;

    (void)guard;

    room = (self->rooms != NULL)
        ? clawt_room_manager_get(self->rooms, room_id) : NULL;

    who = g_string_new(NULL);

    if (room != NULL) {
        GPtrArray *members = clawt_room_get_members(room);
        guint i;

        for (i = 0; i < members->len; i++) {
            if (who->len > 0)
                g_string_append(who, " and ");

            g_string_append(who, g_ptr_array_index(members, i));
        }
    }

    /*
     * Clipped, because the repeated text is model output of any length
     * and an alert is a line somebody reads at a glance.  The transcript
     * still has all of it.
     */
    if (detail != NULL) {
        clipped = (g_utf8_strlen(detail, -1) > 120)
            ? g_strdup_printf("%.*s...", (gint)(g_utf8_offset_to_pointer(
                                  detail, 120) - detail), detail)
            : g_strdup(detail);
    }

	/* What was going round is the agents' text, quoted in a note. */
	if (clipped != NULL) {
		gchar *quoted = clawt_preamble_escape(clipped);

		g_free(clipped);
		clipped = quoted;
	}

    bound = clawt_daemon_tasks_in_exchange(self, room_id);

    /* What ended it, which is not always a repeat. */
    text = g_string_new(NULL);

    if ((ClawtStallReason)reason == CLAWT_STALL_REPEATED_MESSAGE)
        g_string_append_printf(text,
            "[clawtilla] The exchange in %s has been ended: %s kept sending "
            "the same thing after a repeat of it was refused, and each "
            "refusal was costing a turn. What was going round: %s\n",
            room_id,
            (who->len > 0) ? who->str : "the agents in it",
            (clipped != NULL) ? clipped : "(nothing recorded)");
    else
        g_string_append_printf(text,
            "[clawtilla] The exchange in %s has been ended: %s\n",
            room_id,
            (clipped != NULL) ? clipped : "it stopped making progress");

    /*
     * Which tasks went with it, and commands that do reopen it: the
     * operator reads this in a room the clients may not offer a composer
     * for, and "say something here" was no help there (VENTURE #917).
     */
    if (bound->len > 0) {
        guint i;

        g_string_append(text, "Stopped with it: ");
        for (i = 0; i < bound->len; i++)
            g_string_append_printf(text, "%s%s", i > 0 ? ", " : "",
                                   (gchar *)g_ptr_array_index(bound, i));
        g_string_append_printf(text,
            ". To reopen it a person says something in it, "
            "`clawtilla send %s \"...\"`, or retries one of its tasks, "
            "`clawtilla task retry %s`. Either hands back every task "
            "stopped with it.", room_id,
            (gchar *)g_ptr_array_index(bound, 0));
    } else {
        g_string_append_printf(text,
            "No task was stopped. To reopen it a person says something in "
            "it: `clawtilla send %s \"...\"`.", room_id);
    }

    message = g_string_free(g_steal_pointer(&text), FALSE);

    publish_stall(self, room_id, "exchange.stalled",
                  (ClawtStallReason)reason, clipped);

    if (self->router != NULL)
        clawt_mailbox_router_note(self->router, room_id, message, NULL);

    /*
     * And the tasks being worked on in this exchange, because a task
     * behind one that ended is work nobody is doing and nothing will
     * report.  Only those: every task either member had anywhere used to
     * be stopped, and its subtasks' owners with it, for one repeated
     * line in one room (VENTURE #918).
     */
    for (t = 0; t < bound->len; t++)
        clawt_task_manager_stall_by(self->tasks, g_ptr_array_index(bound, t),
                                    CLAWT_SYSTEM_SENDER, room_id, message);
}

/*
 * Whether a sender is an agent rather than a person.
 *
 * The guard needs this to end an exchange -- clawtilla ends conversations
 * between agents and never a person's -- and cannot answer it itself.
 */
static gboolean
sender_is_agent(const gchar *sender_id, gpointer user_data)
{
    ClawtDaemon *self = user_data;

    if (sender_id == NULL || self->agents == NULL)
        return FALSE;

    return clawt_agent_manager_get(self->agents, sender_id) != NULL;
}

/* ── Lifecycle ───────────────────────────────────────────────────── */

void
clawt_daemon_turn_setup(ClawtDaemon *self)
{
    GSource *source;

    g_return_if_fail(CLAWT_IS_DAEMON(self));

    self->repeats = clawt_repeat_watch_new();
    self->turn_watch = clawt_turn_watch_new_activity();
    self->room_watch = clawt_turn_watch_new_work();
    self->busy_watch = clawt_busy_watch_new();
    self->rescues = clawt_rescue_watch_new();
    self->step_recorder = clawt_step_recorder_new();
    self->replays = g_hash_table_new_full(g_str_hash, g_str_equal, g_free,
                                          NULL);
    self->turn_said = g_hash_table_new_full(g_str_hash, g_str_equal,
                                            g_free, g_free);
    self->steers = clawt_steer_queue_new();

    self->room_holder = g_hash_table_new_full(g_str_hash, g_str_equal,
                                              g_free, g_free);

    self->room_steps = g_hash_table_new_full(
        g_str_hash, g_str_equal, g_free, (GDestroyNotify)g_ptr_array_unref);
    self->room_steps_opener = g_hash_table_new_full(g_str_hash, g_str_equal,
                                                    g_free, g_free);

    if (self->turn_grace_seconds == 0)
        self->turn_grace_seconds = TURN_GRACE_SECONDS;
    self->turn_grace = g_hash_table_new_full(g_str_hash, g_str_equal,
                                             g_free, grace_source_free);

    g_signal_connect(self->repeats, "threshold",
                     G_CALLBACK(on_repeat_threshold), self);

    if (self->guard != NULL) {
        g_signal_connect(self->guard, "stalled",
                         G_CALLBACK(on_guard_stalled), self);

        clawt_loop_guard_set_peer_func(self->guard, sender_is_agent, self,
                                       NULL);
    }

    clawt_daemon_turn_configure(self);

    /*
     * Attached to the daemon's own context by name.  g_timeout_add_seconds()
     * takes the global default, which for an embedded daemon is a loop
     * nobody runs -- so the sweep would never fire and every budget here
     * would be a number in a config file and nothing else.
     */
    source = g_timeout_source_new_seconds(TURN_SWEEP_INTERVAL_SECONDS);
    g_source_set_callback(source, on_turn_sweep, self, NULL);
    g_source_attach(source, self->main_context);
    self->turn_sweep = source;
}

void
clawt_daemon_turn_set_grace_seconds(ClawtDaemon *self, guint seconds)
{
    g_return_if_fail(CLAWT_IS_DAEMON(self));

    self->turn_grace_seconds = (seconds > 0) ? seconds : TURN_GRACE_SECONDS;
}

void
clawt_daemon_turn_configure(ClawtDaemon *self)
{
    g_return_if_fail(CLAWT_IS_DAEMON(self));

    if (self->repeats != NULL) {
        g_autofree gchar *thresholds = NULL;

        g_auto(GStrv) list = clawt_config_get_string_list(
            self->config, "orchestration.repeat_thresholds");

        thresholds = (list != NULL) ? g_strjoinv(",", list) : NULL;

        clawt_repeat_watch_set_thresholds(self->repeats, thresholds);
        clawt_repeat_watch_set_max_keys(
            self->repeats,
            (guint)clawt_config_get_int(self->config,
                                        "orchestration.repeat_max_keys"));
    }

    /*
     * The agent watch takes the fleet default here and each turn takes
     * the agent's own value at clawt_daemon_turn_begin(), because the
     * budget is per agent and the watch is one object.
     */
    if (self->turn_watch != NULL)
        clawt_turn_watch_set_budget(
            self->turn_watch,
            (guint)MAX(clawt_config_get_int(
                           self->config,
                           "agents.runtime.turn_timeout_seconds"), 0));
}

void
clawt_daemon_turn_teardown(ClawtDaemon *self)
{
    g_return_if_fail(CLAWT_IS_DAEMON(self));

    if (self->turn_sweep != NULL) {
        g_source_destroy(self->turn_sweep);
        g_clear_pointer(&self->turn_sweep, g_source_unref);
    }

    /*
     * The grace timers go before the objects they would touch.  A timer
     * left armed past this point fires into a daemon that has already
     * dropped its agent manager.
     */
    g_clear_pointer(&self->turn_grace, g_hash_table_unref);
    g_clear_pointer(&self->room_holder, g_hash_table_unref);
    g_clear_pointer(&self->room_steps, g_hash_table_unref);
    g_clear_pointer(&self->room_steps_opener, g_hash_table_unref);

    if (self->guard != NULL) {
        g_signal_handlers_disconnect_by_func(self->guard,
                                             G_CALLBACK(on_guard_stalled),
                                             self);
        clawt_loop_guard_set_peer_func(self->guard, NULL, NULL, NULL);
    }

    if (self->repeats != NULL)
        g_signal_handlers_disconnect_by_func(self->repeats,
                                             G_CALLBACK(on_repeat_threshold),
                                             self);

    g_clear_object(&self->repeats);
    g_clear_object(&self->turn_watch);
    g_clear_object(&self->room_watch);
    g_clear_object(&self->busy_watch);
    g_clear_object(&self->rescues);
    g_clear_object(&self->step_recorder);
    g_clear_pointer(&self->replays, g_hash_table_unref);
    g_clear_pointer(&self->turn_said, g_hash_table_unref);
    g_clear_object(&self->steers);
}

/* ── The turn itself ─────────────────────────────────────────────── */

void
clawt_daemon_turn_begin(ClawtDaemon *self, const gchar *agent_id,
                        const gchar *room_id)
{
    ClawtAgentConfig *config;

    g_return_if_fail(CLAWT_IS_DAEMON(self));

    if (agent_id == NULL || self->turn_watch == NULL)
        return;

    cancel_grace(self, agent_id);

    /*
     * The agent's own budget, not the fleet's.  set_budget() is the
     * allowance the begin() below stamps onto this agent's entry, which
     * then keeps it: the watch used to hold one number for every agent,
     * and since several are routinely mid-turn together that number was
     * whichever agent started last.
     *
     * @room_id is taken for the caller's convenience and no longer used
     * here: the room half is clawt_daemon_turn_begin_room(), because it
     * fires on a different edge.  This one fires when an idle agent
     * becomes busy; that one fires whenever a room's turn starts, which
     * for an agent already talking to somebody else is not the same
     * moment.
     */
    (void)room_id;
    config = (self->config != NULL)
        ? clawt_config_get_agent(self->config, agent_id) : NULL;

    if (config != NULL)
        clawt_turn_watch_set_budget(self->turn_watch,
                                    agent_turn_budget(self, agent_id));

    clawt_turn_watch_begin(self->turn_watch, agent_id);
    note_turn_said(self, agent_id);

    /* Saved steps record per turn, from this edge to the settle. */
    clawt_daemon_steps_turn_began(self, agent_id);

    if (self->busy_watch != NULL)
        clawt_busy_watch_forget(self->busy_watch, agent_id);
}

void
clawt_daemon_turn_begin_room(ClawtDaemon *self, const gchar *agent_id,
                             const gchar *room_id)
{
    g_autofree gchar *key = NULL;
    ClawtRoom *room;
    guint budget;

    g_return_if_fail(CLAWT_IS_DAEMON(self));

    if (agent_id == NULL || room_id == NULL ||
        self->room_watch == NULL || self->rooms == NULL)
        return;

    /*
     * The first-reply watch starts on the same edge, before the room
     * budget's early return: a room with no budget still has a person
     * waiting on its first reply.
     */
    clawt_daemon_rescue_begin(self, agent_id, room_id);

    room = clawt_room_manager_get(self->rooms, room_id);
    budget = (room != NULL) ? clawt_room_get_turn_timeout(room) : 0;

    if (budget == 0)
        return;

    key = room_hold_key(room_id, agent_id);

    clawt_turn_watch_set_budget(self->room_watch, budget);
    clawt_turn_watch_begin(self->room_watch, key);

    g_hash_table_insert(self->room_holder, g_steal_pointer(&key),
                        g_strdup(agent_id));
}

static gboolean agent_has_one_session(ClawtAgent *agent);

/*
 * What a person typed into @room_id while @agent_id's turn there ran,
 * handed over now that that turn has ended -- when the room is a session
 * of its own.
 *
 * Held messages were released only on the agent-wide settle, so a direct
 * room's turn that ended while a peer's turn ran elsewhere kept the
 * person's message held; the next one they typed was not held (the room
 * was no longer busy) and went straight in, answered before the first
 * (VENTURE #769).  In agent mode every room is one session, and the
 * agent-wide settle is the right edge.
 */
static void
release_room_steers(ClawtDaemon *self, const gchar *agent_id,
                    const gchar *room_id)
{
    ClawtAgent *agent;
    g_autofree gchar *steered = NULL;
    g_autoptr(ClawtMessage) typed = NULL;
    g_autoptr(GError) error = NULL;

    if (self->steers == NULL || self->agents == NULL)
        return;

    agent = clawt_agent_manager_get(self->agents, agent_id);

    if (agent == NULL || agent_has_one_session(agent))
        return;

    steered = clawt_steer_queue_drain_thread(self->steers, agent_id,
                                             room_id);

    if (steered == NULL)
        return;

    if (self->bus != NULL) {
        g_autoptr(ClawtEvent) changed =
            clawt_event_new("mailbox.follow-ups-changed", agent_id);

        clawt_event_bus_publish(self->bus, changed);
    }

    if (self->router == NULL)
        return;

    typed = clawt_message_new(agent_id, "user", steered);
    if (clawt_daemon_send_or_record(self, typed, &error) < 0)
        g_warning("steer: could not deliver to %s: %s", agent_id,
                  error != NULL ? error->message : "unknown");
}

void
clawt_daemon_turn_settle_room(ClawtDaemon *self, const gchar *agent_id,
                              const gchar *room_id)
{
    g_autofree gchar *key = NULL;

    g_return_if_fail(CLAWT_IS_DAEMON(self));

    if (agent_id == NULL || room_id == NULL || self->room_watch == NULL)
        return;

    /*
     * The member as well as the room.  Without it, one member of a
     * group finishing ended the watch on the room -- and so on the
     * member still working, whose budget then could not be enforced
     * and whose overrun could not be named.
     */
    key = room_hold_key(room_id, agent_id);

    settle_hold(self, key);
    clawt_daemon_rescue_life(self, agent_id, room_id);
    release_room_steers(self, agent_id, room_id);

    /*
     * The steps of the turn that just ended are *kept*.
     *
     * They used to be dropped here, on the reasoning that they describe
     * work in flight and there is no longer any.  That was wrong about
     * what a reader wants: the tools an agent reached for are how its
     * answer came about, and deleting them the moment the answer
     * arrives takes the working away and leaves the conclusion.  It
     * also read as a bug, because it is one -- text vanishing from a
     * conversation you are looking at.
     *
     * They stay in the room's bounded history instead, which is what
     * makes them survive a room switch and a client restart as well.
     */
}

void
clawt_daemon_turn_activity(ClawtDaemon *self, const gchar *agent_id)
{
    g_return_if_fail(CLAWT_IS_DAEMON(self));

    if (self->turn_watch != NULL)
        clawt_turn_watch_note_activity(self->turn_watch, agent_id);

    note_turn_said(self, agent_id);
}

/*
 * Everything that ends when a turn does.
 *
 * Idempotent, because three things settle a turn -- the runtime's own
 * typing frame, the interrupt verb, and the grace timer -- and any two of
 * them can arrive together.
 */
void
clawt_daemon_turn_settle(ClawtDaemon *self, const gchar *agent_id)
{
    g_autofree gchar *thread_id = NULL;
    g_autofree gchar *steered = NULL;

    g_return_if_fail(CLAWT_IS_DAEMON(self));

    if (agent_id == NULL)
        return;

    cancel_grace(self, agent_id);

    /*
     * An ask still waiting belongs to a turn that is over: nothing will
     * act on its answer. A turn that ends normally cannot leave one --
     * the hook holds the turn open while it waits -- so this reaches only
     * the interrupted, stopped and timed-out ones.
     */
    clawt_daemon_policy_abandon(self, agent_id);

    /*
     * Whatever the runtime still believes it is typing, it is not in a
     * turn now.
     *
     * Three things settle a turn and only one of them is the runtime's
     * own FALSE; an interrupt and the grace timer both end turns the
     * runtime will never close itself.  Leaving the set standing after
     * one of those would mean the agent's next real frame is not a
     * rising edge, so clawt_agent_begin_turn() would be skipped and the
     * new turn would run holding the abandoned turn's depth, origin and
     * task -- the same wrong answer as before, arrived at from the
     * other direction.
     */
    if (self->agents != NULL) {
        ClawtAgent *agent = clawt_agent_manager_get(self->agents, agent_id);

        if (agent != NULL) {
            /*
             * The turns are over, so nothing of them is rerun after a
             * later restart.  Before the set is cleared, which is what
             * says which ones were running.
             */
            clawt_agent_close_running_turns(agent);
            clawt_agent_clear_typing(agent);
        }
    }

    clawt_daemon_task_scope_sweep(self);

    if (self->turn_watch != NULL)
        clawt_turn_watch_end(self->turn_watch, agent_id);

    if (self->busy_watch != NULL)
        clawt_busy_watch_forget(self->busy_watch, agent_id);

    /* Every room's offer is withdrawn: the turns are over. */
    clawt_daemon_rescue_life(self, agent_id, NULL);

    /* And this turn's desktop input becomes the agent's last run. */
    clawt_daemon_steps_turn_ended(self, agent_id);

    if (self->turn_said != NULL)
        g_hash_table_remove(self->turn_said, agent_id);

    if (self->repeats != NULL)
        clawt_repeat_watch_end_turn(self->repeats, agent_id);

    /*
     * Results held while a turn ran are released with it.  An interrupt
     * or the grace timer ends a turn with no falling typing frame, which
     * is the only other place that drains them, so without this they
     * would sit in the mailbox until something unrelated arrived.
     */
    if (self->router != NULL)
        clawt_mailbox_router_drain(self->router, agent_id);

    /*
     * Every room this agent was holding, not the first one found.
     *
     * An agent talking to three peers holds three rooms at once, so a
     * loop that broke on the first match left the other two watched with
     * a holder who had stopped -- and the next sweep would collect them
     * and stall a room over a turn that had already ended.  The break
     * was correct only while an agent could hold one room, which is what
     * the room edge now makes possible to see.
     */
    if (self->room_holder != NULL && self->room_watch != NULL) {
        g_autoptr(GPtrArray) held = g_ptr_array_new_with_free_func(g_free);
        GHashTableIter iter;
        gpointer key;
        gpointer value;
        guint i;

        g_hash_table_iter_init(&iter, self->room_holder);

        while (g_hash_table_iter_next(&iter, &key, &value)) {
            if (g_strcmp0(value, agent_id) == 0)
                g_ptr_array_add(held, g_strdup(key));
        }

        /*
         * Collected first, then removed: g_hash_table_remove() during an
         * iteration is undefined, and g_hash_table_iter_remove() would
         * still leave the keys we are about to read freed underneath us.
         */
        /*
         * Through the per-room settle rather than repeating its body.
         * The two had already diverged once in the making: this loop
         * knew about the watch and the holder, and nothing here would
         * have known about anything a later change added to the other
         * one -- which is the shape that leaves a rule enforced at one
         * call site instead of in the function.
         */
        for (i = 0; i < held->len; i++)
            settle_hold(self, g_ptr_array_index(held, i));
    }

    /*
     * And any handoff waiting on a turn boundary.
     *
     * Every settle, not only this agent's own queue: a handoff held
     * because its recipient was mid-turn is retried when *that* agent
     * finishes, and that settle belongs to somebody else.  Draining only
     * the settling agent's own rows would leave a handoff waiting for a
     * turn its source will never take again.
     */
    clawt_daemon_handoff_pump(self);

    /*
     * And incident reports held because this agent was mid-turn when
     * they arrived -- every one that waited, in one message per room.
     * Before the steers below, which start the agent's next turn: a
     * report held until "the turn ends" must go at the end, not behind
     * whatever the operator typed meanwhile.
     */
    if (self->incidents != NULL)
        clawt_incident_desk_flush(self->incidents, agent_id);

    if (self->steers == NULL)
        return;

    /*
     * And anything typed at the agent while it was working.  Drained in
     * a loop rather than once, because two conversations can each be
     * holding something; each becomes one follow-up turn.
     */
    for (;;) {
        g_autoptr(ClawtMessage) typed = NULL;
        g_autoptr(GError) error = NULL;

        g_clear_pointer(&thread_id, g_free);
        g_clear_pointer(&steered, g_free);

        steered = clawt_steer_queue_drain(self->steers, agent_id, &thread_id);

        if (steered == NULL)
            break;

        if (self->bus != NULL) {
            g_autoptr(ClawtEvent) changed =
                clawt_event_new("mailbox.follow-ups-changed", agent_id);

            clawt_event_bus_publish(self->bus, changed);
        }

        if (self->router == NULL)
            break;

        typed = clawt_message_new(agent_id, "user", steered);
        if (clawt_daemon_send_or_record(self, typed, &error) < 0)
            g_warning("steer: could not deliver to %s: %s", agent_id,
                      error != NULL ? error->message : "unknown");
    }
}

void
clawt_daemon_turn_hold(ClawtDaemon *self, const gchar *agent_id)
{
    g_return_if_fail(CLAWT_IS_DAEMON(self));

    if (agent_id == NULL)
        return;

    if (self->turn_watch != NULL)
        clawt_turn_watch_hold(self->turn_watch, agent_id);

    if (self->room_holder == NULL || self->room_watch == NULL)
        return;

    {
        GHashTableIter iter;
        gpointer key;
        gpointer value;

        g_hash_table_iter_init(&iter, self->room_holder);

        /*
         * Every room the agent holds, not the first.  An agent parked on
         * one decision is parked in all of them -- it is one process --
         * so holding only one room's clock let the others run down while
         * nothing was happening.
         */
        while (g_hash_table_iter_next(&iter, &key, &value)) {
            if (g_strcmp0(value, agent_id) == 0)
                clawt_turn_watch_hold(self->room_watch, key);
        }
    }
}

void
clawt_daemon_turn_release(ClawtDaemon *self, const gchar *agent_id)
{
    g_return_if_fail(CLAWT_IS_DAEMON(self));

    if (agent_id == NULL)
        return;

    if (self->turn_watch != NULL)
        clawt_turn_watch_release(self->turn_watch, agent_id);

    if (self->room_holder == NULL || self->room_watch == NULL)
        return;

    {
        GHashTableIter iter;
        gpointer key;
        gpointer value;

        g_hash_table_iter_init(&iter, self->room_holder);

        /*
         * Every room the agent holds, not the first.  An agent parked on
         * one decision is parked in all of them -- it is one process --
         * so holding only one room's clock let the others run down while
         * nothing was happening.
         */
        while (g_hash_table_iter_next(&iter, &key, &value)) {
            if (g_strcmp0(value, agent_id) == 0)
                clawt_turn_watch_release(self->room_watch, key);
        }
    }
}

void
clawt_daemon_turn_note_tool_call(ClawtDaemon *self,
                                 const gchar *agent_id,
                                 const gchar *tool,
                                 const gchar *args)
{
    g_return_if_fail(CLAWT_IS_DAEMON(self));

    /*
     * A tool call is the clearest sign of life the daemon gets.  An
     * agent's own bash and read never reach here -- they belong to the
     * CLI -- so this and an outbound message are the whole of what
     * "activity" can honestly mean on this side of the socket.
     */
    clawt_daemon_turn_activity(self, agent_id);

	/*
	 * A clawtilla tool call is a tool call of the turn's, and the one
	 * kind that sends something outward.  It carries no room, so every
	 * running turn of the agent is charged -- the direction in which the
	 * acknowledgement check wakes somebody it need not have, never the
	 * one in which it skips somebody it should have woken.
	 */
	if (self->agents != NULL) {
		ClawtAgent *agent = clawt_agent_manager_get(self->agents, agent_id);

		if (agent != NULL) {
			clawt_agent_note_turn_tool(agent, NULL);

			/*
			 * Work, for the task progress guard -- except a progress
			 * note, which says the task is still going and is the one
			 * call a turn that is not moving can always make, and a
			 * reaction (0.83.0), which acknowledges and does nothing.
			 */
			clawt_agent_note_turn_work(agent, NULL,
				g_strcmp0(tool, "clawtilla_task_progress") != 0 &&
				g_strcmp0(tool, "clawtilla_react") != 0 &&
				g_strcmp0(tool, "clawtilla_unreact") != 0, NULL);
		}
	}

    if (self->repeats != NULL)
        clawt_repeat_watch_note(self->repeats, agent_id, tool, args);
}

/* ── Steering ────────────────────────────────────────────────────── */

gboolean
clawt_daemon_turn_person_steers(ClawtDaemon *self,
                                const gchar *target)
{
    g_autofree gchar *direct = NULL;
    ClawtAgent *agent;
    ClawtLink *link;

    g_return_val_if_fail(CLAWT_IS_DAEMON(self), FALSE);

    agent = (self->agents != NULL && target != NULL)
        ? clawt_agent_manager_get(self->agents, target) : NULL;
    if (agent == NULL || clawt_agent_get_config(agent) == NULL)
        return FALSE;

    if ((ClawtSteerPolicy)clawt_agent_config_get_enum(
            clawt_agent_get_config(agent), "steer") != CLAWT_STEER_ALL)
        return FALSE;

    link = (self->link_server != NULL)
        ? clawt_link_server_get_link(self->link_server, target) : NULL;
    if (link == NULL || !clawt_link_get_can_steer(link))
        return FALSE;

    /*
     * Only while the turn is running in the person's own room with the
     * agent.  A turn elsewhere is a conversation they are not in, and
     * their words held for its end is still the right answer there.
     */
    direct = clawt_room_manager_direct_id("user", target);

    return clawt_agent_is_typing_in(agent, direct);
}

ClawtSteerSettle
clawt_daemon_turn_settle_steer(ClawtDaemon *self,
                               const gchar *agent_id,
                               const gchar *room_id,
                               const gchar *item_id,
                               const gchar *outcome,
                               const gchar *reason,
                               gboolean     asked)
{
    g_autoptr(ClawtMailboxItem) item = NULL;
    ClawtSteerSettle settled;
    ClawtAgent *agent;
    const gchar *message_id = NULL;
    const gchar *from = NULL;

    g_return_val_if_fail(CLAWT_IS_DAEMON(self), CLAWT_STEER_SETTLE_UNKNOWN);

    agent = (self->agents != NULL && agent_id != NULL)
        ? clawt_agent_manager_get(self->agents, agent_id) : NULL;
    if (agent == NULL || item_id == NULL || outcome == NULL)
        return CLAWT_STEER_SETTLE_UNKNOWN;

    /*
     * The delivery, for the room message it posted and who sent it --
     * still in the queue, acknowledged at the socket and not yet swept.
     */
    if (clawt_agent_get_mailbox(agent) != NULL)
        item = clawt_mailbox_get(clawt_agent_get_mailbox(agent), item_id);
    if (item != NULL) {
        message_id = clawt_mailbox_item_get_message_id(item);
        from = clawt_mailbox_item_get_from(item);
        if (room_id == NULL)
            room_id = clawt_mailbox_item_get_room(item);
    }

    settled = clawt_agent_settle_steer(agent, room_id, item_id, outcome,
                                       asked);

    if (settled != CLAWT_STEER_SETTLE_JOINED) {
        g_debug("steer: %s did not take %s (%s%s%s)", agent_id, item_id,
                outcome, reason != NULL ? ": " : "",
                reason != NULL ? reason : "");
        return settled;
    }

    g_info("steer: %s took %s into its running turn in %s (%s)", agent_id,
           item_id, room_id != NULL ? room_id : "?", outcome);

    /*
     * Drawn as steered, not as a message waiting for a turn: the mark
     * on the room message, kept in the transcript, and the event every
     * client redraws the room on.
     */
    if (room_id != NULL && message_id != NULL && self->rooms != NULL) {
        ClawtRoom *room = clawt_room_manager_get(self->rooms, room_id);
        g_autoptr(GError) error = NULL;

        if (room != NULL &&
            !clawt_room_mark_steered(room, message_id, outcome, &error) &&
            error != NULL)
            g_warning("steer: could not record that %s was steered: %s",
                      message_id, error->message);
    }

    if (self->bus != NULL) {
        g_autoptr(ClawtEvent) event = clawt_event_new("turn.steered",
                                                      agent_id);

        clawt_event_set_detail(event, "room", room_id);
        clawt_event_set_detail(event, "message", message_id);
        clawt_event_set_detail(event, "item", item_id);
        clawt_event_set_detail(event, "outcome", outcome);
        clawt_event_set_detail(event, "from", from);
        clawt_event_bus_publish(self->bus, event);
    }

    return settled;
}

/* Whether @agent runs every room in one session (routing_mode: agent). */
static gboolean
agent_has_one_session(ClawtAgent *agent)
{
    ClawtAgentConfig *config = clawt_agent_get_config(agent);

    return config != NULL &&
           clawt_agent_config_get_enum(config, "session.routing_mode") ==
               LC_ROUTING_MODE_AGENT;
}

gboolean
clawt_daemon_turn_steer(ClawtDaemon *self,
                        const gchar *from,
                        const gchar *target,
                        const gchar *body)
{
    ClawtAgent *agent;
    ClawtRoom *room;

    g_return_val_if_fail(CLAWT_IS_DAEMON(self), FALSE);

    if (self->steers == NULL || target == NULL || body == NULL)
        return FALSE;

    /*
     * Not held when it can go straight in: under `agents.steer: all` the
     * person's message is routed like any other, and the router asks the
     * agent to steer it into the turn running in this room
     * (clawt_steer_decide()).  Held, it would wait for the end of the
     * very turn it was meant to change.
     */
    if (g_strcmp0(from, "user") == 0 &&
        clawt_daemon_turn_person_steers(self, target))
        return FALSE;

    /*
     * Only a person steers.  A message from one agent to another is
     * ordinary traffic and belongs in the mailbox, which is durable and
     * ordered precisely so that a busy recipient is not a special case.
     */
    if (from != NULL && g_strcmp0(from, "user") != 0)
        return FALSE;

    agent = (self->agents != NULL)
        ? clawt_agent_manager_get(self->agents, target) : NULL;

    /*
     * A stopped agent falls through to the mailbox.  That is what the
     * mailbox is for, and holding the message here instead would lose it
     * -- nothing settles a turn that never started.
     */
    if (agent == NULL || !clawt_agent_get_busy(agent))
        return FALSE;

    room = clawt_room_manager_get_direct(self->rooms, "user", target);

    if (room == NULL)
        return FALSE;

    /*
     * Busy *for this person*.  Outside agent mode the person's direct
     * room is a session of its own, so a turn in another room -- a
     * peer's question, a task room -- does not stop it taking the message
     * now; holding it until every room settled cost one agent 36.8 h in
     * a month (#37).  Held while that room types, then, and while the
     * agent is busy with no room typing yet: a message has just been
     * delivered and its turn has not raised the indicator, so which
     * room it is for is not known.  Agent mode is one session for every
     * room, and busy anywhere is busy here.
     */
    /*
     * Behind anything already held for this room, whatever the room is
     * doing now: a message that overtook one still held would be
     * answered first (VENTURE #769).
     */
    if (!agent_has_one_session(agent) &&
        clawt_steer_queue_pending_in_thread(self->steers,
                                            clawt_room_get_id(room)) == 0 &&
        !clawt_agent_is_typing_in(agent, clawt_room_get_id(room)) &&
        clawt_agent_get_typing_rooms(agent) > 0)
        return FALSE;

    /*
     * Held out of the transcript on purpose.  Appending it now would make
     * the queued line the active leaf, so the rest of the turn already in
     * flight would hang off a line the model was never shown -- and the
     * transcript would read as though the agent had answered something
     * nobody said.
     */
    clawt_steer_queue_add(self->steers, clawt_room_get_id(room), target,
                          body);

    if (self->bus != NULL) {
        g_autoptr(ClawtEvent) event = NULL;

        event = clawt_event_new("message.steered", target);
        clawt_event_set_detail(event, "room", clawt_room_get_id(room));
        clawt_event_set_detail_int(
            event, "held",
            (gint64)clawt_steer_queue_pending(self->steers, target));
        clawt_event_bus_publish(self->bus, event);
        g_clear_pointer(&event, clawt_event_free);
        event = clawt_event_new("mailbox.follow-ups-changed", target);
        clawt_event_bus_publish(self->bus, event);
    }

    return TRUE;
}
