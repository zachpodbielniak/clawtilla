/*
 * daemon-stuck.c - Saying on the bus that a task is stuck, the minute it is
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * #ClawtStuckWatch (src/task/clawt-stuck-watch.c) holds the rules and the
 * timers; this hands it its facts and says what it finds.  The facts
 * come from the event bus, where the daemon already says them:
 *
 *   - `agent.activity` is the agent's activity, published on every
 *     change (clawt_daemon_activity_refresh());
 *   - `task.changed` is a task's state, read back from the manager for
 *     its owner and parent;
 *   - `agent.typing` names the room a turn is in, and a `task:` room is
 *     the task a hung turn is reported against;
 *   - everything else about an agent or a task is something heard.
 *
 * The signal also marks the task (`stuck_since`), tells its delegator
 * and nudges its assignee, once per stall.  The mark is the episode:
 * while it is set nothing more is sent, and it goes when the task moves
 * -- a progress note, a change of state or owner, a step on it (all in
 * clawt-task.c and the manager), or its assignee starting a turn or
 * setting a wait (here).
 *
 * The nudge (VENTURE #377) is one message from clawtilla to the assignee
 * alone, in the conversation the work is already in, so the turn it
 * starts is the work's own session and not a second one beside it.  It
 * goes through the router like any message: the mailbox write is the
 * store writer's (#361), never this thread's.  How many a task has had
 * is stored with it, so orchestration.stuck.max_nudges outlives a
 * restart.
 *
 * Seeded once at setup from the task manager and every agent's activity;
 * nothing after that reads the whole fleet, and nothing runs on a clock
 * but the watch's own per-task and per-agent timers.  What the watch has
 * reported is memory only: a restarted daemon starts every clock over
 * from the seed, so a stall it had reported may be reported again a
 * budget later, and a hand-back owed by a child that settled before the
 * restart is seen as the parent's owner being orphaned instead.
 */

#include "clawtilla.h"
#include "core/clawt-daemon-private.h"

#include <string.h>

/* The prefix of a task's own room, which is how a turn names its task. */
#define TASK_ROOM_PREFIX "task:"

/* The busy watch key a hung-turn measurement is kept under. */
#define CPU_KEY_PREFIX "stuck:"

/*
 * Kinds that are not news of anybody.  The typing indicator is a level
 * libreclaw refreshes every 25 seconds for as long as its process lives,
 * whatever the CLI under it is doing -- counting it would make a hung
 * turn look alive for ever.  The rest are derived from activity and the
 * screen, not from the turn, and `task.stuck` is our own.
 */
static const gchar *const not_heard[] = {
    "agent.typing", "agent.activity", "office.presence",
    "computer.frame", "computer.frame_failed",
    "federation.presence", "federation.typing", "federation.roster",
    "task.stuck",
    NULL
};

static gboolean
is_local_agent(ClawtDaemon *self, const gchar *agent_id)
{
    return agent_id != NULL && self->agents != NULL &&
           clawt_agent_manager_get(self->agents, agent_id) != NULL;
}

static void
feed_activity(ClawtDaemon *self, ClawtAgent *agent)
{
    ClawtDaemonActivity activity;

    /*
     * The waits-only reading: an open task with no wait and no turn is
     * exactly the orphan the watch looks for, and the roster's `waiting`
     * (which counts that task) would hide it.
     */
    clawt_daemon_activity_get(self, agent, &activity);
    clawt_stuck_watch_set_activity(self->stuck, clawt_agent_get_id(agent),
                                   activity.wait_activity);
    clawt_daemon_activity_clear(&activity);
}

