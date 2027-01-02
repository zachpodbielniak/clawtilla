/*
 * daemon-replay.c - What happens to a turn a restart cut short
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * A delivery is acknowledged when it reaches the agent's socket, and
 * libreclaw's own queue is in memory, so a process that dies mid-turn
 * used to take the turn with it: the person who asked heard nothing,
 * and nothing anywhere said the request had been dropped.  The mailbox
 * now keeps a record of every delivery until its turn ends
 * (clawt_mailbox_turn_open()), marked when the turn acts outside the
 * fleet (clawt_agent_mark_outward()).  This file reads those records
 * back once the process that held them is gone, and settles each one
 * of two ways:
 *
 *   - rerun once: the items go back into the queue and the agent is
 *     handed them again, told it is a rerun and to check what it
 *     already did;
 *   - interrupted: a turn that had already sent, posted or run
 *     something outside the fleet, a turn that was itself a rerun, or
 *     one cut by a stop somebody asked for, ends with a notice in its
 *     room instead -- the daemon's voice, marked so every client draws
 *     it apart.
 *
 * Never both and never twice: the record is deleted in the same
 * transaction that decides, and a rerun carries its count with it.
 */

#include "clawtilla.h"
#include "core/clawt-daemon-private.h"
#include "mailbox/clawt-mailbox-private.h"
#include "task/clawt-incident.h"

#include <string.h>

/* How much of the message a notice quotes. */
#define REPLAY_QUOTE_CHARS (160)

/*
 * The notice for one turn that will not be resumed.
 *
 * Says which request it was, because the room may have moved on by the
 * time anybody reads it; why it is not being rerun, because "it already
 * sent the email" and "you stopped it" ask for different follow-ups;
 * and what to do, which is ask again after checking.  The quoted text
 * is somebody else's and is escaped and fenced, so a message ending in
 * a forged `[clawtilla]` line cannot speak in this notice's voice.
 */
static gchar *
interrupted_text(
	const gchar     *agent_id,
	ClawtTurnRecord *record
){
	g_autoptr(GString) text = g_string_new(NULL);

	if (record->redelivered)
		g_string_append_printf(text,
			"[clawtilla] %s's turn was cut short, and part of it will not be "
			"resumed: %s. The rest is handed over again.", agent_id,
			record->reason);
	else
		g_string_append_printf(text,
			"[clawtilla] %s's turn was cut short and will not be resumed: "
			"%s.", agent_id, record->reason != NULL
				? record->reason : "it was interrupted");

	if (record->outward != NULL && *record->outward != '\0')
		g_string_append_printf(text,
			" Before it stopped it had already: %s -- so running it again "
			"could do that twice.", record->outward);

	if (record->body != NULL && *record->body != '\0') {
		g_autofree gchar *line = clawt_clip_line(record->body,
			REPLAY_QUOTE_CHARS);
		g_autofree gchar *escaped = clawt_preamble_escape(line);
		g_autofree gchar *fenced = clawt_incident_fence(NULL, escaped);

		g_string_append_printf(text,
			"\n\nIt was answering%s%s%s:\n%s", record->from != NULL
				? " a message from '" : "",
			record->from != NULL ? record->from : "",
			record->from != NULL ? "'" : "", fenced);
	}

	g_string_append(text,
		"\nIf it still needs doing, check what was already done and ask "
		"again.");

	return g_string_free(g_steal_pointer(&text), FALSE);
}

