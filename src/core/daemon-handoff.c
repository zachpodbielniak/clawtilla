/*
 * daemon-handoff.c - Moving ownership of a task, after the turn that asked
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * `clawtilla_handoff` queues; this runs the queue.  Three properties are
 * the whole of the design, and each of them is a bug somewhere else in
 * this tree that was paid for once already:
 *
 *   **It runs at a turn boundary.**  An agent asking for a handoff must
 *   not wait on the recipient, because the recipient may be mid-turn and
 *   a turn is minutes.  So the tool answers immediately and
 *   clawt_daemon_turn_settle() drains the queue -- which also means the
 *   source has finished writing whatever it was writing before the task
 *   moves out from under it.
 *
 *   **Everything is re-read before it runs.**  Between queueing and
 *   running, an agent can be deleted, a team can be re-arranged, the
 *   task can be completed by somebody else and the recipient can start
 *   another turn.  A handoff that trusted the arguments it was given
 *   would start a turn on an agent that is now busy, or resurrect a task
 *   that has ended.  This is the same rule the decision inbox already
 *   has for anything a person could sleep through.
 *
 *   **Every outcome leaves a receipt and says something in the room.**
 *   Agent-to-agent turns cost real money, and an exchange nobody can see
 *   is the mistake peer coordination exists to prevent.  The receipts
 *   are durable because #ClawtTaskManager is not: after a restart they
 *   are the only answer clawtilla has to "what happened to the thing I
 *   handed over", and an agent that reads silence as "it never happened"
 *   hands the same work over again.
 */

#include "clawtilla.h"

#include "core/clawt-daemon.h"
#include "core/clawt-daemon-private.h"

/*
 * Where the queue and the receipts live.
 *
 * Beside the mailboxes and the decision inbox, under the state directory
 * the daemon already holds a flock on -- one daemon owns this at a time,
 * and that is what the lock is for.
 */
#define HANDOFF_DATABASE_NAME "handoffs.db"

static gint64
receipt_keep_seconds(ClawtDaemon *self)
{
    gint64 days;

    if (self->config == NULL)
        return 0;

    days = clawt_config_get_int(self->config,
                                "orchestration.handoff_receipt_days");

    return (days > 0) ? days * 24 * 60 * 60 : 0;
}

static guint
busy_retries(ClawtDaemon *self)
{
    gint64 retries;

    if (self->config == NULL)
        return 0;

    retries = clawt_config_get_int(self->config,
                                   "orchestration.handoff_busy_retries");

    return (retries > 0) ? (guint)retries : 0;
}

/* ── Saying what happened ────────────────────────────────────────── */

/*
 * The pair's room, if the two have one.
 *
 * clawt_room_manager_get_direct() makes it on demand, which is right:
 * two agents that have never spoken and are now handing work to each
 * other are exactly the pair whose conversation should start existing.
 */
static const gchar *
pair_room(ClawtDaemon *self, const gchar *a, const gchar *b)
{
    ClawtRoom *room;

    if (self->rooms == NULL || a == NULL || b == NULL)
        return NULL;

    room = clawt_room_manager_get_direct(self->rooms, a, b);

    return (room != NULL) ? clawt_room_get_id(room) : NULL;
}

/*
 * Writes one line into the pair's room and into each agent's own thread.
 *
 * Through clawt_mailbox_router_note(), which appends and delivers to
 * nobody: telling somebody that a handoff failed must not itself start
 * a turn, or a fleet with a misconfigured team spends money reporting
 * that it cannot hand anything over.
 *
 * Three places rather than one because they answer different questions.
 * The pair's room is where the exchange lives and is where a person
 * reads it back; each agent's own thread is where its operator is
 * looking.  A handoff that showed up in none of them would be an
 * agent-to-agent turn nobody could see, which is the thing peer
 * coordination is supposed to make visible rather than hide.
 */
static void
announce(ClawtDaemon *self, ClawtHandoff *handoff, const gchar *text)
{
    const gchar *from = clawt_handoff_get_from_agent(handoff);
    const gchar *to = clawt_handoff_get_to_agent(handoff);
    const gchar *room;

    if (self->router == NULL)
        return;

    room = pair_room(self, from, to);

    if (room != NULL) {
        clawt_handoff_set_room(handoff, room);
        clawt_mailbox_router_note(self->router, room, text, NULL);
    }

    /*
     * The agents themselves are addressed by id, which
     * clawt_mailbox_router_note() resolves to each one's conversation
     * with its operator.  A missing agent is not an error here: the
     * commonest reason a handoff settled at all is that one of them went
     * away, and failing to announce that would lose the only record of
     * it.
     */
    if (from != NULL)
        clawt_mailbox_router_note(self->router, from, text, NULL);

    if (to != NULL)
        clawt_mailbox_router_note(self->router, to, text, NULL);
}

static void
publish_handoff(ClawtDaemon *self, const gchar *kind, ClawtHandoff *handoff)
{
    g_autoptr(ClawtEvent) event = NULL;

    if (self->bus == NULL)
        return;

    event = clawt_event_new(kind, clawt_handoff_get_task_id(handoff));
    clawt_event_set_detail(event, "handoff", clawt_handoff_get_id(handoff));
    clawt_event_set_detail(event, "from",
                           clawt_handoff_get_from_agent(handoff));
    clawt_event_set_detail(event, "to", clawt_handoff_get_to_agent(handoff));
    clawt_event_set_detail(event, "state",
                           clawt_enum_to_nick(CLAWT_TYPE_HANDOFF_STATE,
                               (gint)clawt_handoff_get_state(handoff)));

    if (clawt_handoff_get_verdict(handoff) != NULL)
        clawt_event_set_detail(event, "verdict",
                               clawt_handoff_get_verdict(handoff));

    clawt_event_bus_publish(self->bus, event);
}