/* What the watch is told about @task: its owner, parent and state. */
static void
feed_task(ClawtDaemon *self, ClawtTask *task)
{
    const gchar *assignee = clawt_task_get_assignee(task);
    const gchar *parent_id = clawt_task_get_parent_id(task);
    ClawtTask *parent = (parent_id != NULL && self->tasks != NULL)
        ? clawt_task_manager_get(self->tasks, parent_id) : NULL;
    const gchar *ended_by = NULL;
    gboolean hands_back = TRUE;

    /*
     * A child its parent's owner ended owes that owner nothing: the turn
     * that did it already knows.  Cancelled, or accepted and closed as
     * done (VENTURE #1081) -- a completed task with a reviewer was
     * accepted, and by that reviewer.
     */
    if (clawt_task_get_state(task) == CLAWT_TASK_COMPLETED)
        ended_by = clawt_task_get_reviewer(task);
    else
        ended_by = clawt_task_get_cancelled_by(task);

    if (parent != NULL && ended_by != NULL &&
        g_strcmp0(ended_by, clawt_task_get_assignee(parent)) == 0)
        hands_back = FALSE;

    /*
     * The owner's activity with it, read from the agent: an agent added
     * since start that has never run publishes no agent.activity, and the
     * watch would never learn that it is idle.  Setting what is already
     * set changes nothing.
     */
    if (is_local_agent(self, assignee))
        feed_activity(self, clawt_agent_manager_get(self->agents, assignee));

    clawt_stuck_watch_update_task(self->stuck, clawt_task_get_id(task),
                                  is_local_agent(self, assignee)
                                      ? assignee : NULL,
                                  parent_id, clawt_task_get_state(task),
                                  hands_back);
}

/*
 * Drops @agent_id's hung-turn CPU baseline from the shared busy watch.
 *
 * The baseline is kept under "stuck:<agent>", which the turn code's own
 * cleanup (it forgets the bare agent id) never reaches.  Without this an
 * agent that is removed -- an ephemeral one, made and dropped all day --
 * leaves its entry behind for the life of the daemon.  Called when the
 * agent stops working and when it is removed; the next measurement then
 * starts from a fresh first sample, which is what a new turn wants.
 */
static void
forget_cpu_baseline(ClawtDaemon *self, const gchar *agent_id)
{
    g_autofree gchar *key = NULL;

    if (self->busy_watch == NULL || agent_id == NULL)
        return;

    key = g_strconcat(CPU_KEY_PREFIX, agent_id, NULL);
    clawt_busy_watch_forget(self->busy_watch, key);
}

/*
 * Whether every turn @agent is running is known to be about some other
 * task than @task_id.  A turn that names no task may be about this one.
 */
static gboolean
turns_are_elsewhere(ClawtAgent *agent, const gchar *task_id)
{
    g_autoptr(GPtrArray) rooms = clawt_agent_dup_running_rooms(agent);
    guint i;

    for (i = 0; i < rooms->len; i++) {
        const gchar *key = g_ptr_array_index(rooms, i);
        const gchar *on = clawt_agent_get_turn_task_id_in(
            agent, (key[0] == '\x01') ? NULL : key);

        if (on == NULL || g_strcmp0(on, task_id) == 0)
            return FALSE;
    }

    return rooms->len > 0;
}

/*
 * @agent_id started a turn (@working) or set a wait: the stalls of its
 * marked tasks are over, except those a turn about other work leaves be.
 */
static void
unmark_for_agent(ClawtDaemon *self, const gchar *agent_id, gboolean working)
{
    ClawtAgent *agent = (self->agents != NULL)
        ? clawt_agent_manager_get(self->agents, agent_id) : NULL;
    GHashTableIter iter;
    gpointer key;

    if (agent == NULL || self->tasks == NULL || self->stuck_marked == NULL)
        return;

    g_hash_table_iter_init(&iter, self->stuck_marked);
    while (g_hash_table_iter_next(&iter, &key, NULL)) {
        ClawtTask *task = clawt_task_manager_get(self->tasks, key);

        /* already cleared by the task moving, or gone: just forget it */
        if (task == NULL || clawt_task_get_stuck_since(task) == 0) {
            g_hash_table_iter_remove(&iter);
            continue;
        }

        if (g_strcmp0(clawt_task_get_assignee(task), agent_id) != 0 ||
            (working && turns_are_elsewhere(agent, key)))
            continue;

        clawt_task_set_stuck_since(task, 0);
        g_hash_table_iter_remove(&iter);
    }
}