/* Posts one interrupted notice into the turn's room. */
static void
post_interrupted(
	ClawtDaemon     *self,
	const gchar     *agent_id,
	ClawtTurnRecord *record
){
	g_autofree gchar *body = interrupted_text(agent_id, record);
	g_autoptr(ClawtMessage) note = NULL;
	g_autoptr(GError) error = NULL;
	ClawtRoom *room = NULL;

	g_message("%s: a cut turn ends as interrupted (%s)", agent_id,
		record->reason != NULL ? record->reason : "no reason");

	if (self->router == NULL || self->rooms == NULL)
		return;

	/*
	 * The room it ran in, or the operator's direct room with the agent
	 * when it named none or no longer exists -- somebody has to read
	 * this, and that is where they look first.
	 */
	if (record->room != NULL)
		room = clawt_room_manager_get(self->rooms, record->room);
	/*
	 * Only a room the agent is in: the room of a turn is what its
	 * link reported (VENTURE #87).
	 */
	if (room != NULL && !clawt_room_has_member(room, agent_id))
		room = NULL;
	if (room == NULL)
		room = clawt_room_manager_get_direct(self->rooms, "user", agent_id);
	if (room == NULL)
		return;

	note = clawt_message_new(clawt_room_get_id(room), CLAWT_SYSTEM_SENDER,
		body);
	clawt_message_set_invites_reply(note, FALSE);
	clawt_message_set_interrupted(note, TRUE);

	if (!clawt_mailbox_router_record(self->router, note, &error))
		g_warning("%s: could not record that a turn was interrupted: %s",
			agent_id, error != NULL ? error->message : "unknown");
}

/*
 * The note a resumed turn is carried on with (VENTURE #230).  Short on
 * purpose: the session already holds the message and everything the cut
 * turn did with it, so repeating the request would read as a second
 * request.  The daemon's voice, so it carries the marker.
 */
#define RESUME_NOTE \
	"[clawtilla] The daemon restarted while you were in the middle of " \
	"this turn, and your session has been resumed where it stopped. " \
	"Carry on with what you were doing. Check what you had already done " \
	"(files, tasks, messages to other agents) before doing any of it " \
	"again. If it is cut short again it will not be resumed a second time."

/*
 * What follows the note when other open records of the room rode on the
 * resumed one (VENTURE #456).  A record behind the running turn in the
 * same room was handed over while the turn ran and waited in the
 * agent's own queue, which died with the process: the session may
 * never have read it.  So its words come with the note, sectioned the
 * way a merged delivery is, and the agent answers what it has not.
 */
#define RESUME_FOLDED_INTRO \
	"[clawtilla] These messages reached you in this room while that turn " \
	"ran, and the restart may have lost them before you read them. " \
	"Answer any you have not already answered."

/*
 * Every item of the records in @folded, in order.  An item no longer in
 * the queue is skipped.  The array owns what it holds, so the note can
 * quote them and fold one_way from the same reads.
 *
 * Returns: (transfer full): the items, possibly empty
 */
static GPtrArray *
load_folded_items(
	ClawtMailbox *mailbox,
	GPtrArray    *folded
){
	GPtrArray *items = g_ptr_array_new_with_free_func(
		(GDestroyNotify)clawt_mailbox_item_free);
	guint i;
	guint j;

	for (i = 0; folded != NULL && i < folded->len; i++) {
		ClawtTurnRecord *record = g_ptr_array_index(folded, i);

		for (j = 0; record->items != NULL && record->items[j] != NULL; j++) {
			ClawtMailboxItem *item = clawt_mailbox_get(mailbox,
				record->items[j]);

			if (item != NULL)
				g_ptr_array_add(items, item);
		}
	}

	return items;
}

/*
 * Appends one section per item, labelled with its sender the way a
 * merged delivery labels a part.
 *
 * Returns: how many sections were written
 */
static guint
append_folded(
	GString   *body,
	GPtrArray *items
){
	guint i;

	if (items == NULL || items->len == 0)
		return 0;

	g_string_append(body, "\n\n" RESUME_FOLDED_INTRO "\n");

	for (i = 0; i < items->len; i++) {
		ClawtMailboxItem *item = g_ptr_array_index(items, i);
		const gchar *from = clawt_mailbox_item_get_from(item);
		g_autofree gchar *label = g_strdup_printf("from '%s'",
			from != NULL ? from : "?");
		g_autofree gchar *text = clawt_mailbox_item_dup_delivered_body(item);

		/*
		 * The delivered body, as a merged part gets: escaped unless the
		 * operator or the daemon said it, so a peer's forged
		 * [clawtilla] line stays the peer's text.
		 */
		clawt_merge_append_section(body, i + 1, items->len, label, text);
	}

	return items->len;
}