/* Whether another handoff of @handoff's task to the same agent still waits. */
static gboolean
is_asked_again(ClawtDaemon *self, ClawtHandoff *handoff)
{
	g_autoptr(GPtrArray) queued = NULL;
	guint i;

	if (self->handoffs == NULL)
		return FALSE;

	queued = clawt_handoff_store_queued_from(self->handoffs, NULL);
	for (i = 0; queued != NULL && i < queued->len; i++) {
		ClawtHandoff *other = g_ptr_array_index(queued, i);

		if (g_strcmp0(clawt_handoff_get_id(other),
		              clawt_handoff_get_id(handoff)) != 0 &&
		    g_strcmp0(clawt_handoff_get_task_id(other),
		              clawt_handoff_get_task_id(handoff)) == 0 &&
		    g_strcmp0(clawt_handoff_get_to_agent(other),
		              clawt_handoff_get_to_agent(handoff)) == 0)
			return TRUE;
	}

	return FALSE;
}

/*
 * Tells @to, which has read in @room_id that @task is its own, that it is
 * not.  Said where it read that, when it is still a member there.
 *
 * It names no task to the router: mail about a task goes to its owner.
 * And it does not quote the verdict, which is written to the giver.
 */
static void
tell_not_yours(ClawtDaemon *self, ClawtHandoff *handoff, ClawtTask *task,
               const gchar *to, const gchar *room_id)
{
	ClawtRoom *room = (self->rooms != NULL && room_id != NULL)
		? clawt_room_manager_get(self->rooms, room_id) : NULL;
	const gchar *owner = clawt_task_get_assignee(task);
	g_autofree gchar *title = clawt_preamble_escape(
		clawt_task_get_title(task));
	g_autofree gchar *now = NULL;
	g_autofree gchar *body = NULL;
	g_autoptr(ClawtMessage) message = NULL;
	g_autoptr(GError) error = NULL;

	if (self->router == NULL)
		return;

	if (clawt_task_is_finished(task))
		now = g_strdup_printf("it has ended as %s",
			clawt_enum_to_nick(CLAWT_TYPE_TASK_STATE,
			                   clawt_task_get_state(task)));
	else
		now = g_strdup_printf("it is %s's",
		                      owner != NULL ? owner : "nobody");

	body = g_strdup_printf(
		"[clawtilla] Task %s (%s) is not yours after all: you were told it "
		"was handed to you, and that handoff did not go through; %s. Do not "
		"work on it, and if you have started, stop there.",
		clawt_task_get_id(task), title, now);

	message = clawt_message_new(
		room != NULL && clawt_room_has_member(room, to) ? room_id : to,
		CLAWT_SYSTEM_SENDER, body);
	clawt_message_set_only_for(message, to);
	clawt_message_set_composed(message, TRUE);
	clawt_message_set_invites_reply(message, FALSE);
	clawt_message_set_depth(message, clawt_handoff_get_depth(handoff));
	/* Not for the digest: it may be at work on it. */
	clawt_message_set_priority(message, CLAWT_PRIORITY_HIGH);

	if (clawt_mailbox_router_send(self->router, message, &error) < 0)
		g_warning("handoff: %s could not be told that task %s is not its "
		          "own: %s", to, clawt_task_get_id(task),
		          error != NULL ? error->message : "nobody took it");
}

/*
 * A handoff that came to nothing after its notice had gone out -- a stop
 * came between the two, and by now it is refused -- leaves an agent told
 * that a task is its own which is not.  A notice still waiting is
 * withdrawn; one that has been read is answered, and is no longer the
 * notice of the next round, so the next handoff is told like any other.
 */
static void
take_back_notice(ClawtDaemon *self, ClawtHandoff *handoff, const gchar *why)
{
	ClawtMailboxFilter everything = { -1, 0, TRUE };
	const gchar *task_id = clawt_handoff_get_task_id(handoff);
	const gchar *to = clawt_handoff_get_to_agent(handoff);
	ClawtTask *task = (self->tasks != NULL && task_id != NULL)
		? clawt_task_manager_get(self->tasks, task_id) : NULL;
	ClawtAgent *taker = (self->agents != NULL && to != NULL)
		? clawt_agent_manager_get(self->agents, to) : NULL;
	ClawtMailbox *mailbox = (taker != NULL)
		? clawt_agent_get_mailbox(taker) : NULL;
	g_autoptr(GPtrArray) items = NULL;
	g_autofree gchar *read_in = NULL;
	guint round;
	guint i;

	if (task == NULL || mailbox == NULL)
		return;

	round = clawt_task_get_owner_round(task);
	items = clawt_mailbox_list(mailbox, &everything);
	for (i = 0; items != NULL && i < items->len; i++) {
		ClawtMailboxItem *item = g_ptr_array_index(items, i);
		ClawtMailboxState state = clawt_mailbox_item_get_state(item);
		const gchar *id = clawt_mailbox_item_get_id(item);
		g_autoptr(GError) error = NULL;
		gboolean done;

		if (state == CLAWT_MAILBOX_DEAD ||
		    clawt_mailbox_item_get_brief(item) <= round ||
		    g_strcmp0(clawt_mailbox_item_get_task_id(item), task_id) != 0)
			continue;

		if (state == CLAWT_MAILBOX_PENDING ||
		    state == CLAWT_MAILBOX_LEASED) {
			done = clawt_mailbox_drop(mailbox, id, why, &error);
		} else if (is_asked_again(self, handoff)) {
			/* It is about to be true: the next one settles it. */
			continue;
		} else {
			done = clawt_mailbox_set_item_brief(mailbox, id, round, &error);
			if (read_in == NULL)
				read_in = g_strdup(clawt_mailbox_item_get_room(item));
		}

		if (!done)
			g_warning("handoff: %s keeps the notice about task %s: %s", to,
			          task_id, error->message);
	}

	/* Whoever has the task anyway has nothing to be told. */
	if (read_in != NULL && (clawt_task_is_finished(task) ||
	    g_strcmp0(clawt_task_get_assignee(task), to) != 0))
		tell_not_yours(self, handoff, task, to, read_in);
}