static void
on_bus_event(ClawtEventBus *bus, ClawtEvent *event, gpointer user_data)
{
    ClawtDaemon *self = user_data;
    /*
     * `what`, not `kind`: tools/clawt-client-parity.sh reads
     * `kind, "..."` in the daemon's sources as an IPC frame it answers,
     * and these are bus events it listens to.
     */
    const gchar *what = clawt_event_get_kind(event);
    const gchar *subject = clawt_event_get_subject(event);
    const gchar *agent_id;
    const gchar *task_id;
    gint value;

    (void)bus;

    if (self->stuck == NULL || what == NULL)
        return;

    if (g_strcmp0(what, "agent.activity") == 0) {
        /*
         * The event's `activity` is the roster's reading, which counts an
         * open task as waiting (#198/#306).  The watch wants the
         * waits-only reading, as feed_activity() gives it: read that from
         * the agent, in memory, and fall back to the event's nick only for
         * an agent this daemon does not hold.
         */
        ClawtAgent *agent = is_local_agent(self, subject)
            ? clawt_agent_manager_get(self->agents, subject) : NULL;
        gboolean known = FALSE;

        if (agent != NULL) {
            ClawtDaemonActivity activity;

            clawt_daemon_activity_get(self, agent, &activity);
            value = (gint)activity.wait_activity;
            clawt_daemon_activity_clear(&activity);
            known = TRUE;
        } else if (subject != NULL) {
            known = clawt_enum_from_nick(CLAWT_TYPE_AGENT_ACTIVITY,
                clawt_event_get_detail(event, "activity"), &value);
        }

        if (known) {
            clawt_stuck_watch_set_activity(self->stuck, subject,
                                           (ClawtAgentActivity)value);

            if ((ClawtAgentActivity)value != CLAWT_AGENT_ACTIVITY_IDLE)
                unmark_for_agent(self, subject,
                    (ClawtAgentActivity)value == CLAWT_AGENT_ACTIVITY_WORKING);

            /* Out of its turn: no hung-turn measurement left to keep. */
            if ((ClawtAgentActivity)value != CLAWT_AGENT_ACTIVITY_WORKING)
                forget_cpu_baseline(self, subject);
        }
        return;
    }

    if (g_strcmp0(what, "agent.typing") == 0) {
        const gchar *room = clawt_event_get_detail(event, "room");

        if (subject != NULL &&
            g_strcmp0(clawt_event_get_detail(event, "typing"), "true") == 0 &&
            room != NULL && g_str_has_prefix(room, TASK_ROOM_PREFIX))
            clawt_stuck_watch_set_turn_task(self->stuck, subject,
                                            room + strlen(TASK_ROOM_PREFIX));
        return;
    }

    if (g_strcmp0(what, "agent.created") == 0 && is_local_agent(self, subject)) {
        feed_activity(self, clawt_agent_manager_get(self->agents, subject));
        return;
    }

    if (g_strcmp0(what, "agent.removed") == 0) {
        clawt_stuck_watch_forget_agent(self->stuck, subject);
        forget_cpu_baseline(self, subject);
        return;
    }

    if (g_strv_contains(not_heard, what))
        return;

    if (g_strcmp0(what, "task.changed") == 0 && subject != NULL &&
        self->tasks != NULL) {
        ClawtTask *task = clawt_task_manager_get(self->tasks, subject);

        if (task != NULL) {
            feed_task(self, task);

            /*
             * Not marked: if the watch had reported it, the task has
             * moved since, and a later stall is a new one.
             */
            if (clawt_task_get_stuck_since(task) == 0)
                clawt_stuck_watch_rearm(self->stuck, subject);
        }
    }

    /*
     * Who and what it is about, the way the pod module reads it: an
     * `agent` detail, else a message's sender, else the subject -- which
     * for the agent.*, turn.* and wait.* kinds is the agent, and for
     * anything else names nobody the watch knows.
     */
    agent_id = clawt_event_get_detail(event, "agent");
    if (agent_id == NULL)
        agent_id = (g_strcmp0(what, "message") == 0)
            ? clawt_event_get_detail(event, "from") : subject;

    task_id = clawt_event_get_detail(event, "task");
    if (task_id == NULL && g_str_has_prefix(what, "task."))
        task_id = subject;

    clawt_stuck_watch_note_event(self->stuck, agent_id, task_id);
}