/*
 * The messages a later cut of this note has to tell about (VENTURE
 * #1161).  The note quotes a folded message and does not quote the
 * carrier at all, and the turn it opens holds only the note, so the ids
 * go on the note's existing idempotency key.  The items table already
 * has that column; this is not a new one.
 */
static gchar *
resume_of_key(ClawtTurnRecord *record, GPtrArray *folded_items)
{
	GString *key = g_string_new(CLAWT_TURN_RESUME_OF_PREFIX);
	gboolean any = FALSE;
	guint i;

	for (i = 0; record->items != NULL && record->items[i] != NULL; i++) {
		if (any)
			g_string_append_c(key, ',');
		g_string_append(key, record->items[i]);
		any = TRUE;
	}

	for (i = 0; folded_items != NULL && i < folded_items->len; i++) {
		ClawtMailboxItem *item = g_ptr_array_index(folded_items, i);
		const gchar *id = clawt_mailbox_item_get_id(item);

		if (id == NULL)
			continue;

		if (any)
			g_string_append_c(key, ',');
		g_string_append(key, id);
		any = TRUE;
	}

	return g_string_free(key, FALSE);
}

/*
 * Posts the note that carries one resumed turn on, as a copy of the
 * delivery the turn was answering in everything but its text: the same
 * sender, room, task and model, so the turn's answer goes where the
 * first one would have.  Counted as a replay, so a cut of the resumed
 * turn ends as interrupted rather than being resumed again; marked with
 * #CLAWT_MAILBOX_RESUME_SUBJECT so it does not open with the rerun
 * warning a message handed over again gets.  @folded, when not empty,
 * holds the records of the same room and session that rode on this one
 * (VENTURE #456): one note for all of them, quoting what they carried.
 *
 * Returns: %TRUE when it is queued
 */
static gboolean
post_resume_note(
	ClawtDaemon     *self,
	ClawtMailbox    *mailbox,
	const gchar     *agent_id,
	ClawtTurnRecord *record,
	GPtrArray       *folded
){
	g_autoptr(ClawtMailboxItem) first = NULL;
	g_autoptr(ClawtMailboxItem) note = NULL;
	g_autoptr(GError) error = NULL;
	g_autoptr(GString) body = NULL;
	g_autoptr(GPtrArray) folded_items = NULL;
	g_autoptr(GPtrArray) carrier_rest = NULL;
	g_autoptr(GPtrArray) about = NULL;
	g_autofree gchar *id = NULL;
	guint i;

	(void)self;

	first = record->items != NULL && record->items[0] != NULL
		? clawt_mailbox_get(mailbox, record->items[0]) : NULL;

	if (first == NULL)
		return FALSE;

	/*
	 * One read of the folded records.  The quote and the one-way fold
	 * both use it.  Freed after @about, which only borrows.
	 */
	folded_items = load_folded_items(mailbox, folded);

	body = g_string_new(RESUME_NOTE);
	append_folded(body, folded_items);

	note = clawt_mailbox_item_new(clawt_mailbox_item_get_from(first),
		clawt_mailbox_item_get_to(first), body->str);
	clawt_mailbox_item_set_room(note, clawt_mailbox_item_get_room(first));
	clawt_mailbox_item_set_task_id(note,
		clawt_mailbox_item_get_task_id(first));
	clawt_mailbox_item_set_reply_to(note,
		clawt_mailbox_item_get_reply_to(first));
	clawt_mailbox_item_set_model(note, clawt_mailbox_item_get_model(first));
	clawt_mailbox_item_set_request_context(note,
		clawt_mailbox_item_get_request_room(first),
		clawt_mailbox_item_get_request_origin(first),
		clawt_mailbox_item_get_request_task(first));
	clawt_mailbox_item_set_priority(note,
		clawt_mailbox_item_get_priority(first));
	clawt_mailbox_item_set_depth(note, clawt_mailbox_item_get_depth(first));
	clawt_mailbox_item_set_invites_reply(note,
		clawt_mailbox_item_get_invites_reply(first));
	clawt_mailbox_item_set_consult(note,
		clawt_mailbox_item_get_consult(first));
	clawt_mailbox_item_set_round_chain(note,
		clawt_mailbox_item_get_round(first),
		clawt_mailbox_item_get_chain(first));
	/* The same work, so it is taken back when that is. */
	clawt_mailbox_item_set_brief(note, clawt_mailbox_item_get_brief(first));
	clawt_mailbox_item_set_composed(note, TRUE);
	clawt_mailbox_item_set_subject(note, CLAWT_MAILBOX_RESUME_SUBJECT);
	/*
	 * The turns table has no one_way column and must not grow one.
	 * The items do.  Fold them the way a merged delivery does: other
	 * work for this task decides.  The folded records were loaded
	 * once, above.  The carrier's later ids are only strings on the
	 * record -- settle() does not hold the items -- so those reads
	 * stay.
	 */
	about = g_ptr_array_new();
	carrier_rest = g_ptr_array_new_with_free_func(
		(GDestroyNotify)clawt_mailbox_item_free);
	g_ptr_array_add(about, first);

	for (i = 1; record->items != NULL && record->items[i] != NULL; i++) {
		ClawtMailboxItem *item = clawt_mailbox_get(mailbox,
			record->items[i]);

		if (item == NULL)
			continue;

		g_ptr_array_add(carrier_rest, item);
		g_ptr_array_add(about, item);
	}

	for (i = 0; i < folded_items->len; i++)
		g_ptr_array_add(about, g_ptr_array_index(folded_items, i));

	clawt_mailbox_item_set_one_way(note,
		clawt_mailbox_items_one_way_about(about,
			clawt_mailbox_item_get_task_id(first)));
	clawt_mailbox_item_set_replays(note, record->replays + 1);
	/*
	 * So a cut of the resumed turn can find these messages.  The note
	 * is the only item that turn holds, and nothing else links it back.
	 */
	{
		g_autofree gchar *of = resume_of_key(record, folded_items);

		clawt_mailbox_item_set_idempotency_key(note, of);
	}

	id = clawt_mailbox_post(mailbox, note, &error);

	if (id == NULL) {
		g_warning("%s: could not queue the note that resumes a cut turn "
			"(room %s): %s", agent_id,
			record->room != NULL ? record->room : "unnamed",
			error != NULL ? error->message : "unknown");
		return FALSE;
	}

	return TRUE;
}