/*
 * Ends one handoff, writes its receipt, and says so where it can be seen.
 *
 * One function for every terminal state, so there is no outcome that
 * reaches the store without reaching the room, or the room without
 * reaching the store.  The two drifted apart in the first draft of this
 * file, and a `denied` handoff was invisible to everybody but a reader
 * of the database.
 */
static void
settle(ClawtDaemon      *self,
       ClawtHandoff     *handoff,
       ClawtHandoffState state,
       const gchar      *verdict)
{
    g_autoptr(GError) error = NULL;

    clawt_handoff_set_verdict(handoff, verdict);
    clawt_handoff_set_state(handoff, state);

    if (state != CLAWT_HANDOFF_DONE)
        take_back_notice(self, handoff, verdict);

    announce(self, handoff, verdict);

    if (self->handoffs != NULL &&
        !clawt_handoff_store_update(self->handoffs, handoff, &error))
        g_warning("handoff: could not record the outcome of %s: %s",
                  clawt_handoff_get_id(handoff),
                  error != NULL ? error->message : "unknown");

    publish_handoff(self, "handoff.settled", handoff);
}

/* ── What the new owner is told ──────────────────────────────────── */

/*
 * Whether @task has not been handed over yet: it waits for the tasks it
 * was delegated `after`, or for its sender's rate limit.  Its delivery is
 * kept until then.
 */
static gboolean
is_held(ClawtDaemon *self, ClawtTask *task)
{
    if (clawt_task_get_state(task) == CLAWT_TASK_BLOCKED)
        return clawt_task_get_waiting_on(task) == NULL;

    return self->task_store != NULL &&
           clawt_task_get_state(task) == CLAWT_TASK_PENDING &&
           clawt_task_store_has_delivery(self->task_store,
                                         clawt_task_get_id(task));
}

/*
 * What a task handed on while it waits on somebody says about that, or "".
 * Its new owner did not ask the question and cannot see that anybody did.
 */
static gchar *
waiting_paragraph(ClawtTask *task, const gchar *to)
{
    const gchar *party = clawt_task_get_waiting_on(task);
    const gchar *asked_by = clawt_task_get_asked_by(task);
    g_autofree gchar *question = NULL;

    if (clawt_task_get_state(task) != CLAWT_TASK_BLOCKED || party == NULL)
        return g_strdup("");

    question = clawt_preamble_escape(clawt_task_get_question(task));

    if (g_strcmp0(party, to) == 0)
        return g_strdup_printf(
            "\n\nIt was waiting for you to answer %s, and is not any more, "
            "since it is yours. What you were asked:\n%s", asked_by,
            question != NULL ? question : "(nothing recorded)");

    return g_strdup_printf(
        "\n\nIt is blocked, waiting on %s. You will be told here when that "
        "is over, with the answer if there is one: do not ask again.%s%s",
        party, question != NULL ? " What was asked:\n" : "",
        question != NULL ? question : "");
}

/*
 * The notice that gives @task to its new owner, now or, @held, when what
 * holds it is over.
 *
 * The same closing contract a delegation carries, from the same function
 * -- handed-off work settles the same way, and two texts describing how a
 * task ends would drift into two lifecycles.
 */
static gchar *
handoff_notice(ClawtHandoff *handoff, ClawtTask *task, gboolean held)
{
    g_autofree gchar *guidance = clawt_task_assignment_guidance_for(task);
    g_autofree gchar *waiting = NULL;
    g_autofree gchar *reason = NULL;
    g_autofree gchar *prompt = NULL;
    const gchar *again = "";

    /*
     * An agent that had it before may have been handed its first brief and
     * not have come to it: that one is with its CLI, out of reach, and
     * read as a second piece of work it was done twice (#1033).
     */
    if (clawt_task_has_left(task, clawt_handoff_get_to_agent(handoff)))
        again = " You had it before. If an earlier assignment of this same "
                "task still reaches you, before this or after, it is this "
                "work: do it once.";

    /*
     * The reason and the task's prompt are agents' words inside the
     * daemon's own notice, and the notice goes out under the giver's name,
     * so the router would escape it whole -- the genuine opening line with
     * it.  So the quoted parts are escaped here and the message is marked
     * composed by whoever sends it.
     */
    reason = clawt_preamble_escape(clawt_handoff_get_reason(handoff));
    /* Fenced when another fleet wrote it (VENTURE #1034). */
    prompt = clawt_fed_task_asked(task, clawt_task_get_prompt(task));
    waiting = waiting_paragraph(task, clawt_handoff_get_to_agent(handoff));

    return g_strdup_printf(
        "[clawtilla] %s has handed you task %s. %s%s\n\nWhy you: %s%s\n\n"
        "What the task is:\n%s%s",
        clawt_handoff_get_from_agent(handoff), clawt_task_get_id(task),
        held ? "It was held until now and nobody has started it: it is "
               "yours to do."
             : "It is yours now -- they are no longer working on it.",
        again,
        reason != NULL ? reason : "not said", waiting,
        prompt != NULL ? prompt : "(nothing recorded)", guidance);
}

/*
 * Makes the room of @task's own, if it has one, its delegator's and @to's.
 * FALSE when it has none, or when @to is the delegator, who is that room's
 * other member already and has nobody to share it with.
 */