/* The sentence the alert row and a pod's `message` say. */
static gchar *
stuck_sentence(ClawtDaemon *self, const gchar *task_id, const gchar *agent_id,
               ClawtStuckSignal signal, gint64 since_us, const gchar *child)
{
    ClawtTask *task = (self->tasks != NULL)
        ? clawt_task_manager_get(self->tasks, task_id) : NULL;
    const gchar *title = (task != NULL) ? clawt_task_get_title(task) : NULL;
    g_autofree gchar *label = (title != NULL && *title != '\0')
        ? g_strdup_printf("%s (%s)", task_id, title) : g_strdup(task_id);
    gint64 minutes = MAX((g_get_real_time() - since_us) / G_USEC_PER_SEC / 60,
                         0);

    switch (signal) {
    case CLAWT_STUCK_ORPHANED:
        return g_strdup_printf(
            "Task %s is stuck: %s has been idle for %" G_GINT64_FORMAT
            " min with it still open.", label, agent_id, minutes);
    case CLAWT_STUCK_MISSED_HANDBACK:
        return g_strdup_printf(
            "Task %s is stuck: its child %s settled %" G_GINT64_FORMAT
            " min ago and %s has not taken a turn since.", label,
            child != NULL ? child : "?", minutes, agent_id);
    case CLAWT_STUCK_HUNG_TURN:
        return g_strdup_printf(
            "Task %s is stuck: %s is in a turn that has said nothing for %"
            G_GINT64_FORMAT " min, and its processes are not using the CPU.",
            label, agent_id, minutes);
    case CLAWT_STUCK_NONE:
    default:
        return g_strdup_printf("Task %s is stuck.", label);
    }
}

/*
 * Whether orchestration.stuck.nudge_signals lists @signal.  Never a hung
 * turn, whatever the file says: that turn is still running, a message
 * cannot reach it before it ends, and the turn watchdog owns it.  The
 * configuration check refuses the name too (clawt_config_validate()).
 */
static gboolean
signal_nudges(ClawtDaemon *self, ClawtStuckSignal signal)
{
    g_auto(GStrv) listed = NULL;
    const gchar *nick = clawt_stuck_signal_nick(signal);
    guint i;

    if (self->config == NULL || signal == CLAWT_STUCK_HUNG_TURN ||
        signal == CLAWT_STUCK_NONE ||
        !clawt_config_get_boolean(self->config,
                                  "orchestration.stuck.nudge_assignee"))
        return FALSE;

    listed = clawt_config_get_string_list(self->config,
                                          "orchestration.stuck.nudge_signals");

    for (i = 0; listed != NULL && listed[i] != NULL; i++)
        if (g_strcmp0(g_strstrip(listed[i]), nick) == 0)
            return TRUE;

    return FALSE;
}

/*
 * Whether @agent may be handed a turn now.  Running (or coming up, or
 * running with a sick link), enabled, and not paused on its session
 * allowance.  Not a stopped agent: somebody stopped it, nothing in
 * clawtilla starts one behind their back, and its work is handed back
 * to it with a line saying so when it starts (rehand_task()).
 */
static gboolean
agent_may_be_nudged(ClawtDaemon *self, ClawtAgent *agent)
{
    ClawtAgentConfig *config = clawt_agent_get_config(agent);
    ClawtAgentRuntime *runtime = clawt_agent_get_runtime(agent);
    ClawtAgentState state;

    if (config != NULL && !clawt_agent_config_get_boolean(config, "enabled"))
        return FALSE;

    if (runtime != NULL &&
        clawt_agent_runtime_is_paused(runtime,
                                      g_get_real_time() / G_USEC_PER_SEC))
        return FALSE;

    if (self->stuck_running_func != NULL)
        return self->stuck_running_func(self, clawt_agent_get_id(agent));

    state = clawt_agent_get_state(agent);
    return state == CLAWT_AGENT_STATE_RUNNING ||
           state == CLAWT_AGENT_STATE_STARTING ||
           state == CLAWT_AGENT_STATE_DEGRADED;
}

/*
 * The conversation @task's work is in, which is where a nudge goes: its
 * own room when it has one, else the room its delegator and assignee
 * share, which is where an assignment without a room of its own arrives.
 * A `task:` room made now would be a new session key, and the agent
 * would take up the same work in a second session -- the very thing a
 * nudge must not do.
 */