/* Files the tasks of one cut turn that had acted outward. */
static void
note_outward_tasks(
	ClawtDaemon     *self,
	ClawtMailbox    *mailbox,
	ClawtTurnRecord *record
){
	guint i;

	for (i = 0; record->items != NULL && record->items[i] != NULL; i++) {
		g_autoptr(ClawtMailboxItem) item = clawt_mailbox_get(mailbox,
			record->items[i]);

		if (item != NULL)
			clawt_daemon_tasks_note_cut_outward(self,
				clawt_mailbox_item_get_task_id(item));
	}
}

/*
 * What becomes of @item when the cut turn it was in is handed back.  It
 * stays behind when it is the work of a task that is over, or that somebody
 * else has now, and for nothing else (VENTURE #1155).  An agent that crashes
 * mid-run has its running tasks failed and their delegators told
 * (docs/orchestration.org, "Incidents") before this runs, so a rerun would
 * do work for a task its delegator already heard had failed, and the answer
 * would arrive for something that no longer exists.  What the turn was
 * handed besides -- a result, an answer, a message about something else --
 * is no such work.
 *
 * Nor is a session resumed that was on such a task, whatever goes back: told
 * to carry on, it would carry on the task.
 */
static ClawtTurnItemFate
judge_item(
	ClawtMailbox      *mailbox,
	ClawtMailboxItem  *item,
	const gchar      **why,
	gpointer           user_data
){
	ClawtDaemon *self = user_data;
	const gchar *agent_id = clawt_mailbox_get_agent_id(mailbox);
	const gchar *task_id = clawt_mailbox_item_get_task_id(item);
	ClawtTask *task = task_id != NULL && self->tasks != NULL
		? clawt_task_manager_get(self->tasks, task_id) : NULL;

	if (task == NULL)
		return CLAWT_TURN_ITEM_RETURNS;

	if (clawt_mailbox_router_item_is_over(item, task, agent_id)) {
		*why = "the task it was working on had already ended";
		return CLAWT_TURN_ITEM_STAYS;
	}

	/*
	 * The work itself, which was handed on.  Anything else goes back to
	 * the queue, and from there to whoever has the task now.
	 */
	if (clawt_mailbox_router_item_moved(item, task, agent_id)) {
		*why = "the task it was working on had been handed on";
		return CLAWT_TURN_ITEM_STAYS;
	}

	return clawt_task_has_left(task, agent_id) ||
		(clawt_task_is_finished(task) &&
			g_strcmp0(clawt_task_get_assignee(task), agent_id) == 0)
		? CLAWT_TURN_ITEM_HANDED_BACK : CLAWT_TURN_ITEM_RETURNS;
}