static gboolean
share_task_room(ClawtDaemon *self, ClawtTask *task, const gchar *to)
{
    const gchar *origin = clawt_task_get_origin(task);

    if (self->rooms == NULL || clawt_task_get_thread_room(task) == NULL ||
        origin == NULL || to == NULL || g_strcmp0(origin, to) == 0)
        return FALSE;

    clawt_room_manager_get_task(self->rooms, clawt_task_get_id(task), origin,
                                to);
    return TRUE;
}

void
clawt_daemon_task_notice_route(ClawtDaemon *self, ClawtTask *task,
                               const gchar *giver, const gchar *owner,
                               const gchar **out_target,
                               const gchar **out_sender)
{
    const gchar *origin = clawt_task_get_origin(task);
    const gchar *thread = clawt_task_get_thread_room(task);
    const gchar *sender = giver;
    ClawtRoom *room = (thread != NULL && self->rooms != NULL)
        ? clawt_room_manager_get(self->rooms, thread) : NULL;

    *out_target = owner;

    /*
     * The session is keyed on who the room is with, so what the new owner
     * is told first comes from whom every later word there comes from.
     */
    if (room != NULL && g_strcmp0(origin, owner) != 0 &&
        clawt_room_has_member(room, owner)) {
        *out_target = clawt_room_get_id(room);
        sender = origin;
    }

    *out_sender = (sender != NULL && self->agents != NULL &&
                   g_strcmp0(sender, owner) != 0 &&
                   clawt_agent_manager_get(self->agents, sender) != NULL)
        ? sender : CLAWT_SYSTEM_SENDER;
}

/* Ownership moves, and is written.  See run_one() for when. */
static void
move_task(ClawtDaemon *self, ClawtTask *task, const gchar *to)
{
    g_autofree gchar *what = NULL;
    g_autofree gchar *was = g_strdup(clawt_task_get_assignee(task));

    if (!clawt_task_transfer_owner(task, to))
        return;

    /* Back with its delegator, it is worked on where they talk to it. */
    if (!share_task_room(self, task, to) &&
        g_strcmp0(clawt_task_get_origin(task), to) == 0)
        clawt_task_set_thread_room(task, NULL);

    what = g_strdup_printf("handed over to %s", to);
    clawt_task_manager_save(self->tasks, task, what);

    /* What it was still to be told goes with it, once that is written. */
    if (self->router != NULL)
        clawt_mailbox_router_task_moved(self->router, task, was);

    /* Its new owner is whom it waited on, and nobody asks themselves. */
    if (g_strcmp0(clawt_task_get_waiting_on(task), to) == 0 &&
        clawt_task_get_state(task) == CLAWT_TASK_BLOCKED) {
        clawt_task_set_waiting_on(task, NULL);
        clawt_task_set_question(task, NULL);
        clawt_task_set_asked_by(task, NULL);
        clawt_task_manager_unblock(self->tasks, clawt_task_get_id(task));
    }
}

/*
 * Hands on a task that has not been handed over yet.
 *
 * What is held is rewritten for the new owner and stays held.  It used to
 * keep naming the old one, and the new one was told "it is yours now" at
 * once: it began before the work it was to wait for, and the release then
 * gave the same task to the agent that had given it away (#1020).
 *
 * Nobody is woken, so the new owner may be busy.  The delivery is written
 * first: cut between the two, the handoff is still queued and runs again.
 */
static void
hand_on_held(ClawtDaemon *self, ClawtHandoff *handoff, ClawtTask *task)
{
    const gchar *from = clawt_handoff_get_from_agent(handoff);
    const gchar *to = clawt_handoff_get_to_agent(handoff);
    const gchar *task_id = clawt_task_get_id(task);
    g_autofree gchar *body = handoff_notice(handoff, task, TRUE);
    g_autofree gchar *reason = NULL;
    g_autofree gchar *verdict = NULL;
    g_autoptr(JsonNode) held = NULL;
    g_autoptr(GError) error = NULL;
    guint limit = 0;

    /*
     * It goes out at this depth when it is released, and is refused then
     * if it is too deep, with nobody left to do the work: the task failed
     * and its new owner had never heard of it (#1023).  Refused now, as a
     * handoff of work that is not held is, it stays where it was.
     */
    if (clawt_loop_guard_depth_refused(
            self->guard,
            clawt_task_get_thread_room(task) != NULL
                ? clawt_room_manager_get(self->rooms,
                                         clawt_task_get_thread_room(task))
                : clawt_room_manager_get_direct(self->rooms, from, to),
            clawt_handoff_get_depth(handoff), &limit)) {
        verdict = g_strdup_printf(
            "Handing task %s to %s failed: it would be %d hops from the "
            "original request, and the limit is %u. It is still held, for "
            "whoever had it.", task_id, to, clawt_handoff_get_depth(handoff),
            limit);
        settle(self, handoff, CLAWT_HANDOFF_FAILED, verdict);
        return;
    }

    held = clawt_task_build_held_delivery("router", from, to, body,
                                          clawt_handoff_get_depth(handoff),
                                          CLAWT_PRIORITY_NORMAL, NULL);
    json_object_set_boolean_member(json_node_get_object(held), "composed",
                                   TRUE);

    if (!clawt_task_manager_hold_delivery(self->tasks, task_id, held,
                                          &error)) {
        verdict = g_strdup_printf("Handing task %s to %s failed: %s", task_id,
                                  to, error->message);
        settle(self, handoff, CLAWT_HANDOFF_FAILED, verdict);
        return;
    }

    move_task(self, task, to);

    reason = clawt_preamble_escape(clawt_handoff_get_reason(handoff));
    verdict = g_strdup_printf(
        "Task %s now belongs to %s, handed over by %s: %s. It has not "
        "started: it is still held, and %s gets it when what holds it is "
        "over.", task_id, to, from,
        reason != NULL ? reason : "no reason given", to);
    settle(self, handoff, CLAWT_HANDOFF_DONE, verdict);
}