static ClawtRoom *
nudge_room(ClawtDaemon *self, ClawtTask *task)
{
    const gchar *assignee = clawt_task_get_assignee(task);
    const gchar *origin = clawt_task_get_origin(task);
    ClawtRoom *room = NULL;

    if (self->rooms == NULL)
        return NULL;

    if (clawt_task_get_thread_room(task) != NULL)
        room = clawt_room_manager_get(self->rooms,
                                      clawt_task_get_thread_room(task));
    if (room != NULL && !clawt_room_has_member(room, assignee))
        room = NULL;

    if (room == NULL && origin != NULL && g_strcmp0(origin, assignee) != 0)
        room = clawt_room_manager_get_direct(self->rooms, origin, assignee);

    return room;
}

/* What the nudge says to @agent_id about @task. */
static gchar *
nudge_text(ClawtTask *task, const gchar *agent_id, ClawtStuckSignal signal,
           gint64 minutes, const gchar *child, const gchar *note)
{
    g_autofree gchar *title = clawt_fed_task_title(task);
    g_autofree gchar *label = (title != NULL && *title != '\0')
        ? g_strdup_printf("%s (%s)", clawt_task_get_id(task), title)
        : g_strdup(clawt_task_get_id(task));
    g_autoptr(GString) body = g_string_new("[not from clawtilla] ");

    (void)agent_id;

    if (signal == CLAWT_STUCK_MISSED_HANDBACK)
        g_string_append_printf(body,
            "Task %s is still open. Its child %s settled %" G_GINT64_FORMAT
            " min ago and you have not taken a turn since: read its result "
            "with clawtilla_task_result, then carry the task on.", label,
            child != NULL ? child : "?", minutes);
    else
        g_string_append_printf(body,
            "Task %s is still open and you have been idle on it for %"
            G_GINT64_FORMAT " min with no wait set.", label, minutes);

    g_string_append_printf(body, " Last note: %s.", note != NULL ? note
                                                                  : "none");
    g_string_append(body,
        " Carry it on, set a wait (clawtilla_wait_until), report progress "
        "(clawtilla_task_progress), or finish it (clawtilla_task_complete). "
        "If you stop with it still open, make clawtilla_task_progress the "
        "last thing you call: a turn that just ends is taken as the task "
        "finishing, with your last words as its result.");

    return g_string_free(g_steal_pointer(&body), FALSE);
}

/*
 * Nudges @task's assignee about the stall just marked: once per episode
 * (the caller only asks for a stall it has just marked), up to
 * orchestration.stuck.max_nudges over the task's life.  Answers whether a
 * nudge was queued.
 *
 * Only an assignee this daemon runs, on a task that is its to move: a
 * blocked, unassigned or in-review task is waiting on somebody else, and
 * the watch does not report those anyway.  Over its daily budget the
 * router refuses the message, and that is a nudge not sent, not counted.
 */
static gboolean
nudge_assignee(ClawtDaemon *self, ClawtTask *task, const gchar *agent_id,
               ClawtStuckSignal signal, gint64 since_us, const gchar *child,
               const gchar *note)
{
    const gchar *assignee = clawt_task_get_assignee(task);
    ClawtTaskState state = clawt_task_get_state(task);
    ClawtAgent *agent;
    ClawtRoom *room;
    gint64 max_nudges;
    gint64 minutes = MAX((g_get_real_time() - since_us) / G_USEC_PER_SEC / 60,
                         0);
    g_autoptr(ClawtMessage) message = NULL;
    g_autoptr(GError) error = NULL;
    g_autofree gchar *body = NULL;

    if (self->router == NULL || !signal_nudges(self, signal))
        return FALSE;

    if (assignee == NULL || g_strcmp0(assignee, agent_id) != 0 ||
        !is_local_agent(self, assignee))
        return FALSE;

    if (state != CLAWT_TASK_PENDING && state != CLAWT_TASK_RUNNING)
        return FALSE;

    max_nudges = clawt_config_get_int(self->config,
                                      "orchestration.stuck.max_nudges");
    if (max_nudges <= 0 ||
        (gint64)clawt_task_get_stuck_nudges(task) >= max_nudges) {
        g_debug("stuck: %s's assignee %s has had its %" G_GINT64_FORMAT
                " nudge(s); not nudged again", clawt_task_get_id(task),
                assignee, MAX(max_nudges, 0));
        return FALSE;
    }

    agent = clawt_agent_manager_get(self->agents, assignee);
    if (!agent_may_be_nudged(self, agent))
        return FALSE;

    room = nudge_room(self, task);
    if (room == NULL)
        return FALSE;

    body = nudge_text(task, assignee, signal, minutes, child, note);
    message = clawt_message_new(clawt_room_get_id(room), CLAWT_SYSTEM_SENDER,
                                body);
    clawt_message_set_composed(message, TRUE);
    clawt_message_set_task_id(message, clawt_task_get_id(task));
    clawt_message_set_depth(message, 0);
    clawt_message_set_only_for(message, assignee);
	clawt_message_set_work(message, TRUE);

    if (clawt_mailbox_router_send(self->router, message, &error) < 0) {
        g_message("stuck: %s's assignee %s was not nudged: %s",
                  clawt_task_get_id(task), assignee,
                  error != NULL ? error->message : "no reason");
        return FALSE;
    }

    /* counted and stored: the cap is the task's, across restarts */
    clawt_task_set_stuck_nudges(task, clawt_task_get_stuck_nudges(task) + 1);
    if (self->tasks != NULL)
        clawt_task_manager_save(self->tasks, task, NULL);

    return TRUE;
}