/*
 * Adds to @ended the items @record left behind because their task is over.
 * Their senders are told, since nobody is handed them again (VENTURE #1151).
 */
static void
gather_ended(
	ClawtDaemon     *self,
	ClawtMailbox    *mailbox,
	ClawtTurnRecord *record,
	GPtrArray       *ended
){
	guint i;

	for (i = 0; record->left != NULL && record->left[i] != NULL; i++) {
		g_autoptr(ClawtMailboxItem) item = clawt_mailbox_get(mailbox,
			record->left[i]);
		const gchar *task_id = item != NULL
			? clawt_mailbox_item_get_task_id(item) : NULL;
		ClawtTask *task = task_id != NULL
			? clawt_task_manager_get(self->tasks, task_id) : NULL;

		if (task != NULL && clawt_task_is_finished(task))
			g_ptr_array_add(ended, g_steal_pointer(&item));
	}
}

/*
 * Settles every open turn record of one agent, either way, and acts on
 * the outcome.  The shared half of recover and abandon.
 */
static guint
settle(
	ClawtDaemon *self,
	const gchar *agent_id,
	gboolean     replay,
	const gchar *why
){
	ClawtAgent *agent;
	ClawtMailbox *mailbox;
	g_autoptr(GPtrArray) settled = NULL;
	g_autoptr(GPtrArray) ended = NULL;
	g_autoptr(GPtrArray) lost = NULL;
	g_autoptr(GError) error = NULL;
	guint redelivered = 0;
	guint i;

	if (self->agents == NULL || agent_id == NULL)
		return 0;

	agent = clawt_agent_manager_get(self->agents, agent_id);
	mailbox = agent != NULL ? clawt_agent_get_mailbox(agent) : NULL;

	if (mailbox == NULL || clawt_mailbox_turn_count_open(mailbox) == 0)
		return 0;

	ended = g_ptr_array_new_with_free_func(
		(GDestroyNotify)clawt_mailbox_item_free);
	/* Not owned: the records belong to @settled. */
	lost = g_ptr_array_new();
	settled = clawt_mailbox_turn_recover_items(mailbox, replay, why,
		judge_item, self, &error);

	if (settled == NULL) {
		/*
		 * Left as they were, which is the safe failure: the records
		 * are still open and the next start asks again.  Rerunning
		 * from a half-read table is how a turn would run twice.
		 */
		g_warning("%s: could not read back the turns a restart cut "
			"short: %s", agent_id,
			error != NULL ? error->message : "unknown");
		return 0;
	}

	for (i = 0; i < settled->len; i++) {
		ClawtTurnRecord *record = g_ptr_array_index(settled, i);

		gather_ended(self, mailbox, record, ended);

		/*
		 * Not resumed and not riding on one: those turns are carried
		 * on.  An operator's stop is replay FALSE and is not told of.
		 * What remains had acted outward, or was already a rerun, and
		 * is not handed over again (VENTURE #1161).
		 */
		if (replay && !record->resumed && record->resumed_with == 0 &&
			((record->outward != NULL && *record->outward != '\0') ||
			 record->replays > 0))
			g_ptr_array_add(lost, record);

		if (record->resumed) {
			g_autoptr(GPtrArray) folded = g_ptr_array_new();
			guint j;

			/*
			 * The records that ride on this one (VENTURE #456): same
			 * room, same session, settled by the same note.  Always
			 * later in the array, since the carrier is the oldest.
			 */
			for (j = i + 1; j < settled->len; j++) {
				ClawtTurnRecord *other = g_ptr_array_index(settled, j);

				if (other->resumed_with == record->id)
					g_ptr_array_add(folded, other);
			}

			/*
			 * The record is gone by now, so a note that does not
			 * queue leaves the turn's task with nothing carrying it
			 * on -- which the task reconciliation then retries once
			 * (VENTURE #230), so the loss is bounded either way.
			 */
			if (post_resume_note(self, mailbox, agent_id, record, folded)) {
				g_message("%s: a turn cut short by a restart resumes its "
					"CLI session %s (room %s)", agent_id, record->cli_session,
					record->room != NULL ? record->room : "unnamed");
				redelivered++;
			}
		} else if (record->resumed_with != 0) {
			/*
			 * Settled with the record that resumes its session, whose
			 * note quotes it: no note, no hand-back and no
			 * "interrupted" of its own (VENTURE #456).
			 */
			g_message("%s: a turn cut short by a restart rides on the "
				"resume of its CLI session %s (room %s)", agent_id,
				record->cli_session,
				record->room != NULL ? record->room : "unnamed");
		} else if (record->redelivered) {
			g_message("%s: a turn cut short by a restart is handed back "
				"once (room %s)", agent_id,
				record->room != NULL ? record->room : "unnamed");
			redelivered++;
			/* Of what stays behind, the room is told all the same. */
			if (record->left != NULL)
				post_interrupted(self, agent_id, record);
		} else {
			post_interrupted(self, agent_id, record);

			/*
			 * A task whose cut turn had acted outward is not retried
			 * by the reconciliation that runs next (VENTURE #230): a
			 * rerun could repeat what the turn already did, the same
			 * reason the turn itself is not handed back.
			 */
			if (replay && record->outward != NULL &&
				*record->outward != '\0')
				note_outward_tasks(self, mailbox, record);
		}
	}

	/*
	 * Delivered at once when the agent is up -- a restart policy brings
	 * it back before anything else would drain -- and otherwise left
	 * queued, which is the mailbox doing what it is for.
	 */
	if (redelivered > 0 && self->router != NULL &&
		clawt_agent_get_link(agent) != NULL)
		clawt_mailbox_router_drain(self->router, agent_id);

	/*
	 * Last, with every record settled and this agent's mail handed over:
	 * telling somebody drains each mailbox of the room it is told in.
	 */
	if (self->router != NULL) {
		clawt_mailbox_router_tell_cut(self->router, agent_id, ended);
		if (lost->len > 0)
			clawt_mailbox_router_tell_lost(self->router, agent_id, lost);
	}

	return redelivered;
}

guint
clawt_daemon_turns_recover(
	ClawtDaemon *self,
	const gchar *agent_id
){
	g_return_val_if_fail(CLAWT_IS_DAEMON(self), 0);

	return settle(self, agent_id, TRUE, NULL);
}

void
clawt_daemon_turns_abandon(
	ClawtDaemon *self,
	const gchar *agent_id,
	const gchar *why
){
	g_return_if_fail(CLAWT_IS_DAEMON(self));

	settle(self, agent_id, FALSE, why);
}

void
clawt_daemon_turns_recover_all(
	ClawtDaemon *self
){
	GPtrArray *agents;
	guint i;

	g_return_if_fail(CLAWT_IS_DAEMON(self));

	if (self->agents == NULL)
		return;

	/*
	 * Before anything starts: a record still open when the daemon comes
	 * up was left by one that died, and its agent's process went with
	 * it.  Read now, a rerun is queued before the agent's link exists
	 * and is the first thing it is handed.
	 */
	/* transfer none: the manager's own list */
	agents = clawt_agent_manager_list(self->agents);

	for (i = 0; agents != NULL && i < agents->len; i++)
		settle(self, clawt_agent_get_id(g_ptr_array_index(agents, i)),
			TRUE, NULL);
}