/* ── Running one ─────────────────────────────────────────────────── */

/*
 * Whether @taker's mailbox has had the notice that begins @round of
 * @task_id: a stop came between sending it and moving the task.  Sent
 * again when the daemon was back, it was the same work twice.
 *
 * One in the dead letters was withdrawn or never arrived: counted, the
 * next handoff moved the task and told nobody.
 */
static gboolean
was_told(ClawtAgent *taker, const gchar *task_id, guint round)
{
	ClawtMailboxFilter everything = { -1, 0, TRUE };
	ClawtMailbox *mailbox = clawt_agent_get_mailbox(taker);
	g_autoptr(GPtrArray) items = NULL;
	guint i;

	if (mailbox == NULL)
		return FALSE;

	items = clawt_mailbox_list(mailbox, &everything);
	for (i = 0; items != NULL && i < items->len; i++) {
		ClawtMailboxItem *item = g_ptr_array_index(items, i);

		if (clawt_mailbox_item_get_state(item) != CLAWT_MAILBOX_DEAD &&
		    clawt_mailbox_item_get_brief(item) == round &&
		    g_strcmp0(clawt_mailbox_item_get_task_id(item), task_id) == 0)
			return TRUE;
	}

	return FALSE;
}

/*
 * Carries out a handoff that is at the front of the queue.
 *
 * Returns %TRUE when the handoff has settled one way or another, %FALSE
 * when it is to stay queued and be tried again.
 */