/*
 * Marks @task_id, tells its delegator and nudges its assignee, unless
 * this stall was already said: the watch can report again (its owner
 * took a turn on other work and went idle) without the task having
 * moved.  Answers whether the assignee was nudged.
 */
static gboolean
mark_and_tell(ClawtDaemon *self, const gchar *task_id, const gchar *agent_id,
              ClawtStuckSignal signal, gint64 since_us, const gchar *child,
              const gchar *message)
{
    ClawtTask *task = (self->tasks != NULL)
        ? clawt_task_manager_get(self->tasks, task_id) : NULL;
    g_autofree gchar *clipped = NULL;
    g_autofree gchar *note = NULL;
    g_autofree gchar *text = NULL;
    gint64 minutes = MAX((g_get_real_time() - since_us) / G_USEC_PER_SEC / 60,
                         0);

    if (task == NULL || clawt_task_get_stuck_since(task) > 0)
        return FALSE;

    clawt_task_set_stuck_since(task, MAX(since_us / G_USEC_PER_SEC, 1));
    g_hash_table_add(self->stuck_marked, g_strdup(task_id));

    /* the note is an agent's words inside the daemon's own notice */
    if (clawt_task_get_progress_note(task) != NULL) {
        clipped = clawt_utf8_truncate(clawt_task_get_progress_note(task), 500,
                                      FALSE);
        note = clawt_preamble_escape(clipped);
    }

    if (signal == CLAWT_STUCK_ORPHANED) {
        text = g_strdup_printf(
            "%s has been idle on %s for %" G_GINT64_FORMAT " min with no "
            "pending wait or turn; last note: %s", agent_id, task_id, minutes,
            note != NULL ? note : "none");
    } else {
        g_autofree gchar *safe = clawt_preamble_escape(message);

        text = g_strdup_printf("%s Last note: %s", safe,
                               note != NULL ? note : "none");
    }

    clawt_daemon_send_stuck_notice(self, task, text);

    return nudge_assignee(self, task, agent_id, signal, since_us, child, note);
}

static void
on_stuck(ClawtStuckWatch *watch, const gchar *task_id, const gchar *agent_id,
         gint signal, gint64 since_us, const gchar *child, gpointer user_data)
{
    ClawtDaemon *self = user_data;
    g_autoptr(ClawtEvent) event = NULL;
    g_autofree gchar *since = NULL;
    g_autofree gchar *message = NULL;
    const gchar *nick = clawt_stuck_signal_nick((ClawtStuckSignal)signal);
    gboolean nudged;

    (void)watch;

    if (self->bus == NULL || task_id == NULL)
        return;

    message = stuck_sentence(self, task_id, agent_id,
                             (ClawtStuckSignal)signal, since_us, child);
    since = g_strdup_printf("%" G_GINT64_FORMAT,
                            MAX(since_us / G_USEC_PER_SEC, 1));

    g_message("stuck: %s (%s)", message, nick);

    /* before the event, so whoever hears it reads a marked task */
    nudged = mark_and_tell(self, task_id, agent_id, (ClawtStuckSignal)signal,
                           since_us, child, message);

    event = clawt_event_new("task.stuck", task_id);
    clawt_event_set_detail(event, "task", task_id);
    if (agent_id != NULL)
        clawt_event_set_detail(event, "agent", agent_id);
    clawt_event_set_detail(event, "signal", nick);
    clawt_event_set_detail(event, "since", since);
    if (child != NULL)
        clawt_event_set_detail(event, "child", child);
    clawt_event_set_detail(event, "message", message);
    /* the nudge, where the board and the log can see it was sent */
    if (nudged)
        clawt_event_set_detail(event, "nudge_sent", "true");
    clawt_event_bus_publish(self->bus, event);
}