static gboolean
run_one(ClawtDaemon *self, ClawtHandoff *handoff)
{
    const gchar *from = clawt_handoff_get_from_agent(handoff);
    const gchar *to = clawt_handoff_get_to_agent(handoff);
    const gchar *task_id = clawt_handoff_get_task_id(handoff);
    ClawtAgent *giver;
    ClawtAgent *taker;
    ClawtTask *task;
    g_autofree gchar *body = NULL;
	gboolean sent = FALSE;
	gboolean told;
    g_autoptr(GError) error = NULL;

    /*
     * Everything is looked up again here rather than trusted from the
     * queue row.  Between the call and this moment a whole turn has
     * gone by, and on the restart path days may have.
     */
    task = (self->tasks != NULL)
        ? clawt_task_manager_get(self->tasks, task_id) : NULL;

    if (task == NULL) {
        g_autofree gchar *verdict = g_strdup_printf(
            "Handing task %s to %s was dropped: the task is no longer being "
            "tracked -- it was removed after the retention window, or the "
            "task store could not be read when the daemon started.",
            task_id, to);

        settle(self, handoff, CLAWT_HANDOFF_DROPPED, verdict);
        return TRUE;
    }

    if (clawt_task_is_finished(task)) {
        g_autofree gchar *verdict = g_strdup_printf(
            "Handing task %s to %s was dropped: it had already ended as %s "
            "by the time the handoff ran, so there was no ownership left to "
            "move.", task_id, to,
            clawt_enum_to_nick(CLAWT_TYPE_TASK_STATE,
                               clawt_task_get_state(task)));

        settle(self, handoff, CLAWT_HANDOFF_DROPPED, verdict);
        return TRUE;
    }

    /*
     * A best-of group or attempt is not a task to move.  The reviewer
     * who received it would rank work they now own, and the delegator
     * can do the same with a candidate.  Checked again here because the
     * tool's refusal is one call site: a row already queued, or queued
     * by anything other than the tool, would still move the checkout.
     */
    if (clawt_task_is_best_of_group(task) ||
        clawt_task_is_best_of_candidate(task)) {
        g_autofree gchar *verdict = g_strdup_printf(
            "Handing task %s to %s was refused: it is a best-of %s. "
            "cancel it and delegate again.",
            task_id, to,
            clawt_task_is_best_of_group(task) ? "group" : "candidate");

        settle(self, handoff, CLAWT_HANDOFF_DENIED, verdict);
        return TRUE;
    }

    /*
     * Finished since the tool was called, and with this very agent for a
     * verdict: the owner of a result cannot judge it, so it would wait
     * for one nobody may give.
     */
    if (clawt_task_get_state(task) == CLAWT_TASK_REVIEW &&
        g_strcmp0(clawt_task_get_reviewer(task), to) == 0) {
        g_autofree gchar *verdict = g_strdup_printf(
            "Handing task %s to %s was refused: it is finished, and %s is "
            "reviewing the result.", task_id, to, to);

        settle(self, handoff, CLAWT_HANDOFF_DENIED, verdict);
        return TRUE;
    }

    /*
     * Still with whoever had it when this was asked for.  The delegator
     * and the assignee may each give one task away in turns that overlap,
     * and both used to run: two agents were told "it is yours now" and
     * worked in the same checkout (VENTURE #1001).  The first to run
     * moves it; the other is told where it went.
     */
    if (clawt_handoff_get_owner(handoff) != NULL &&
        g_strcmp0(clawt_handoff_get_owner(handoff),
                  clawt_task_get_assignee(task)) != 0) {
        g_autofree gchar *verdict = g_strdup_printf(
            "Handing task %s to %s was dropped: it was %s's when that was "
            "asked for and is %s's now, so it had already moved.",
            task_id, to, clawt_handoff_get_owner(handoff),
            clawt_task_get_assignee(task) != NULL
                ? clawt_task_get_assignee(task) : "nobody");

        settle(self, handoff, CLAWT_HANDOFF_DROPPED, verdict);
        return TRUE;
    }

    taker = (self->agents != NULL)
        ? clawt_agent_manager_get(self->agents, to) : NULL;

    if (taker == NULL) {
        g_autofree gchar *verdict = g_strdup_printf(
            "Handing task %s to %s was dropped: there is no longer an agent "
            "called %s. The task is still yours.", task_id, to, to);

        settle(self, handoff, CLAWT_HANDOFF_DROPPED, verdict);
        return TRUE;
    }

    giver = (self->agents != NULL && from != NULL)
        ? clawt_agent_manager_get(self->agents, from) : NULL;

    if (giver == NULL) {
        g_autofree gchar *verdict = g_strdup_printf(
            "Handing task %s to %s was dropped: the agent that asked for it "
            "is no longer in the fleet, so there is nobody whose permission "
            "to check.", task_id, to);

        settle(self, handoff, CLAWT_HANDOFF_DROPPED, verdict);
        return TRUE;
    }

    /*
     * The team rule again, and not because the first check was
     * unreliable: a team can be re-arranged while a handoff sits in the
     * queue, and on the restart path an operator has had the whole
     * downtime to edit clawtilla.yaml.  Enforcing it only where it was
     * convenient would be a rule about that call site.
     */
    {
        g_autofree gchar *refusal = NULL;

        if (!clawt_team_may_assign(clawt_agent_get_config(giver),
                                   clawt_agent_get_config(taker),
                                   &refusal)) {
            g_autofree gchar *verdict = g_strdup_printf(
                "Handing task %s to %s was refused: %s", task_id, to,
                refusal != NULL ? refusal
                                : "that is not yours to assign");

            settle(self, handoff, CLAWT_HANDOFF_DENIED, verdict);
            return TRUE;
        }
    }

    if (is_held(self, task)) {
        hand_on_held(self, handoff, task);
        return TRUE;
    }

    /*
     * A busy recipient waits rather than being interrupted.  Delivering
     * into a running turn is what the mailbox is for, but a *handoff*
     * needs the recipient to read the reason and pick the work up, and
     * an item queued behind an agent that is mid-turn arrives with
     * whatever else is queued -- so it is held here where it can still
     * be reported if the agent never frees up.
     */
    told = g_strcmp0(clawt_task_get_assignee(task), to) != 0 &&
           was_told(taker, task_id, clawt_task_get_owner_round(task) + 1);

    /*
     * One that has the notice already is not waited for: it may be busy
     * with this very work, under somebody else's name.
     */
    if (!told && clawt_agent_get_busy(taker)) {
        guint attempts = clawt_handoff_get_attempts(handoff) + 1;
        guint limit = busy_retries(self);

        clawt_handoff_set_attempts(handoff, attempts);

        if (limit > 0 && attempts > limit) {
            g_autofree gchar *verdict = g_strdup_printf(
                "Handing task %s to %s was given up on: %s was still "
                "mid-turn after %u tries. Nothing went wrong and nobody "
                "refused -- they were busy. The task is still yours, so "
                "either do it or hand it to somebody else.",
                task_id, to, to, limit);

            settle(self, handoff, CLAWT_HANDOFF_BUSY_GAVE_UP, verdict);
            return TRUE;
        }

        /*
         * The attempt count is written back even though nothing has
         * settled.  A counter kept only in memory would restart at zero
         * on every daemon restart, and a handoff to an agent that is
         * permanently wedged would be retried for ever.
         */
        if (self->handoffs != NULL)
            clawt_handoff_store_update(self->handoffs, handoff, NULL);

        return FALSE;
    }

    body = handoff_notice(handoff, task, FALSE);

	/* The same refusals clawt_mailbox_router_send_to() made, kept. */
	if (told) {
		sent = TRUE;
	} else if (self->router != NULL && from != NULL && to != NULL) {
		g_autoptr(ClawtMessage) message = NULL;
		const gchar *target = NULL;
		const gchar *sender = NULL;
		guint limit = 0;

		/* In first, so what it is told is in the room it answers in. */
		share_task_room(self, task, to);
		clawt_daemon_task_notice_route(self, task, from, to, &target,
		                               &sender);

		/*
		 * In the task's room it goes out as the delegator's, and what the
		 * delegator has sent this minute is nothing the giver can help:
		 * it stays queued until the limit has room.  Refused, the task
		 * was left with an agent whose turn had ended on handing it over.
		 */
		if (g_strcmp0(sender, from) != 0 &&
			clawt_sender_kind_of(sender) != CLAWT_SENDER_SYSTEM) {
			gint64 wait = clawt_loop_guard_rate_wait(self->guard, sender);

			if (wait > 0) {
				share_task_room(self, task, clawt_task_get_assignee(task));
				clawt_daemon_tasks_wait_for_rate(self, wait);
				return FALSE;
			}
		}

		message = clawt_message_new(target, sender, body);
		if (g_strcmp0(target, to) != 0)
			clawt_message_set_only_for(message, to);
		clawt_message_set_task_id(message, task_id);
		/* For the round that begins when it moves, below. */
		clawt_message_set_brief(message, clawt_task_get_owner_round(task) +
			(g_strcmp0(clawt_task_get_assignee(task), to) != 0 ? 1 : 0));
		clawt_message_set_depth(message, clawt_handoff_get_depth(handoff));
		clawt_message_set_priority(message, CLAWT_PRIORITY_NORMAL);
		clawt_message_set_composed(message, TRUE);

		/* The router measures no message of clawtilla's own. */
		if (g_strcmp0(sender, CLAWT_SYSTEM_SENDER) == 0 &&
			clawt_loop_guard_depth_refused(self->guard,
				clawt_room_manager_get(self->rooms, target),
				clawt_handoff_get_depth(handoff), &limit))
			g_set_error(&error, CLAWT_ERROR, CLAWT_ERROR_LOOP_LIMIT,
			            "it would be %d hops from the original request, "
			            "and the limit is %u", clawt_handoff_get_depth(
				            handoff), limit);
		else
			sent = clawt_mailbox_router_send(self->router, message,
			                                 &error) >= 0;
		if (!sent)
			share_task_room(self, task, clawt_task_get_assignee(task));
	}

    if (!sent) {
        g_autofree gchar *verdict = g_strdup_printf(
            "Handing task %s to %s failed: %s", task_id, to,
            error != NULL ? error->message
                          : "there is nowhere to route it");

        settle(self, handoff, CLAWT_HANDOFF_FAILED, verdict);
        return TRUE;
    }

    /*
     * Ownership moves only once the delivery has been accepted.
     *
     * The other order looks equivalent and is not: a transfer written
     * before a refused send leaves a task whose assignee has never been
     * told about it, which reads to everybody -- the giver, the taker
     * and a person looking at the list -- as work in progress that
     * nobody is doing.  Enqueuing is what makes the recipient certain to
     * hear about it, since the mailbox is durable and survives them
     * being stopped.
     */
    move_task(self, task, to);

    {
		/* The giver's reason, quoted in a note a room's catch-up shows. */
		g_autofree gchar *reason =
			clawt_preamble_escape(clawt_handoff_get_reason(handoff));
        g_autofree gchar *verdict = g_strdup_printf(
            "Task %s now belongs to %s, handed over by %s: %s",
            task_id, to, from != NULL ? from : "somebody",
            reason != NULL ? reason : "no reason given");

        settle(self, handoff, CLAWT_HANDOFF_DONE, verdict);
    }

    return TRUE;
}

/* ── The queue ───────────────────────────────────────────────────── */

void
clawt_daemon_handoff_pump(ClawtDaemon *self)
{
    g_autoptr(GPtrArray) queued = NULL;
    guint i;
    guint settled = 0;

    g_return_if_fail(CLAWT_IS_DAEMON(self));

    if (self->handoffs == NULL)
        return;

    /*
     * Re-entrancy is real here and it is quiet.  Running a handoff
     * writes into rooms and delivers a message, both of which publish
     * events, and an event handler that ends a turn would call straight
     * back into this function -- where it would find rows it had already
     * begun and run them twice.
     */
    if (self->handoff_pumping)
        return;

    self->handoff_pumping = TRUE;

    queued = clawt_handoff_store_queued_from(self->handoffs, NULL);

    for (i = 0; queued != NULL && i < queued->len; i++) {
        ClawtHandoff *handoff = g_ptr_array_index(queued, i);
        const gchar *from = clawt_handoff_get_from_agent(handoff);
        ClawtAgent *giver = (self->agents != NULL && from != NULL)
            ? clawt_agent_manager_get(self->agents, from) : NULL;

        /*
         * A handoff runs when the turn that asked for it ends, and this
         * is where that is enforced -- the pump is called on every
         * settle in the fleet, so a source that is still mid-turn is
         * skipped rather than raced.  Without it a handoff queued by one
         * agent would run the moment any other agent finished a turn,
         * and the source would find its task gone mid-sentence.
         */
        if (giver != NULL && clawt_agent_get_busy(giver))
            continue;

        if (run_one(self, handoff))
            settled++;
    }

    /*
     * Pruned only when something settled, so a fleet full of queued
     * handoffs and an idle recipient does not run two DELETE statements
     * on every turn boundary for nothing.
     */
    if (settled > 0)
        clawt_handoff_store_prune(self->handoffs, receipt_keep_seconds(self));

    self->handoff_pumping = FALSE;
}

void
clawt_daemon_handoff_drop_queued(ClawtDaemon *self,
                                 const gchar *agent_id,
                                 const gchar *why)
{
    g_autoptr(GPtrArray) queued = NULL;
    guint i;

    g_return_if_fail(CLAWT_IS_DAEMON(self));

    if (self->handoffs == NULL || agent_id == NULL)
        return;

    queued = clawt_handoff_store_queued_from(self->handoffs, agent_id);

    for (i = 0; queued != NULL && i < queued->len; i++) {
        ClawtHandoff *handoff = g_ptr_array_index(queued, i);
        g_autofree gchar *verdict = NULL;

        verdict = g_strdup_printf(
            "Handing task %s to %s was dropped: %s. The task is still %s's.",
            clawt_handoff_get_task_id(handoff),
            clawt_handoff_get_to_agent(handoff),
            why != NULL ? why : "the turn that asked for it was stopped",
            agent_id);

        settle(self, handoff, CLAWT_HANDOFF_DROPPED, verdict);
    }
}

/* ── The hook the tool calls ─────────────────────────────────────── */

/* What @from already has queued for @task_id: a change of mind replaces it. */
static GPtrArray *
queued_for_task(ClawtDaemon *self, const gchar *from, const gchar *task_id)
{
    g_autoptr(GPtrArray) queued =
        clawt_handoff_store_queued_from(self->handoffs, from);
    GPtrArray *same = g_ptr_array_new_with_free_func(
        (GDestroyNotify)clawt_handoff_free);
    guint i;

    for (i = 0; from != NULL && i < queued->len; i++) {
        ClawtHandoff *handoff = g_ptr_array_index(queued, i);

        if (g_strcmp0(clawt_handoff_get_task_id(handoff), task_id) == 0)
            g_ptr_array_add(same, clawt_handoff_copy(handoff));
    }

    return same;
}

/*
 * Queues one handoff on behalf of the agent that asked for it.
 *
 * The fan-out cap lives here because only the daemon can see the queue.
 * It is small on purpose: a blocking ask gets backpressure for free
 * because the caller waits, and an asynchronous handoff does not -- so
 * this number is the only thing standing between a confused chief of
 * staff and a fan-out of real turns that each cost money.
 */