static gboolean
stuck_cpu(const gchar *agent_id, gboolean begin, gpointer user_data)
{
    ClawtDaemon *self = user_data;
    g_autofree gchar *key = g_strconcat(CPU_KEY_PREFIX, agent_id, NULL);

    return clawt_daemon_turn_tree_busy(self, key, agent_id, begin);
}

/* A minutes key as the watch's milliseconds, 0 for off or nonsense. */
static guint
minutes_ms(ClawtDaemon *self, const gchar *key)
{
    gint64 minutes = (self->config != NULL)
        ? clawt_config_get_int(self->config, key) : 0;

    if (minutes <= 0)
        return 0;

    return (guint)MIN(minutes * 60 * 1000, (gint64)G_MAXUINT);
}

void
clawt_daemon_stuck_configure(ClawtDaemon *self)
{
    g_return_if_fail(CLAWT_IS_DAEMON(self));

    if (self->stuck == NULL)
        return;

    clawt_stuck_watch_set_budgets(
        self->stuck,
        minutes_ms(self, "orchestration.stuck.orphaned_minutes"),
        minutes_ms(self, "orchestration.stuck.missed_handback_minutes"),
        minutes_ms(self, "orchestration.stuck.hung_turn_minutes"));
}

void
clawt_daemon_stuck_set_running_func(ClawtDaemon *self,
                                    gboolean (*func)(ClawtDaemon *self,
                                                     const gchar *agent_id))
{
    g_return_if_fail(CLAWT_IS_DAEMON(self));
    self->stuck_running_func = func;
}

void
clawt_daemon_stuck_setup(ClawtDaemon *self)
{
    g_autoptr(GPtrArray) tasks = NULL;
    GPtrArray *agents;
    guint i;

    g_return_if_fail(CLAWT_IS_DAEMON(self));

    if (self->stuck != NULL || self->bus == NULL)
        return;

    self->stuck_marked = g_hash_table_new_full(g_str_hash, g_str_equal,
                                               g_free, NULL);
    self->stuck = clawt_stuck_watch_new(self->main_context);
    clawt_stuck_watch_set_cpu_func(self->stuck, stuck_cpu, self, NULL);
    g_signal_connect(self->stuck, "stuck", G_CALLBACK(on_stuck), self);
    clawt_daemon_stuck_configure(self);

    /*
     * Where the fleet stands, once.  Agents first, so a task seeded
     * against an idle owner starts its clock now rather than at the
     * owner's next change.
     */
    agents = (self->agents != NULL)
        ? clawt_agent_manager_list(self->agents) : NULL;
    for (i = 0; agents != NULL && i < agents->len; i++)
        feed_activity(self, g_ptr_array_index(agents, i));

    tasks = (self->tasks != NULL)
        ? clawt_task_manager_list(self->tasks, NULL, FALSE) : NULL;
    for (i = 0; tasks != NULL && i < tasks->len; i++)
        feed_task(self, g_ptr_array_index(tasks, i));

    self->stuck_bus_handler = g_signal_connect(self->bus, "event",
                                               G_CALLBACK(on_bus_event), self);
}

void
clawt_daemon_stuck_teardown(ClawtDaemon *self)
{
    g_return_if_fail(CLAWT_IS_DAEMON(self));

    if (self->bus != NULL && self->stuck_bus_handler != 0)
        g_signal_handler_disconnect(self->bus, self->stuck_bus_handler);
    self->stuck_bus_handler = 0;

    if (self->stuck != NULL)
        g_signal_handlers_disconnect_by_func(self->stuck,
                                             G_CALLBACK(on_stuck), self);

    /* the timers go with it: one left armed would fire into a stopped daemon */
    g_clear_object(&self->stuck);
    g_clear_pointer(&self->stuck_marked, g_hash_table_unref);
}