static gboolean
queue_handoff_for_tools(const gchar  *from_agent,
                        const gchar  *task_id,
                        const gchar  *to_agent,
                        const gchar  *reason,
                        guint        *out_queued,
                        gpointer      user_data,
                        GError      **error)
{
    ClawtDaemon *self = user_data;
    g_autoptr(ClawtHandoff) handoff = NULL;
    g_autoptr(GPtrArray) replaced = NULL;
    ClawtAgent *giver;
    ClawtTask *task;
    guint already;
    gint64 limit;
    guint i;

    if (self->handoffs == NULL) {
        g_set_error_literal(error, CLAWT_ERROR, CLAWT_ERROR_FAILED,
                            "this daemon has nowhere to record a handoff, so "
                            "it cannot promise to carry one out");
        return FALSE;
    }

    /*
     * One queued handoff of a task per giver.  Naming beta and then gamma
     * in one turn is a change of mind, not two owners: the later one is
     * what the agent meant, and the earlier is settled as dropped below.
     */
    replaced = queued_for_task(self, from_agent, task_id);
    already = clawt_handoff_store_count_queued(self->handoffs, from_agent);
    already -= MIN(already, replaced->len);
    limit = (self->config != NULL)
        ? clawt_config_get_int(self->config,
                               "orchestration.handoff_max_per_turn")
        : 0;

    if (limit > 0 && already >= (guint)limit) {
        g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_LOOP_LIMIT,
                    "you already have %u handoffs waiting to run when this "
                    "turn ends, and the limit is %" G_GINT64_FORMAT ". Each "
                    "one starts a real turn on somebody, so finish deciding "
                    "before you queue more -- or do this piece yourself.",
                    already, limit);
        return FALSE;
    }

    handoff = clawt_handoff_new(task_id, from_agent, to_agent, reason);

    /*
     * The depth is taken now, while the turn that asked is still the
     * turn running.  Read at run time it would be whatever the agent's
     * next turn had, or zero -- and a handoff delivered at zero restarts
     * the chain, so a task could be passed round the fleet for ever
     * without orchestration.max_hops ever being reached.
     */
    giver = (self->agents != NULL && from_agent != NULL)
        ? clawt_agent_manager_get(self->agents, from_agent) : NULL;

    clawt_handoff_set_depth(handoff,
                            (giver != NULL)
                                ? clawt_agent_get_hop_depth(giver) + 1 : 1);

    task = (self->tasks != NULL)
        ? clawt_task_manager_get(self->tasks, task_id) : NULL;

    if (task != NULL)
        clawt_handoff_set_owner(handoff, clawt_task_get_assignee(task));

    if (!clawt_handoff_store_queue(self->handoffs, handoff, error))
        return FALSE;

    for (i = 0; i < replaced->len; i++) {
        ClawtHandoff *old = g_ptr_array_index(replaced, i);
        g_autofree gchar *verdict = g_strdup_printf(
            "Handing task %s to %s was dropped: %s named %s for it instead "
            "before it had run.", task_id, clawt_handoff_get_to_agent(old),
            from_agent, to_agent);

        settle(self, old, CLAWT_HANDOFF_DROPPED, verdict);
    }

    publish_handoff(self, "handoff.queued", handoff);

    if (out_queued != NULL)
        *out_queued = already + 1;

    return TRUE;
}

/* ── Lifecycle ───────────────────────────────────────────────────── */

void
clawt_daemon_handoff_setup(ClawtDaemon *self)
{
    g_autofree gchar *path = NULL;
    g_autoptr(GError) error = NULL;

    g_return_if_fail(CLAWT_IS_DAEMON(self));

    if (self->state_dir == NULL)
        return;

    path = g_build_filename(self->state_dir, HANDOFF_DATABASE_NAME, NULL);
    self->handoffs = clawt_handoff_store_new(path, &error);

    if (self->handoffs == NULL) {
        /*
         * A warning rather than a failure to start.  A fleet with no
         * handoff store is a fleet where one tool is not offered, which
         * is a smaller problem than a daemon that will not come up --
         * and clawt_mcp_tools_is_permitted() already withholds
         * clawtilla_handoff when the hook is unset, so nothing is
         * offered and then broken.
         */
        g_warning("handoff: could not open %s, so handing tasks over is "
                  "not available: %s", path,
                  error != NULL ? error->message : "unknown");
        return;
    }

    /*
     * Old receipts go at start, because that is the one moment nobody is
     * waiting on the daemon and the file has just been opened.
     */
    clawt_handoff_store_prune(self->handoffs, receipt_keep_seconds(self));

    if (self->mcp_tools == NULL)
        return;

    clawt_mcp_tools_set_handoff_func(self->mcp_tools, queue_handoff_for_tools,
                                     self, NULL);
    clawt_mcp_tools_set_handoff_store(self->mcp_tools, self->handoffs);

    /*
     * Anything queued when the daemon last stopped runs now.  The point
     * of persisting the queue is that a handoff an agent was told was on
     * its way still happens -- it stopped being the source's problem the
     * instant the tool answered.  Not while one may name an agent a
     * rename has yet to follow through: it would be dropped as for an
     * agent there is not (clawt_daemon_renames_resume_stores()).
     */
    if (self->renames_unfinished == NULL)
        clawt_daemon_handoff_pump(self);
}

void
clawt_daemon_handoff_teardown(ClawtDaemon *self)
{
    g_return_if_fail(CLAWT_IS_DAEMON(self));

    /*
     * The tools lose their pointer before the store goes, or a call
     * arriving during shutdown reads a freed one.  The queue itself is
     * deliberately left on disk: a handoff that has not run has not been
     * cancelled, and the next daemon picks it up.
     */
    if (self->mcp_tools != NULL) {
        clawt_mcp_tools_set_handoff_func(self->mcp_tools, NULL, NULL, NULL);
        clawt_mcp_tools_set_handoff_store(self->mcp_tools, NULL);
    }

    g_clear_object(&self->handoffs);
}
