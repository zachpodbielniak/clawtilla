/*
 * daemon-task.c - The client surface: task.*
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 */

#include "clawtilla.h"

#include <glib/gstdio.h>
#include <string.h>

#include "core/clawt-daemon.h"
#include "core/clawt-daemon-private.h"
#include "mcp/clawt-mcp-tools-private.h"
#include "task/clawt-task-manager-private.h"
#include "usage/clawt-usage-private.h"

/*
 * Whether the operator's Retry can do anything for @incident right now.
 *
 * Decided here, once, so three clients do not each guess from the state
 * names which rows get the button: a resolved incident, a run still
 * going, and an agent that never started (its work is still queued) all
 * say no.
 */
static gboolean
incident_retryable(
	ClawtDaemon   *self,
	ClawtIncident *incident
){
	ClawtTask *task;

	if (clawt_incident_is_resolved(incident) ||
	    clawt_incident_get_kind(incident) == CLAWT_INCIDENT_UNSTARTABLE)
		return FALSE;

	task = clawt_task_manager_get(self->tasks,
	                              clawt_incident_get_task_id(incident));

	if (task == NULL)
		return clawt_incident_get_routine_id(incident) != NULL;

	/* A routine is run again, whatever became of its last run's task. */
	if (clawt_incident_get_routine_id(incident) != NULL)
		return clawt_task_state_is_retryable(clawt_task_get_state(task));

	return clawt_task_manager_can_retry(self->tasks, clawt_task_get_id(task),
	                                    NULL);
}

static void
add_incident_object(
	ClawtDaemon   *self,
	JsonBuilder   *builder,
	ClawtIncident *incident
){
	const gchar *const *lines = clawt_incident_get_log_lines(incident);
	gsize i;

	json_builder_begin_object(builder);

	clawt_daemon_add_string_member(builder, "id",
	                               clawt_incident_get_id(incident));
	clawt_daemon_add_string_member(
		builder, "kind",
		clawt_enum_to_nick(CLAWT_TYPE_INCIDENT_KIND,
		                   clawt_incident_get_kind(incident)));
	clawt_daemon_add_string_member(
		builder, "kind_label",
		clawt_incident_kind_label(clawt_incident_get_kind(incident)));
	clawt_daemon_add_string_member(builder, "agent",
	                               clawt_incident_get_agent(incident));
	clawt_daemon_add_string_member(builder, "team",
	                               clawt_incident_get_team(incident));
	clawt_daemon_add_string_member(builder, "room",
	                               clawt_incident_get_room(incident));
	clawt_daemon_add_string_member(builder, "run_room",
	                               clawt_incident_get_run_room(incident));
	clawt_daemon_add_string_member(builder, "task",
	                               clawt_incident_get_task_id(incident));
	clawt_daemon_add_string_member(builder, "routine",
	                               clawt_incident_get_routine_id(incident));
	clawt_daemon_add_string_member(builder, "reason",
	                               clawt_incident_get_reason(incident));
	clawt_daemon_add_string_member(builder, "recipient",
	                               clawt_incident_get_recipient(incident));
	clawt_daemon_add_string_member(builder, "note",
	                               clawt_incident_get_note(incident));
	clawt_daemon_add_string_member(builder, "retried_by",
	                               clawt_incident_get_retried_by(incident));

	json_builder_set_member_name(builder, "occurrences");
	json_builder_add_int_value(builder,
	                           clawt_incident_get_occurrences(incident));
	json_builder_set_member_name(builder, "retries");
	json_builder_add_int_value(builder, clawt_incident_get_retries(incident));

	/* Microseconds, like every timestamp but a task's. */
	json_builder_set_member_name(builder, "opened_at");
	json_builder_add_int_value(builder,
	                           clawt_incident_get_opened_at(incident));
	json_builder_set_member_name(builder, "updated_at");
	json_builder_add_int_value(builder,
	                           clawt_incident_get_updated_at(incident));
	json_builder_set_member_name(builder, "delivered_at");
	json_builder_add_int_value(builder,
	                           clawt_incident_get_delivered_at(incident));

	json_builder_set_member_name(builder, "queued");
	json_builder_add_boolean_value(builder,
	                               clawt_incident_is_queued(incident));
	json_builder_set_member_name(builder, "resolved");
	json_builder_add_boolean_value(builder,
	                               clawt_incident_is_resolved(incident));
	json_builder_set_member_name(builder, "retryable");
	json_builder_add_boolean_value(builder,
	                               incident_retryable(self, incident));

	json_builder_set_member_name(builder, "log_lines");
	json_builder_begin_array(builder);

	for (i = 0; lines != NULL && lines[i] != NULL; i++)
		json_builder_add_string_value(builder, lines[i]);

	json_builder_end_array(builder);
	json_builder_end_object(builder);
}

/*
 * The operator's message that handed @task over is its request
 * (VENTURE #149): the newest message in the operator's conversation with
 * the assignee, when it is the operator's and carries this task.  The
 * router appends it before it returns, so it is there to read; anything
 * else there is left alone rather than guessed at.
 */
static void
note_operator_request(ClawtDaemon *self, ClawtTask *task)
{
	g_autoptr(GPtrArray) last = NULL;
	ClawtMessage *message;
	ClawtRoom *room;

	if (self->rooms == NULL || clawt_task_get_assignee(task) == NULL ||
	    clawt_task_get_request_message(task) != NULL)
		return;

	room = clawt_room_manager_get_direct(self->rooms, "user",
	                                     clawt_task_get_assignee(task));
	if (room == NULL)
		return;

	last = clawt_room_get_history(room, 1);
	if (last == NULL || last->len == 0)
		return;

	message = g_ptr_array_index(last, 0);

	if (g_strcmp0(clawt_message_get_sender_id(message), "user") != 0 ||
	    g_strcmp0(clawt_message_get_task_id(message),
	              clawt_task_get_id(task)) != 0)
		return;

	clawt_task_set_request_message(task, clawt_message_get_id(message));
	if (clawt_task_get_room(task) == NULL)
		clawt_task_set_room(task, clawt_room_get_id(room));
	clawt_task_manager_save(self->tasks, task, NULL);
}

/*
 * Who made the request being answered: `user`, or the agent in whose
 * shell the CLI was run.  The verbs here said "user" whoever asked, so
 * an agent's comment reached the assignee as "The operator commented" and
 * its verdict skipped the check that it is the reviewer (VENTURE #919).
 *
 * Attribution, not authentication: the name is the frame's
 * `acting_agent`, which the CLI reads from the environment and a process
 * can leave out (clawt_daemon_handle_request()).
 */
const gchar *
clawt_daemon_request_actor(void)
{
	const gchar *actor = clawt_change_actor_get();

	return actor != NULL ? actor : "user";
}

/* The agent in whose shell the CLI making this request runs, or NULL. */
const gchar *
clawt_daemon_cli_agent(void)
{
	return g_strcmp0(clawt_change_actor_get_via(), "cli") == 0
		? clawt_change_actor_get() : NULL;
}

/* Who is acting, for a sentence: "The operator", or the agent's id. */
const gchar *
clawt_daemon_request_actor_name(void)
{
	const gchar *agent = clawt_daemon_cli_agent();

	return agent != NULL ? agent : "The operator";
}

/*
 * The conversation a CLI request was made in, as the frame's
 * `acting_room` has it: the same word from the same environment that a
 * tool.rpc's `room` is, and worth as much.  The tools ask the room's turn
 * state only while a turn runs there, and a notice goes only to a room
 * its reader is in, so a wrong one buys nothing.
 */
const gchar *
clawt_daemon_cli_room(
	JsonNode *request
){
	JsonObject *frame = json_node_get_object(request);
	JsonNode *node = json_object_has_member(frame, "acting_room")
		? json_object_get_member(frame, "acting_room") : NULL;

	return node != NULL && JSON_NODE_HOLDS_VALUE(node) &&
	       json_node_get_value_type(node) == G_TYPE_STRING
		? json_node_get_string(node) : NULL;
}

/*
 * Whether the agent whose shell the CLI runs in may put work on
 * @assignee's list: the team rule clawtilla_delegate applies, so the
 * command line is no way round it (VENTURE #974).  TRUE for the operator,
 * who needs no permission.
 */
static gboolean
cli_agent_may_assign(
	ClawtDaemon  *self,
	const gchar  *assignee,
	GError      **error
){
	const gchar *actor = clawt_daemon_cli_agent();
	g_autofree gchar *refusal = NULL;

	if (actor == NULL ||
	    clawt_team_may_assign(clawt_config_get_agent(self->config, actor),
	                          clawt_config_get_agent(self->config, assignee),
	                          &refusal))
		return TRUE;

	g_set_error_literal(error, CLAWT_ERROR, CLAWT_ERROR_PERMISSION_DENIED,
	                    refusal);
	return FALSE;
}

/*
 * The work as its assignee is told it, when a request that is the
 * operator's own came from an agent's shell: the assignee is told who
 * asked, and an agent's words are escaped as they are in any other
 * delivery from one.
 */
static gchar *
operator_task_work(ClawtTask *task)
{
	const gchar *actor = clawt_daemon_request_actor();
	g_autofree gchar *prompt = NULL;

	if (g_strcmp0(clawt_change_actor_get_via(), "cli") != 0)
		return g_strdup(clawt_task_get_prompt(task));

	prompt = clawt_preamble_escape(clawt_task_get_prompt(task));

	return g_strdup_printf("[clawtilla] %s handed out this task with the "
	                       "clawtilla command line; the operator did not "
	                       "type it.\n\n%s", actor, prompt);
}

/*
 * Hands an operator's task to its assignee: the work and the task
 * contract, from `user`, into the conversation the two already share.
 * A send that is refused fails the task, so it is not left `pending`
 * with nobody told -- which reads as work in progress nobody is doing.
 */
gboolean
clawt_daemon_deliver_operator_task(
	ClawtDaemon  *self,
	ClawtTask    *task,
	GError      **error
){
	g_autofree gchar *guidance = NULL;
	g_autofree gchar *work = operator_task_work(task);
	g_autofree gchar *body = NULL;

	guidance = clawt_task_assignment_guidance_for(task);
	body = g_strconcat(work, guidance, NULL);

	if (clawt_mailbox_router_send_brief(self->router, "user",
	                                    clawt_task_get_assignee(task), body,
	                                    task, error) >= 0) {
		note_operator_request(self, task);
		return TRUE;
	}

	clawt_task_manager_fail(self->tasks, clawt_task_get_id(task),
	                        "it could not be handed to its assignee");
	return FALSE;
}

/*
 * A backlog task an agent handed out with the CLI: from that agent, one
 * hop deeper than the turn it is in, so the loop limits and the pair's
 * budget count it as they count a delegation (VENTURE #974).  Its result
 * still goes to whoever wrote the task down.
 */
static gboolean
deliver_cli_assignment(
	ClawtDaemon  *self,
	ClawtTask    *task,
	const gchar  *actor,
	const gchar  *room,
	GError      **error
){
	ClawtAgent *agent = clawt_agent_manager_get(self->agents, actor);
	g_autofree gchar *work = clawt_preamble_escape(
		clawt_task_get_prompt(task));
	g_autofree gchar *guidance = clawt_task_assignment_guidance_for(task);
	g_autofree gchar *body = g_strconcat(work, guidance, NULL);
	g_autoptr(ClawtMessage) message = clawt_message_new(
		clawt_task_get_assignee(task), actor, body);

	/* The contract's own line is genuine; the agent's part is escaped. */
	clawt_message_set_composed(message, TRUE);
	clawt_message_set_task_id(message, clawt_task_get_id(task));
	clawt_message_set_brief(message, clawt_task_get_owner_round(task));
	clawt_message_set_depth(message, 1 +
		(room != NULL && clawt_agent_is_typing_in(agent, room)
			? clawt_agent_get_hop_depth_in(agent, room)
			: clawt_agent_get_hop_depth(agent)));

	if (clawt_mailbox_router_send(self->router, message, error) >= 0)
		return TRUE;

	clawt_task_manager_fail(self->tasks, clawt_task_get_id(task),
	                        "it could not be handed to its assignee");
	return FALSE;
}

static void publish_note(ClawtDaemon *self, ClawtTask *task,
                         const gchar *author);
static void arm_rate_held(ClawtDaemon *self, gint64 wait);

/*
 * The comment that ends a task's wait, for on_task_resumed() to put in
 * the notice it sends; self->wait_answer for as long as the resume runs.
 */
typedef struct {
	const gchar *task_id;
	const gchar *body;
	gboolean     told;
	/* The answer itself is in the task's room, so no notice follows it. */
	gboolean     delivered;
} WaitAnswer;

/*
 * An agent's comment, said to the assignee as that agent's (VENTURE
 * #919): from the agent, one hop deeper than the turn it is in, so the
 * loop limits count it.  An agent that is not in the task's own room
 * cannot post there, and its direct room with the assignee would be a
 * second session beside the work, so clawtilla says it there for it.
 */
static gboolean
send_agent_comment(
	ClawtDaemon  *self,
	ClawtTask    *task,
	ClawtAgent   *author,
	const gchar  *text,
	GError      **error
){
	const gchar *name = clawt_agent_get_id(author);
	const gchar *task_id = clawt_task_get_id(task);
	const gchar *thread = clawt_task_get_thread_room(task);
	ClawtRoom *room = (thread != NULL)
		? clawt_room_manager_get(self->rooms, thread) : NULL;
	g_autoptr(ClawtMessage) message = NULL;
	g_autofree gchar *title = NULL;
	g_autofree gchar *quoted = NULL;
	g_autofree gchar *body = NULL;

	if (room == NULL || clawt_room_has_member(room, name)) {
		title = clawt_fed_task_title(task);
		body = g_strdup_printf("%s commented on task %s (%s):\n\n%s", name,
		                       task_id, title, text);

		return clawt_mailbox_router_send_to(
			self->router, name,
			room != NULL ? thread : clawt_task_get_assignee(task), body,
			task_id, clawt_agent_get_hop_depth(author) + 1, error) >= 0;
	}

	title = clawt_fed_task_title(task);
	quoted = clawt_preamble_escape(text);
	body = g_strdup_printf("[clawtilla] %s commented on task %s (%s):\n\n%s",
	                       name, task_id, title, quoted);

	message = clawt_message_new(thread, CLAWT_SYSTEM_SENDER, body);
	clawt_message_set_task_id(message, task_id);
	clawt_message_set_invites_reply(message, FALSE);
	clawt_message_set_only_for(message, clawt_task_get_assignee(task));
	/* Not a notice for the digest: it is about work under way. */
	clawt_message_set_priority(message, CLAWT_PRIORITY_HIGH);
	clawt_message_set_work(message, TRUE);

	return clawt_mailbox_router_send(self->router, message, error) >= 0;
}

/*
 * Whether @task's own hand-over is still kept, for its sender's rate limit.
 * Said to its assignee now, a comment would start a turn on work it has not
 * been given; the task is then running, and what was kept is never sent.
 */
static gboolean
waits_for_rate(
	ClawtDaemon *self,
	ClawtTask   *task
){
	return self->task_store != NULL &&
	       clawt_task_get_state(task) == CLAWT_TASK_PENDING &&
	       clawt_task_store_has_delivery(self->task_store,
	                                     clawt_task_get_id(task));
}

/*
 * A comment on a task: kept as a note by @author and, while the task is
 * with its assignee, said to it in the conversation the work is in.  With
 * a turn running there the router steers it in when it may, and otherwise
 * keeps it until that turn ends; it then goes over with everything else
 * that waits about the task, as one turn (clawtilla#149).  With none
 * running it starts one.
 * A backlog or finished task, or one held for other tasks or for its
 * sender's rate limit, only keeps it.
 *
 * A task that waits on somebody is with its assignee too (VENTURE
 * #1013).  A comment by @party, when that is who it waits on, is the
 * answer: it ends the wait, and the one notice that says so carries the
 * comment, so the assignee is woken once, in the task's own room.
 * Anybody else's is said and the task goes on waiting.
 *
 * @said is how the assignee hears it, when that is not the author's
 * plain words (a VENTURE comment is fenced).  With none, an agent's
 * comment is said as that agent's and anybody else's is the operator's;
 * the assignee's own is only kept.
 */
gint64
clawt_daemon_task_comment(
	ClawtDaemon  *self,
	const gchar  *task_id,
	const gchar  *author,
	const gchar  *party,
	const gchar  *said,
	const gchar  *text,
	gboolean     *told,
	GError      **error
){
	ClawtTask *task;
	ClawtAgent *agent = (said == NULL && author != NULL)
		? clawt_agent_manager_get(self->agents, author) : NULL;
	const gchar *waits_on;
	gint64 note_id;

	if (told != NULL)
		*told = FALSE;

	note_id = clawt_task_manager_add_note(self->tasks, task_id, author,
	                                      CLAWT_TASK_NOTE_COMMENT, text, error);

	if (note_id == 0)
		return 0;

	task = clawt_task_manager_get(self->tasks, task_id);

	/* Set only while blocked on somebody, never by an `after` hold. */
	waits_on = (task != NULL &&
	            clawt_task_get_state(task) == CLAWT_TASK_BLOCKED)
		? clawt_task_get_waiting_on(task) : NULL;

	if (waits_on != NULL && clawt_task_get_assignee(task) != NULL &&
	    g_strcmp0(waits_on, party) == 0) {
		g_autofree gchar *on = g_strdup(waits_on);
		g_autofree gchar *quoted = (said == NULL)
			? clawt_preamble_escape(text) : NULL;
		g_autofree gchar *body = (said != NULL) ? g_strdup(said)
			: g_strdup_printf("%s%s commented on task %s:\n\n%s",
			                  agent != NULL ? "" : "The ",
			                  agent != NULL ? author : "operator", task_id,
			                  quoted);
		WaitAnswer answer = { task_id, body, FALSE, FALSE };

		/* ::task-resumed is emitted, and handled, inside the call. */
		self->wait_answer = &answer;
		clawt_task_manager_resume(self->tasks, task_id, on,
		                          "the answer is a comment on the task");
		self->wait_answer = NULL;

		if (told != NULL)
			*told = answer.told;
	} else if (task != NULL &&
	    (waits_on != NULL ||
	     clawt_task_state_is_active(clawt_task_get_state(task))) &&
	    !waits_for_rate(self, task) &&
	    clawt_task_get_assignee(task) != NULL &&
	    (agent == NULL ||
	     g_strcmp0(author, clawt_task_get_assignee(task)) != 0)) {
		g_autofree gchar *title = clawt_fed_task_title(task);
		g_autofree gchar *body = (said != NULL) ? g_strdup(said)
			: g_strdup_printf("The operator commented on task %s (%s):\n\n%s",
			                  task_id, title, text);
		const gchar *target = clawt_task_get_thread_room(task) != NULL
			? clawt_task_get_thread_room(task)
			: clawt_task_get_assignee(task);
		g_autoptr(GError) send_error = NULL;
		gboolean sent;

		sent = (agent != NULL)
			? send_agent_comment(self, task, agent, text, &send_error)
			: clawt_mailbox_router_send_to(self->router, "user", target,
			                               body, task_id, 0,
			                               &send_error) >= 0;

		if (!sent)
			g_warning("task %s: the comment was kept but not delivered: "
			          "%s", task_id, send_error->message);

		if (told != NULL)
			*told = sent;
	}

	if (task != NULL)
		publish_note(self, task, author);

	return note_id;
}

/*
 * Tells the clients a task's thread grew.  Its own event rather than
 * ::task-changed, which settle notices and incidents hang off: a note on
 * a finished task must not send its delegator the result a second time.
 */
static void
publish_note(
	ClawtDaemon *self,
	ClawtTask   *task,
	const gchar *author
){
	g_autoptr(ClawtEvent) event = NULL;

	if (self->bus == NULL)
		return;

	event = clawt_event_new("task.noted", clawt_task_get_id(task));

	if (author != NULL)
		clawt_event_set_detail(event, "author", author);
	if (clawt_task_get_assignee(task) != NULL)
		clawt_event_set_detail(event, "agent", clawt_task_get_assignee(task));

	clawt_event_bus_publish(self->bus, event);
}

/*
 * Links @task to every id in @after (comma- or space-separated) and, if
 * any of them has not completed, holds it.  Nothing to do for no ids.
 */
static gboolean
link_after(
	ClawtDaemon  *self,
	ClawtTask    *task,
	const gchar  *after,
	GError      **error
){
	g_auto(GStrv) ids = NULL;
	g_autoptr(GPtrArray) open = NULL;
	guint i;

	if (after == NULL || *after == '\0')
		return TRUE;

	ids = g_strsplit_set(after, ", \t\n", -1);

	for (i = 0; ids[i] != NULL; i++) {
		if (*ids[i] == '\0')
			continue;

		if (!clawt_task_manager_link(self->tasks, clawt_task_get_id(task),
		                             ids[i], error))
			return FALSE;
	}

	open = clawt_task_manager_waiting_on(self->tasks, clawt_task_get_id(task));

	if (open->len > 0)
		clawt_task_manager_block(self->tasks, clawt_task_get_id(task));

	return TRUE;
}

static JsonNode *handle_checkout_request(ClawtDaemon *self,
                                         const gchar *kind,
                                         JsonNode    *request,
                                         JsonObject  *payload);

/* ── Waiting on somebody (clawtilla_task_progress waiting_on) ─────── */

static gboolean assignee_is_gone(ClawtDaemon *self, ClawtTask *task);
static void notice_about_task(ClawtDaemon *self, ClawtTask *task,
                              const gchar *to, const gchar *other,
                              guint review_of, const gchar *body);

/*
 * A task's assignee now waits on another agent: that agent is asked,
 * once, in its direct room with the assignee, so its answer goes back
 * to the assignee as an ordinary reply -- and that reply is what ends
 * the wait (on_answer_queued() below).  `operator` and `external:` are
 * told by the task.changed event and the mirrored ticket, not here --
 * the operator has their own notifiers and a service cannot read.
 *
 * Returns why the agent could not be asked, or NULL.  The manager then
 * undoes the wait, so a task is never blocked on a question that never
 * went out, and the tool that asked says so instead of "sent".
 */
static gchar *
on_task_waiting(ClawtTaskManager *tasks, const gchar *task_id,
                gint depth, gpointer user_data)
{
    ClawtDaemon *self = user_data;
    ClawtTask *task = clawt_task_manager_get(tasks, task_id);
    const gchar *party;
    const gchar *assignee;
    g_autofree gchar *what = NULL;
    g_autoptr(ClawtMessage) message = NULL;
    g_autoptr(GError) error = NULL;
    g_autofree gchar *body = NULL;
    ClawtRoom *room;

    if (task == NULL)
        return NULL;

    party = clawt_task_get_waiting_on(task);
    assignee = clawt_task_get_assignee(task);

    /* Nobody in this fleet to ask: nothing to send, nothing to fail. */
    if (party == NULL || assignee == NULL ||
        g_strcmp0(party, "operator") == 0 ||
        g_str_has_prefix(party, "external:"))
        return NULL;

    if (clawt_agent_manager_get(self->agents, party) == NULL)
        return g_strdup_printf("there is no agent %s in this fleet", party);

    /*
     * Never across a rehearsal's edge (fix-check of #148): the question
     * goes from the assignee and the answer resumes its task, so a copy
     * waiting on a live agent would talk to the live fleet both ways.
     * waiting_on is refused at the tool already; this is the daemon's
     * own word on it, for any other door that sets a wait, and the
     * router's fence stands behind both.
     */
    if (g_strcmp0(clawt_daemon_rehearsal_of(self, assignee),
                  clawt_daemon_rehearsal_of(self, party)) != 0)
        return g_strdup_printf("%s and %s are on two sides of a rehearsal "
                               "and never wait on each other", assignee,
                               party);

    if (self->router == NULL || self->rooms == NULL)
        return g_strdup("the daemon is not routing messages yet");

    room = clawt_room_manager_get_direct(self->rooms, assignee, party);
    if (room == NULL)
        return g_strdup_printf("there is no direct room between %s and %s",
                               assignee, party);

    what = clawt_fed_task_title(task);
    if (what == NULL)
        what = clawt_fed_task_excerpt(task, clawt_task_get_prompt(task), TRUE,
                                   120);
    if (what == NULL)
        what = clawt_utf8_truncate(clawt_task_get_prompt(task), 120, FALSE);

    body = g_strdup_printf(
        "%s cannot go on with task %s (\"%s\") until you answer:\n\n%s\n\n"
        "[clawtilla] Reply here and %s gets your answer. The task is "
        "blocked on you until then.",
        assignee, task_id, what != NULL ? what : "",
        clawt_task_get_question(task) != NULL
            ? clawt_task_get_question(task) : "", assignee);

    message = clawt_message_new(clawt_room_get_id(room), assignee, body);
    clawt_message_set_only_for(message, party);
    /* clawtilla's wording, and let past the hop limit: carries_wait(). */
    clawt_message_set_wait_question(message, TRUE);

    /*
     * The caller's turn plus one, the same figure message_agent stamps.
     * Left at 0, everything sent because of it would read as a fresh
     * chain.
     */
    clawt_message_set_depth(message, depth);

    /*
     * Logged, not warned: the refusal goes back to the assignee as the
     * tool's answer and onto the task as a note, so it is handled.
     */
    if (clawt_mailbox_router_send(self->router, message, &error) < 0) {
        g_message("daemon: task %s would wait on %s, who could not be "
                  "asked: %s", task_id, party, error->message);
        return g_strdup(error->message);
    }

    return NULL;
}

/*
 * An answer from the agent a task waits on, queued for the task's
 * assignee in their direct room.
 *
 * The question went out as an ordinary room message, so the answer comes
 * back as one, in a turn that is not the task's.  Nothing else ended the
 * wait -- a blocked task is not "active", so no turn end completes it and
 * no turn timeout is about it -- and an assignee that read the answer and
 * ended its turn without a task tool left the task blocked for good.  So
 * the answer itself resumes every task of the assignee's waiting on that
 * agent, and ::task-resumed wakes the assignee in the task's room, in a
 * turn that is the task's.
 *
 * Matched on the router's mailbox.queued, so only an answer that was
 * really queued for the assignee counts, and on nothing kept in memory:
 * a task restored blocked after a restart is resumed by the answer the
 * same way.  Run from an idle, not inside the router's send that
 * published the event, so the wake is not routed from inside that send.
 */
typedef struct {
    ClawtDaemon *daemon;    /* a reference */
    gchar       *assignee;
    gchar       *party;
    gchar       *room;         /* where it was said */
    gchar       *carried_by;   /* the task whose room has it, or NULL */
    gboolean     one_task;     /* said in that room, so about no other */
} Answered;

static void
answered_free(gpointer data)
{
    Answered *answered = data;

    g_object_unref(answered->daemon);
    g_free(answered->assignee);
    g_free(answered->party);
    g_free(answered->room);
    g_free(answered->carried_by);
    g_free(answered);
}

/*
 * The tasks blocked on what @asker asked @party; borrowed tasks, in a
 * container.  The asker's, not the assignee's: a task handed on while it
 * waited is somebody else's by the time the answer comes.
 */
static GPtrArray *
tasks_waiting_for(ClawtDaemon *self, const gchar *asker,
                  const gchar *party)
{
    g_autoptr(GPtrArray) mine = NULL;
    GPtrArray *out = g_ptr_array_new();
    guint i;

    if (self->tasks == NULL)
        return out;

    mine = clawt_task_manager_list(self->tasks, NULL, FALSE);

    for (i = 0; mine != NULL && i < mine->len; i++) {
        ClawtTask *task = g_ptr_array_index(mine, i);

        if (clawt_task_get_state(task) == CLAWT_TASK_BLOCKED &&
            g_strcmp0(clawt_task_get_asked_by(task), asker) == 0 &&
            g_strcmp0(clawt_task_get_waiting_on(task), party) == 0)
            g_ptr_array_add(out, task);
    }

    return out;
}

static gchar *
pair_key(const gchar *assignee, const gchar *party)
{
    return g_strconcat(assignee, "\n", party, NULL);
}

/* An answer on its way: from @party to @assignee, in @room. */
static gchar *
due_key(const gchar *assignee, const gchar *party, const gchar *room)
{
    return g_strjoin("\n", assignee, party, room, NULL);
}

/*
 * Whether what @task's asker is told in @room is heard by the session
 * working on it: its own room, while it is still that agent's.
 */
static gboolean
works_in(ClawtTask *task, const gchar *room)
{
    return clawt_task_get_thread_room(task) != NULL &&
           g_strcmp0(clawt_task_get_thread_room(task), room) == 0 &&
           g_strcmp0(clawt_task_get_assignee(task),
                     clawt_task_get_asked_by(task)) == 0;
}

static ClawtPairAnswer *answer_between(ClawtDaemon *self,
                                       const gchar *assignee,
                                       const gchar *party);

static gboolean
on_answer_idle(gpointer user_data)
{
    Answered *answered = user_data;
    ClawtDaemon *self = answered->daemon;
    g_autoptr(GPtrArray) waiting = NULL;
    g_autoptr(GPtrArray) ids = g_ptr_array_new_with_free_func(g_free);
    g_autofree gchar *by = NULL;
    guint i;

    if (self->answers_due != NULL) {
        g_autofree gchar *key = due_key(answered->assignee, answered->party,
                                        answered->room);

        g_hash_table_remove(self->answers_due, key);
    }

    waiting = tasks_waiting_for(self, answered->assignee, answered->party);

    /* Ids first: resuming emits signals that may change the list. */
    for (i = 0; i < waiting->len; i++) {
        const gchar *id = clawt_task_get_id(g_ptr_array_index(waiting, i));

        /* Said in one task's room, it is about that task alone. */
        if (!answered->one_task || g_strcmp0(id, answered->carried_by) == 0)
            g_ptr_array_add(ids, g_strdup(id));
    }

    by = g_strdup_printf("%s answered you in %s", answered->party,
                         answered->one_task ? "the task's room"
                                            : "your direct room");

    for (i = 0; i < ids->len; i++) {
        const gchar *id = g_ptr_array_index(ids, i);
        ClawtTask *task = clawt_task_manager_get(self->tasks, id);
        ClawtPairAnswer *answer = answer_between(self, answered->assignee,
                                                 answered->party);
        g_autofree gchar *handed = NULL;
        g_autofree gchar *said = NULL;
        WaitAnswer told = { id, NULL, FALSE, FALSE };

        /*
         * Handed on since it was asked: its owner was never sent the
         * answer, so it is told as the party's comment on the task, which
         * ends the wait and is what the notice carries.
         */
        if (task != NULL && answer != NULL && answer->text != NULL &&
            g_strcmp0(clawt_task_get_assignee(task),
                      answered->assignee) != 0 &&
            clawt_daemon_task_comment(self, id, answered->party,
                                      answered->party, NULL, answer->text,
                                      NULL, NULL) != 0)
            continue;

        if (task != NULL && g_strcmp0(clawt_task_get_assignee(task),
                                      answered->assignee) != 0)
            handed = g_strdup_printf("%s answered %s, who asked",
                                     answered->party, answered->assignee);

        /*
         * The task whose room took the answer needs no notice beside it;
         * another that waited for the same party has not seen it, and is
         * given it in its notice (VENTURE #1054).
         */
        told.delivered = g_strcmp0(id, answered->carried_by) == 0;
        if (!told.delivered && answered->carried_by != NULL &&
            answer != NULL && answer->text != NULL) {
            g_autofree gchar *quoted = clawt_preamble_escape(answer->text);

            said = g_strdup_printf("%s's answer:\n\n%s", answered->party,
                                   quoted);
            told.body = said;
        }

        self->wait_answer = (told.delivered || told.body != NULL)
            ? &told : NULL;
        clawt_task_manager_resume(self->tasks, id, answered->party,
                                  handed != NULL ? handed : by);
        self->wait_answer = NULL;
    }

    return G_SOURCE_REMOVE;
}

static void
pair_answer_free(gpointer data)
{
    ClawtPairAnswer *answer = data;

    g_free(answer->text);
    g_hash_table_unref(answer->told_turns);
    g_free(answer);
}

static gchar *
turn_key(const gchar *room_id, gint64 started)
{
    return g_strdup_printf("%s\n%" G_GINT64_FORMAT,
                           room_id != NULL ? room_id : "", started);
}

static gboolean
began_before_the_answer(const ClawtPairAnswer *answer, gint64 started)
{
    return started != 0 && started >= answer->asked_at &&
           started < answer->answered_at;
}

static ClawtMailboxItem *
newest_item_from(ClawtAgent *assignee, const gchar *party,
                 const gchar *room_id)
{
    ClawtMailboxFilter every_item = { -1, 0, TRUE };
    g_autoptr(GPtrArray) items = NULL;
    guint i;

    if (assignee == NULL || clawt_agent_get_mailbox(assignee) == NULL)
        return NULL;

    items = clawt_mailbox_list(clawt_agent_get_mailbox(assignee),
                               &every_item);
    for (i = items != NULL ? items->len : 0; i > 0; i--) {
        ClawtMailboxItem *item = g_ptr_array_index(items, i - 1);

        if (g_strcmp0(clawt_mailbox_item_get_from(item), party) == 0 &&
            g_strcmp0(clawt_mailbox_item_get_room(item), room_id) == 0)
            return clawt_mailbox_item_copy(item);
    }

    return NULL;
}

static void
remember_answer(ClawtDaemon *self, const gchar *assignee, const gchar *party,
                const gchar *room_id, GPtrArray *waiting)
{
    ClawtAgent *answerer = clawt_agent_manager_get(self->agents, party);
    ClawtPairAnswer *answer;
    g_autoptr(ClawtMailboxItem) item = newest_item_from(
        clawt_agent_manager_get(self->agents, assignee), party, room_id);
    gint64 started;
    guint i;

    answer = g_new0(ClawtPairAnswer, 1);
    answer->text = (item != NULL)
        ? g_strdup(clawt_mailbox_item_get_body(item)) : NULL;
    answer->answered_at = g_get_real_time();
    answer->asked_at = answer->answered_at;
    answer->told_turns = g_hash_table_new_full(g_str_hash, g_str_equal,
                                               g_free, NULL);

    for (i = 0; i < waiting->len; i++)
        answer->asked_at = MIN(answer->asked_at,
            clawt_task_get_state_at(g_ptr_array_index(waiting, i)) *
            G_USEC_PER_SEC);

    started = clawt_agent_get_turn_started_in(answerer, room_id);
    if (started != 0)
        g_hash_table_add(answer->told_turns, turn_key(room_id, started));

    if (self->answers_by_pair == NULL)
        self->answers_by_pair = g_hash_table_new_full(g_str_hash,
            g_str_equal, g_free, pair_answer_free);
    g_hash_table_replace(self->answers_by_pair, pair_key(assignee, party),
                         answer);
}

static ClawtPairAnswer *
answer_between(ClawtDaemon *self, const gchar *assignee, const gchar *party)
{
    g_autofree gchar *key = NULL;

    if (self->answers_by_pair == NULL || party == NULL || assignee == NULL)
        return NULL;

    key = pair_key(assignee, party);
    return g_hash_table_lookup(self->answers_by_pair, key);
}

void
clawt_daemon_note_answer_sent(ClawtDaemon *self, const gchar *party,
                              const gchar *assignee, const gchar *turn_room)
{
    ClawtPairAnswer *answer;
    gint64 started;

    g_return_if_fail(CLAWT_IS_DAEMON(self));

    answer = answer_between(self, assignee, party);
    if (answer == NULL)
        return;

    started = clawt_agent_get_turn_started_in(
        clawt_agent_manager_get(self->agents, party), turn_room);
    if (began_before_the_answer(answer, started))
        g_hash_table_add(answer->told_turns, turn_key(turn_room, started));
}

gchar *
clawt_daemon_refuse_stale_answer(ClawtDaemon *self, const gchar *party,
                                 const gchar *assignee,
                                 const gchar *turn_room)
{
    g_autofree gchar *turn = NULL;
    ClawtPairAnswer *answer;
    gint64 started;

    g_return_val_if_fail(CLAWT_IS_DAEMON(self), NULL);

    answer = answer_between(self, assignee, party);
    if (answer == NULL)
        return NULL;

    started = clawt_agent_get_turn_started_in(
        clawt_agent_manager_get(self->agents, party), turn_room);
    if (!began_before_the_answer(answer, started))
        return NULL;

    turn = turn_key(turn_room, started);
    if (!g_hash_table_add(answer->told_turns, g_steal_pointer(&turn)))
        return NULL;

    return g_strdup_printf(
        "Not sent: another of your sessions already answered %s's question, "
        "after this session began, and %s is working on that answer:\n\n"
        "%s\n\n"
        "If yours still has to reach %s knowing that, send it again.",
        assignee, assignee,
        answer->text != NULL ? answer->text : "(its text was not kept)",
        assignee);
}

/*
 * Puts an answer given in the pair's direct room into the room of a task
 * that waits for it, and answers which task took it.
 *
 * Left where it was said, it began a turn beside the work, and the notice
 * that the wait was over began another in the task's room without the
 * answer: two sessions on one task, and the one that had it did not know
 * what was said (VENTURE #1054).  Done here, before the router drains the
 * mailbox, so there is one delivery.  The transcript keeps the answer
 * where it was said.
 */
static gchar *
carry_answer_to_the_work(ClawtDaemon *self, const gchar *assignee,
                         const gchar *party, const gchar *direct,
                         GPtrArray *waiting)
{
    ClawtAgent *agent = clawt_agent_manager_get(self->agents, assignee);
    guint i;

    for (i = 0; agent != NULL && i < waiting->len; i++) {
        ClawtTask *task = g_ptr_array_index(waiting, i);
        g_autoptr(ClawtMailboxItem) item = NULL;
        g_autoptr(GError) error = NULL;

        if (!works_in(task, clawt_task_get_thread_room(task)))
            continue;

        item = newest_item_from(agent, party, direct);
        if (item == NULL)
            return NULL;

        if (clawt_mailbox_move_item(clawt_agent_get_mailbox(agent),
                                    clawt_mailbox_item_get_id(item),
                                    clawt_task_get_thread_room(task),
                                    clawt_task_get_id(task), &error))
            return g_strdup(clawt_task_get_id(task));

        g_message("daemon: %s's answer stays out of the room of task %s: %s",
                  party, clawt_task_get_id(task), error->message);
        return NULL;
    }

    return NULL;
}

static void
on_answer_queued(ClawtEventBus *bus, ClawtEvent *event, gpointer user_data)
{
    ClawtDaemon *self = user_data;
    const gchar *assignee;
    const gchar *party;
    const gchar *room;
    g_autofree gchar *direct = NULL;
    g_autofree gchar *carried_by = NULL;
    g_autoptr(GPtrArray) waiting = NULL;
    gboolean in_direct;
    Answered *answered;
    GSource *source;
    guint i;

    (void)bus;

    if (g_strcmp0(clawt_event_get_kind(event), "mailbox.queued") != 0)
        return;

    assignee = clawt_event_get_subject(event);
    party = clawt_event_get_detail(event, "from");
    room = clawt_event_get_detail(event, "room");

    if (assignee == NULL || party == NULL || room == NULL ||
        self->agents == NULL ||
        clawt_agent_manager_get(self->agents, party) == NULL)
        return;

    /*
     * Their direct room, where the question was asked, answers whatever
     * waits; the room of a task that waits answers that one (#1029).
     */
    direct = clawt_room_manager_direct_id(assignee, party);
    in_direct = g_strcmp0(direct, room) == 0;

    /* Checked now so that ordinary mail does not schedule anything. */
    waiting = tasks_waiting_for(self, assignee, party);
    for (i = waiting->len; !in_direct && i > 0; i--)
        if (!works_in(g_ptr_array_index(waiting, i - 1), room))
            g_ptr_array_remove_index(waiting, i - 1);
    if (waiting->len == 0)
        return;

    remember_answer(self, assignee, party, room, waiting);
    carried_by = in_direct
        ? carry_answer_to_the_work(self, assignee, party, direct, waiting)
        : g_strdup(clawt_task_get_id(g_ptr_array_index(waiting, 0)));

    /* This is the answer; a second message is not, wherever the wait is. */
    if (self->answers_due == NULL)
        self->answers_due = g_hash_table_new_full(g_str_hash, g_str_equal,
                                                  g_free, NULL);
    g_hash_table_add(self->answers_due, due_key(assignee, party, room));

    answered = g_new0(Answered, 1);
    answered->room = g_strdup(room);
    answered->carried_by = g_steal_pointer(&carried_by);
    answered->one_task = !in_direct;
    answered->daemon = g_object_ref(self);
    answered->assignee = g_strdup(assignee);
    answered->party = g_strdup(party);

    source = g_idle_source_new();
    g_source_set_callback(source, on_answer_idle, answered, answered_free);
    g_source_attach(source, self->main_context);
    g_source_unref(source);
}

/*
 * The wait is over, said by somebody other than the assignee: the
 * operator's `task unblock`, or a service coming back.  The assignee is
 * woken in the task's room, since the work is back with it.
 */
static void
on_task_resumed(ClawtTaskManager *tasks, const gchar *task_id,
                const gchar *waiting_on, const gchar *by,
                gpointer user_data)
{
    ClawtDaemon *self = user_data;
    ClawtTask *task = clawt_task_manager_get(tasks, task_id);
    g_autoptr(ClawtMessage) message = NULL;
    g_autoptr(GError) error = NULL;
    g_autofree gchar *body = NULL;
    const gchar *assignee;
    ClawtRoom *room = NULL;
    WaitAnswer *answer = self->wait_answer;

    if (answer != NULL && g_strcmp0(answer->task_id, task_id) != 0)
        answer = NULL;
    if (answer != NULL && answer->delivered)
        return;

    if (task == NULL || self->router == NULL || self->rooms == NULL)
        return;

    assignee = clawt_task_get_assignee(task);
    if (assignee == NULL)
        return;

    /*
     * The task's own room first, when it has one: that is the session
     * doing the work.  Told in the room it was delegated from, the
     * assignee took the work up again in a second session, and that
     * turn's end was taken for the task's (VENTURE #932).
     */
    if (clawt_task_get_thread_room(task) != NULL)
        room = clawt_room_manager_get(self->rooms,
                                      clawt_task_get_thread_room(task));
    if (room == NULL && clawt_task_get_room(task) != NULL)
        room = clawt_room_manager_get(self->rooms, clawt_task_get_room(task));
    /*
     * Only a room the assignee is in, as notice_about_task() has it.  A
     * task's room is the turn it was delegated from, which the delegator
     * named; a room the assignee is not in would carry the notice into
     * somebody else's transcript (VENTURE #75).  The direct room with
     * whoever handed it over is then the conversation instead.
     */
    if (room != NULL && !clawt_room_has_member(room, assignee))
        room = NULL;
    /* Handed back to its delegator, it has no such room but the operator's. */
    if (room == NULL && clawt_task_get_origin(task) != NULL)
        room = clawt_room_manager_get_direct(self->rooms,
            g_strcmp0(clawt_task_get_origin(task), assignee) != 0
                ? clawt_task_get_origin(task) : "user",
            assignee);
    if (room == NULL)
        return;

    body = g_strdup_printf(
        "[clawtilla] Task %s no longer waits on %s%s%s. It is running and "
        "yours again: carry on with it.%s%s",
        task_id, waiting_on != NULL ? waiting_on : "anybody",
        by != NULL ? " -- " : "", by != NULL ? by : "",
        answer != NULL ? "\n\n" : "", answer != NULL ? answer->body : "");

    message = clawt_message_new(clawt_room_get_id(room), CLAWT_SYSTEM_SENDER,
                                body);
    clawt_message_set_task_id(message, task_id);
    clawt_message_set_only_for(message, assignee);
	clawt_message_set_work(message, TRUE);

    if (clawt_mailbox_router_send(self->router, message, &error) < 0 &&
        answer != NULL) {
        /*
         * Refused with the comment in it -- too long for a message, most
         * likely.  The task runs again either way, so its assignee hears
         * that much, and where the comment is.
         */
        g_autofree gchar *plain = g_strdup_printf(
            "[clawtilla] Task %s no longer waits on %s: the answer is a "
            "comment on the task (clawtilla_task_status shows it). It is "
            "running and yours again: carry on with it.",
            task_id, waiting_on != NULL ? waiting_on : "anybody");

        g_message("daemon: the comment on task %s was not sent whole: %s",
                  task_id, error->message);
        g_clear_error(&error);
        g_clear_object(&message);
        message = clawt_message_new(clawt_room_get_id(room),
                                    CLAWT_SYSTEM_SENDER, plain);
        clawt_message_set_task_id(message, task_id);
        clawt_message_set_only_for(message, assignee);
		clawt_message_set_work(message, TRUE);
        clawt_mailbox_router_send(self->router, message, &error);
    }

    if (error != NULL)
        g_warning("daemon: task %s resumed and %s could not be told: %s",
                  task_id, assignee, error->message);
    else if (answer != NULL)
        answer->told = TRUE;
}

/*
 * Whether @message is a waiting question or the answer to one, which the
 * hop limit lets through (clawt_loop_guard_set_wait_func()).
 *
 * Read from the tasks, not from the message alone.  The question is the
 * daemon's own and names a wait its sender's task records.  The answer is
 * whatever the waited-on agent says in the direct room it was asked in,
 * or in the task's own room, while that wait stands -- a reply carries nothing that says so -- and
 * only the first: once it is queued the wait is over, though it is lifted
 * from an idle a moment later.
 */
static gboolean
carries_wait(ClawtMessage *message, gpointer user_data)
{
    ClawtDaemon *self = user_data;
    const gchar *sender = clawt_message_get_sender_id(message);
    const gchar *room = clawt_message_get_room_id(message);
    gboolean asks = clawt_message_get_wait_question(message);
    g_autoptr(GPtrArray) open = NULL;
    guint i;

    if (self->tasks == NULL || sender == NULL || room == NULL)
        return FALSE;

    open = clawt_task_manager_list(self->tasks, asks ? sender : NULL, FALSE);

    for (i = 0; open != NULL && i < open->len; i++) {
        ClawtTask *task = g_ptr_array_index(open, i);
        /* Where it was asked is where it is answered, handed on or not. */
        const gchar *assignee = clawt_task_get_asked_by(task);
        const gchar *party = clawt_task_get_waiting_on(task);
        g_autofree gchar *direct = NULL;
        g_autofree gchar *key = NULL;

        if (assignee == NULL || party == NULL ||
            g_strcmp0(asks ? clawt_message_get_only_for(message) : sender,
                      party) != 0)
            continue;

        direct = clawt_room_manager_direct_id(assignee, party);
        if (g_strcmp0(direct, room) != 0 && (asks || !works_in(task, room)))
            continue;

        if (asks)
            return TRUE;

        key = due_key(assignee, party, room);
        if (clawt_task_get_state(task) == CLAWT_TASK_BLOCKED &&
            (self->answers_due == NULL ||
             !g_hash_table_contains(self->answers_due, key)))
            return TRUE;
    }

    return FALSE;
}

/*
 * A task that has just blocked on a service, after a question its
 * assignee tried to ask a colleague was refused.  Whoever delegated it
 * sees a blocked task and no question, and is usually the one who could
 * have answered, so it is told once (VENTURE #931).
 */
static void
on_blocked_unheard(ClawtTaskManager *tasks, const gchar *task_id, gint state,
                   gpointer user_data)
{
    ClawtDaemon *self = user_data;
    ClawtTask *task;
    const gchar *origin;
    const gchar *assignee;
    const gchar *party;
    g_autofree gchar *unasked = NULL;
    g_autofree gchar *note = NULL;
    g_autofree gchar *body = NULL;

    if (state != CLAWT_TASK_BLOCKED)
        return;

    task = clawt_task_manager_get(tasks, task_id);
    if (task == NULL || clawt_task_get_unasked(task) == NULL)
        return;

    origin = clawt_task_get_origin(task);
    assignee = clawt_task_get_assignee(task);
    party = clawt_task_get_waiting_on(task);

    if (party == NULL || !g_str_has_prefix(party, "external:") ||
        origin == NULL || assignee == NULL ||
        g_strcmp0(origin, assignee) == 0 ||
        clawt_agent_manager_get(self->agents, origin) == NULL)
        return;

    unasked = clawt_preamble_escape(clawt_task_get_unasked(task));
    note = clawt_preamble_escape(clawt_task_get_progress_note(task));

    /* Once: cleared before the send, which changes nothing on the task. */
    clawt_task_set_unasked(task, NULL);
    clawt_task_manager_save(tasks, task, NULL);

    body = g_strdup_printf(
        "[clawtilla] Task %s, which you delegated to '%s', is blocked on "
        "%s. Before that %s tried to ask a question that was refused, so "
        "nobody has answered it.\n\nThe question, to %s\n\nIts note: "
        "%s\n\nIf you can answer or unblock it, tell %s with "
        "clawtilla_message_agent and task_id %s.",
        task_id, assignee, party, assignee, unasked,
        note != NULL ? note : "(none)", assignee, task_id);

    notice_about_task(self, task, origin, assignee, 0, body);
}

/* ── An exchange clawtilla ended, and its tasks ───────────────────── */

/* The room @task is worked on in, or NULL.  See the private header. */
static gchar *
task_exchange(ClawtTask *task)
{
    const gchar *origin = clawt_task_get_origin(task);
    const gchar *assignee = clawt_task_get_assignee(task);

    if (clawt_task_get_thread_room(task) != NULL)
        return g_strdup(clawt_task_get_thread_room(task));

    if (origin == NULL || assignee == NULL ||
        g_strcmp0(origin, assignee) == 0)
        return NULL;

    /* Work for a linked fleet runs in the conversation with it. */
    if (g_str_has_prefix(origin, "fleet:"))
        return g_strdup(clawt_task_get_room(task));

    /* And work a linked fleet does for us runs over there. */
    if (clawt_task_get_remote_peer(task) != NULL)
        return NULL;

    return clawt_room_manager_direct_id(origin, assignee);
}

GPtrArray *
clawt_daemon_tasks_in_exchange(ClawtDaemon *self, const gchar *room_id)
{
    GPtrArray *ids = g_ptr_array_new_with_free_func(g_free);
    g_autoptr(GPtrArray) open = NULL;
    guint i;

    g_return_val_if_fail(CLAWT_IS_DAEMON(self), ids);

    if (self->tasks == NULL || room_id == NULL)
        return ids;

    open = clawt_task_manager_list(self->tasks, NULL, FALSE);

    for (i = 0; i < open->len; i++) {
        ClawtTask *task = g_ptr_array_index(open, i);
        g_autofree gchar *exchange = NULL;

        /*
         * Only what was with its assignee: a task waiting on its
         * blockers, its reviewer or an owner is not what went round.
         */
        if (!clawt_task_state_is_active(clawt_task_get_state(task)))
            continue;

        exchange = task_exchange(task);
        if (g_strcmp0(exchange, room_id) == 0)
            g_ptr_array_add(ids, g_strdup(clawt_task_get_id(task)));
    }

    return ids;
}

/* A room a person reopened. */
typedef struct {
    ClawtDaemon *daemon;    /* a reference */
    gchar       *room;
} Reopened;

static void
reopened_free(gpointer data)
{
    Reopened *reopened = data;

    g_object_unref(reopened->daemon);
    g_free(reopened->room);
    g_free(reopened);
}

/* The tasks @room_id's ending stalled that are still stalled; their ids. */
static GPtrArray *
tasks_stalled_with(ClawtDaemon *self, const gchar *room_id)
{
    GPtrArray *ids = g_ptr_array_new_with_free_func(g_free);
    g_autoptr(GPtrArray) all = clawt_task_manager_list(self->tasks, NULL, TRUE);
    guint i;

    for (i = 0; i < all->len; i++) {
        ClawtTask *task = g_ptr_array_index(all, i);

        if (clawt_task_get_state(task) == CLAWT_TASK_STALLED &&
            g_strcmp0(clawt_task_get_stalled_room(task), room_id) == 0)
            g_ptr_array_add(ids, g_strdup(clawt_task_get_id(task)));
    }

    return ids;
}

/*
 * Hands back every task the room's ending stopped, as the operator's
 * retry of each would.  Reopening a task clears the room it was stalled
 * with, so a second message in the room finds nothing to resume; one that
 * cannot be retried has it cleared here for the same reason.
 */
static gboolean
on_reopened_idle(gpointer user_data)
{
    Reopened *reopened = user_data;
    ClawtDaemon *self = reopened->daemon;
    g_autoptr(GPtrArray) ids = NULL;
    guint i;

    if (self->tasks == NULL || self->incidents == NULL || self->router == NULL)
        return G_SOURCE_REMOVE;

    ids = tasks_stalled_with(self, reopened->room);

    /* Oldest first, the order the work was given in. */
    for (i = ids->len; i > 0; i--) {
        const gchar *id = g_ptr_array_index(ids, i - 1);
        g_autoptr(GError) error = NULL;
        g_autofree gchar *now = NULL;
        ClawtTask *task;

        now = clawt_incident_desk_retry(self->incidents, id, NULL, "user",
            "the exchange it was stopped with has been reopened", NULL,
            &error);
        if (now != NULL)
            continue;

        g_message("daemon: task %s was not handed back when %s was "
                  "reopened: %s", id, reopened->room, error->message);

        task = clawt_task_manager_get(self->tasks, id);
        if (task != NULL && clawt_task_get_stalled_room(task) != NULL) {
            clawt_task_set_stalled_room(task, NULL);
            clawt_task_manager_save(self->tasks, task, NULL);
        }
    }

    return G_SOURCE_REMOVE;
}

/*
 * From an idle, so nothing is routed from inside the send or the retry
 * that reopened the room.
 */
static void
exchange_reopened(ClawtDaemon *self, const gchar *room_id)
{
    g_autoptr(GPtrArray) ids = tasks_stalled_with(self, room_id);
    Reopened *reopened;
    GSource *source;

    /* Checked now so that ordinary mail does not schedule anything. */
    if (ids->len == 0)
        return;

    reopened = g_new0(Reopened, 1);
    reopened->daemon = g_object_ref(self);
    reopened->room = g_strdup(room_id);

    source = g_idle_source_new();
    g_source_set_callback(source, on_reopened_idle, reopened, reopened_free);
    g_source_attach(source, self->main_context);
    g_source_unref(source);
}

/*
 * A person wrote in a room.  Read off the router's mailbox.queued
 * rather than the guard's stall, which a restart forgets while the tasks
 * it stopped are still stalled in the store.
 */
static void
on_room_spoken_in(ClawtEventBus *bus, ClawtEvent *event, gpointer user_data)
{
    ClawtDaemon *self = user_data;
    const gchar *room;

    (void)bus;

    if (g_strcmp0(clawt_event_get_kind(event), "mailbox.queued") != 0 ||
        clawt_event_get_detail(event, "typed") == NULL)
        return;

    room = clawt_event_get_detail(event, "room");
    if (room != NULL && self->tasks != NULL)
        exchange_reopened(self, room);
}

void
clawt_daemon_tasks_reopen_room(ClawtTask *task, const gchar *stalled_room,
                               const gchar *who, gpointer user_data)
{
    ClawtDaemon *self = user_data;
    g_autofree gchar *exchange = task_exchange(task);
    const gchar *thread = clawt_task_get_thread_room(task);
    ClawtRoom *room;

    g_return_if_fail(CLAWT_IS_DAEMON(self));

    if (self->guard == NULL)
        return;

    if (g_strcmp0(who, "user") == 0) {
        /*
         * Asked of the tasks and not of what clear_stall() answers: after
         * a restart no room is stalled and its tasks still are.
         */
        if (exchange != NULL) {
            clawt_loop_guard_clear_stall(self->guard, exchange);
            exchange_reopened(self, exchange);
        }
        if (stalled_room != NULL &&
            g_strcmp0(stalled_room, exchange) != 0) {
            clawt_loop_guard_clear_stall(self->guard, stalled_room);
            exchange_reopened(self, stalled_room);
        }
        return;
    }

    if (exchange == NULL ||
        clawt_loop_guard_get_stall_reason(self->guard, exchange) ==
            CLAWT_STALL_NONE)
        return;

    /*
     * An agent's retry, which the desk allows twice an incident.  The
     * task's own thread holds nothing but the task, so it is reopened;
     * the two agents' direct room stays ended and the task moves out of
     * it.  A linked fleet's conversation is neither, and stays refused.
     */
    if (g_strcmp0(thread, exchange) == 0) {
        clawt_loop_guard_clear_stall(self->guard, exchange);
        return;
    }

    if (self->rooms == NULL ||
        clawt_agent_manager_get(self->agents,
                                clawt_task_get_origin(task)) == NULL)
        return;

    room = clawt_room_manager_get_task(self->rooms, clawt_task_get_id(task),
                                       clawt_task_get_origin(task),
                                       clawt_task_get_assignee(task));
    if (room == NULL)
        return;

    clawt_task_set_thread_room(task, clawt_room_get_id(room));
    clawt_task_manager_save(self->tasks, task, NULL);
}

void
clawt_daemon_tasks_watch_waits(ClawtDaemon *self)
{
    g_return_if_fail(CLAWT_IS_DAEMON(self));

    if (self->tasks == NULL)
        return;

    g_signal_connect(self->tasks, "task-waiting",
                     G_CALLBACK(on_task_waiting), self);
    g_signal_connect(self->tasks, "task-resumed",
                     G_CALLBACK(on_task_resumed), self);

    g_signal_connect(self->tasks, "task-changed",
                     G_CALLBACK(on_blocked_unheard), self);

    if (self->guard != NULL)
        clawt_loop_guard_set_wait_func(self->guard, carries_wait, self, NULL);

    if (self->bus != NULL && self->waits_bus_handler == 0) {
        self->waits_bus_handler = g_signal_connect(
            self->bus, "event", G_CALLBACK(on_answer_queued), self);
        self->reopen_bus_handler = g_signal_connect(
            self->bus, "event", G_CALLBACK(on_room_spoken_in), self);
    }
}

void
clawt_daemon_tasks_unwatch_waits(ClawtDaemon *self)
{
    g_return_if_fail(CLAWT_IS_DAEMON(self));

    if (self->bus != NULL && self->waits_bus_handler != 0)
        g_signal_handler_disconnect(self->bus, self->waits_bus_handler);
    if (self->bus != NULL && self->reopen_bus_handler != 0)
        g_signal_handler_disconnect(self->bus, self->reopen_bus_handler);
    self->waits_bus_handler = 0;
    self->reopen_bus_handler = 0;
    if (self->guard != NULL)
        clawt_loop_guard_set_wait_func(self->guard, NULL, NULL, NULL);
    g_clear_pointer(&self->answers_due, g_hash_table_unref);
    g_clear_pointer(&self->answers_by_pair, g_hash_table_unref);
}

/* A string filter: absent or null is none, and anything else is refused. */
static gboolean
filter_string(JsonObject *payload, const gchar *name, const gchar **value,
              GError **error)
{
    *value = NULL;

    if (payload == NULL || !json_object_has_member(payload, name) ||
        json_object_get_null_member(payload, name))
        return TRUE;

    *value = clawt_ipc_payload_string(payload, name);

    if (*value == NULL)
        g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_INVALID_ARGUMENT,
                    "%s must be text", name);

    return *value != NULL;
}

/*
 * A number, as JSON or as digits in a string: a client that builds its
 * payload from string pairs sends the second.
 */
static gboolean
filter_number(JsonObject *payload, const gchar *name, gint64 fallback,
              gint64 *value, GError **error)
{
    JsonNode *node;

    *value = fallback;

    if (payload == NULL || !json_object_has_member(payload, name) ||
        json_object_get_null_member(payload, name))
        return TRUE;

    node = json_object_get_member(payload, name);

    if (JSON_NODE_HOLDS_VALUE(node) &&
        json_node_get_value_type(node) == G_TYPE_INT64) {
        *value = json_node_get_int(node);
        return TRUE;
    }

    if (JSON_NODE_HOLDS_VALUE(node) &&
        json_node_get_value_type(node) == G_TYPE_STRING &&
        g_ascii_string_to_signed(json_node_get_string(node), 10, G_MININT64,
                                 G_MAXINT64, value, NULL))
        return TRUE;

    g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_INVALID_ARGUMENT,
                "%s must be a whole number", name);
    return FALSE;
}

gboolean
clawt_daemon_task_list_query(
    JsonObject      *payload,
    gboolean         history,
    ClawtTaskQuery  *query,
    GError         **error
)
{
    const gchar *state;
    const gchar *cursor;
    gint64 number;

    memset(query, 0, sizeof(*query));
    query->state = -1;

    if (!filter_string(payload, "agent", &query->assignee, error) ||
        !filter_string(payload, "origin", &query->origin, error) ||
        !filter_string(payload, "state", &state, error))
        return FALSE;

    if (state != NULL &&
        !clawt_enum_from_nick(CLAWT_TYPE_TASK_STATE, state, &query->state)) {
        g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_INVALID_ARGUMENT,
                    "state must be a task state, such as failed; there is "
                    "no \"%s\"", state);
        return FALSE;
    }

    /* The history is always a page; the live list only when asked. */
    if (!filter_number(payload, "limit",
                       history ? CLAWT_TASK_STORE_PAGE : 0, &number, error))
        return FALSE;

    if (history ||
        (payload != NULL && json_object_has_member(payload, "limit")))
        query->limit = (guint)CLAMP(number, 1, 1000);

    /* A page's `next`, or a bare time, which is what it was before 0.99. */
    cursor = clawt_ipc_payload_string(payload, "before");

    if (cursor != NULL && strchr(cursor, ':') != NULL) {
        if (clawt_task_cursor_parse(cursor, &query->before,
                                    &query->before_id))
            return TRUE;
    } else if (filter_number(payload, "before", 0, &number, NULL)) {
        query->before = MAX(number, 0);
        return TRUE;
    }

    g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_INVALID_ARGUMENT,
                "before must be the next of an earlier page, or a Unix time");
    return FALSE;
}

/*
 * task.list's `fields`: the members asked for, or NULL in @fields for all
 * of them.  A name no task has is refused, naming those there are.
 */
static gboolean
list_fields(JsonObject *payload, GPtrArray **fields, GError **error)
{
    const gchar * const *known = clawt_daemon_task_object_fields();
    g_autoptr(GPtrArray) out = NULL;
    g_autofree gchar *names = NULL;
    JsonNode *node;
    JsonArray *asked;
    guint i;

    *fields = NULL;

    if (payload == NULL || !json_object_has_member(payload, "fields") ||
        json_object_get_null_member(payload, "fields"))
        return TRUE;

    names = g_strjoinv(", ", (gchar **)known);
    node = json_object_get_member(payload, "fields");
    asked = JSON_NODE_HOLDS_ARRAY(node) ? json_node_get_array(node) : NULL;

    if (asked == NULL || json_array_get_length(asked) == 0) {
        g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_INVALID_ARGUMENT,
                    "fields must be a list of one or more of: %s", names);
        return FALSE;
    }

    out = g_ptr_array_new();

    for (i = 0; i < json_array_get_length(asked); i++) {
        JsonNode *item = json_array_get_element(asked, i);
        const gchar *name = JSON_NODE_HOLDS_VALUE(item) &&
                json_node_get_value_type(item) == G_TYPE_STRING
            ? json_node_get_string(item) : NULL;

        if (name == NULL || !g_strv_contains(known, name)) {
            g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_INVALID_ARGUMENT,
                        "a task has no field \"%s\"; the fields are: %s",
                        name != NULL ? name : "(not text)", names);
            return FALSE;
        }

        /* Once each: a member written twice keeps only its last. */
        if (!g_ptr_array_find_with_equal_func(out, name, g_str_equal, NULL))
            g_ptr_array_add(out, (gpointer)name);
    }

    *fields = g_steal_pointer(&out);
    return TRUE;
}

/* The members of @task named in @fields, those it has, in that order. */
static void
add_task_fields(JsonBuilder *builder, ClawtTask *task, GPtrArray *fields)
{
    g_autoptr(JsonBuilder) whole = json_builder_new();
    g_autoptr(JsonNode) node = NULL;
    JsonObject *object;
    guint i;

    clawt_daemon_add_task_object_raw(whole, task);
    node = json_builder_get_root(whole);
    object = json_node_get_object(node);

    json_builder_begin_object(builder);

    for (i = 0; i < fields->len; i++) {
        const gchar *name = g_ptr_array_index(fields, i);

        if (!json_object_has_member(object, name))
            continue;

        json_builder_set_member_name(builder, name);
        json_builder_add_value(builder, json_object_dup_member(object, name));
    }

    json_builder_end_object(builder);
}

/* What of one text survives in a task that is too big for a reply. */
#define TASK_LIST_TEXT_BYTES (64 * 1024)

/* One task as the list sends it: all of it, or the members asked for. */
static JsonNode *
task_list_node(ClawtTask *task, GPtrArray *fields)
{
    g_autoptr(JsonBuilder) builder = json_builder_new();

    if (fields != NULL)
        add_task_fields(builder, task, fields);
    else
        clawt_daemon_add_task_object_raw(builder, task);

    return json_builder_get_root(builder);
}

/*
 * A task that fills a reply by itself keeps its place in the list with
 * its long texts cut: left out, it would be left out of every page, and
 * the cursor would never get past it.
 */
static void
shorten_task_texts(JsonNode *node)
{
    JsonObject *object = json_node_get_object(node);
    g_autoptr(GList) names = json_object_get_members(object);
    GList *l;

    for (l = names; l != NULL; l = l->next) {
        JsonNode *member = json_object_get_member(object, l->data);
        const gchar *text;
        g_autofree gchar *head = NULL;
        g_autofree gchar *cut = NULL;

        if (!JSON_NODE_HOLDS_VALUE(member) ||
            json_node_get_value_type(member) != G_TYPE_STRING)
            continue;

        text = json_node_get_string(member);
        if (text == NULL || strlen(text) <= TASK_LIST_TEXT_BYTES)
            continue;

        head = clawt_utf8_truncate(text, TASK_LIST_TEXT_BYTES, FALSE);
        cut = g_strconcat(head, " [... cut to fit the list]", NULL);
        json_object_set_string_member(object, l->data, cut);
    }
}

/*
 * The tasks of @page that fit in one reply, newest first.  @cut is how
 * many did not; the last one that did is where the next page starts.
 */
static JsonArray *
task_list_fitting(ClawtTaskPage *page, GPtrArray *fields, guint *cut)
{
    JsonArray *out = json_array_new();
    gsize size = 0;
    guint i;

    *cut = 0;

    for (i = 0; i < page->tasks->len; i++) {
        ClawtTask *task = g_ptr_array_index(page->tasks, i);
        g_autoptr(JsonNode) node = task_list_node(task, fields);
        gsize one;

        if (clawt_ipc_json_size(node) + 1 > CLAWT_IPC_LIST_BYTES)
            shorten_task_texts(node);

        /* After the cut, which would take a fence's end with it. */
        clawt_daemon_fence_task(json_node_get_object(node), task);
        one = clawt_ipc_json_size(node) + 1;

        if (i > 0 && size + one > CLAWT_IPC_LIST_BYTES) {
            *cut = page->tasks->len - i;
            break;
        }

        size += one;
        json_array_add_element(out, g_steal_pointer(&node));
    }

    return out;
}

/*
 * task.list.  Two lists.  Without `history`, the live set from memory:
 * every task that has not finished and, unless `all` is false, those that
 * finished in the last day, which is what a Tasks page shows.  With it,
 * every task the store still holds, a page at a time.  Both newest first,
 * and both take the same filters: the live one used to ignore every one
 * but `agent`, and answer --state failed with everything (VENTURE #925).
 *
 * Either is cut to what one reply can carry.  Refused whole, as it was
 * (VENTURE #926), a couple of hundred open tasks with long prompts left
 * every client's Tasks page with an error and no way round it.
 */
static JsonNode *
handle_list(ClawtDaemon *self, JsonNode *request, JsonObject *payload)
{
    g_autoptr(JsonBuilder) builder = json_builder_new();
    g_autoptr(ClawtTaskPage) page = NULL;
    g_autoptr(GPtrArray) fields = NULL;
    g_autoptr(GError) error = NULL;
    gboolean history = clawt_ipc_payload_boolean(payload, "history", FALSE);
    gboolean all = clawt_ipc_payload_boolean(payload, "all", TRUE);
    JsonArray *listed;
    ClawtTaskQuery query;
    guint cut = 0;
    guint i;

    if (!clawt_daemon_task_list_query(payload, history, &query, &error) ||
        !list_fields(payload, &fields, &error))
        return clawt_ipc_error_new(request, error->code, error->message);

    if (history)
        page = clawt_task_manager_list_history_page(self->tasks, &query,
                                                    &error);
    else
        page = clawt_task_manager_list_live_page(self->tasks, &query, all);

    if (page == NULL)
        return clawt_ipc_error_new(request, CLAWT_ERROR_FAILED,
                                   error->message);

    listed = task_list_fitting(page, fields, &cut);

    if (cut > 0) {
        /*
         * An unlimited list is in the order the tasks were made in; one
         * with a next must be in the order the cursor is defined over.
         */
        if (!history && query.limit == 0) {
            query.limit = page->tasks->len;
            clawt_task_page_free(page);
            page = clawt_task_manager_list_live_page(self->tasks, &query,
                                                     all);
            json_array_unref(listed);
            listed = task_list_fitting(page, fields, &cut);
        }
    }

    if (cut > 0) {
        ClawtTask *last = g_ptr_array_index(page->tasks,
                                            page->tasks->len - cut - 1);

        g_free(page->next);
        page->next = clawt_task_cursor_new(clawt_task_get_created_at(last),
                                           clawt_task_get_id(last));
    }

    json_builder_begin_object(builder);

    /*
     * When this daemon started, kept for clients that still print it;
     * and how far back the list reaches now that tasks are kept, which is
     * what clawt_task_list_caption() says.
     */
    json_builder_set_member_name(builder, "since");
    json_builder_add_int_value(builder, self->started_at);
    json_builder_set_member_name(builder, "kept");
    json_builder_add_boolean_value(builder, self->task_store != NULL);
    json_builder_set_member_name(builder, "retention_days");
    json_builder_add_int_value(builder, clawt_config_get_int(
        self->config, "orchestration.task_retention_days"));

    json_builder_set_member_name(builder, "tasks");
    {
        JsonNode *node = json_node_new(JSON_NODE_ARRAY);

        json_node_take_array(node, listed);
        json_builder_add_value(builder, node);
    }

    /* How many of this page did not fit; they start the next one. */
    if (cut > 0) {
        json_builder_set_member_name(builder, "omitted");
        json_builder_add_int_value(builder, cut);
    }

    /* Only when there is more, so its absence is the end. */
    if (page->next != NULL) {
        json_builder_set_member_name(builder, "next");
        json_builder_add_string_value(builder, page->next);
    }

    /*
     * What the store could not read, history only: the live list is from
     * memory, and cannot say what never got there.
     */
    if (history) {
        json_builder_set_member_name(builder, "skipped");
        json_builder_add_int_value(builder, page->skipped->len);
    }

    if (page->skipped->len > 0) {
        json_builder_set_member_name(builder, "skipped_tasks");
        json_builder_begin_array(builder);
        for (i = 0; i < page->skipped->len; i++)
            json_builder_add_string_value(
                builder, g_ptr_array_index(page->skipped, i));
        json_builder_end_array(builder);
    }

    json_builder_end_object(builder);

    return clawt_ipc_response_new(request, json_builder_get_root(builder));
}

/* A checkout_then call.  Holds the daemon until the callback has run. */
typedef struct {
    ClawtDaemon           *daemon;
    gchar                 *task_id;
    ClawtCheckoutThenFunc  func;
    gpointer               data;
    GDestroyNotify         notify;
} CheckoutThen;

static void
on_orphan_checkout_removed(GObject *source, GAsyncResult *result,
                           gpointer user_data)
{
    g_autoptr(GError) error = NULL;

    (void)source;
    (void)user_data;

    if (!clawt_task_checkout_discard_finish(result, &error) && error != NULL)
        g_warning("checkout: an orphan could not be removed: %s",
                  error->message);
}

static void
on_checkout_then(GObject *source, GAsyncResult *result, gpointer user_data)
{
    CheckoutThen *job = user_data;
    ClawtDaemon *self = job->daemon;
    g_autoptr(GError) error = NULL;
    g_autofree gchar *repository = NULL;
    g_autofree gchar *path = NULL;
    g_autofree gchar *branch = NULL;
    g_autofree gchar *base = NULL;
    g_autofree gchar *guest = NULL;
    ClawtCheckoutMode mode = CLAWT_CHECKOUT_NONE;
    ClawtCheckoutThenKind kind;
    ClawtTask *task = NULL;
    ClawtTask *passed = NULL;
    gboolean opened;

    (void)source;

    opened = clawt_task_checkout_open_finish(result, &repository, &path,
                                             &branch, &base, &guest, &mode,
                                             &error);

    if (self->running && self->tasks != NULL)
        task = clawt_task_manager_get(self->tasks, job->task_id);

    /*
     * Apply only onto a task that is still waiting for this checkout.
     * A cancel or a stop during the git wins: the work is not handed
     * over, and a checkout that did get made is removed off the loop.
     */
    if (opened &&
        (task == NULL || !self->running ||
         clawt_task_state_is_finished(clawt_task_get_state(task)))) {
        if (self->main_context != NULL)
            g_main_context_push_thread_default(self->main_context);

        clawt_task_checkout_discard_async(repository, path, branch, mode,
                                          NULL, on_orphan_checkout_removed,
                                          NULL);

        if (self->main_context != NULL)
            g_main_context_pop_thread_default(self->main_context);

        if (task != NULL && self->tasks != NULL && self->running == FALSE &&
            !clawt_task_state_is_finished(clawt_task_get_state(task)))
            clawt_task_manager_cancel(
                self->tasks, job->task_id,
                "the daemon stopped while its checkout was being made",
                CLAWT_SYSTEM_SENDER);

        kind = CLAWT_CHECKOUT_THEN_DROPPED;
    } else if (!opened) {
        if (task != NULL && self->running &&
            !clawt_task_state_is_finished(clawt_task_get_state(task)))
            kind = CLAWT_CHECKOUT_THEN_FAILED;
        else
            kind = CLAWT_CHECKOUT_THEN_DROPPED;
    } else {
        clawt_task_set_checkout(task, repository, path, branch, base, mode);
        clawt_task_set_checkout_guest(task, guest);
        kind = CLAWT_CHECKOUT_THEN_READY;
        passed = task;
    }

    if (kind != CLAWT_CHECKOUT_THEN_DROPPED)
        passed = task;

    job->func(self, passed, kind, error, job->data);

    if (job->notify != NULL)
        job->notify(job->data);

    g_object_unref(self);
    g_free(job->task_id);
    g_free(job);
}

void
clawt_daemon_checkout_then(ClawtDaemon           *self,
                           ClawtTask             *task,
                           const gchar           *repository,
                           const gchar           *base,
                           ClawtCheckoutThenFunc  func,
                           gpointer               data,
                           GDestroyNotify         notify)
{
    const gchar *assignee_id;
    ClawtAgentConfig *assignee = NULL;

    if (!CLAWT_IS_DAEMON(self) || task == NULL || repository == NULL ||
        func == NULL) {
        if (notify != NULL)
            notify(data);
        return;
    }

    assignee_id = clawt_task_get_assignee(task);

    if (assignee_id != NULL && self->config != NULL)
        assignee = clawt_config_get_agent(self->config, assignee_id);

    /*
     * The ref keeps dispose behind the callback.  A test that stops and
     * unrefs the daemon, then iterates, still has a live task manager
     * when the result is applied or dropped.
     */
    g_object_ref(self);

    if (self->main_context != NULL)
        g_main_context_push_thread_default(self->main_context);

    {
        CheckoutThen *job = g_new0(CheckoutThen, 1);

        job->daemon = self;
        job->task_id = g_strdup(clawt_task_get_id(task));
        job->func = func;
        job->data = data;
        job->notify = notify;
        clawt_task_checkout_open_async(task, assignee, repository, base,
                                       NULL, on_checkout_then, job);
    }

    if (self->main_context != NULL)
        g_main_context_pop_thread_default(self->main_context);
}

/*
 * task.create after its checkout, if it asked for one.
 *
 * The synchronous path and the worker's callback share this, so a
 * refusal is the same node either way.  @request is the client's frame.
 */
static JsonNode *
task_create_finish(ClawtDaemon *self, JsonNode *request, ClawtTask *task,
                   const gchar *agent, const gchar *project,
                   const gchar *after, gboolean review_given)
{
    g_autoptr(GError) error = NULL;
    g_autoptr(JsonBuilder) builder = NULL;

    if (!clawt_daemon_project_place(self, task, project, NULL, review_given,
                                    &error)) {
        clawt_task_manager_cancel(self->tasks, clawt_task_get_id(task),
                                  error->message, clawt_daemon_request_actor());
        return clawt_ipc_error_new(request, error->code, error->message);
    }

    clawt_task_manager_save(self->tasks, task, NULL);

    if (!link_after(self, task, after, &error)) {
        clawt_task_manager_cancel(self->tasks, clawt_task_get_id(task),
                                  "it could not wait as asked",
                                  clawt_daemon_request_actor());
        return clawt_ipc_error_new(request, error->code, error->message);
    }

    if (clawt_task_get_state(task) == CLAWT_TASK_BLOCKED) {
        if (agent != NULL) {
            g_autofree gchar *guidance =
                clawt_task_assignment_guidance_for(task);
            g_autofree gchar *work = operator_task_work(task);
            g_autofree gchar *body = g_strconcat(work, guidance, NULL);
            g_autoptr(JsonNode) held = clawt_task_build_held_delivery(
                "router", "user", agent, body, 0, CLAWT_PRIORITY_NORMAL,
                NULL);

            if (!clawt_task_manager_hold_delivery(
                    self->tasks, clawt_task_get_id(task), held, &error))
                return clawt_ipc_error_new(request, error->code,
                                           error->message);
        }
    } else if (agent != NULL &&
               !clawt_daemon_deliver_operator_task(self, task, &error)) {
        return clawt_ipc_error_new(request, error->code, error->message);
    }

    builder = json_builder_new();
    json_builder_begin_object(builder);
    json_builder_set_member_name(builder, "task");
    clawt_daemon_add_task_object(builder, task);
    json_builder_end_object(builder);

    return clawt_ipc_response_new(request, json_builder_get_root(builder));
}

/*
 * An in-process task.create waiting for its checkout (VENTURE #411): the
 * caller's own frame, filled in by the callback while the caller runs
 * the daemon's context.
 */
typedef struct {
    JsonNode *reply;     /* the answer, once given */
    gboolean  done;      /* the job is over, answered or not */
} TaskCreateWait;

typedef struct {
    ClawtIpcPending *pending;   /* over a connection */
    TaskCreateWait  *wait;      /* in-process: not owned */
    JsonNode        *request;   /* in-process: reffed */
    gchar           *agent;
    gchar           *project;
    gchar           *after;
    gchar           *actor;     /* who asked, for the late half */
    gchar           *via;
    gboolean         review_given;
} TaskCreateJob;

/* Runs the daemon's context until @wait's job is over; its answer. */
static JsonNode *
task_create_wait(ClawtDaemon *self, JsonNode *request, TaskCreateWait *wait)
{
    GMainContext *context = (self->main_context != NULL)
        ? self->main_context : g_main_context_default();

    /* Pushed as well as run, as the daemon's own loop has it. */
    g_main_context_push_thread_default(context);
    while (!wait->done)
        g_main_context_iteration(context, TRUE);
    g_main_context_pop_thread_default(context);

    if (wait->reply != NULL)
        return wait->reply;

    return clawt_ipc_error_new(request, CLAWT_ERROR_FAILED,
                               "the checkout ended without an answer");
}

static void
task_create_job_free(gpointer data)
{
    TaskCreateJob *job = data;

    if (job == NULL)
        return;

    /*
     * Released without its callback (clawt_daemon_checkout_then() refused
     * the arguments): the waiter must still stop waiting.
     */
    if (job->wait != NULL)
        job->wait->done = TRUE;

    g_clear_pointer(&job->request, json_node_unref);
    g_free(job->agent);
    g_free(job->project);
    g_free(job->after);
    g_free(job->actor);
    g_free(job->via);
    g_free(job);
}

static void
on_task_create_checkout(ClawtDaemon *self, ClawtTask *task,
                        ClawtCheckoutThenKind kind, const GError *error,
                        gpointer data)
{
    TaskCreateJob *job = data;
    JsonNode *request = (job->pending != NULL)
        ? clawt_ipc_pending_get_request(job->pending) : job->request;
    JsonNode *reply;

    if (kind == CLAWT_CHECKOUT_THEN_DROPPED || task == NULL) {
        reply = clawt_ipc_error_new(
            request, CLAWT_ERROR_FAILED,
            "the task was cancelled while its checkout was being made");
    } else if (kind == CLAWT_CHECKOUT_THEN_FAILED) {
        const gchar *why = (error != NULL && error->message != NULL)
            ? error->message : "its checkout could not be made";
        gint code = error != NULL ? error->code : CLAWT_ERROR_FAILED;

        clawt_task_manager_cancel(self->tasks, clawt_task_get_id(task),
                                  why, "user");
        reply = clawt_ipc_error_new(request, code, why);
    } else {
        clawt_task_manager_save(self->tasks, task, NULL);
        clawt_change_actor_push(job->actor, job->via);
        reply = task_create_finish(self, request, task, job->agent,
                                   job->project, job->after,
                                   job->review_given);
        clawt_change_actor_pop();
    }

    if (job->wait != NULL) {
        job->wait->reply = reply;
        job->wait->done = TRUE;
        return;
    }

    clawt_ipc_pending_respond(job->pending, reply);
}

/* A CLI verb from an agent's shell, being done with that agent's tool. */
typedef struct {
    ClawtDaemon       *daemon;    /* reffed */
    ClawtIpcPending   *pending;   /* over a connection */
    TaskCreateWait    *wait;      /* in-process: not owned */
    JsonNode          *request;   /* reffed */
    gchar             *agent_id;
    ClawtDaemonToolFunc func;
    gpointer           data;
} CliToolJob;

/* The verb's answer, from the tool's; frees @job. */
static JsonNode *
cli_tool_reply(CliToolJob *job, JsonNode *response)
{
    JsonObject *result = NULL;
    const gchar *said = "the call gave no answer";
    gboolean refused = TRUE;
    JsonNode *reply;

    if (response != NULL && JSON_NODE_HOLDS_OBJECT(response) &&
        json_object_has_member(json_node_get_object(response), "result"))
        result = json_object_get_object_member(
            json_node_get_object(response), "result");

    if (result != NULL) {
        JsonArray *content = json_object_get_array_member(result, "content");

        refused = json_object_get_boolean_member(result, "isError");
        if (content != NULL && json_array_get_length(content) > 0)
            said = json_object_get_string_member(
                json_array_get_object_element(content, 0), "text");
    }

    reply = job->func(job->daemon, job->request, job->agent_id, refused, said,
                      job->data);

    json_node_unref(job->request);
    g_free(job->agent_id);
    g_object_unref(job->daemon);
    g_free(job);

    return reply;
}

static void
on_cli_tool_done(GObject *source, GAsyncResult *result, gpointer data)
{
    CliToolJob *job = data;
    ClawtIpcPending *pending = job->pending;
    TaskCreateWait *wait = job->wait;
    g_autoptr(JsonNode) response = clawt_mcp_tools_call_finish(
        CLAWT_MCP_TOOLS(source), result);
    JsonNode *reply = cli_tool_reply(job, response);

    if (wait != NULL) {
        wait->reply = reply;
        wait->done = TRUE;
        return;
    }

    clawt_ipc_pending_respond(pending, reply);
}

JsonNode *
clawt_daemon_run_cli_tool(
    ClawtDaemon         *self,
    JsonNode            *request,
    const gchar         *agent_id,
    const gchar         *tool,
    JsonObject          *arguments,
    ClawtDaemonToolFunc  func,
    gpointer             data
){
    g_autoptr(JsonNode) rpc = json_node_new(JSON_NODE_OBJECT);
    JsonObject *root = json_object_new();
    JsonObject *params = json_object_new();
    const gchar *room = clawt_daemon_cli_room(request);
    TaskCreateWait wait = { NULL, FALSE };
    CliToolJob *job;
    gboolean deferred;

    json_object_set_string_member(params, "name", tool);
    json_object_set_object_member(params, "arguments", arguments);
    json_object_set_string_member(root, "method", "tools/call");
    json_object_set_object_member(root, "params", params);
    json_node_take_object(rpc, root);

    job = g_new0(CliToolJob, 1);
    job->daemon = g_object_ref(self);
    job->request = json_node_ref(request);
    job->agent_id = g_strdup(agent_id);
    job->func = func;
    job->data = data;

    if (!clawt_mcp_tools_call_defers_in_room(self->mcp_tools, agent_id, room,
                                             rpc)) {
        g_autoptr(JsonNode) response = clawt_mcp_tools_call(
            self->mcp_tools, agent_id, room, rpc);

        return cli_tool_reply(job, response);
    }

    if (self->ipc_server != NULL &&
        clawt_ipc_server_can_defer(self->ipc_server))
        job->pending = clawt_ipc_server_defer(self->ipc_server, request);

    deferred = job->pending != NULL;
    if (!deferred)
        job->wait = &wait;

    clawt_mcp_tools_call_async(self->mcp_tools, agent_id, room, rpc,
                               on_cli_tool_done, job);

    if (deferred)
        return NULL;

    return task_create_wait(self, request, &wait);
}

/* A task.create's answer: the task its delegation (@data's token) made. */
static JsonNode *
on_cli_task_created(
    ClawtDaemon *self,
    JsonNode    *request,
    const gchar *agent_id,
    gboolean     refused,
    const gchar *said,
    gpointer     data
){
    g_autofree gchar *token = data;
    g_autofree gchar *task_id = clawt_mcp_tools_cli_call_end(self->mcp_tools,
                                                             token);
    ClawtTask *task = (self->tasks != NULL)
        ? clawt_task_manager_get(self->tasks, task_id) : NULL;
    g_autoptr(JsonBuilder) builder = NULL;

    (void)agent_id;

    if (refused || task == NULL)
        return clawt_ipc_error_new(request, CLAWT_ERROR_FAILED, said);

    builder = json_builder_new();
    json_builder_begin_object(builder);
    json_builder_set_member_name(builder, "task");
    clawt_daemon_add_task_object(builder, task);
    json_builder_end_object(builder);

    return clawt_ipc_response_new(request, json_builder_get_root(builder));
}

/*
 * `clawtilla task create --agent` in @actor's shell: that agent's own
 * delegation (VENTURE #974), made by the tool it would have used.  So
 * the task is a child of what the agent is working on, its result goes
 * back to it, and the team rule, the action rules, a consultation, the
 * hop limit and the budgets all answer as they do for the tool, from one
 * implementation.  NULL when it is answered later.
 */
static JsonNode *
task_create_as_agent(
    ClawtDaemon *self,
    JsonNode    *request,
    JsonObject  *payload,
    const gchar *actor,
    const gchar *assignee,
    GStrv        tags
){
    static const gchar *const same[] = {
        "title", "after", "review", "repo", "base", "project"
    };
    JsonObject *arguments = json_object_new();
    gchar *token = clawt_mcp_tools_cli_call_begin(self->mcp_tools);
    guint i;

    for (i = 0; i < G_N_ELEMENTS(same); i++) {
        const gchar *value = clawt_ipc_payload_string(payload, same[i]);

        if (value != NULL)
            json_object_set_string_member(arguments, same[i], value);
    }

    if (tags != NULL) {
        g_autofree gchar *joined = g_strjoinv(",", tags);

        json_object_set_string_member(arguments, "tags", joined);
    }

    json_object_set_string_member(arguments, "agent_id", assignee);
    json_object_set_string_member(arguments, "task",
        clawt_ipc_payload_string(payload, "prompt"));
    json_object_set_string_member(arguments, CLAWT_MCP_TOOLS_CLI_CALL, token);

    return clawt_daemon_run_cli_tool(self, request, actor,
                                     "clawtilla_delegate", arguments,
                                     on_cli_task_created, token);
}

JsonNode *
clawt_daemon_handle_task(
    ClawtDaemon  *self,
    const gchar  *kind,
    JsonNode     *request,
    JsonObject   *payload,
    gboolean     *handled
)
{
    g_autoptr(JsonBuilder) builder = NULL;

    builder = json_builder_new();
    *handled = TRUE;

    /* ── tasks ── */
    if (g_strcmp0(kind, "task.list") == 0)
        return handle_list(self, request, payload);

    if (g_strcmp0(kind, "task.diff") == 0 ||
        g_strcmp0(kind, "task.checkout_remove") == 0)
        return handle_checkout_request(self, kind, request, payload);

    /* The agent board (0.78.0): one agent's work, column by column. */
    if (g_strcmp0(kind, "task.board") == 0)
        return clawt_daemon_task_board(self, request, payload);

    /*
     * The operator's Retry on a task the mirror gave up on, or found
     * unmatched: its dead rows queued again, and the task looked at
     * afresh.
     */
    if (g_strcmp0(kind, "task.venture_retry") == 0) {
        const gchar *task_id = clawt_ipc_payload_string(payload, "task");
        guint revived;

        /* Kept tasks too: read back ahead of this request (VENTURE #242). */
        if (task_id == NULL ||
            clawt_task_manager_get(self->tasks, task_id) == NULL)
            return clawt_ipc_error_new(request, CLAWT_ERROR_NOT_FOUND,
                                       "no such task");

        if (self->venture_mirror == NULL ||
            clawt_venture_mirror_account_count(self->venture_mirror) == 0)
            return clawt_ipc_error_new(request, CLAWT_ERROR_INVALID_ARGUMENT,
                                       "no venture connector has "
                                       "mirror_tasks on");

        revived = clawt_daemon_venture_mirror_retry(self, task_id);

        json_builder_begin_object(builder);
        json_builder_set_member_name(builder, "task");
        json_builder_add_string_value(builder, task_id);
        json_builder_set_member_name(builder, "queued");
        json_builder_add_int_value(builder, revived);
        json_builder_end_object(builder);

        return clawt_ipc_response_new(request, json_builder_get_root(builder));
    }

    if (g_strcmp0(kind, "task.show") == 0) {
        const gchar *task_id = clawt_ipc_payload_string(payload, "task");
        ClawtTask *task = (task_id != NULL)
                          ? clawt_task_manager_get(self->tasks, task_id)
                          : NULL;

        if (task == NULL)
            return clawt_ipc_error_new(request, CLAWT_ERROR_NOT_FOUND,
                                       "no such task");

        json_builder_begin_object(builder);
        json_builder_set_member_name(builder, "task");
        clawt_daemon_add_task_object(builder, task);

        /*
         * Its thread: what was said about it -- comments, progress,
         * results.  Always, because it is short and it is what a person
         * opening a task wants to read; absent without a store.
         */
        {
            JsonNode *notes = clawt_daemon_fence_notes(
                clawt_task_manager_notes(self->tasks, task_id, NULL), task);

            if (notes != NULL) {
                json_builder_set_member_name(builder, "notes");
                json_builder_add_value(builder, notes);
            }
        }

        /*
         * Its VENTURE ticket, when the mirror has looked at it: the
         * ticket and its page, or why it is not mirrored, or why the
         * mirror gave up (0.44.0).
         */
        {
            JsonNode *venture = clawt_daemon_venture_mirror_describe(self,
                                                                     task_id);

            if (venture != NULL) {
                json_builder_set_member_name(builder, "venture");
                json_builder_add_value(builder, venture);
            }
        }

        /*
         * Its history, when asked for: every state it was left in and
         * what moved it there.  Absent without a store rather than an
         * error -- the task itself is still worth answering with.
         */
        if (clawt_ipc_payload_boolean(payload, "journal", FALSE)) {
            JsonNode *journal = clawt_daemon_fence_journal(
                clawt_task_manager_journal(self->tasks, task_id, NULL), task);

            if (journal != NULL) {
                json_builder_set_member_name(builder, "journal");
                json_builder_add_value(builder, journal);
            }
        }

        clawt_daemon_best_of_add_group(self, builder, task);

        json_builder_end_object(builder);

        return clawt_ipc_response_new(request, json_builder_get_root(builder));
    }

    if (g_strcmp0(kind, "task.rank") == 0)
        return clawt_daemon_best_of_rank_frame(self, request, payload);

    /*
     * The operator's own tasks.  "user" throughout, because the clients
     * are the operator's hands: the assignee is told the work came from
     * them, and a result goes back to them rather than to an agent.
     *
     * One made from an agent's shell is that agent's (VENTURE #974):
     * with an assignee it is its delegation, made by the tool; without
     * one it goes on the backlog with the agent as its origin, as
     * clawtilla_task_backlog writes one down.
     */
    if (g_strcmp0(kind, "task.create") == 0) {
        const gchar *prompt = clawt_ipc_payload_string(payload, "prompt");
        const gchar *title = clawt_ipc_payload_string(payload, "title");
        const gchar *agent = clawt_ipc_payload_string(payload, "agent");
        const gchar *actor = clawt_daemon_cli_agent();
        g_auto(GStrv) given = clawt_ipc_payload_strv(payload, "tags");
        g_auto(GStrv) tags = clawt_usage_tag_set_new(
            (const gchar *const *)given);
        g_autoptr(GError) error = NULL;
        g_autofree gchar *reviewer = NULL;
        ClawtTask *task;

        if (prompt == NULL || *prompt == '\0')
            return clawt_ipc_error_new(request, CLAWT_ERROR_INVALID_ARGUMENT,
                                       "what is the task? (prompt)");

        if (!clawt_config_check_cost_tags(self->config,
                                          (const gchar *const *)tags, &error))
            return clawt_ipc_error_new(request, error->code, error->message);

        if (agent != NULL && *agent == '\0')
            agent = NULL;

        /*
         * Work for another fleet's agent (0.69.0): a proxy task here, the
         * real one there, and the two kept in step over the link.
         */
        if (agent != NULL && strchr(agent, '@') != NULL && actor != NULL)
            return task_create_as_agent(self, request, payload, actor, agent,
                                        tags);

        if (agent != NULL && strchr(agent, '@') != NULL) {
            g_autofree gchar *task_id = clawt_daemon_federation_delegate(
                self, "user", agent, prompt, title, NULL, NULL, &error);

            if (task_id == NULL)
                return clawt_ipc_error_new(request, error->code, error->message);
            task = clawt_task_manager_get(self->tasks, task_id);
            if (tags != NULL)
                clawt_task_set_tags(task, (const gchar *const *)tags);
            clawt_task_manager_save(self->tasks, task, NULL);
            json_builder_begin_object(builder);
            json_builder_set_member_name(builder, "task");
            clawt_daemon_add_task_object(builder, task);
            json_builder_end_object(builder);
            return clawt_ipc_response_new(request, json_builder_get_root(builder));
        }

        if (agent != NULL &&
            clawt_agent_manager_get(self->agents, agent) == NULL)
            return clawt_ipc_error_new(request, CLAWT_ERROR_NOT_FOUND,
                                       "there is no agent by that name");

        if (agent != NULL && actor != NULL) {
            if (!cli_agent_may_assign(self, agent, &error))
                return clawt_ipc_error_new(request, error->code,
                                           error->message);

            return task_create_as_agent(self, request, payload, actor, agent,
                                        tags);
        }

        /*
         * Everything that can refuse the request is asked before the task
         * exists.  It used to be made first and cancelled on a later
         * refusal, so each refused create left a "cancelled" task in the
         * list for six months, reading as though somebody had made it and
         * changed their mind (VENTURE #450).  What can only fail once the
         * work is under way -- a checkout's git, a budget stop at the
         * project's admission -- still cancels, with its reason.
         */
        {
            const gchar *repo = clawt_ipc_payload_string(payload, "repo");

            if (repo != NULL && *repo != '\0' && agent == NULL)
                return clawt_ipc_error_new(request,
                    CLAWT_ERROR_INVALID_ARGUMENT,
                    "a repository needs an agent to check it out for; "
                    "assign the task, or leave the repository out");
        }

        {
            const gchar *project = clawt_ipc_payload_string(payload,
                                                            "project");

            if (project != NULL && *project != '\0') {
                g_autoptr(ClawtProjectSpec) spec = clawt_project_resolve(
                    self->config, project, NULL, NULL, &error);

                if (error != NULL)
                    return clawt_ipc_error_new(request, error->code,
                                               error->message);
            }
        }

        {
            const gchar *after = clawt_ipc_payload_string(payload, "after");
            g_auto(GStrv) ids = (after != NULL)
                ? g_strsplit_set(after, ", \t\n", -1) : NULL;
            guint a;

            for (a = 0; ids != NULL && ids[a] != NULL; a++) {
                if (*ids[a] == '\0')
                    continue;

                if (clawt_task_manager_get(self->tasks, ids[a]) == NULL) {
                    g_autofree gchar *why = g_strdup_printf(
                        "there is no task %s", ids[a]);

                    return clawt_ipc_error_new(request, CLAWT_ERROR_NOT_FOUND,
                                               why);
                }
            }
        }

        /*
         * Who reviews it: the operator's `review`, else the assignee's
         * agents.review_by.  The delegator here is the operator, so
         * `delegator` is the operator too.  A backlog task keeps the
         * `review` it was given (VENTURE #449): named outright it is
         * checked now; `lead` is whose lead, which a task with nobody on
         * it cannot say, so it is refused rather than meaning no review.
         * With no `review`, the assignee's review_by applies when it is
         * assigned (task.assign).
         */
        {
            const gchar *spec = clawt_ipc_payload_string(payload, "review");

            if (agent == NULL && g_strcmp0(spec, "lead") == 0)
                return clawt_ipc_error_new(request,
                    CLAWT_ERROR_INVALID_ARGUMENT,
                    "--review lead means the assignee's lead, and a backlog "
                    "task has no assignee yet; give --agent, or name the "
                    "reviewer");

            if (agent != NULL && spec == NULL) {
                ClawtAgentConfig *to = clawt_config_get_agent(self->config,
                                                              agent);

                spec = (to != NULL)
                    ? clawt_agent_config_get_string(to, "review_by") : NULL;
            }

            if (agent != NULL || spec != NULL) {
                reviewer = clawt_task_resolve_reviewer(
                    self->config, spec, actor != NULL ? actor : "user",
                    agent, &error);

                if (error != NULL)
                    return clawt_ipc_error_new(request, error->code,
                                               error->message);
            }
        }

        task = clawt_task_manager_create(self->tasks,
                                         actor != NULL ? actor : "user",
                                         agent, prompt, NULL, &error);

        if (task == NULL)
            return clawt_ipc_error_new(request, error->code, error->message);

        clawt_task_set_from_cli(task, actor != NULL);

        if (title != NULL && *title != '\0')
            clawt_task_set_title(task, title);
        if (tags != NULL)
            clawt_task_set_tags(task, (const gchar *const *)tags);
        clawt_task_manager_save(self->tasks, task, NULL);

        if (reviewer != NULL) {
            clawt_task_set_reviewer(task, reviewer);
            clawt_task_manager_save(self->tasks, task, NULL);
        }

        /*
         * A checkout of its own, when the operator named a repository.
         * Only with an assignee: the checkout lives in its workspace, and
         * a backlog task has none yet -- so that is refused, not put off.
         */
        {
            const gchar *repo = clawt_ipc_payload_string(payload, "repo");

            if (repo != NULL && *repo != '\0') {
                TaskCreateJob *job = g_new0(TaskCreateJob, 1);
                TaskCreateWait wait = { NULL, FALSE };
                gboolean deferred;

                job->agent = g_strdup(agent);
                job->project = g_strdup(clawt_ipc_payload_string(payload,
                                                                 "project"));
                job->after = g_strdup(clawt_ipc_payload_string(payload,
                                                               "after"));
                job->actor = g_strdup(clawt_daemon_request_actor());
                job->via = g_strdup(clawt_change_actor_get_via());
                job->review_given =
                    clawt_ipc_payload_string(payload, "review") != NULL;

                /*
                 * Git on the worker, always.  Over a connection the client
                 * is answered from the callback.  A request with nobody
                 * to answer later -- a test, an embedder calling
                 * clawt_daemon_handle_request() -- used to run the same
                 * git on the calling thread, which is the daemon's
                 * context (VENTURE #411); it now waits for the worker by
                 * running that context, so timers, links and other
                 * clients are still served while git works.
                 */
                if (self->ipc_server != NULL &&
                    clawt_ipc_server_can_defer(self->ipc_server))
                    job->pending = clawt_ipc_server_defer(self->ipc_server,
                                                          request);

                deferred = job->pending != NULL;
                if (!deferred) {
                    job->wait = &wait;
                    job->request = json_node_ref(request);
                }

                clawt_daemon_checkout_then(
                    self, task, repo,
                    clawt_ipc_payload_string(payload, "base"),
                    on_task_create_checkout, job, task_create_job_free);

                /* @job is not read again: the callback may have freed it */
                if (deferred)
                    return NULL;

                return task_create_wait(self, request, &wait);
            }
        }

        return task_create_finish(
            self, request, task, agent,
            clawt_ipc_payload_string(payload, "project"),
            clawt_ipc_payload_string(payload, "after"),
            clawt_ipc_payload_string(payload, "review") != NULL);
    }

    /*
     * The operator changing what a task waits for.  Linking holds a
     * backlog task or adds to a held one; work already with its
     * assignee cannot be held back.  Unlinking may release it, which the
     * manager's blockers-changed does.
     */
    if (g_strcmp0(kind, "task.link") == 0 ||
        g_strcmp0(kind, "task.unlink") == 0) {
        const gchar *task_id = clawt_ipc_payload_string(payload, "task");
        const gchar *blocker = clawt_ipc_payload_string(payload, "after");
        gboolean linking = g_strcmp0(kind, "task.link") == 0;
        g_autoptr(GError) error = NULL;
        ClawtTask *task;

        if (task_id == NULL || blocker == NULL)
            return clawt_ipc_error_new(request, CLAWT_ERROR_INVALID_ARGUMENT,
                                       "which task, and which task should "
                                       "it wait for? (task, after)");

        task = clawt_task_manager_get(self->tasks, task_id);

        if (task == NULL)
            return clawt_ipc_error_new(request, CLAWT_ERROR_NOT_FOUND,
                                       "no such task");

        if (linking) {
            ClawtTaskState state = clawt_task_get_state(task);

            if (state != CLAWT_TASK_UNASSIGNED && state != CLAWT_TASK_BLOCKED)
                return clawt_ipc_error_new(
                    request, CLAWT_ERROR_INVALID_ARGUMENT,
                    "only a task on the backlog, or one already waiting, "
                    "can be made to wait: this one's work has been handed "
                    "over");

            if (!link_after(self, task, blocker, &error))
                return clawt_ipc_error_new(request, error->code,
                                           error->message);
        } else if (!clawt_task_manager_unlink(self->tasks, task_id, blocker,
                                              &error)) {
            return clawt_ipc_error_new(request, error->code, error->message);
        }

        json_builder_begin_object(builder);
        json_builder_set_member_name(builder, "task");
        clawt_daemon_add_task_object(builder,
                                     clawt_task_manager_get(self->tasks,
                                                            task_id));
        json_builder_end_object(builder);

        return clawt_ipc_response_new(request, json_builder_get_root(builder));
    }

    /*
     * The operator's verdict on a result in review -- theirs to give
     * whoever the reviewer is.  The same as answering the inbox's
     * decision, or an agent reviewer's clawtilla_task_review.
     */
    if (g_strcmp0(kind, "task.review") == 0) {
        const gchar *task_id = clawt_ipc_payload_string(payload, "task");
        const gchar *verdict = clawt_ipc_payload_string(payload, "verdict");
        g_autoptr(GError) error = NULL;
        g_autofree gchar *said = NULL;

        if (task_id == NULL ||
            (g_strcmp0(verdict, "accept") != 0 &&
             g_strcmp0(verdict, "changes") != 0))
            return clawt_ipc_error_new(request, CLAWT_ERROR_INVALID_ARGUMENT,
                                       "which task, and accept or changes?");

        said = clawt_daemon_tasks_review(
            self, clawt_daemon_request_actor(), task_id,
            g_strcmp0(verdict, "accept") == 0,
            clawt_ipc_payload_string(payload, "notes"), &error);

        if (said == NULL)
            return clawt_ipc_error_new(request, error->code, error->message);

        json_builder_begin_object(builder);
        clawt_daemon_add_string_member(builder, "said", said);
        json_builder_set_member_name(builder, "task");
        clawt_daemon_add_task_object(builder,
                                     clawt_task_manager_get(self->tasks,
                                                            task_id));
        json_builder_end_object(builder);

        return clawt_ipc_response_new(request, json_builder_get_root(builder));
    }

    if (g_strcmp0(kind, "task.assign") == 0) {
        const gchar *task_id = clawt_ipc_payload_string(payload, "task");
        const gchar *agent = clawt_ipc_payload_string(payload, "agent");
        const gchar *actor = clawt_daemon_cli_agent();
        g_autoptr(GError) error = NULL;
        ClawtTask *task;

        if (task_id == NULL || agent == NULL)
            return clawt_ipc_error_new(request, CLAWT_ERROR_INVALID_ARGUMENT,
                                       "which task, and to whom?");

        if (clawt_agent_manager_get(self->agents, agent) == NULL)
            return clawt_ipc_error_new(request, CLAWT_ERROR_NOT_FOUND,
                                       "there is no agent by that name");

        /* Writing it down and assigning it is no way round a delegation. */
        if (!cli_agent_may_assign(self, agent, &error))
            return clawt_ipc_error_new(request, error->code, error->message);

        if (actor != NULL) {
            g_autofree gchar *refusal = clawt_mcp_tools_cli_refusal(
                self->mcp_tools, actor, clawt_daemon_cli_room(request),
                "clawtilla_delegate");

            if (refusal != NULL)
                return clawt_ipc_error_new(
                    request, CLAWT_ERROR_PERMISSION_DENIED, refusal);
        }

        /*
         * Nobody does what they review.  A backlog task can carry its
         * reviewer from the create (VENTURE #449).
         */
        task = clawt_task_manager_get(self->tasks, task_id);
        if (task != NULL &&
            g_strcmp0(clawt_task_get_reviewer(task), agent) == 0)
            return clawt_ipc_error_new(request, CLAWT_ERROR_INVALID_ARGUMENT,
                                       "that agent reviews this task, so it "
                                       "cannot also do it");

        /*
         * Assigning a backlog task is new work for its project, as a
         * create or the release of a blocked task is: a hard-stop budget
         * that is spent refuses it here, and the task stays in the
         * backlog.  This door skipped admit, so a spent project's backlog
         * could still be handed out one task at a time (VENTURE #776).
         */
        if (task != NULL &&
            !clawt_daemon_project_admit(self, clawt_task_get_project(task),
                                        &error))
            return clawt_ipc_error_new(request, error->code, error->message);

        if (!clawt_task_manager_assign(self->tasks, task_id, agent,
                                       clawt_daemon_request_actor(), &error))
            return clawt_ipc_error_new(request, error->code, error->message);

        task = clawt_task_manager_get(self->tasks, task_id);

        /*
         * A task given no reviewer when it was made takes its new
         * assignee's agents.review_by, as one assigned at create does.
         */
        if (task != NULL && clawt_task_get_reviewer(task) == NULL) {
            ClawtAgentConfig *to = clawt_config_get_agent(self->config, agent);
            const gchar *spec = (to != NULL)
                ? clawt_agent_config_get_string(to, "review_by") : NULL;
            g_autoptr(GError) review_error = NULL;
            g_autofree gchar *reviewer = clawt_task_resolve_default_reviewer(
                self->config, task, spec, "user", &review_error);

            if (reviewer != NULL) {
                clawt_task_set_reviewer(task, reviewer);
                clawt_task_manager_save(self->tasks, task, NULL);
            }
        }

        /* An agent's own to-do reports back where it handed it out. */
        if (actor != NULL && clawt_task_get_room(task) == NULL &&
            g_strcmp0(clawt_task_get_origin(task), actor) == 0) {
            clawt_task_set_room(task, clawt_daemon_cli_room(request));
            clawt_task_manager_save(self->tasks, task, NULL);
        }

        if (actor != NULL
                ? !deliver_cli_assignment(self, task, actor,
                                          clawt_daemon_cli_room(request), &error)
                : !clawt_daemon_deliver_operator_task(self, task, &error))
            return clawt_ipc_error_new(request, error->code, error->message);

        json_builder_begin_object(builder);
        json_builder_set_member_name(builder, "task");
        clawt_daemon_add_task_object(builder, task);
        json_builder_end_object(builder);

        return clawt_ipc_response_new(request, json_builder_get_root(builder));
    }

    if (g_strcmp0(kind, "task.comment") == 0) {
        const gchar *task_id = clawt_ipc_payload_string(payload, "task");
        const gchar *text = clawt_ipc_payload_string(payload, "text");
        g_autoptr(GError) error = NULL;
        gboolean told = FALSE;
        gint64 note_id;

        if (task_id == NULL || text == NULL || *text == '\0')
            return clawt_ipc_error_new(request, CLAWT_ERROR_INVALID_ARGUMENT,
                                       "which task, and what to say?");

        /* An agent's shell comments as that agent; anybody else is the
         * operator, as the wording above has it. */
        note_id = clawt_daemon_task_comment(
            self, task_id, clawt_daemon_request_actor(),
            clawt_daemon_request_actor() != NULL &&
                    clawt_agent_manager_get(self->agents,
                                            clawt_daemon_request_actor()) != NULL
                ? clawt_daemon_request_actor() : "operator",
            NULL, text, &told, &error);

        if (note_id == 0)
            return clawt_ipc_error_new(request, error->code, error->message);

        json_builder_begin_object(builder);
        json_builder_set_member_name(builder, "note");
        json_builder_add_int_value(builder, note_id);
        json_builder_set_member_name(builder, "delivered");
        json_builder_add_boolean_value(builder, told);
        clawt_daemon_add_string_member(builder, "author", clawt_daemon_request_actor());
        json_builder_end_object(builder);

        return clawt_ipc_response_new(request, json_builder_get_root(builder));
    }

    if (g_strcmp0(kind, "task.cancel") == 0) {
        const gchar *task_id = clawt_ipc_payload_string(payload, "task");
        guint cancelled;

        if (task_id == NULL)
            return clawt_ipc_error_new(request, CLAWT_ERROR_INVALID_ARGUMENT,
                                       "which task?");

        /*
         * `user` unless the CLI ran in an agent's shell.  Cancelled by
         * the operator, the delegating agent is told its task was cancelled over its
         * head -- which is the notice it is waiting on, where its own
         * cancel would be a notice about what it just did.
         */
        cancelled = clawt_task_manager_cancel(self->tasks, task_id,
                                              "cancelled from a client",
                                              clawt_daemon_request_actor());

        /* Nothing stopped is not a success (VENTURE #921). */
        if (cancelled == 0) {
            g_autofree gchar *why = clawt_task_manager_cancel_refusal(
                self->tasks, task_id);

            return clawt_ipc_error_new(request,
                clawt_task_manager_get(self->tasks, task_id) == NULL
                    ? CLAWT_ERROR_NOT_FOUND : CLAWT_ERROR_INVALID_ARGUMENT,
                why);
        }

        json_builder_begin_object(builder);
        json_builder_set_member_name(builder, "cancelled");
        json_builder_add_int_value(builder, cancelled);
        json_builder_end_object(builder);

        return clawt_ipc_response_new(request, json_builder_get_root(builder));
    }

    /*
     * The wait a task's assignee declared is over: one task, or every
     * task waiting on one party (`on`, e.g. external:venture, when the
     * service is back).  The operator says, or the agent whose shell
     * the CLI ran in.
     */
    if (g_strcmp0(kind, "task.unblock") == 0) {
        const gchar *task_id = clawt_ipc_payload_string(payload, "task");
        const gchar *on = clawt_ipc_payload_string(payload, "on");
        const gchar *actor = clawt_daemon_request_actor();
        guint resumed;

        if (task_id == NULL && on == NULL)
            return clawt_ipc_error_new(request, CLAWT_ERROR_INVALID_ARGUMENT,
                                       "which task, or waiting on what?");

        /* Told it was running again, it was running under nobody (#1034). */
        if (task_id != NULL) {
            ClawtTask *stranded = clawt_task_manager_get(self->tasks, task_id);

            if (stranded != NULL && !clawt_task_is_finished(stranded) &&
                assignee_is_gone(self, stranded)) {
                g_autofree gchar *why = g_strdup_printf(
                    "%s, who has task %s, is not in the fleet, so nobody would "
                    "carry it on: put the agent back, or cancel the task and "
                    "delegate the work again", clawt_task_get_assignee(stranded), task_id);

                return clawt_ipc_error_new(request, CLAWT_ERROR_AGENT_STATE,
                                           why);
            }
        }

        resumed = clawt_task_manager_resume(
            self->tasks, task_id, on,
            g_strcmp0(actor, "user") == 0 ? "the operator" : actor);

        if (resumed == 0 && task_id != NULL) {
            ClawtTask *task = clawt_task_manager_get(self->tasks, task_id);

            return clawt_ipc_error_new(request, CLAWT_ERROR_INVALID_ARGUMENT,
                task == NULL ? "there is no such task"
                : clawt_task_get_state(task) == CLAWT_TASK_BLOCKED
                    ? "that task waits on the tasks it was delegated after, "
                      "not on somebody; `task link` changes those"
                    : "that task is not waiting on anybody");
        }

        json_builder_begin_object(builder);
        json_builder_set_member_name(builder, "resumed");
        json_builder_add_int_value(builder, resumed);
        json_builder_end_object(builder);

        return clawt_ipc_response_new(request, json_builder_get_root(builder));
    }

    /* ── incidents ── */
    if (g_strcmp0(kind, "task.retry") == 0) {
        const gchar *task_id = clawt_ipc_payload_string(payload, "task");
        const gchar *incident_id = clawt_ipc_payload_string(payload,
                                                            "incident");
        g_autoptr(GError) error = NULL;
        g_autofree gchar *now = NULL;
        gboolean rerun = FALSE;

        if (task_id == NULL && incident_id == NULL)
            return clawt_ipc_error_new(request, CLAWT_ERROR_INVALID_ARGUMENT,
                                       "which task or incident?");

        if (self->incidents == NULL)
            return clawt_ipc_error_new(request, CLAWT_ERROR_NOT_SUPPORTED,
                                       "retrying is not available");

        /*
         * The operator's retry is not counted against the agents'
         * limit, since a person pressing the button has looked.
         */
        now = clawt_incident_desk_retry(
            self->incidents, task_id, incident_id, clawt_daemon_request_actor(),
            clawt_ipc_payload_string(payload, "reason"), &rerun, &error);

        if (now == NULL)
            return clawt_ipc_error_new(request, error->code, error->message);

        json_builder_begin_object(builder);
        clawt_daemon_add_string_member(builder, "task", now);
        json_builder_set_member_name(builder, "rerun");
        json_builder_add_boolean_value(builder, rerun);
        json_builder_end_object(builder);

        return clawt_ipc_response_new(request, json_builder_get_root(builder));
    }

    if (g_strcmp0(kind, "incident.list") == 0) {
        gboolean all = clawt_ipc_payload_boolean(payload, "all", FALSE);
        g_autoptr(GPtrArray) incidents = NULL;
        guint i;

        json_builder_begin_object(builder);

        /*
         * The settings travel with the list, so the page that shows the
         * incidents can say who they went to without a second request.
         */
        json_builder_set_member_name(builder, "enabled");
        json_builder_add_boolean_value(
            builder, clawt_config_get_boolean(
                         self->config, "orchestration.incidents.enabled"));
        clawt_daemon_add_string_member(
            builder, "to",
            clawt_incident_recipient_nick((ClawtIncidentRecipient)
                clawt_config_get_enum(self->config,
                                      "orchestration.incidents.to")));

        /* Kept with the tasks they describe; see task.list. */
        json_builder_set_member_name(builder, "since");
        json_builder_add_int_value(builder, self->started_at);

        json_builder_set_member_name(builder, "incidents");
        json_builder_begin_array(builder);

        if (self->incidents != NULL)
            incidents = clawt_incident_desk_list(self->incidents);

        for (i = 0; incidents != NULL && i < incidents->len; i++) {
            ClawtIncident *incident = g_ptr_array_index(incidents, i);

            if (!all && clawt_incident_is_resolved(incident))
                continue;

            {
                g_autoptr(JsonBuilder) own = json_builder_new();
                JsonNode *node;

                add_incident_object(self, own, incident);
                node = json_builder_get_root(own);
                clawt_daemon_fence_incident(self, json_node_get_object(node));
                json_builder_add_value(builder, node);
            }
        }

        json_builder_end_array(builder);
        json_builder_end_object(builder);

        return clawt_ipc_response_new(request, json_builder_get_root(builder));
    }

    if (g_strcmp0(kind, "incident.configure") == 0) {
        const gchar *to = clawt_ipc_payload_string(payload, "to");
        g_autoptr(GError) error = NULL;

        if (!clawt_daemon_fields_typed(payload, "orchestration.incidents.",
                                       &error))
            return clawt_ipc_error_new(request, error->code, error->message);

        /*
         * Refused where it arrives rather than saved and read back as
         * the default: an unknown recipient would otherwise become
         * `lead` with nothing to say so.
         */
        if (to != NULL) {
            gint value = 0;

            if (!clawt_enum_from_nick(CLAWT_TYPE_INCIDENT_RECIPIENT, to,
                                      &value))
                return clawt_ipc_error_new(
                    request, CLAWT_ERROR_INVALID_ARGUMENT,
                    "orchestration.incidents.to is lead, chief or none");

            clawt_config_set_string(self->config,
                                    "orchestration.incidents.to",
                                    clawt_incident_recipient_nick(
                                        (ClawtIncidentRecipient)value));
        }

        if (json_object_has_member(payload, "enabled"))
            clawt_config_set_boolean(
                self->config, "orchestration.incidents.enabled",
                clawt_ipc_payload_boolean(payload, "enabled", TRUE));

        if (!clawt_config_save(self->config, &error))
            return clawt_ipc_error_new(request, error->code, error->message);

        clawt_event_bus_emit(self->bus, "incident.configured", NULL);

        json_builder_begin_object(builder);
        json_builder_set_member_name(builder, "enabled");
        json_builder_add_boolean_value(
            builder, clawt_config_get_boolean(
                         self->config, "orchestration.incidents.enabled"));
        clawt_daemon_add_string_member(
            builder, "to",
            clawt_incident_recipient_nick((ClawtIncidentRecipient)
                clawt_config_get_enum(self->config,
                                      "orchestration.incidents.to")));
        json_builder_end_object(builder);

        return clawt_ipc_response_new(request, json_builder_get_root(builder));
    }

    *handled = FALSE;
    return NULL;
}

/* ── The task store ──────────────────────────────────────────────── */

/*
 * Opens tasks.db and restores the live set into the manager.
 *
 * Called straight after the manager is built and before anything
 * connects to ::task-changed, which is what keeps the restore silent: a
 * task read back must not send its settle notice, raise its incident or
 * reach a client as news.  A store that will not open is said once and
 * survived -- the daemon runs as it always did, in memory -- because a
 * damaged file must not cost the operator their fleet.
 */
/* ── tasks.db and revisions.db at daemon start (VENTURE #726) ──── */

typedef struct {
	GMutex lock;
	GCond  cond;
	guint  done;
} StartStoresWait;

typedef struct {
	ClawtDaemonStartStores *stores;
	StartStoresWait        *wait;
} StartStoresJob;

static void
start_stores_landed(StartStoresWait *wait)
{
	g_mutex_lock(&wait->lock);
	wait->done++;
	g_cond_signal(&wait->cond);
	g_mutex_unlock(&wait->lock);
}

/*
 * tasks.db on its own thread: the open, then the live set read back
 * through the store's own thread.  clawt_task_store_load_live() waits on
 * a condition, not on a loop, so it may be asked from any thread.
 */
static gpointer
start_stores_open_tasks(gpointer data)
{
	StartStoresJob *job = data;
	ClawtDaemonStartStores *stores = job->stores;

	stores->task_store = clawt_task_store_new(stores->tasks_path,
	                                          &stores->task_error);
	if (stores->task_store != NULL)
		stores->tasks = clawt_task_store_load_live(stores->task_store,
		                                           stores->finished_since,
		                                           &stores->load_error);

	start_stores_landed(job->wait);
	return NULL;
}

static gpointer
start_stores_open_revisions(gpointer data)
{
	StartStoresJob *job = data;
	ClawtDaemonStartStores *stores = job->stores;

	stores->revisions = clawt_revisions_new(stores->revisions_path,
	                                        &stores->revisions_error);

	start_stores_landed(job->wait);
	return NULL;
}

ClawtDaemonStartStores *
clawt_daemon_start_stores_open(
	ClawtDaemon *self
){
	ClawtDaemonStartStores *stores;
	StartStoresWait wait;
	StartStoresJob job;
	GThread *tasks_thread;
	GThread *revisions_thread;
	guint reported = 0;

	g_return_val_if_fail(CLAWT_IS_DAEMON(self), NULL);

	stores = g_new0(ClawtDaemonStartStores, 1);
	stores->tasks_path = g_build_filename(self->state_dir, "tasks.db", NULL);
	stores->finished_since = g_get_real_time() / G_USEC_PER_SEC -
		CLAWT_DAEMON_TASK_LIVE_SECONDS;
	stores->revisions_path = g_build_filename(self->state_dir,
	                                          "revisions.db", NULL);

	g_mutex_init(&wait.lock);
	g_cond_init(&wait.cond);
	wait.done = 0;
	job.stores = stores;
	job.wait = &wait;

	/*
	 * Each thread writes only its own members of @stores, and the join
	 * below orders every write before the main thread reads them.
	 */
	tasks_thread = g_thread_new("clawt-open-tasks", start_stores_open_tasks,
	                            &job);
	revisions_thread = g_thread_new("clawt-open-revisions",
	                                start_stores_open_revisions, &job);

	/*
	 * Each store landing is the start moving: systemd hears so for each,
	 * as it does for each agent's files (VENTURE #718).
	 */
	g_mutex_lock(&wait.lock);
	while (reported < 2) {
		while (wait.done == reported)
			g_cond_wait(&wait.cond, &wait.lock);
		reported = wait.done;
		g_mutex_unlock(&wait.lock);
		clawt_sd_notify_extend_start(self->sd_notify);
		g_mutex_lock(&wait.lock);
	}
	g_mutex_unlock(&wait.lock);

	g_thread_join(tasks_thread);
	g_thread_join(revisions_thread);
	g_mutex_clear(&wait.lock);
	g_cond_clear(&wait.cond);

	return stores;
}

void
clawt_daemon_start_stores_free(
	ClawtDaemonStartStores *stores
){
	if (stores == NULL)
		return;

	g_free(stores->tasks_path);
	g_free(stores->revisions_path);
	g_clear_object(&stores->task_store);
	g_clear_error(&stores->task_error);
	g_clear_pointer(&stores->tasks, g_ptr_array_unref);
	g_clear_error(&stores->load_error);
	g_clear_object(&stores->revisions);
	g_clear_error(&stores->revisions_error);
	g_free(stores);
}

/* ── Changes that are not on disk (VENTURE #1023) ────────────────── */

/*
 * The store keeps a change the disk refused and tries it again, but
 * until it lands a restart loses it, and nothing else would tell the
 * operator: every task reads as it should.  Said once when it begins and
 * once when it ends, not once per change.
 */
static void
on_unsaved_changed(
	ClawtTaskStore *store,
	guint           unsaved,
	const gchar    *reason,
	gpointer        user_data
){
	ClawtDaemon *self = user_data;
	g_autoptr(ClawtEvent) event = NULL;
	g_autofree gchar *line = NULL;

	event = clawt_event_new(unsaved > 0 ? "store.unsaved" : "store.saved",
	                        "tasks");

	if (unsaved > 0)
		line = g_strdup_printf(
			"Changes to tasks cannot be saved to %s (%s). clawtilla goes on "
			"trying; free the space, and do not restart it before it says "
			"they are saved, or they are lost.",
			clawt_task_store_get_path(store),
			reason != NULL ? reason : "no reason given");
	else
		line = g_strdup("Every change to a task is saved to disk again.");

	clawt_event_set_detail(event, "message", line);
	clawt_event_set_detail_int(event, "count", (gint64)unsaved);

	if (reason != NULL)
		clawt_event_set_detail(event, "reason", reason);

	clawt_event_bus_publish(self->bus, event);
}

/*
 * Whether @request asks for a change to a task, not only for its record.
 * A review's verdict and a best-of pick are given through the decision
 * inbox too: the same change by another door.
 */
static gboolean
request_changes_tasks(
	JsonNode *request
){
	static const gchar *const reads[] = {
		"task.list", "task.show", "task.diff", "task.board", NULL
	};
	const gchar *kind = clawt_ipc_frame_get_kind(request);

	if (g_strcmp0(kind, "decision.answer") == 0) {
		const gchar *id = clawt_ipc_payload_string(
			clawt_ipc_frame_get_payload(request), "decision");

		return id != NULL && (clawt_daemon_review_owns(id) ||
		                      clawt_daemon_best_of_owns(id));
	}

	return kind != NULL && g_str_has_prefix(kind, "task.") &&
	       !g_strv_contains(reads, kind);
}

/*
 * The answer to @request when its change is made and not saved.  An
 * error, because every client shows one and a script sees it in the exit
 * status, where an extra member in a success is read by nobody; and it
 * says the change stands, because making it again would make it twice.
 */
static JsonNode *
unsaved_reply(
	JsonNode    *request,
	const gchar *reason
){
	g_autofree gchar *line = g_strdup_printf(
		"the change is made and in use, but it is not saved yet: %s. "
		"clawtilla goes on trying to save it. Do not make it again; free "
		"the space first, since a restart before then loses it",
		reason != NULL ? reason : "the disk refused it");

	return clawt_ipc_error_new(request, CLAWT_ERROR_FAILED, line);
}

typedef struct {
	ClawtDaemon     *daemon;    /* owned */
	ClawtIpcPending *pending;
	JsonNode        *response;
	guint64          stamp;
} TaskReply;

static void
on_task_reply_settled(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	TaskReply *held = user_data;
	g_autofree gchar *reason = NULL;

	if (clawt_task_store_settle_finish(CLAWT_TASK_STORE(source), result,
	                                   &reason) > 0) {
		json_node_unref(held->response);
		held->response = unsaved_reply(
			clawt_ipc_pending_get_request(held->pending), reason);
	}

	/* On to the renders it may also be waiting for. */
	if (!clawt_daemon_render_reply_gate(held->pending, held->stamp,
	                                    held->response, held->daemon))
		clawt_ipc_pending_respond(held->pending, held->response);

	g_object_unref(held->daemon);
	g_free(held);
}

gboolean
clawt_daemon_reply_gate(
	ClawtIpcPending *pending,
	guint64          stamp,
	JsonNode        *response,
	gpointer         user_data
){
	ClawtDaemon *self = CLAWT_DAEMON(user_data);
	TaskReply *held;

	if (self->task_store == NULL || clawt_ipc_frame_is_error(response) ||
	    !request_changes_tasks(clawt_ipc_pending_get_request(pending)))
		return clawt_daemon_render_reply_gate(pending, stamp, response,
		                                      user_data);

	held = g_new0(TaskReply, 1);
	held->daemon = g_object_ref(self);
	held->pending = pending;
	held->response = response;
	held->stamp = stamp;
	clawt_task_store_settle_async(self->task_store, NULL,
	                              on_task_reply_settled, held);
	return TRUE;
}

JsonNode *
clawt_daemon_task_settle_in_process(
	ClawtDaemon *self,
	JsonNode    *request,
	JsonNode    *reply
){
	g_autofree gchar *reason = NULL;

	if (reply == NULL || self->task_store == NULL ||
	    clawt_ipc_frame_is_error(reply) || !request_changes_tasks(request))
		return reply;

	clawt_task_store_flush(self->task_store);

	if (clawt_task_store_dup_unsaved(self->task_store, &reason) == 0)
		return reply;

	json_node_unref(reply);
	return unsaved_reply(request, reason);
}

void
clawt_daemon_tasks_setup(
	ClawtDaemon            *self,
	ClawtDaemonStartStores *opened
){
	const gchar *path;
	gint64 now = g_get_real_time() / G_USEC_PER_SEC;
	guint loaded;

	g_return_if_fail(CLAWT_IS_DAEMON(self));
	g_return_if_fail(opened != NULL);

	path = opened->tasks_path;
	self->task_store = g_steal_pointer(&opened->task_store);

	if (self->task_store == NULL) {
		g_warning("tasks: %s: %s; tasks and incidents are held in memory "
		          "only until it opens", path,
		          opened->task_error != NULL ? opened->task_error->message
		                                     : "unknown error");
		return;
	}

	/* Where the store's async answers arrive (VENTURE #242). */
	clawt_task_store_set_main_context(self->task_store, self->main_context);
	g_signal_connect_object(self->task_store, "unsaved-changed",
	                        G_CALLBACK(on_unsaved_changed), self,
	                        G_CONNECT_DEFAULT);
	clawt_task_manager_set_store(self->tasks, self->task_store);
	clawt_daemon_set_wire_tasks(self->tasks);

	/* Read on the opener's thread; adopted here, silently. */
	loaded = clawt_task_manager_restore(self->tasks, opened->tasks);

	if (opened->load_error != NULL)
		g_warning("tasks: could not read back the live tasks: %s",
		          opened->load_error->message);
	else if (loaded > 0)
		g_message("tasks: %u restored from %s", loaded, path);

	/*
	 * Each project's month, read on a worker before any agent is
	 * started, so a delegation never waits on the ledgers for it
	 * (VENTURE #242) and the start does not either (VENTURE #718).
	 */
	{
		g_autoptr(GPtrArray) projects = clawt_config_get_projects(
			self->config);
		g_autoptr(GPtrArray) ids = g_ptr_array_new();
		guint p;

		for (p = 0; projects != NULL && p < projects->len; p++)
			g_ptr_array_add(ids, ((ClawtProjectSpec *)
				g_ptr_array_index(projects, p))->id);

		clawt_daemon_project_prime_spend(self, ids, now);
	}

	/*
	 * A task with a room of its own (`thread: new`) points at a room the
	 * room manager holds in memory: made again here, with the same two
	 * members, and it reads its transcript back as it is inserted.
	 * Without this the task would name a room nothing can open, and its
	 * assignee's next message would go nowhere.
	 */
	if (loaded > 0 && self->rooms != NULL) {
		g_autoptr(GPtrArray) live = clawt_task_manager_list(self->tasks, NULL,
		                                                    TRUE);
		guint i;

		for (i = 0; i < live->len; i++) {
			ClawtTask *task = g_ptr_array_index(live, i);

			if (clawt_task_get_thread_room(task) == NULL ||
			    clawt_task_get_origin(task) == NULL ||
			    clawt_task_get_assignee(task) == NULL)
				continue;

			/*
			 * Handed back to its delegator before 0.105.0: it has no room
			 * of two any more.  The room is still made this once, for
			 * mail that was queued in it.
			 */
			if (!clawt_task_is_finished(task) &&
			    g_strcmp0(clawt_task_get_origin(task),
			              clawt_task_get_assignee(task)) == 0) {
				clawt_task_set_thread_room(task, NULL);
				clawt_task_manager_save(self->tasks, task, NULL);
			}

			clawt_room_manager_get_task(self->rooms, clawt_task_get_id(task),
			                            clawt_task_get_origin(task),
			                            clawt_task_get_assignee(task));
		}
	}
}

/*
 * The incidents the last daemon left, as it left them.  After the desk
 * exists and before anything can raise one, so a restored incident and
 * a new one for the same run are one incident counting up.
 */
void
clawt_daemon_tasks_restore_incidents(
	ClawtDaemon *self
){
	guint restored;

	g_return_if_fail(CLAWT_IS_DAEMON(self));

	if (self->incidents == NULL || self->task_store == NULL)
		return;

	clawt_incident_desk_set_store(self->incidents, self->task_store);
	restored = clawt_incident_desk_restore(self->incidents);

	if (restored > 0)
		g_message("tasks: %u incident%s restored", restored,
		          restored == 1 ? "" : "s");
}

/*
 * Whether anything is still carrying @task forward after a restart.
 *
 * A task that has not finished is alive when any of these holds, and
 * each is something that will move it without anybody's help:
 *
 *   - its assignee armed a completion hold (it said it is not done);
 *   - its assignee's turn ended by spending that hold, and no turn of
 *     it has worked since: the assignee stopped with the work open, as
 *     clawtilla_task_progress says it may, and comes back to it;
 *   - a task it handed on has not finished (the child's settle notice
 *     wakes it);
 *   - its assignee's mailbox holds a pending or leased item for it,
 *     which includes a turn the restart cut short and turn recovery
 *     handed back;
 *   - its assignee has a wait pending (the wait's ending wakes it);
 *   - a handoff of it is still queued.
 *
 * Read after turn recovery, so a cut-short turn has already become a
 * queued item or an interrupted notice.
 */
static gboolean
task_is_carried(
	ClawtDaemon *self,
	ClawtTask   *task
){
	const gchar *task_id = clawt_task_get_id(task);
	const gchar *assignee = clawt_task_get_assignee(task);
	ClawtAgent *agent;
	ClawtMailbox *mailbox;

	if (clawt_task_get_holds_completion(task) ||
	    clawt_task_get_kept_open_at(task) != 0)
		return TRUE;

	/* Its attempts, and then its ranking (clawt_daemon_best_of_resume()). */
	if (clawt_task_is_best_of_group(task))
		return TRUE;

	if (self->task_store != NULL &&
	    clawt_task_store_has_delivery(self->task_store, task_id))
		return TRUE;

	/*
	 * A proxy for work another fleet is doing (0.69.0) is carried by
	 * that fleet, whatever this one did: its state comes back over the
	 * link when the fleet answers again.
	 */
	if (clawt_task_get_remote_peer(task) != NULL &&
	    clawt_sender_kind_of(clawt_task_get_origin(task)) != CLAWT_SENDER_REMOTE)
		return TRUE;

	if (clawt_task_manager_count_unfinished_children(self->tasks,
	                                                 task_id) > 0)
		return TRUE;

	if (self->handoffs != NULL) {
		g_autoptr(GPtrArray) moves =
			clawt_handoff_store_for_task(self->handoffs, task_id);
		guint i;

		for (i = 0; moves != NULL && i < moves->len; i++)
			if (clawt_handoff_get_state(g_ptr_array_index(moves, i)) ==
			    CLAWT_HANDOFF_QUEUED)
				return TRUE;
	}

	if (assignee == NULL)
		return FALSE;

	if (self->waits != NULL &&
	    clawt_wait_manager_count(self->waits, assignee) > 0)
		return TRUE;

	agent = clawt_agent_manager_get(self->agents, assignee);
	mailbox = agent != NULL ? clawt_agent_get_mailbox(agent) : NULL;

	if (mailbox != NULL) {
		ClawtMailboxFilter filter = { -1, 0, TRUE };
		g_autoptr(GPtrArray) items = clawt_mailbox_list(mailbox, &filter);
		guint i;

		for (i = 0; items != NULL && i < items->len; i++) {
			ClawtMailboxItem *item = g_ptr_array_index(items, i);
			ClawtMailboxState state = clawt_mailbox_item_get_state(item);

			if ((state == CLAWT_MAILBOX_PENDING ||
			     state == CLAWT_MAILBOX_LEASED) &&
			    g_strcmp0(clawt_mailbox_item_get_task_id(item),
			              task_id) == 0)
				return TRUE;
		}
	}

	return FALSE;
}

/*
 * Seeds the loop guard with what each restored task has already cost,
 * charged up its tree as a live turn is, so
 * orchestration.task_budget_usd keeps counting where it left off:
 * a budget that reset on every restart would be a budget a crash loop
 * never meets.
 *
 * The reading is every agent's ledger, its database and each reset
 * archive beside it -- directory listings and SQLite files -- so it runs
 * on a worker, and the charges are applied back on the daemon's context
 * (on_seed_read()).  Until they are:
 *
 * - autostart is held (clawt_daemon_start() checks spend_seed_pending),
 *   so no agent of this daemon takes a turn, on a restored task or any
 *   other;
 * - the guard refuses an agent's message for a restored task, or for
 *   one in a tree whose root is restored
 *   (clawt_loop_guard_set_spend_pending()), with "try again", where a
 *   task budget is set.  Only an agent process that outlived the last
 *   daemon could send one; this daemon's own are not started yet.
 *
 * What else can run in the window: the operator over IPC, a routine, a
 * trigger, VENTURE intake, a held task's hand-over.  Their messages are
 * checked against the figure as it stands and queued; they are not
 * refused, because a refused hand-over fails its task.  The router
 * delivers nothing to anybody while the read is out
 * (clawt_loop_guard_get_spend_pending()), and on_seed_read() releases
 * what it held; each delivery is then checked against the figure that
 * has landed (clawt_loop_guard_check_delivery()), so a message for a
 * restored task that was already over its budget is dead-lettered
 * rather than costing a turn (VENTURE #311).  Before that check only
 * admission looked at the budget, and such a message was delivered once.
 *
 * A task made in the window has no history of its own to wait for.  A
 * live charge in the window (an agent that outlived the daemon) adds to
 * the seed rather than being replaced by it, so the figure can only come
 * out high, never low.
 */
typedef struct {
	GPtrArray  *state_dirs;  /* gchar *, owned */
	gchar      *daemon_dir;  /* and where those of agents gone are */
	GHashTable *ids;         /* task id set, owned */
	GHashTable *spend;       /* task id -> micros, filled by the worker */
	gchar      *error;       /* the first agent that could not be read */
	guint       serial;
} SeedRead;

static void
seed_read_free(SeedRead *read)
{
	g_ptr_array_unref(read->state_dirs);
	g_free(read->daemon_dir);
	g_hash_table_unref(read->ids);
	g_hash_table_unref(read->spend);
	g_free(read->error);
	g_free(read);
}

/* On the worker: disk only, no daemon state. */
static void
seed_read_thread(
	GTask        *task,
	gpointer      source,
	gpointer      data,
	GCancellable *cancellable
){
	SeedRead *read = data;
	g_autoptr(GError) error = NULL;

	(void)source;
	(void)cancellable;

	clawt_usage_spent_append(read->daemon_dir, read->state_dirs, 0);
	if (!clawt_usage_agents_task_spend(read->state_dirs, read->ids,
	                                   read->spend, &error))
		read->error = g_strdup(error->message);

	g_task_return_boolean(task, TRUE);
}

/* Back on the daemon's context: the charges, then the held autostart. */
static void
on_seed_read(
	GObject      *source,
	GAsyncResult *result,
	gpointer      data
){
	g_autoptr(ClawtDaemon) self = data;
	SeedRead *read = g_task_get_task_data(G_TASK(result));
	GHashTableIter iter;
	gpointer key;
	gpointer value;

	(void)source;

	/* Overtaken by a stop, or by the next start's own read. */
	if (read->serial != self->spend_seed_serial || !self->spend_seed_pending)
		return;

	if (read->error != NULL)
		g_warning("tasks: could not read everything the restored tasks "
		          "spent: %s", read->error);

	g_hash_table_iter_init(&iter, read->spend);

	while (g_hash_table_iter_next(&iter, &key, &value)) {
		gint64 micros = (gint64)GPOINTER_TO_SIZE(value);

		/*
		 * Up the tree, as a live charge is, so a restart leaves every
		 * figure covering its subtree.
		 */
		if (micros > 0)
			clawt_daemon_tree_charge(self, key,
			                         (gdouble)micros / 1000000.0);
	}

	self->spend_seed_pending = FALSE;

	if (self->guard != NULL)
		clawt_loop_guard_set_spend_pending(self->guard, NULL);

	/*
	 * What the router held while the figures were out: each delivery is
	 * now checked against them (clawt_loop_guard_check_delivery()), so a
	 * message admitted in the window for a task already over its budget
	 * costs no turn (VENTURE #311).
	 */
	if (self->router != NULL)
		clawt_mailbox_router_release_held(self->router);

	clawt_daemon_autostart_after_seed(self);
}

static void
seed_task_spend(
	ClawtDaemon *self,
	GPtrArray   *live
){
	g_autoptr(GTask) task = NULL;
	SeedRead *read;
	guint i;

	if (self->guard == NULL || live == NULL || live->len == 0)
		return;

	read = g_new0(SeedRead, 1);
	read->ids = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
	read->spend = g_hash_table_new_full(g_str_hash, g_str_equal, g_free,
	                                    NULL);

	for (i = 0; i < live->len; i++)
		g_hash_table_add(read->ids, g_strdup(clawt_task_get_id(
			g_ptr_array_index(live, i))));

	/* Which agents, from the config on this thread: no file is touched. */
	read->state_dirs = clawt_daemon_agent_state_dirs(self);
	read->daemon_dir = g_strdup(self->state_dir);
	read->serial = ++self->spend_seed_serial;
	self->spend_seed_pending = TRUE;
	clawt_loop_guard_set_spend_pending(self->guard, read->ids);

	/*
	 * The callback lands on the daemon's context.  No source object: the
	 * worker drops its reference to the task, and that must never be the
	 * daemon's last; the daemon rides along to the callback instead.
	 */
	if (self->main_context != NULL)
		g_main_context_push_thread_default(self->main_context);

	task = g_task_new(NULL, NULL, on_seed_read, g_object_ref(self));

	if (self->main_context != NULL)
		g_main_context_pop_thread_default(self->main_context);

	g_task_set_source_tag(task, seed_task_spend);
	g_task_set_task_data(task, read, (GDestroyNotify)seed_read_free);
	g_task_run_in_thread(task, seed_read_thread);
}

void
clawt_daemon_tasks_seed_cancel(
	ClawtDaemon *self
){
	g_return_if_fail(CLAWT_IS_DAEMON(self));

	if (!self->spend_seed_pending)
		return;

	/* The read still lands, and finds its serial stale. */
	self->spend_seed_serial++;
	self->spend_seed_pending = FALSE;

	if (self->guard != NULL)
		clawt_loop_guard_set_spend_pending(self->guard, NULL);
}

/* ── Retrying what a restart cut (VENTURE #230) ──────────────────── */

void
clawt_daemon_tasks_note_cut_outward(
	ClawtDaemon *self,
	const gchar *task_id
){
	g_return_if_fail(CLAWT_IS_DAEMON(self));

	if (task_id == NULL)
		return;

	if (self->restart_outward_tasks == NULL)
		self->restart_outward_tasks = g_hash_table_new_full(g_str_hash,
			g_str_equal, g_free, NULL);

	g_hash_table_add(self->restart_outward_tasks, g_strdup(task_id));
}

/*
 * Re-queues one task the reconciliation chose, then lets the loop go
 * round before the next: each re-queue writes the task and the
 * assignee's mailbox, and a restart that cut forty tasks should not
 * spend one long stretch of the main context on all forty.
 */
static gboolean
on_restart_retry(
	gpointer user_data
){
	ClawtDaemon *self = user_data;
	g_autofree gchar *id = NULL;
	g_autoptr(GError) error = NULL;
	ClawtTask *task;

	id = self->restart_retries != NULL
		? g_queue_pop_head(self->restart_retries) : NULL;

	if (id == NULL) {
		g_clear_pointer(&self->restart_retry_source, g_source_unref);
		return G_SOURCE_REMOVE;
	}

	task = clawt_task_manager_get(self->tasks, id);

	/*
	 * Looked at again: between the walk and this tick a task can have
	 * been cancelled, or picked up by something the walk did not see.
	 */
	if (task != NULL && clawt_task_state_is_active(clawt_task_get_state(task))
	    && !clawt_task_get_retried_after_restart(task)) {
		g_autofree gchar *missing = g_strdup(
			clawt_task_get_missing_agent(task));
		gint64 since = clawt_task_get_missing_since(task);

		/* Set first, so the re-queue's save carries it. */
		clawt_task_set_retried_after_restart(task, TRUE);

		if (!clawt_incident_desk_requeue_cut(self->incidents, id,
		        "the daemon restarted while it ran", &error)) {
			g_message("tasks: %s could not be retried after the restart "
			          "(%s); failing it", id,
			          error != NULL ? error->message : "unknown");
			clawt_task_manager_fail(self->tasks, id,
			                        "the daemon restarted while this ran, "
			                        "and retrying it once by itself did "
			                        "not work. Retry it to run it again.");
		} else {
			g_message("tasks: %s is retried once after the restart", id);

			/*
			 * The reviewer it misses is no nearer for that, and a restart
			 * does not start its time again.
			 */
			if (missing != NULL &&
			    clawt_daemon_agent_is_gone(self, missing)) {
				clawt_task_set_missing(task, missing, since);
				clawt_task_manager_save(self->tasks, task,
					"it still misses an agent");
			}
		}
	}

	if (self->restart_retries == NULL ||
	    g_queue_is_empty(self->restart_retries)) {
		g_clear_pointer(&self->restart_retry_source, g_source_unref);
		return G_SOURCE_REMOVE;
	}

	return G_SOURCE_CONTINUE;
}

static void
schedule_restart_retry(
	ClawtDaemon *self
){
	if (self->restart_retry_source != NULL)
		return;

	self->restart_retry_source = g_idle_source_new();
	g_source_set_name(self->restart_retry_source, "clawt-restart-retry");
	g_source_set_callback(self->restart_retry_source, on_restart_retry,
	                      self, NULL);
	g_source_attach(self->restart_retry_source, self->main_context);
}

void
clawt_daemon_tasks_restart_retry_cancel(
	ClawtDaemon *self
){
	g_return_if_fail(CLAWT_IS_DAEMON(self));

	if (self->restart_retry_source != NULL) {
		g_source_destroy(self->restart_retry_source);
		g_clear_pointer(&self->restart_retry_source, g_source_unref);
	}

	if (self->restart_retries != NULL) {
		g_queue_free_full(self->restart_retries, g_free);
		self->restart_retries = NULL;
	}

	g_clear_pointer(&self->restart_outward_tasks, g_hash_table_unref);
}

guint
clawt_daemon_tasks_reconcile(
	ClawtDaemon *self
){
	g_autoptr(GPtrArray) live = NULL;
	g_autoptr(GPtrArray) orphans = NULL;
	guint failed = 0;
	guint retried = 0;
	guint i;

	g_return_val_if_fail(CLAWT_IS_DAEMON(self), 0);

	if (self->task_store == NULL)
		return 0;

	live = clawt_task_manager_list(self->tasks, NULL, FALSE);

	/*
	 * Every task, finished ones too: a subtask that ended before the
	 * restart still spent against the live parent above it.
	 */
	{
		g_autoptr(GPtrArray) every = clawt_task_manager_list(self->tasks, NULL, TRUE);

		seed_task_spend(self, every);
	}

	/*
	 * A held task whose blockers all completed while nobody was
	 * listening -- the daemon stopped between the two -- goes now.
	 */
	for (i = 0; i < live->len; i++) {
		ClawtTask *task = g_ptr_array_index(live, i);

		if (clawt_task_get_state(task) == CLAWT_TASK_BLOCKED)
			clawt_daemon_tasks_release_ready(self, clawt_task_get_id(task));
	}

	arm_rate_held(self, clawt_daemon_tasks_send_rate_held(self));

	/*
	 * Taken out of the file with the daemon down, or left behind by a
	 * daemon that did not see to these (#1034); or back again.
	 */
	clawt_daemon_missing_check(self, g_get_real_time() / G_USEC_PER_SEC,
	                           TRUE);

	/*
	 * Decided first and failed after, because failing a task emits and
	 * a handler could change what the rest of the walk would see.
	 */
	orphans = g_ptr_array_new_with_free_func(g_free);

	for (i = 0; i < live->len; i++) {
		ClawtTask *task = g_ptr_array_index(live, i);

		/*
		 * Only what was with an assignee.  A backlog item, a task held
		 * for its blockers and one in review were waiting on somebody
		 * other than an agent's turn, and a restart changes nothing
		 * about that.
		 */
		if (!clawt_task_state_is_active(clawt_task_get_state(task)))
			continue;

		/* Not in the file just now: it is given time to come back. */
		if (assignee_is_gone(self, task))
			continue;

		if (!task_is_carried(self, task))
			g_ptr_array_add(orphans, g_strdup(clawt_task_get_id(task)));
	}

	/*
	 * Failed rather than stalled: nothing stopped it on a limit, the
	 * daemon went away under it -- the same answer an agent crash gets,
	 * and the one a delegator knows to retry.  Quietly, as far as the
	 * incident desk goes, as when an agent's tasks are orphaned: one
	 * restart is not a dozen problem reports.  The settle notices still
	 * go, each to the room it was asked from, and the router folds a
	 * delegator's several into one turn.
	 */
	if (orphans->len > 0 && self->incidents != NULL)
		clawt_incident_desk_quiet_begin(self->incidents);

	/*
	 * Retried once rather than failed (VENTURE #230), as a delegator
	 * would have done by hand -- and mostly did not: a November day of
	 * restarts failed 29 tasks this way and 19 were never retried.  Not
	 * a task already retried after a restart, which a second restart
	 * fails as before, and not one whose cut turn had already acted
	 * outside the fleet, which a rerun could do twice.  A cancelled task
	 * is not active and never reaches this list.
	 */
	for (i = 0; i < orphans->len; i++) {
		const gchar *id = g_ptr_array_index(orphans, i);
		ClawtTask *task = clawt_task_manager_get(self->tasks, id);
		const gchar *why = NULL;

		if (task == NULL)
			continue;

		if (clawt_task_get_retried_after_restart(task))
			why = "the daemon restarted while this ran, and nothing was "
			      "left to carry it on. It had already been retried once "
			      "after a restart, so it is not retried again. Retry it "
			      "to run it again.";
		else if (self->restart_outward_tasks != NULL &&
		         g_hash_table_contains(self->restart_outward_tasks, id))
			why = "the daemon restarted while this ran, after its turn "
			      "had already acted outside the fleet, so it is not "
			      "retried by itself: a rerun could do that twice. Check "
			      "what it did, and retry it to run it again.";
		else if (self->incidents == NULL)
			why = "the daemon restarted while this ran, and nothing was "
			      "left to carry it on: no turn, queued message, wait, "
			      "handoff or unfinished task of its own. Retry it to run "
			      "it again.";

		if (why != NULL) {
			clawt_task_manager_fail(self->tasks, id, why);
			failed++;
			continue;
		}

		if (self->restart_retries == NULL)
			self->restart_retries = g_queue_new();
		g_queue_push_tail(self->restart_retries, g_strdup(id));
		retried++;
	}

	if (orphans->len > 0 && self->incidents != NULL)
		clawt_incident_desk_quiet_end(self->incidents);

	g_clear_pointer(&self->restart_outward_tasks, g_hash_table_unref);

	if (failed > 0)
		g_message("tasks: %u left with nothing carrying them on after the "
		          "restart, and failed so their delegators know", failed);

	if (retried > 0) {
		g_message("tasks: %u left with nothing carrying them on after the "
		          "restart are retried once", retried);
		schedule_restart_retry(self);
	}

	return failed;
}

/*
 * Moves finished tasks out of memory after a day, and out of the store
 * after the retention window.  Hourly: neither is urgent, and a task
 * that finished a minute ago belongs on everybody's list.
 */
/* ── Checkouts ───────────────────────────────────────────────────── */

/* The largest diff answered; the rest is cut at a line, and said so. */
#define CLAWT_DAEMON_DIFF_MAX_BYTES (512 * 1024)

/* One task.checkout_remove, copied off the task for the worker. */
typedef struct {
	ClawtDaemon                *daemon;    /* reffed */
	gchar                      *task_id;
	gchar                      *repo;
	gchar                      *root;
	gchar                      *path;
	gchar                      *branch;
	gchar                      *who;
	ClawtCheckoutMode           mode;
	gboolean                    force;
	ClawtDaemonCheckoutRemoved  done;
	gpointer                    data;
} RemoveJob;

static void
remove_job_free(
	gpointer data
){
	RemoveJob *job = data;

	g_object_unref(job->daemon);
	g_free(job->task_id);
	g_free(job->repo);
	g_free(job->root);
	g_free(job->path);
	g_free(job->branch);
	g_free(job->who);
	g_free(job);
}

/*
 * On a worker: the dirty check and the removal, each a git subprocess
 * (and, for a clone, a fetch of its branch back into the repository).
 * Only the job's copies are touched.
 */
static void
remove_in_thread(
	GTask        *task,
	gpointer      source,
	gpointer      task_data,
	GCancellable *cancellable
){
	RemoveJob *job = task_data;
	GError *error = NULL;

	(void)source;
	(void)cancellable;

	if (!job->force && g_file_test(job->path, G_FILE_TEST_IS_DIR)) {
		g_autoptr(GError) unread = NULL;
		ClawtCheckoutStatus status =
			clawt_task_checkout_status(job->path, &unread);

		if (status == CLAWT_CHECKOUT_STATUS_DIRTY) {
			g_task_return_new_error(task, CLAWT_ERROR,
				CLAWT_ERROR_INVALID_ARGUMENT,
				"the checkout of task %s has uncommitted changes, which "
				"removing it would lose; remove it with force to do so "
				"anyway", job->task_id);
			return;
		}

		/*
		 * Not "uncommitted changes" (VENTURE #430): git failing said
		 * nothing about the work, and naming it as changes sent the
		 * operator looking for edits that were not there.
		 */
		if (status == CLAWT_CHECKOUT_STATUS_UNKNOWN) {
			g_warning("tasks: the checkout of %s at %s: %s", job->task_id,
			          job->path, unread != NULL ? unread->message : "?");
			g_task_return_new_error(task, CLAWT_ERROR,
				CLAWT_ERROR_FAILED,
				"could not tell whether the checkout of task %s is clean "
				"(%s); remove it with force to do so anyway",
				job->task_id,
				unread != NULL ? unread->message : "no reason given");
			return;
		}

		/*
		 * Clean is not kept: only the task's branch goes back into the
		 * repository, and a commit on another one went with the clone
		 * under a "branch kept" (VENTURE #998).
		 */
		{
			g_autofree gchar *unkept = NULL;

			if (!clawt_task_checkout_find_unkept(job->repo, job->path,
			                                     job->branch, job->mode,
			                                     &unkept, &unread)) {
				g_task_return_new_error(task, CLAWT_ERROR,
					CLAWT_ERROR_FAILED,
					"could not tell whether the checkout of task %s holds "
					"work that is nowhere else (%s); remove it with force "
					"to do so anyway", job->task_id, unread->message);
				return;
			}

			if (unkept != NULL) {
				g_task_return_new_error(task, CLAWT_ERROR,
					CLAWT_ERROR_INVALID_ARGUMENT,
					"the checkout of task %s holds commits that are not on "
					"its branch %s and are nowhere else (%s), which "
					"removing it would lose; merge them into the branch, "
					"or remove it with force to do so anyway",
					job->task_id, job->branch, unkept);
				return;
			}
		}
	}

	if (!clawt_task_checkout_remove(job->repo, job->root, job->path,
	                                job->branch, job->mode, &error)) {
		g_task_return_error(task, error);
		return;
	}

	g_task_return_boolean(task, TRUE);
}

static gboolean checkout_claim(ClawtDaemon *self, const gchar *path);
static void checkout_release_claim(ClawtDaemon *self, const gchar *path);

/* Back on the loop: the history line, then whoever asked. */
static void
on_remove_done(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	RemoveJob *job = g_task_get_task_data(G_TASK(result));
	g_autoptr(GError) error = NULL;

	(void)source;
	(void)user_data;

	checkout_release_claim(job->daemon, job->path);

	if (g_task_propagate_boolean(G_TASK(result), &error) &&
	    job->daemon->tasks != NULL) {
		g_autofree gchar *what = g_strdup_printf(
			"checkout removed by %s; branch %s kept in %s",
			job->who, job->branch, job->repo);

		clawt_task_manager_record(job->daemon->tasks, job->task_id, what);
	}

	job->done(job->daemon, job->task_id, error, job->data);
}

/*
 * Removes a task's checkout, keeping its branch, and says so in its
 * history.  Refused for work still under way, and -- unless @force --
 * for a checkout with uncommitted changes, which would go with it.
 *
 * The refusals that need only memory are made here, and FALSE returned
 * with @error set and @done never called.  Otherwise git -- the dirty
 * check, the removal and a clone's fetch-back -- runs on a worker and
 * @done is called on the daemon's context when it ends (VENTURE #411:
 * all of it used to run on the loop, inside the IPC request).
 */
gboolean
clawt_daemon_tasks_remove_checkout_start(
	ClawtDaemon                 *self,
	ClawtTask                   *task,
	gboolean                     force,
	const gchar                 *who,
	ClawtDaemonCheckoutRemoved   done,
	gpointer                     data,
	GError                     **error
){
	ClawtAgentConfig *config;
	g_autofree gchar *root = NULL;
	GMainContext *context;
	RemoveJob *job;
	const gchar *path;

	g_return_val_if_fail(CLAWT_IS_DAEMON(self), FALSE);
	g_return_val_if_fail(done != NULL, FALSE);

	path = clawt_task_get_checkout_path(task);

	if (clawt_task_get_checkout_mode(task) == CLAWT_CHECKOUT_NONE ||
	    path == NULL) {
		g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_NOT_FOUND,
		            "task %s has no checkout", clawt_task_get_id(task));
		return FALSE;
	}

	if (clawt_task_state_is_active(clawt_task_get_state(task))) {
		g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_INVALID_ARGUMENT,
		            "task %s is still being worked on in it; cancel it "
		            "or wait for it to finish", clawt_task_get_id(task));
		return FALSE;
	}

	config = clawt_config_get_agent(self->config,
	                                clawt_task_get_assignee(task));
	root = (config != NULL) ? clawt_task_checkout_root_for(config) : NULL;

	if (root == NULL) {
		g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_NOT_FOUND,
		            "%s, whose workspace holds the checkout, is no longer "
		            "configured; remove %s by hand",
		            clawt_task_get_assignee(task), path);
		return FALSE;
	}

	/*
	 * Claimed, as the finish tidy and the hourly sweep claim a checkout:
	 * the removal ran git in a directory one of those could be deleting
	 * at the same moment (VENTURE #828).  Released in on_remove_done().
	 */
	if (!checkout_claim(self, path)) {
		g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_AGENT_STATE,
		            "the checkout of task %s is being tidied; try again in "
		            "a moment", clawt_task_get_id(task));
		return FALSE;
	}

	job = g_new0(RemoveJob, 1);
	job->daemon = g_object_ref(self);
	job->task_id = g_strdup(clawt_task_get_id(task));
	job->repo = g_strdup(clawt_task_get_checkout_repo(task));
	job->root = g_steal_pointer(&root);
	job->path = g_strdup(path);
	job->branch = g_strdup(clawt_task_get_checkout_branch(task));
	job->who = g_strdup(who != NULL ? who : "user");
	job->mode = clawt_task_get_checkout_mode(task);
	job->force = force;
	job->done = done;
	job->data = data;

	/* g_task_new() takes the thread-default: the daemon's, pushed. */
	context = (self->main_context != NULL) ? self->main_context
	                                       : g_main_context_default();
	g_main_context_push_thread_default(context);
	{
		g_autoptr(GTask) gtask = g_task_new(NULL, NULL, on_remove_done,
		                                    NULL);

		g_task_set_source_tag(gtask, clawt_daemon_tasks_remove_checkout_start);
		g_task_set_task_data(gtask, job, remove_job_free);
		g_task_run_in_thread(gtask, remove_in_thread);
	}
	g_main_context_pop_thread_default(context);

	return TRUE;
}

/* ── Tidying and sweeping finished checkouts (VENTURE #430) ──────── */

/*
 * One finished task's checkout, copied off the task for a worker: what
 * may be done to it, and what was.  Shared by the clean when the task
 * finishes and the hourly sweep, so both decide one way.
 */
typedef struct {
	gchar             *task_id;
	gchar             *path;
	gchar             *repo;
	gchar             *root;
	gchar             *branch;
	ClawtCheckoutMode  mode;
	gint64             finished_at;
	gboolean           past_keep;    /* checkout_keep_days is up */
	gboolean           clean;        /* checkout_clean_on_finish */
	gboolean           release;      /* checkout_release_submodules */

	/* what the worker did */
	gboolean           removed;
	gboolean           by_cap;
	gboolean           unknown;      /* git could not tell if it is clean */
	guint64            cleaned;
	guint64            released;
	gchar             *kept_because;
	gchar             *trouble;      /* a tidy step that failed */
} SweepItem;

static void
sweep_item_free(
	gpointer data
){
	SweepItem *item = data;

	g_free(item->task_id);
	g_free(item->path);
	g_free(item->repo);
	g_free(item->root);
	g_free(item->branch);
	g_free(item->kept_because);
	g_free(item->trouble);
	g_free(item);
}

/*
 * A finished task's checkout as a sweep item, or NULL when there is
 * nothing to do to it: no checkout, not finished, the assignee no longer
 * configured (whose root confines every removal), or a path outside that
 * root.  Memory only.
 */
static SweepItem *
sweep_item_for(
	ClawtDaemon *self,
	ClawtTask   *task
){
	ClawtAgentConfig *assignee;
	g_autofree gchar *root = NULL;
	const gchar *path;
	SweepItem *item;

	path = clawt_task_get_checkout_path(task);

	if (clawt_task_get_checkout_mode(task) == CLAWT_CHECKOUT_NONE ||
	    path == NULL || !clawt_task_is_finished(task) ||
	    clawt_task_get_checkout_repo(task) == NULL ||
	    clawt_task_get_checkout_branch(task) == NULL)
		return NULL;

	assignee = clawt_config_get_agent(self->config,
	                                  clawt_task_get_assignee(task));
	root = (assignee != NULL) ? clawt_task_checkout_root_for(assignee)
	                          : NULL;

	if (root == NULL || !clawt_path_is_within(path, root))
		return NULL;

	item = g_new0(SweepItem, 1);
	item->task_id = g_strdup(clawt_task_get_id(task));
	item->path = g_strdup(path);
	item->repo = g_strdup(clawt_task_get_checkout_repo(task));
	item->root = g_steal_pointer(&root);
	item->branch = g_strdup(clawt_task_get_checkout_branch(task));
	item->mode = clawt_task_get_checkout_mode(task);
	item->finished_at = clawt_task_get_finished_at(task);
	item->clean = clawt_config_get_boolean(
		self->config, "orchestration.checkout_clean_on_finish");
	item->release = clawt_config_get_boolean(
		self->config, "orchestration.checkout_release_submodules");

	return item;
}

/* The words for a status that keeps a checkout. */
static gchar *
kept_reason(
	ClawtCheckoutStatus  status,
	const GError        *error
){
	if (status == CLAWT_CHECKOUT_STATUS_DIRTY)
		return g_strdup("it has uncommitted changes, which removing it "
		                "would lose; remove it with force to do so anyway");

	return g_strdup_printf("could not tell whether it is clean (%s)",
	                       error != NULL ? error->message
	                                     : "no reason given");
}

/*
 * Whether removing @item loses no commit, for the sweep and the cap
 * alike.  FALSE with kept_because set: a tree nobody asked to remove is
 * kept on any doubt.
 */
static gboolean
nothing_unkept(
	SweepItem *item
){
	g_autoptr(GError) error = NULL;
	g_autofree gchar *unkept = NULL;

	if (!clawt_task_checkout_find_unkept(item->repo, item->path,
	                                     item->branch, item->mode, &unkept,
	                                     &error)) {
		g_free(item->kept_because);
		item->kept_because = g_strdup_printf(
			"could not tell whether it holds work that is nowhere else (%s)",
			error->message);
		item->unknown = TRUE;
		return FALSE;
	}

	if (unkept == NULL)
		return TRUE;

	g_free(item->kept_because);
	item->kept_because = g_strdup_printf(
		"it holds commits that are not on its branch %s and are nowhere "
		"else (%s), which removing it would lose; remove it with force to "
		"do so anyway", item->branch, unkept);

	return FALSE;
}

/*
 * Releases @item's submodules, if it has any.  FALSE when one was kept
 * -- a commit on no remote -- which keeps the whole checkout too.
 */
static gboolean
release_item(
	SweepItem *item
){
	g_autoptr(GError) error = NULL;
	guint64 freed = 0;
	guint kept = 0;

	if (!clawt_task_checkout_holds_submodules(item->path))
		return TRUE;

	if (!clawt_task_checkout_release_submodules(item->path, &freed, NULL,
	                                            &kept, &error)) {
		item->released += freed;
		g_free(item->trouble);
		item->trouble = g_strdup_printf("releasing its submodules failed: %s",
		                                error->message);
		return FALSE;
	}

	item->released += freed;

	if (kept > 0) {
		g_free(item->kept_because);
		item->kept_because = g_strdup_printf(
			"%u of its submodules hold a commit no remote has, which "
			"removing it would lose", kept);
		return FALSE;
	}

	return TRUE;
}

/*
 * On a worker: one item.  A finished checkout loses its ignored files
 * and, once nothing in it is uncommitted, its submodules; past
 * checkout_keep_days it is removed altogether, branch kept.  The status
 * is asked once and decides both: "has changes" and "git failed" each
 * keep the checkout, and are said differently.
 */
static void
tidy_item(
	SweepItem *item
){
	g_autoptr(GError) error = NULL;
	ClawtCheckoutStatus status;

	if (!g_file_test(item->path, G_FILE_TEST_IS_DIR))
		return;

	status = clawt_task_checkout_status(item->path, &error);

	/* Removed under it -- by hand, or task.checkout_remove: nothing to say. */
	if (!g_file_test(item->path, G_FILE_TEST_IS_DIR))
		return;

	if (status == CLAWT_CHECKOUT_STATUS_UNKNOWN) {
		g_warning("tasks: the checkout of %s at %s: git could not tell "
		          "whether it is clean: %s", item->task_id, item->path,
		          error != NULL ? error->message : "no reason given");
		item->unknown = TRUE;
	}

	if (item->past_keep) {
		g_autoptr(GError) removing = NULL;

		if (status != CLAWT_CHECKOUT_STATUS_CLEAN) {
			item->kept_because = kept_reason(status, error);
			return;
		}

		if (!nothing_unkept(item) || !release_item(item))
			return;

		if (clawt_task_checkout_remove(item->repo, item->root, item->path,
		                               item->branch, item->mode, &removing))
			item->removed = TRUE;
		else
			item->kept_because = g_strdup(removing->message);
		return;
	}

	/* Ignored files are build output whatever else the checkout holds. */
	if (item->clean) {
		g_autoptr(GError) cleaning = NULL;
		guint64 freed = 0;

		if (!clawt_task_checkout_clean_ignored(item->path, &freed, NULL,
		                                       &cleaning))
			item->trouble = g_strdup_printf("cleaning its ignored files "
			                                "failed: %s",
			                                cleaning->message);
		item->cleaned += freed;
	}

	/* Submodules only from a clean checkout: theirs is work too. */
	if (item->release && status == CLAWT_CHECKOUT_STATUS_CLEAN)
		(void)release_item(item);

	if (item->trouble != NULL &&
	    !g_file_test(item->path, G_FILE_TEST_IS_DIR))
		g_clear_pointer(&item->trouble, g_free);
}

/* The finished-on-the-loop half shared by the finish clean and the sweep. */
static void
apply_item(
	ClawtDaemon *self,
	SweepItem   *item
){
	g_autofree gchar *cleaned = NULL;
	g_autofree gchar *released = NULL;
	gboolean known;

	known = self->tasks != NULL &&
	        clawt_task_manager_get(self->tasks, item->task_id) != NULL;

	if (item->cleaned > 0) {
		cleaned = clawt_disk_format_mib(item->cleaned);
		if (known) {
			g_autofree gchar *what = g_strdup_printf(
				"ignored files cleaned: %s", cleaned);

			clawt_task_manager_record(self->tasks, item->task_id, what);
		}
	}

	if (item->released > 0) {
		released = clawt_disk_format_mib(item->released);
		if (known) {
			g_autofree gchar *what = g_strdup_printf(
				"submodules released: %s", released);

			clawt_task_manager_record(self->tasks, item->task_id, what);
		}
	}

	if (item->trouble != NULL)
		g_warning("tasks: the checkout of %s: %s", item->task_id,
		          item->trouble);

	if (item->removed) {
		g_autofree gchar *what = g_strdup_printf(
			"checkout removed by clawtilla; branch %s kept in %s%s",
			item->branch, item->repo,
			item->by_cap ? " (the checkouts together were over "
			               "orchestration.checkout_max_total_gb)" : "");

		if (known)
			clawt_task_manager_record(self->tasks, item->task_id, what);
		if (item->by_cap)
			g_message("tasks: removed the checkout of %s, over "
			          "orchestration.checkout_max_total_gb; branch %s kept",
			          item->task_id, item->branch);
		if (self->checkout_kept != NULL)
			g_hash_table_remove(self->checkout_kept, item->task_id);
		return;
	}

	if (item->kept_because == NULL)
		return;

	g_message("tasks: kept the checkout of %s: %s", item->task_id,
	          item->kept_because);

	/*
	 * In the task's history too when git could not answer, since that is
	 * the case nobody would otherwise look for -- once per reason, not
	 * once an hour.
	 */
	if (item->unknown && known) {
		const gchar *last;
		g_autofree gchar *what = NULL;

		if (self->checkout_kept == NULL)
			self->checkout_kept = g_hash_table_new_full(
				g_str_hash, g_str_equal, g_free, g_free);

		last = g_hash_table_lookup(self->checkout_kept, item->task_id);
		if (g_strcmp0(last, item->kept_because) == 0)
			return;

		what = g_strdup_printf("checkout kept: %s", item->kept_because);
		clawt_task_manager_record(self->tasks, item->task_id, what);
		g_hash_table_replace(self->checkout_kept,
		                     g_strdup(item->task_id),
		                     g_strdup(item->kept_because));
	}
}

/* Oldest finish first, for the cap. */
static gint
sweep_item_compare_finished(
	gconstpointer a,
	gconstpointer b
){
	const SweepItem *x = a;
	const SweepItem *y = b;

	return (x->finished_at > y->finished_at) -
	       (x->finished_at < y->finished_at);
}

/* Paths a worker holds, so a finish clean and a sweep never overlap. */
static gboolean
checkout_claim(
	ClawtDaemon *self,
	const gchar *path
){
	if (self->checkout_busy == NULL)
		self->checkout_busy = g_hash_table_new_full(g_str_hash, g_str_equal,
		                                            g_free, NULL);

	return g_hash_table_add(self->checkout_busy, g_strdup(path));
}

static void
checkout_release_claim(
	ClawtDaemon *self,
	const gchar *path
){
	if (self->checkout_busy != NULL)
		g_hash_table_remove(self->checkout_busy, path);
}

/* ── When a task finishes ── */

/*
 * The finish tidy holds the daemon weakly: a daemon stopped and dropped
 * while git still runs (a test's teardown, a shutdown) must not be kept
 * alive by a callback that will never be dispatched.
 */
typedef struct {
	GWeakRef   daemon;
	SweepItem *item;
} FinishJob;

static void
finish_job_free(
	gpointer data
){
	FinishJob *job = data;

	g_weak_ref_clear(&job->daemon);
	sweep_item_free(job->item);
	g_free(job);
}

static void
finish_in_thread(
	GTask        *task,
	gpointer      source,
	gpointer      task_data,
	GCancellable *cancellable
){
	FinishJob *job = task_data;

	(void)source;
	(void)cancellable;

	tidy_item(job->item);
	g_task_return_boolean(task, TRUE);
}

static void
on_finish_tidied(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	FinishJob *job = g_task_get_task_data(G_TASK(result));
	g_autoptr(ClawtDaemon) self = g_weak_ref_get(&job->daemon);

	(void)source;
	(void)user_data;

	if (self == NULL)
		return;

	apply_item(self, job->item);
	checkout_release_claim(self, job->item->path);
	if (self->checkout_tidies > 0)
		self->checkout_tidies--;
}

void
clawt_daemon_tasks_checkout_finished(
	ClawtDaemon *self,
	const gchar *task_id
){
	ClawtTask *task;
	SweepItem *item;
	FinishJob *job;
	GMainContext *context;

	g_return_if_fail(CLAWT_IS_DAEMON(self));

	/* Not while stopping: clawt_daemon_stop() waits for these. */
	if (self->tasks == NULL || task_id == NULL || !self->running)
		return;

	task = clawt_task_manager_get(self->tasks, task_id);
	if (task == NULL || (item = sweep_item_for(self, task)) == NULL)
		return;

	/* Neither step wanted, or the sweep has it now: nothing to start. */
	if ((!item->clean && !item->release) ||
	    !checkout_claim(self, item->path)) {
		sweep_item_free(item);
		return;
	}

	self->checkout_tidies++;
	job = g_new0(FinishJob, 1);
	g_weak_ref_init(&job->daemon, self);
	job->item = item;

	context = (self->main_context != NULL) ? self->main_context
	                                       : g_main_context_default();
	g_main_context_push_thread_default(context);
	{
		g_autoptr(GTask) gtask = g_task_new(NULL, NULL, on_finish_tidied,
		                                    NULL);

		g_task_set_source_tag(gtask, clawt_daemon_tasks_checkout_finished);
		g_task_set_task_data(gtask, job, finish_job_free);
		g_task_run_in_thread(gtask, finish_in_thread);
	}
	g_main_context_pop_thread_default(context);
}

void
clawt_daemon_tasks_set_checkout_cap_bytes(
	ClawtDaemon *self,
	guint64      bytes
){
	g_return_if_fail(CLAWT_IS_DAEMON(self));

	self->checkout_cap_bytes_override = bytes;
}

gboolean
clawt_daemon_tasks_checkout_tidying(
	ClawtDaemon *self
){
	g_return_val_if_fail(CLAWT_IS_DAEMON(self), FALSE);

	return self->checkout_tidies > 0;
}

/* ── The hourly sweep ── */

typedef struct {
	gint64      now;
	gint64      keep_days;
	guint64     cap_bytes;
	GPtrArray  *roots;     /* every agent's tasks/ */
	GPtrArray  *ids;       /* task ids with a directory there */
	GPtrArray  *items;     /* SweepItem */
	guint64     total;     /* the roots together, when the cap needs it */
} SweepJob;

static void
sweep_job_free(
	gpointer data
){
	SweepJob *job = data;

	g_clear_pointer(&job->roots, g_ptr_array_unref);
	g_clear_pointer(&job->ids, g_ptr_array_unref);
	g_clear_pointer(&job->items, g_ptr_array_unref);
	g_free(job);
}

static void
sweep_finish(
	ClawtDaemon *self
){
	self->checkout_sweep_running = FALSE;
}

/* On a worker: the directory listing, which is disk I/O too. */
static void
list_in_thread(
	GTask        *task,
	gpointer      source,
	gpointer      task_data,
	GCancellable *cancellable
){
	SweepJob *job = task_data;
	guint i;

	(void)source;
	(void)cancellable;

	for (i = 0; i < job->roots->len; i++) {
		g_autoptr(GDir) dir = g_dir_open(g_ptr_array_index(job->roots, i),
		                                 0, NULL);
		const gchar *name;

		if (dir == NULL)
			continue;

		while ((name = g_dir_read_name(dir)) != NULL)
			g_ptr_array_add(job->ids, g_strconcat("task-", name, NULL));
	}

	g_task_return_boolean(task, TRUE);
}

/*
 * On a worker: each item tidied or removed, then -- with a ceiling set
 * -- the oldest finished clean checkouts removed until the tasks/
 * directories together fit under it.  Nothing of the daemon is touched
 * here; every item is a copy (VENTURE #212).
 */
static void
sweep_in_thread(
	GTask        *task,
	gpointer      source,
	gpointer      task_data,
	GCancellable *cancellable
){
	SweepJob *job = task_data;
	g_autoptr(GPtrArray) oldest = NULL;
	guint i;

	(void)source;
	(void)cancellable;

	for (i = 0; i < job->items->len; i++)
		tidy_item(g_ptr_array_index(job->items, i));

	if (job->cap_bytes == 0)
		goto done;

	job->total = 0;
	for (i = 0; i < job->roots->len; i++)
		job->total += clawt_disk_usage(g_ptr_array_index(job->roots, i),
		                               NULL);

	if (job->total <= job->cap_bytes)
		goto done;

	/* Oldest finish first. */
	oldest = g_ptr_array_new();
	for (i = 0; i < job->items->len; i++) {
		SweepItem *item = g_ptr_array_index(job->items, i);

		if (!item->removed && item->kept_because == NULL)
			g_ptr_array_add(oldest, item);
	}
	g_ptr_array_sort_values(oldest, sweep_item_compare_finished);

	for (i = 0; i < oldest->len && job->total > job->cap_bytes; i++) {
		SweepItem *item = g_ptr_array_index(oldest, i);
		g_autoptr(GError) error = NULL;
		ClawtCheckoutStatus status;
		guint64 size;

		if (!g_file_test(item->path, G_FILE_TEST_IS_DIR))
			continue;

		status = clawt_task_checkout_status(item->path, &error);
		if (status != CLAWT_CHECKOUT_STATUS_CLEAN) {
			item->unknown = status == CLAWT_CHECKOUT_STATUS_UNKNOWN;
			item->kept_because = kept_reason(status, error);
			continue;
		}

		if (!nothing_unkept(item))
			continue;

		size = clawt_disk_usage(item->path, NULL);

		if (!release_item(item))
			continue;

		g_clear_error(&error);
		if (!clawt_task_checkout_remove(item->repo, item->root, item->path,
		                                item->branch, item->mode, &error)) {
			item->kept_because = g_strdup(error->message);
			continue;
		}

		item->removed = TRUE;
		item->by_cap = TRUE;
		job->total = (job->total > size) ? job->total - size : 0;
	}

done:
	g_task_return_boolean(task, TRUE);
}

/* Back on the loop: the history lines, one total, and the sweep is free. */
static void
on_sweep_done(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	ClawtDaemon *self = CLAWT_DAEMON(source);
	SweepJob *job = g_task_get_task_data(G_TASK(result));
	guint64 freed = 0;
	guint cleaned = 0;
	guint released = 0;
	guint removed = 0;
	guint i;

	(void)user_data;

	for (i = 0; i < job->items->len; i++) {
		SweepItem *item = g_ptr_array_index(job->items, i);

		apply_item(self, item);
		checkout_release_claim(self, item->path);

		freed += item->cleaned + item->released;
		cleaned += item->cleaned > 0;
		released += item->released > 0;
		removed += item->removed;
	}

	if (freed > 0 || removed > 0) {
		g_autofree gchar *shown = clawt_disk_format_mib(freed);

		g_message("tasks: the checkout sweep freed %s besides what removal "
		          "took: %u cleaned of ignored files, %u released their "
		          "submodules, %u removed (branches kept)", shown, cleaned,
		          released, removed);
	}

	sweep_finish(self);
}

/* Which checkouts the sweep takes this time; the records are in memory. */
static void
sweep_decide(
	ClawtDaemon *self,
	GTask       *listed
){
	SweepJob *job = g_task_get_task_data(listed);
	g_autoptr(GTask) task = NULL;
	GMainContext *context;
	SweepJob *sweep;
	guint i;

	job->items = g_ptr_array_new_with_free_func(sweep_item_free);

	for (i = 0; self->tasks != NULL && i < job->ids->len; i++) {
		ClawtTask *found = clawt_task_manager_get(
			self->tasks, g_ptr_array_index(job->ids, i));
		SweepItem *item;

		if (found == NULL || (item = sweep_item_for(self, found)) == NULL)
			continue;

		item->past_keep = job->keep_days > 0 &&
		                  item->finished_at <=
		                  job->now - job->keep_days * 24 * 60 * 60;

		if ((!item->past_keep && !item->clean && !item->release &&
		     job->cap_bytes == 0) ||
		    !checkout_claim(self, item->path)) {
			sweep_item_free(item);
			continue;
		}

		g_ptr_array_add(job->items, item);
	}

	if (job->items->len == 0) {
		sweep_finish(self);
		return;
	}

	/*
	 * The listing's job stays with the listing's task, which frees it;
	 * what the sweep needs moves to a job of its own.
	 */
	sweep = g_new0(SweepJob, 1);
	sweep->now = job->now;
	sweep->keep_days = job->keep_days;
	sweep->cap_bytes = job->cap_bytes;
	sweep->roots = g_steal_pointer(&job->roots);
	sweep->items = g_steal_pointer(&job->items);

	context = (self->main_context != NULL) ? self->main_context
	                                       : g_main_context_default();
	g_main_context_push_thread_default(context);
	task = g_task_new(self, NULL, on_sweep_done, NULL);
	g_main_context_pop_thread_default(context);
	g_task_set_source_tag(task, clawt_daemon_tasks_sweep_checkouts);
	g_task_set_task_data(task, sweep, sweep_job_free);
	g_task_run_in_thread(task, sweep_in_thread);
}

static void
on_sweep_fetched(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	GTask *listed = user_data;
	ClawtDaemon *self = CLAWT_DAEMON(g_task_get_source_object(listed));

	(void)clawt_task_manager_fetch_finish(CLAWT_TASK_MANAGER(source), result,
	                                      NULL);
	sweep_decide(self, listed);
	g_object_unref(listed);
}

/*
 * The listing is back.  A task that finished more than a day ago has
 * left memory (CLAWT_DAEMON_TASK_LIVE_SECONDS), and before VENTURE #430
 * the sweep asked memory only -- so a checkout_keep_days longer than a
 * day removed nothing.  Those are read back from the store first.
 */
static void
on_sweep_listed(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	ClawtDaemon *self = CLAWT_DAEMON(source);
	GTask *listed = G_TASK(result);
	SweepJob *job = g_task_get_task_data(listed);
	g_autoptr(GPtrArray) missing = g_ptr_array_new();
	guint i;

	(void)user_data;

	if (self->tasks == NULL) {
		sweep_finish(self);
		return;
	}

	for (i = 0; i < job->ids->len; i++) {
		const gchar *id = g_ptr_array_index(job->ids, i);

		if (!clawt_task_manager_has_in_memory(self->tasks, id))
			g_ptr_array_add(missing, (gpointer)id);
	}
	g_ptr_array_add(missing, NULL);

	if (missing->len > 1 &&
	    clawt_task_manager_needs_fetch(self->tasks,
	                                   (const gchar * const *)missing->pdata,
	                                   FALSE)) {
		clawt_task_manager_fetch_async(self->tasks,
		                               (const gchar * const *)missing->pdata,
		                               FALSE, NULL, on_sweep_fetched,
		                               g_object_ref(listed));
		return;
	}

	sweep_decide(self, listed);
}

gboolean
clawt_daemon_tasks_sweep_running(
	ClawtDaemon *self
){
	g_return_val_if_fail(CLAWT_IS_DAEMON(self), FALSE);

	return self->checkout_sweep_running;
}

/*
 * The hourly sweep: every agent's tasks/ directory, each finished task's
 * checkout in it cleaned of build output and released of its
 * submodules, removed once checkout_keep_days is up and it is clean, and
 * -- with orchestration.checkout_max_total_gb -- the oldest removed
 * early until they fit.  A directory whose task is unknown -- pruned, or
 * never one of ours -- is left alone: there is no record of which
 * repository to give its branch back to.
 *
 * Nothing here waits on the disk: the listing is on a worker, old task
 * records are read back on the store's thread, and git and the removals
 * run on a worker (VENTURE #212, #430).  Only which checkouts qualify is
 * decided on the loop, from the task records.
 */
void
clawt_daemon_tasks_sweep_checkouts(
	ClawtDaemon *self,
	gint64       now
){
	g_autoptr(GTask) task = NULL;
	SweepJob *job;
	GPtrArray *agents;
	gint64 cap_gb;
	guint i;

	g_return_if_fail(CLAWT_IS_DAEMON(self));

	if (self->tasks == NULL || self->checkout_sweep_running)
		return;

	job = g_new0(SweepJob, 1);
	job->now = now;
	job->keep_days = clawt_config_get_int(self->config,
	                                      "orchestration.checkout_keep_days");
	cap_gb = clawt_config_get_int(self->config,
	                              "orchestration.checkout_max_total_gb");
	job->cap_bytes = (cap_gb > 0) ? (guint64)cap_gb * 1024 * 1024 * 1024 : 0;
	if (self->checkout_cap_bytes_override > 0)
		job->cap_bytes = self->checkout_cap_bytes_override;

	if (job->keep_days <= 0 && job->cap_bytes == 0 &&
	    !clawt_config_get_boolean(self->config,
	                              "orchestration.checkout_clean_on_finish") &&
	    !clawt_config_get_boolean(self->config,
	                              "orchestration.checkout_release_submodules")) {
		sweep_job_free(job);
		return;
	}

	job->roots = g_ptr_array_new_with_free_func(g_free);
	job->ids = g_ptr_array_new_with_free_func(g_free);
	agents = clawt_config_get_agents(self->config);

	for (i = 0; agents != NULL && i < agents->len; i++) {
		gchar *root = clawt_task_checkout_root_for(
			g_ptr_array_index(agents, i));

		if (root != NULL)
			g_ptr_array_add(job->roots, root);
	}

	if (job->roots->len == 0) {
		sweep_job_free(job);
		return;
	}

	self->checkout_sweep_running = TRUE;

	/* Completed on the daemon's own context, whoever called. */
	{
		GMainContext *context = (self->main_context != NULL)
			? self->main_context : g_main_context_default();

		g_main_context_push_thread_default(context);
		task = g_task_new(self, NULL, on_sweep_listed, NULL);
		g_main_context_pop_thread_default(context);
	}
	g_task_set_source_tag(task, clawt_daemon_tasks_sweep_checkouts);
	g_task_set_task_data(task, job, sweep_job_free);
	g_task_run_in_thread(task, list_in_thread);
}

typedef struct {
	ClawtIpcPending *pending;
	gchar           *task_id;
	gboolean         from_branch;
} DiffJob;

static void
on_diffed(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	DiffJob *job = user_data;
	g_autoptr(GError) error = NULL;
	g_auto(GStrv) untracked = NULL;
	gboolean truncated = FALSE;
	g_autofree gchar *diff = clawt_task_checkout_diff_finish(
		result, &truncated, &untracked, &error);
	JsonNode *request = clawt_ipc_pending_get_request(job->pending);

	(void)source;

	job->from_branch = clawt_task_checkout_diff_was_from_branch(result);

	if (diff == NULL) {
		clawt_ipc_pending_respond(job->pending,
			clawt_ipc_error_new(request, CLAWT_ERROR_FAILED,
			                    error->message));
	} else {
		g_autoptr(JsonBuilder) builder = json_builder_new();
		guint i;

		json_builder_begin_object(builder);
		clawt_daemon_add_string_member(builder, "task", job->task_id);
		clawt_daemon_add_string_member(builder, "diff", diff);
		json_builder_set_member_name(builder, "truncated");
		json_builder_add_boolean_value(builder, truncated);
		json_builder_set_member_name(builder, "from_branch");
		json_builder_add_boolean_value(builder, job->from_branch);
		json_builder_set_member_name(builder, "untracked");
		json_builder_begin_array(builder);
		for (i = 0; untracked != NULL && untracked[i] != NULL; i++)
			json_builder_add_string_value(builder, untracked[i]);
		json_builder_end_array(builder);
		json_builder_end_object(builder);

		clawt_ipc_pending_respond(job->pending,
			clawt_ipc_response_new(request, json_builder_get_root(builder)));
	}

	g_free(job->task_id);
	g_free(job);
}

/* A task.checkout_remove waiting for its worker. */
typedef struct {
	JsonNode        *request;   /* reffed */
	ClawtIpcPending *pending;   /* nullable: in-process when NULL */
	JsonNode        *reply;     /* in-process: the answer */
	gboolean         done;
} RemoveAnswer;

static void
remove_answer_free(
	RemoveAnswer *answer
){
	g_clear_pointer(&answer->request, json_node_unref);
	g_clear_pointer(&answer->reply, json_node_unref);
	g_free(answer);
}

/* The reply task.checkout_remove always gave: the task, or the error. */
static void
on_checkout_removed(
	ClawtDaemon  *self,
	const gchar  *task_id,
	const GError *error,
	gpointer      data
){
	RemoveAnswer *answer = data;
	ClawtTask *task = (self->tasks != NULL)
		? clawt_task_manager_get(self->tasks, task_id) : NULL;
	JsonNode *reply;

	if (error != NULL) {
		reply = clawt_ipc_error_new(answer->request, error->code,
		                            error->message);
	} else if (task == NULL) {
		reply = clawt_ipc_error_new(answer->request, CLAWT_ERROR_NOT_FOUND,
		                            "the checkout was removed, and the "
		                            "task is no longer known");
	} else {
		g_autoptr(JsonBuilder) builder = json_builder_new();

		json_builder_begin_object(builder);
		json_builder_set_member_name(builder, "task");
		clawt_daemon_add_task_object(builder, task);
		json_builder_end_object(builder);
		reply = clawt_ipc_response_new(answer->request,
		                               json_builder_get_root(builder));
	}

	if (answer->pending != NULL) {
		clawt_ipc_pending_respond(g_steal_pointer(&answer->pending), reply);
		remove_answer_free(answer);
		return;
	}

	answer->reply = reply;
	answer->done = TRUE;
}

/* task.diff and task.checkout_remove. */
static JsonNode *
handle_checkout_request(
	ClawtDaemon *self,
	const gchar *kind,
	JsonNode    *request,
	JsonObject  *payload
){
	const gchar *task_id = clawt_ipc_payload_string(payload, "task");
	ClawtTask *task = clawt_task_manager_get(self->tasks, task_id);

	if (task == NULL)
		return clawt_ipc_error_new(request, CLAWT_ERROR_NOT_FOUND,
		                           "no such task");

	if (clawt_task_get_checkout_mode(task) == CLAWT_CHECKOUT_NONE)
		return clawt_ipc_error_new(request, CLAWT_ERROR_NOT_FOUND,
		                           "this task has no checkout: it was not "
		                           "given a repository");

	if (g_strcmp0(kind, "task.diff") == 0) {
		DiffJob *job = g_new0(DiffJob, 1);

		job->task_id = g_strdup(task_id);
		job->pending = clawt_ipc_server_defer(self->ipc_server, request);

		if (job->pending == NULL) {
			g_free(job->task_id);
			g_free(job);
			return clawt_ipc_error_new(request, CLAWT_ERROR_FAILED,
			                           "this request cannot be answered "
			                           "later");
		}

		/*
		 * The checkout as it stands, uncommitted work included; or, once
		 * it has been removed, the branch it left in the repository.
		 * Which is asked on the worker: the stat that decided it used to
		 * run here, on the loop (VENTURE #411).  The daemon's context is
		 * pushed so the answer comes back to it.
		 */
		if (self->main_context != NULL)
			g_main_context_push_thread_default(self->main_context);

		clawt_task_checkout_diff_either_async(
			clawt_task_get_checkout_path(task) != NULL
			    ? clawt_task_get_checkout_path(task) : "",
			clawt_task_get_checkout_repo(task),
			clawt_task_get_checkout_base(task),
			clawt_task_get_checkout_branch(task),
			CLAWT_DAEMON_DIFF_MAX_BYTES, NULL, on_diffed, job);

		if (self->main_context != NULL)
			g_main_context_pop_thread_default(self->main_context);

		return NULL;
	}

	{
		g_autoptr(GError) error = NULL;
		RemoveAnswer *answer = g_new0(RemoveAnswer, 1);
		GMainContext *context;
		JsonNode *reply;

		answer->request = json_node_ref(request);

		/*
		 * The refusals that need only memory come back at once.  The
		 * worker's answer never does -- a GTask completes from the
		 * context, not inside the call -- so the request is deferred
		 * after it is started.
		 */
		if (!clawt_daemon_tasks_remove_checkout_start(
		        self, task, clawt_ipc_payload_boolean(payload, "force", FALSE),
		        clawt_daemon_request_actor(), on_checkout_removed, answer, &error)) {
			remove_answer_free(answer);
			return clawt_ipc_error_new(request, error->code,
			                           error->message);
		}

		if (self->ipc_server != NULL &&
		    clawt_ipc_server_can_defer(self->ipc_server))
			answer->pending = clawt_ipc_server_defer(self->ipc_server,
			                                         request);

		if (answer->pending != NULL)
			return NULL;

		/*
		 * In-process (a test, an embedder): nobody to answer later, so
		 * the caller waits -- by running the daemon's context, pushed
		 * as its own run has it, so the loop's other sources go on.
		 */
		context = (self->main_context != NULL) ? self->main_context
		                                       : g_main_context_default();
		g_main_context_push_thread_default(context);
		while (!answer->done)
			g_main_context_iteration(context, TRUE);
		g_main_context_pop_thread_default(context);

		reply = g_steal_pointer(&answer->reply);
		remove_answer_free(answer);

		return reply;
	}
}

typedef struct {
	ClawtDaemon *daemon;   /* a reference */
	gint         days;
} Pruned;

static void
on_pruned(GObject *source, GAsyncResult *result, gpointer data)
{
	Pruned *pruned = data;
	g_autoptr(GError) error = NULL;
	guint removed = clawt_task_store_prune_finish(CLAWT_TASK_STORE(source),
	                                              result, &error);

	if (error != NULL)
		g_warning("tasks: could not prune old tasks: %s", error->message);
	else if (removed > 0) {
		g_message("tasks: removed %u finished more than %d days ago",
		          removed, pruned->days);
		/* One that failed kept its room's directory until now. */
		clawt_daemon_session_dirs_sweep(pruned->daemon);
	}

	g_object_unref(pruned->daemon);
	g_free(pruned);
}

static gboolean
on_task_prune_tick(
	gpointer user_data
){
	ClawtDaemon *self = user_data;
	gint64 now = g_get_real_time() / G_USEC_PER_SEC;
	gint64 days;

	days = clawt_config_get_int(self->config,
	                            "orchestration.task_retention_days");

	/* A stalled task stays until it is decided, or until its row goes. */
	clawt_task_manager_forget_finished_full(self->tasks,
		now - CLAWT_DAEMON_TASK_LIVE_SECONDS,
		days > 0 ? now - days * 24 * 60 * 60 : 0);

	clawt_daemon_tasks_sweep_checkouts(self, now);
	clawt_daemon_computers_sweep_tmp(self, now);

	/* On the store's thread (VENTURE #242): a prune is a long delete. */
	if (self->task_store != NULL && days > 0) {
		Pruned *pruned = g_new0(Pruned, 1);

		pruned->daemon = g_object_ref(self);
		pruned->days = (gint)days;
		clawt_task_store_prune_async(self->task_store,
		                             now - days * 24 * 60 * 60, NULL,
		                             on_pruned, pruned);
	}

	/*
	 * The notification list on the same hourly tick: notices.keep and
	 * notices.keep_days, and any mute that has lapsed.
	 */
	clawt_daemon_notices_prune(self, now);

	/* What the operator settled is kept as long as the work it was about. */
	if (self->decisions != NULL && days > 0) {
		guint gone = clawt_decision_store_prune(
			self->decisions, now - days * 24 * 60 * 60);

		if (gone > 0)
			g_message("decisions: removed %u settled more than %"
			          G_GINT64_FORMAT " days ago", gone, days);
	}

	/* Files whose conversation is gone, once a day. */
	clawt_daemon_attachments_sweep(self, now);

	/* Webhook receipts too: each keeps its body, up to a megabyte. */
	clawt_daemon_triggers_prune(self);

	/* And the provenance ledger's provenance.keep_days (VENTURE #149). */
	clawt_daemon_provenance_prune(self);

	return G_SOURCE_CONTINUE;
}

void
clawt_daemon_tasks_start_pruning(
	ClawtDaemon *self
){
	g_return_if_fail(CLAWT_IS_DAEMON(self));

	if (self->task_prune != NULL)
		return;

	on_task_prune_tick(self);

	/* On the daemon's own context; see clawt_timeout_add_seconds(). */
	self->task_prune = clawt_timeout_add_seconds(60 * 60, on_task_prune_tick,
	                                              self);
}

void
clawt_daemon_tasks_stop(
	ClawtDaemon *self
){
	g_return_if_fail(CLAWT_IS_DAEMON(self));

	if (self->task_prune != NULL) {
		g_source_destroy(self->task_prune);
		g_clear_pointer(&self->task_prune, g_source_unref);
	}

	clawt_daemon_best_of_stop(self);
	if (self->rate_held != NULL) {
		g_source_destroy(self->rate_held);
		g_clear_pointer(&self->rate_held, g_source_unref);
	}

	if (self->release_retry != NULL) {
		g_source_destroy(self->release_retry);
		g_clear_pointer(&self->release_retry, g_source_unref);
	}
	g_clear_pointer(&self->release_deferred, g_hash_table_unref);
}

/* ── Blockers ────────────────────────────────────────────────────── */

/*
 * Where @task's held @delivery goes now, and whose message it is.
 *
 * To whoever has the task.  A handoff rewrites what is held, and before
 * 0.104.0 it did not: a task handed on under one of those still names the
 * agent that gave it away.  A room is left as it is, but a handoff's
 * notice goes to the task's own when it has one.
 */
static void
held_route(
	ClawtDaemon  *self,
	const gchar  *task_id,
	JsonObject   *delivery,
	const gchar **out_target,
	const gchar **out_sender
){
	ClawtTask *task = clawt_task_manager_get(self->tasks, task_id);
	const gchar *owner = clawt_task_get_assignee(task);

	*out_target = json_object_get_string_member_with_default(delivery,
	                                                         "target", "");
	*out_sender = json_object_get_string_member_with_default(delivery,
	                                                         "from", "user");

	if (owner == NULL ||
	    clawt_agent_manager_get(self->agents, *out_target) == NULL ||
	    clawt_agent_manager_get(self->agents, owner) == NULL)
		return;

	*out_target = owner;

	/* A handoff's notice, whose giver may have been removed since. */
	if (json_object_get_boolean_member_with_default(delivery, "composed",
	                                                FALSE))
		clawt_daemon_task_notice_route(self, task, *out_sender, owner,
		                               out_target, out_sender);
}

/*
 * How long what is held for @task_id has to wait for the rate limit of
 * whoever it is sent as, which after a handoff is not its delegator.
 */
static gint64
held_rate_wait(
	ClawtDaemon *self,
	const gchar *task_id
){
	g_autoptr(JsonNode) held = (self->task_store != NULL)
		? clawt_task_store_peek_delivery(self->task_store, task_id) : NULL;
	const gchar *target = NULL;
	const gchar *sender = NULL;

	if (held == NULL || !JSON_NODE_HOLDS_OBJECT(held))
		return 0;

	held_route(self, task_id, json_node_get_object(held), &target, &sender);

	/* clawtilla's own notices are measured by nobody. */
	return clawt_sender_kind_of(sender) == CLAWT_SENDER_SYSTEM
		? 0 : clawt_loop_guard_rate_wait(self->guard, sender);
}

static gboolean
send_held_delivery(
	ClawtDaemon  *self,
	const gchar  *task_id,
	JsonNode     *held,
	GError      **error
){
	g_autoptr(ClawtMessage) message = NULL;
	JsonObject *delivery;
	const gchar *target = NULL;
	const gchar *from = NULL;
	gboolean composed;

	if (held == NULL || !JSON_NODE_HOLDS_OBJECT(held))
		return FALSE;

	delivery = json_node_get_object(held);
	held_route(self, task_id, delivery, &target, &from);

	if (g_strcmp0(json_object_get_string_member_with_default(delivery, "via",
	                                                         ""), "tool") == 0
	    && self->mcp_tools != NULL)
		return clawt_mcp_tools_deliver_held(
			self->mcp_tools,
			json_object_get_string_member_with_default(delivery, "from", ""),
			target,
			json_object_get_string_member_with_default(delivery, "body", ""),
			task_id,
			(gint)json_object_get_int_member_with_default(delivery, "depth", 0),
			(ClawtPriority)json_object_get_int_member_with_default(
				delivery, "priority", CLAWT_PRIORITY_NORMAL),
			json_object_get_string_member_with_default(delivery, "turn_room",
			                                           NULL),
			error);

	if (self->router == NULL)
		return FALSE;

	composed = json_object_get_boolean_member_with_default(delivery,
	                                                       "composed", FALSE);
	message = clawt_message_new(
		target, from,
		json_object_get_string_member_with_default(delivery, "body", ""));
	clawt_message_set_task_id(message, task_id);
	clawt_message_set_depth(message,
		(gint)json_object_get_int_member_with_default(delivery, "depth", 0));
	clawt_message_set_hand_over(message, TRUE);
	clawt_message_set_brief(message, clawt_task_get_owner_round(
		clawt_task_manager_get(self->tasks, task_id)));
	/* The daemon's own notice, its quoted parts escaped as it was held. */
	clawt_message_set_composed(message, composed);
	if (composed)
		clawt_message_set_only_for(message, clawt_task_get_assignee(
			clawt_task_manager_get(self->tasks, task_id)));

	return clawt_mailbox_router_send(self->router, message, error) >= 0;
}

static gboolean
on_rate_held_tick(
	gpointer data
){
	ClawtDaemon *self = data;

	g_clear_pointer(&self->rate_held, g_source_unref);
	arm_rate_held(self, clawt_daemon_tasks_send_rate_held(self));
	clawt_daemon_handoff_pump(self);

	return G_SOURCE_REMOVE;
}

static void
arm_rate_held(
	ClawtDaemon *self,
	gint64       wait
){
	gint64 due;

	if (wait <= 0)
		return;

	due = g_get_monotonic_time() + wait;

	if (self->rate_held != NULL) {
		if (g_source_get_ready_time(self->rate_held) <= due)
			return;

		g_source_destroy(self->rate_held);
		g_clear_pointer(&self->rate_held, g_source_unref);
	}

	self->rate_held = clawt_timeout_add_seconds(
		(guint)((wait + G_USEC_PER_SEC - 1) / G_USEC_PER_SEC),
		on_rate_held_tick, self);
}

void
clawt_daemon_tasks_wait_for_rate(
	ClawtDaemon *self,
	gint64       wait
){
	g_return_if_fail(CLAWT_IS_DAEMON(self));

	arm_rate_held(self, wait);
}

gboolean
clawt_daemon_tasks_hold_for_rate(
	ClawtDaemon  *self,
	ClawtTask    *task,
	JsonNode     *delivery,
	GError      **error
){
	g_return_val_if_fail(CLAWT_IS_DAEMON(self), FALSE);

	if (!clawt_task_manager_hold_delivery(self->tasks,
	                                      clawt_task_get_id(task), delivery,
	                                      error))
		return FALSE;

	/* Never 0, which arms nothing: the limit may have cleared just now. */
	arm_rate_held(self, MAX(held_rate_wait(self, clawt_task_get_id(task)),
	                        1));
	return TRUE;
}

gint64
clawt_daemon_tasks_send_rate_held(
	ClawtDaemon *self
){
	g_autoptr(GPtrArray) live = NULL;
	g_autoptr(GPtrArray) held = NULL;
	gint64 soonest = 0;
	guint i;

	g_return_val_if_fail(CLAWT_IS_DAEMON(self), 0);

	if (self->task_store == NULL)
		return 0;

	live = clawt_task_manager_list(self->tasks, NULL, FALSE);
	held = g_ptr_array_new_with_free_func(g_free);

	for (i = live->len; i > 0; i--) {
		ClawtTask *task = g_ptr_array_index(live, i - 1);

		/*
		 * Not only a pending one: whatever else reached its assignee may
		 * have started it, and the work itself is still to be given.
		 */
		if (clawt_task_state_is_active(clawt_task_get_state(task)) &&
		    clawt_task_store_has_delivery(self->task_store,
		                                  clawt_task_get_id(task)))
			g_ptr_array_add(held, g_strdup(clawt_task_get_id(task)));
	}

	for (i = 0; i < held->len; i++) {
		const gchar *task_id = g_ptr_array_index(held, i);
		ClawtTask *task = clawt_task_manager_get(self->tasks, task_id);
		g_autoptr(JsonNode) delivery = NULL;
		g_autoptr(GError) error = NULL;
		gint64 wait;

		if (task == NULL ||
		    !clawt_task_state_is_active(clawt_task_get_state(task)))
			continue;

		wait = held_rate_wait(self, task_id);

		if (wait > 0) {
			if (soonest == 0 || wait < soonest)
				soonest = wait;
			continue;
		}

		delivery = clawt_task_manager_take_delivery(self->tasks, task_id);

		if (!send_held_delivery(self, task_id, delivery, &error)) {
			g_autofree gchar *why = g_strdup_printf(
				"it waited for its sender's rate limit, then could not be "
				"handed over: %s",
				error != NULL ? error->message : "no way to send it");

			clawt_task_manager_fail(self->tasks, task_id, why);
		}
	}

	return soonest;
}

/*
 * Hands a held task over, now that nothing holds it.
 *
 * Its delivery was kept exactly as it would have been sent, so it goes
 * the same way: a delegation through the delegation path, as the
 * delegator, at its hop depth, into the same conversation; an operator's
 * task as a message from `user`.  A send that is refused fails the task,
 * so its delegator's settle notice says why rather than leaving it
 * pending with nobody told.
 */
gboolean
clawt_daemon_tasks_release_ready(
	ClawtDaemon *self,
	const gchar *task_id
){
	g_autoptr(GPtrArray) open = NULL;
	g_autoptr(JsonNode) held = NULL;
	g_autoptr(GError) error = NULL;
	ClawtTask *task;
	gint64 wait;

	g_return_val_if_fail(CLAWT_IS_DAEMON(self), FALSE);

	task = clawt_task_manager_get(self->tasks, task_id);

	if (task == NULL || clawt_task_get_state(task) != CLAWT_TASK_BLOCKED)
		return FALSE;

	/*
	 * Waiting on the operator, a colleague or something outside: no task
	 * completing ends that wait, so nothing here is a release and its
	 * project's budget has no say (VENTURE #1001).  It was failed for it.
	 */
	if (clawt_task_get_waiting_on(task) != NULL)
		return FALSE;

	open = clawt_task_manager_waiting_on(self->tasks, task_id);

	if (open->len > 0)
		return FALSE;

	/* Nobody to hand it to for now; asked again when its agent is back. */
	if (assignee_is_gone(self, task))
		return FALSE;

	/*
	 * The project's spend has not been read -- at every start, since the
	 * read is on a worker and the reconcile asks before it can land.  Not
	 * known is not refused: the task stays held, its delivery with it,
	 * and is asked again when the figure is in.  It was failed instead,
	 * and lost its work on every restart (VENTURE #998).
	 */
	if (clawt_daemon_project_budget_unread(self,
	                                       clawt_task_get_project(task))) {
		if (self->release_deferred == NULL)
			self->release_deferred = g_hash_table_new_full(
				g_str_hash, g_str_equal, g_free, NULL);
		g_hash_table_add(self->release_deferred, g_strdup(task_id));
		return FALSE;
	}

	/*
	 * A project that stopped taking work while this waited: the release
	 * is new work, so it is refused as a delegation would be -- the task
	 * fails with the reason, and its delivery goes with it.
	 */
	if (!clawt_daemon_project_admit(self, clawt_task_get_project(task),
	                                &error)) {
		g_autoptr(JsonNode) dropped = clawt_task_manager_take_delivery(
			self->tasks, task_id);

		clawt_task_manager_unblock(self->tasks, task_id);
		clawt_task_manager_fail(self->tasks, task_id, error->message);
		return TRUE;
	}

	/*
	 * Several tasks waited for the one that has just ended, and this is
	 * one more than its sender may send in a minute.  Nothing is looping:
	 * it was asked for long ago, so it waits its turn, still held, where
	 * it used to be failed for good (#1024).
	 */
	wait = held_rate_wait(self, task_id);
	if (wait > 0) {
		clawt_task_manager_unblock(self->tasks, task_id);
		arm_rate_held(self, wait);
		return TRUE;
	}

	held = clawt_task_manager_take_delivery(self->tasks, task_id);
	clawt_task_manager_unblock(self->tasks, task_id);

	/* Nothing to hand over: an operator's backlog task goes back there. */
	if (held == NULL || !JSON_NODE_HOLDS_OBJECT(held))
		return TRUE;

	if (!send_held_delivery(self, task_id, held, &error)) {
		g_autofree gchar *why = g_strdup_printf(
			"everything it waited for completed, but it could not be handed "
			"over: %s", error != NULL ? error->message : "no way to send it");

		clawt_task_manager_fail(self->tasks, task_id, why);
		return FALSE;
	}

	return TRUE;
}

/* How long before a spend read that failed is asked for again. */
#define RELEASE_RETRY_SECONDS (60)

static gboolean
on_release_retry(
	gpointer user_data
){
	ClawtDaemon *self = user_data;

	g_clear_pointer(&self->release_retry, g_source_unref);
	clawt_daemon_tasks_release_deferred(self, FALSE);

	return G_SOURCE_REMOVE;
}

void
clawt_daemon_tasks_release_deferred(
	ClawtDaemon *self,
	gboolean     read_failed
){
	g_autoptr(GHashTable) waiting = NULL;
	g_autoptr(GPtrArray) ids = NULL;
	GHashTableIter iter;
	gpointer key;
	guint i;

	g_return_if_fail(CLAWT_IS_DAEMON(self));

	if (!self->running || self->release_deferred == NULL ||
	    g_hash_table_size(self->release_deferred) == 0)
		return;

	/*
	 * Asking starts the read, so asking at once after one that failed
	 * would read a broken ledger for ever.
	 */
	if (read_failed) {
		if (self->release_retry == NULL) {
			GMainContext *context = (self->main_context != NULL)
				? self->main_context : g_main_context_default();

			g_main_context_push_thread_default(context);
			self->release_retry = clawt_timeout_add_seconds(
				RELEASE_RETRY_SECONDS, on_release_retry, self);
			g_main_context_pop_thread_default(context);
		}
		return;
	}

	/* Taken whole: one whose figure is still out puts itself back. */
	waiting = g_steal_pointer(&self->release_deferred);
	ids = g_ptr_array_new();
	g_hash_table_iter_init(&iter, waiting);
	while (g_hash_table_iter_next(&iter, &key, NULL))
		g_ptr_array_add(ids, key);

	for (i = 0; i < ids->len; i++)
		clawt_daemon_tasks_release_ready(self, g_ptr_array_index(ids, i));
}

/*
 * One notice to whoever is waiting on @dependent: a task it waits for
 * ended without completing, so it will not start by itself.  To the
 * delegating agent as a system notice in the conversation it delegated
 * from; for the operator's own task, a note in its thread, which every
 * client shows.
 */
static void
tell_blocker_ended(
	ClawtDaemon *self,
	ClawtTask   *dependent,
	ClawtTask   *blocker
){
	const gchar *origin = clawt_task_get_origin(dependent);
	const gchar *how = clawt_enum_to_nick(CLAWT_TYPE_TASK_STATE,
	                                      clawt_task_get_state(blocker));
	g_autofree gchar *body = NULL;
	g_autofree gchar *title = clawt_fed_task_title(dependent);
	g_autofree gchar *blocker_title = clawt_fed_task_title(blocker);

	body = g_strdup_printf(
		"[clawtilla] Task %s (%s) is waiting for task %s (%s), which %s. "
		"It will not be handed over until that one completes. %s "
		"cancel the waiting task "
		"(clawtilla_task_cancel), or stop waiting for it "
		"(clawtilla_task_link with remove: true), which hands the work "
		"over now if nothing else holds it.",
		clawt_task_get_id(dependent), title, clawt_task_get_id(blocker),
		blocker_title,
		g_strcmp0(how, "cancelled") == 0 ? "was cancelled" :
		g_strcmp0(how, "stalled") == 0 ? "stalled" : "failed",
		/* A cancelled one, or a best-of group, would be refused. */
		clawt_task_manager_can_retry(self->tasks,
		                             clawt_task_get_id(blocker), NULL)
			? "Retry it (clawtilla_task_retry),"
			: "It cannot be retried: delegate its work again if it is "
			  "still wanted and link the new task,");

	if (origin == NULL || g_strcmp0(origin, "user") == 0 ||
	    clawt_agent_manager_get(self->agents, origin) == NULL) {
		clawt_task_manager_add_note(self->tasks, clawt_task_get_id(dependent),
		                            NULL, "blocker", body, NULL);
		publish_note(self, dependent, NULL);
		return;
	}

	{
		ClawtRoom *room = NULL;
		g_autoptr(ClawtMessage) message = NULL;
		g_autoptr(GError) error = NULL;

		if (clawt_task_get_room(dependent) != NULL)
			room = clawt_room_manager_get(self->rooms,
			                              clawt_task_get_room(dependent));
		/* Only a room the delegator is in (VENTURE #87). */
		if (room != NULL && !clawt_room_has_member(room, origin))
			room = NULL;
		if (room == NULL && clawt_task_get_assignee(dependent) != NULL)
			room = clawt_room_manager_get_direct(
				self->rooms, origin, clawt_task_get_assignee(dependent));
		if (room == NULL || self->router == NULL)
			return;

		message = clawt_message_new(clawt_room_get_id(room),
		                            CLAWT_SYSTEM_SENDER, body);
		clawt_message_set_task_id(message, clawt_task_get_id(dependent));
		clawt_message_set_depth(message, 0);
		clawt_message_set_invites_reply(message, FALSE);
		clawt_message_set_only_for(message, origin);

		if (clawt_mailbox_router_send(self->router, message, &error) < 0)
			g_warning("task %s: could not say that %s ended: %s",
			          clawt_task_get_id(dependent),
			          clawt_task_get_id(blocker),
			          error != NULL ? error->message : "unknown");
	}
}

void
clawt_daemon_tasks_blocker_settled(
	ClawtDaemon *self,
	ClawtTask   *task
){
	g_autoptr(GPtrArray) dependents = NULL;
	gboolean completed;
	guint i;

	g_return_if_fail(CLAWT_IS_DAEMON(self));

	if (task == NULL)
		return;

	/*
	 * A task that ended while still held -- cancelled, say -- drops the
	 * delivery it was waiting to send: nothing will ever release it.
	 */
	{
		g_autoptr(JsonNode) dropped = clawt_task_manager_take_delivery(
			self->tasks, clawt_task_get_id(task));

		(void)dropped;
	}

	dependents = clawt_task_manager_dependents(self->tasks,
	                                           clawt_task_get_id(task));
	completed = clawt_task_state_is_success(clawt_task_get_state(task));

	for (i = 0; i < dependents->len; i++) {
		const gchar *id = g_ptr_array_index(dependents, i);
		ClawtTask *dependent = clawt_task_manager_get(self->tasks, id);

		if (dependent == NULL ||
		    clawt_task_get_state(dependent) != CLAWT_TASK_BLOCKED)
			continue;

		if (completed)
			clawt_daemon_tasks_release_ready(self, id);
		else
			tell_blocker_ended(self, dependent, task);
	}
}

void
clawt_daemon_tasks_on_blockers_changed(
	ClawtTaskManager *manager,
	const gchar      *task_id,
	gpointer          user_data
){
	(void)manager;

	/* A blocker taken away may be the last: release if nothing holds it. */
	clawt_daemon_tasks_release_ready(user_data, task_id);
}

/* ── Review ──────────────────────────────────────────────────────── */

#define REVIEW_DECISION_PREFIX "review-"

/*
 * A system notice to @to about @task, in the conversation the work is
 * in: the task's own room, the one it was delegated from, or the direct
 * room between @to and @other.  Daemon-composed, depth 0, invites no
 * reply, for @to alone.
 *
 * High, so no digest holds it (VENTURE #943).  Every caller tells
 * somebody that the task is theirs to move -- judge it, change it, or
 * answer for a question nobody heard -- and until they do nobody is
 * working on it; an idle reviewer with a 600 s digest
 * was told ten minutes late.  Whether a person is waiting does not come
 * into it, as it does for a settled task's notice.
 *
 * @review_of is clawt_message_set_review_of()'s mark for a request to
 * review, and 0 for anything else.
 */
static void
notice_about_task(
	ClawtDaemon *self,
	ClawtTask   *task,
	const gchar *to,
	const gchar *other,
	guint        review_of,
	const gchar *body
){
	g_autoptr(ClawtMessage) message = NULL;
	g_autoptr(GError) error = NULL;
	ClawtRoom *room = NULL;

	if (self->router == NULL || to == NULL)
		return;

	if (clawt_task_get_thread_room(task) != NULL)
		room = clawt_room_manager_get(self->rooms,
		                              clawt_task_get_thread_room(task));
	if (room == NULL && clawt_task_get_room(task) != NULL)
		room = clawt_room_manager_get(self->rooms, clawt_task_get_room(task));
	if (room != NULL && !clawt_room_has_member(room, to))
		room = NULL;
	if (room == NULL && other != NULL)
		room = clawt_room_manager_get_direct(self->rooms, to, other);
	if (room == NULL)
		return;

	message = clawt_message_new(clawt_room_get_id(room), CLAWT_SYSTEM_SENDER,
	                            body);
	clawt_message_set_task_id(message, clawt_task_get_id(task));
	clawt_message_set_depth(message, 0);
	clawt_message_set_invites_reply(message, FALSE);
	clawt_message_set_only_for(message, to);
	clawt_message_set_priority(message, CLAWT_PRIORITY_HIGH);
	clawt_message_set_review_of(message, review_of);
	/*
	 * To its assignee it is that changes are asked for.  To a reviewer it
	 * is none, whose request goes by @review_of.
	 */
	clawt_message_set_work(message,
		g_strcmp0(to, clawt_task_get_assignee(task)) == 0);

	if (clawt_mailbox_router_send(self->router, message, &error) < 0)
		g_warning("task %s: could not tell %s: %s", clawt_task_get_id(task),
		          to, error != NULL ? error->message : "unknown");
}

/*
 * The result is with its reviewer, so it has been handed on: the invite
 * of the assignee's turn in the room the work was delegated in is spent,
 * as a settle notice spends it, or the sign-off an AI CLI cannot help
 * writing after it reaches the delegator as a second delivery about the
 * same result.  The room is the one a settle notice would use: the room
 * recorded on the task when the delegator is in it, else the pair's.
 */
static void
spend_assignee_invite(
	ClawtDaemon *self,
	ClawtTask   *task
){
	ClawtAgent *assignee;
	ClawtRoom *room = NULL;
	const gchar *origin = clawt_task_get_origin(task);

	if (clawt_task_get_assignee(task) == NULL || origin == NULL)
		return;

	assignee = clawt_agent_manager_get(self->agents,
	                                   clawt_task_get_assignee(task));
	if (assignee == NULL)
		return;

	if (clawt_task_get_room(task) != NULL)
		room = clawt_room_manager_get(self->rooms, clawt_task_get_room(task));
	if (room != NULL && !clawt_room_has_member(room, origin))
		room = NULL;
	if (room == NULL)
		room = clawt_room_manager_get_direct(self->rooms, origin,
		                                     clawt_task_get_assignee(task));
	if (room != NULL)
		clawt_agent_close_turn_exchange(assignee, clawt_room_get_id(room));
}

/* Whether @task's assignee has left, so nobody will take it up again. */
static gboolean
assignee_is_gone(
	ClawtDaemon *self,
	ClawtTask   *task
){
	return clawt_daemon_agent_is_gone(self, clawt_task_get_assignee(task));
}

void
clawt_daemon_tasks_agent_gone(
	ClawtDaemon *self,
	const gchar *agent_id,
	const gchar *why
){
	g_autoptr(GPtrArray) live = NULL;
	g_autoptr(GPtrArray) judged = g_ptr_array_new_with_free_func(g_free);
	guint i;

	g_return_if_fail(CLAWT_IS_DAEMON(self));
	g_return_if_fail(agent_id != NULL && why != NULL);

	if (self->tasks == NULL)
		return;

	/*
	 * Quietly, as far as incidents go: somebody removed this agent, and
	 * a report telling its lead the work stopped is telling them about
	 * that person's own decision.  The delegators are still told, by
	 * the settle notice, because they are waiting on the work.
	 */
	if (self->incidents != NULL)
		clawt_incident_desk_quiet_begin(self->incidents);

	clawt_task_manager_fail_agent_tasks(self->tasks, agent_id, why);

	if (self->incidents != NULL)
		clawt_incident_desk_quiet_end(self->incidents);

	/* Whoever waits on its answer would wait for ever. */
	clawt_task_manager_resume(self->tasks, NULL, agent_id,
	                          "clawtilla: it is no longer in the fleet and "
	                          "will not answer, so ask somebody else or go on "
	                          "without it");

	/*
	 * What it was to judge is the operator's now.  And what it did
	 * itself and is being judged can be accepted but not sent back, which
	 * an open card in the inbox has to say.
	 */
	live = clawt_task_manager_list(self->tasks, NULL, FALSE);

	for (i = 0; live != NULL && i < live->len; i++) {
		ClawtTask *task = g_ptr_array_index(live, i);
		gboolean ours = g_strcmp0(clawt_task_get_reviewer(task),
		                          agent_id) == 0;

		if (ours) {
			g_autofree gchar *what = g_strdup_printf(
				"%s was to review it and is no longer in the fleet; the "
				"operator reviews it", agent_id);

			clawt_task_set_reviewer(task, "user");
			clawt_task_manager_save(self->tasks, task, what);
		}

		if (ours || (assignee_is_gone(self, task) &&
		             clawt_task_get_state(task) == CLAWT_TASK_REVIEW &&
		             g_strcmp0(clawt_task_get_reviewer(task), "user") == 0 &&
		             g_strcmp0(clawt_task_get_assignee(task),
		                       agent_id) == 0))
			g_ptr_array_add(judged, g_strdup(clawt_task_get_id(task)));
	}

	for (i = 0; i < judged->len; i++) {
		ClawtTask *task = clawt_task_manager_get(
			self->tasks, g_ptr_array_index(judged, i));

		if (task == NULL)
			continue;

		if (clawt_task_get_state(task) == CLAWT_TASK_REVIEW)
			clawt_daemon_tasks_review_requested(self, task);
		else
			clawt_daemon_best_of_reviewer_changed(self, task);
	}
}

static gchar *
review_decision_id(const gchar *task_id)
{
	return g_strconcat(REVIEW_DECISION_PREFIX, task_id, NULL);
}

/*
 * A result is waiting for its reviewer.  An agent reviewer is told, with
 * the result and how to answer; the operator gets a decision in the
 * inbox (answer `accept`, or write what to change), and the task's page
 * has the same two buttons.  The tree's budget renews, as on a settle:
 * a review round is owed work, not a runaway.
 */
void
clawt_daemon_tasks_review_requested(
	ClawtDaemon *self,
	ClawtTask   *task
){
	const gchar *reviewer;
	g_autofree gchar *result = NULL;
	g_autofree gchar *title = NULL;
	gboolean inferred;

	g_return_if_fail(CLAWT_IS_DAEMON(self));

	/*
	 * Never across a rehearsal's edge, whichever door set the reviewer
	 * -- a project's rule, the escalation after too many rounds
	 * (security review of #148).  Read after, since it can change it.
	 */
	if (clawt_daemon_rehearsal_contain_review(self, task))
		return;

	reviewer = clawt_task_get_reviewer(task);

	if (reviewer == NULL)
		return;

	clawt_daemon_tree_settled(self, task);
	spend_assignee_invite(self, task);

	result = clawt_fed_task_words(task, clawt_task_get_result(task));
	title = clawt_fed_task_title(task);

	/*
	 * An inferred result (VENTURE #491) is not the assignee saying the
	 * work is done, and the reviewer is asked to judge exactly that:
	 * whether the last words are the result or an interim note.
	 */
	inferred = clawt_task_get_result_inferred(task);

	if (g_strcmp0(reviewer, "user") == 0) {
		g_autofree gchar *id = review_decision_id(clawt_task_get_id(task));
		g_autofree gchar *question = NULL;
		g_autoptr(ClawtDecision) decision = NULL;
		g_autofree gchar *stored = NULL;
		static const gchar *const options[] = { "accept", NULL };
		const gchar *whose = clawt_task_get_assignee(task) != NULL
			? clawt_task_get_assignee(task) : "its assignee";

		if (self->decisions == NULL)
			return;

		/* One open decision per task; a second round replaces the first. */
		clawt_decision_store_delete(self->decisions, id, NULL);

		if (assignee_is_gone(self, task))
			question = g_strdup_printf(
				"Review task %s (%s), finished by %s, who is no longer in "
				"the fleet, so changes cannot be asked for. "
				"Answer accept if the result will do; if not, cancel the "
				"task and delegate the work again.\n\nThe result:\n%s",
				clawt_task_get_id(task), clawt_task_get_title(task), whose,
				clawt_task_get_result(task) != NULL
					? clawt_task_get_result(task) : "(nothing written)");
		else question = inferred
			? g_strdup_printf(
				"Review task %s (%s): %s's turn ended without reporting it "
				"done, so its last words below were not written as a report "
				"-- they may be an interim note. Answer accept if they are "
				"the result, or write what is still to do and it goes back "
				"to them.\n\nThe last words:\n%s",
				clawt_task_get_id(task), clawt_task_get_title(task),
				clawt_task_get_assignee(task) != NULL
					? clawt_task_get_assignee(task) : "its assignee",
				clawt_task_get_result(task) != NULL
					? clawt_task_get_result(task) : "(nothing written)")
			: g_strdup_printf(
				"Review task %s (%s), finished by %s%s. Answer accept, or "
				"write what to change and it goes back to them.\n\nThe "
				"result:\n%s",
				clawt_task_get_id(task), clawt_task_get_title(task),
				clawt_task_get_assignee(task) != NULL
					? clawt_task_get_assignee(task) : "its assignee",
				clawt_task_get_review_round(task) > 0 ? " again" : "",
				clawt_task_get_result(task) != NULL
					? clawt_task_get_result(task) : "(nothing written)");
		decision = clawt_decision_new(id, clawt_task_get_assignee(task),
		                              question);
		clawt_decision_set_options(decision, options);
		clawt_decision_set_task(decision, clawt_task_get_id(task));
		clawt_decision_set_default(decision, "accept",
			"nothing happens until somebody answers; the task waits in "
			"review");
		stored = clawt_decision_store_post(self->decisions, decision, NULL);

		if (stored != NULL)
			clawt_daemon_publish_decision_asked(self, decision);

		return;
	}

	{
		g_autofree gchar *body = inferred
			? g_strdup_printf(
				"[clawtilla] Task %s (%s) is waiting for your review: %s's "
				"turn ended without reporting it done, so the result below "
				"was not written as a report -- it is the last thing they "
				"wrote, and may be an interim note.\n\nThe last words:\n%s"
				"\n\nGive your verdict with clawtilla_task_review: accept: "
				"true if this is the result, or accept: false with notes "
				"saying what is still to do -- it goes back to them with "
				"your notes. If they report it done themselves first, it "
				"completes and you are told.",
				clawt_task_get_id(task), title,
				clawt_task_get_assignee(task) != NULL
					? clawt_task_get_assignee(task) : "its assignee",
				result != NULL ? result : "(nothing written)")
			: g_strdup_printf(
				"[clawtilla] Task %s (%s) is finished by %s and waiting for "
				"your review%s.\n\nThe result:\n%s\n\nGive your verdict "
				"with clawtilla_task_review: accept: true if it is right, or "
				"accept: false with notes saying exactly what to change -- it "
				"goes back to them with your notes.",
				clawt_task_get_id(task), title,
				clawt_task_get_assignee(task) != NULL
					? clawt_task_get_assignee(task) : "its assignee",
				clawt_task_get_review_round(task) > 0 ? " again" : "",
				result != NULL ? result : "(nothing written)");

		notice_about_task(self, task, reviewer,
		                  clawt_task_get_assignee(task),
		                  clawt_task_get_review_round(task) + 1, body);
	}
}

void
clawt_daemon_tasks_withdraw_review(
	ClawtDaemon *self,
	const gchar *task_id
){
	g_autofree gchar *id = NULL;
	g_autoptr(ClawtDecision) decision = NULL;

	g_return_if_fail(CLAWT_IS_DAEMON(self));

	if (self->decisions == NULL || task_id == NULL)
		return;

	id = review_decision_id(task_id);
	decision = clawt_decision_store_get(self->decisions, id);

	/*
	 * Only an open one, and announced: a dismissal nobody hears leaves
	 * every client's inbox badge counting a question that is gone.
	 */
	if (decision == NULL ||
	    clawt_decision_get_state(decision) != CLAWT_DECISION_OPEN)
		return;

	if (clawt_decision_store_dismiss(self->decisions, id, NULL))
		clawt_daemon_publish_decision_settled(self, decision, "dismissed");
}

/*
 * Who judges a result inferred from the end of a turn (VENTURE #491):
 * the delegator.  An agent that delegated it, if it is still in the
 * fleet -- or its lead, when it did so with the CLI (VENTURE #974); the operator for anything a person started -- the operator's
 * own delegation, a VENTURE ticket, an integration's request.  Nobody
 * for automated runs (a routine or trigger with nobody waiting on its
 * answer, whose every hourly run would otherwise wait in the inbox),
 * for work done for another fleet (its delegator is there, and judges
 * the proxy), and for a rehearsal's copy, which
 * clawt_task_resolve_reviewer() keeps inside its rehearsal.
 */
gchar *
clawt_daemon_tasks_inferred_reviewer(
	ClawtTask *task,
	gpointer   user_data
){
	ClawtDaemon *self = user_data;
	const gchar *origin = clawt_task_get_origin(task);
	const ClawtUsageOrigin *source;

	g_return_val_if_fail(CLAWT_IS_DAEMON(self), NULL);

	source = clawt_daemon_task_run_source(self, clawt_task_get_id(task));
	if (source != NULL && (source->kind == CLAWT_USAGE_ORIGIN_ROUTINE ||
	                       source->kind == CLAWT_USAGE_ORIGIN_TRIGGER))
		return NULL;

	switch (clawt_sender_kind_of(origin)) {
	case CLAWT_SENDER_OPERATOR:
		if (g_strcmp0(origin, "routine") == 0 ||
		    g_strcmp0(origin, "trigger") == 0)
			return NULL;
		return clawt_task_resolve_reviewer(self->config, "operator", NULL,
		                                   clawt_task_get_assignee(task),
		                                   NULL);

	case CLAWT_SENDER_SYSTEM:
	case CLAWT_SENDER_INTEGRATION:
		return clawt_task_resolve_reviewer(self->config, "operator", NULL,
		                                   clawt_task_get_assignee(task),
		                                   NULL);

	case CLAWT_SENDER_AGENT:
		/* "skill-test", "rehearsal", an agent since removed: nobody. */
		if (clawt_config_get_agent(self->config, origin) == NULL)
			return NULL;
		return clawt_task_resolve_default_reviewer(self->config, task,
		                                           "delegator", origin,
		                                           NULL);

	case CLAWT_SENDER_REMOTE:
		return NULL;
	}

	return NULL;
}

void
clawt_daemon_tasks_on_review_requested(
	ClawtTaskManager *manager,
	const gchar      *task_id,
	gpointer          user_data
){
	ClawtDaemon *self = user_data;
	ClawtTask *task = clawt_task_manager_get(manager, task_id);

	if (task != NULL)
		clawt_daemon_tasks_review_requested(self, task);
}

/*
 * A verdict, from whichever door: the reviewer's tool, a client, the
 * decision inbox.  Changes go back to the assignee with the notes; an
 * accept completes the task, and the usual settle notice tells its
 * delegator -- unless the delegator was the reviewer, who knows.
 */
gchar *
clawt_daemon_tasks_review(
	ClawtDaemon  *self,
	const gchar  *who,
	const gchar  *task_id,
	gboolean      accept,
	const gchar  *notes,
	GError      **error
){
	ClawtTaskReviewOutcome outcome;
	ClawtTask *task;
	gint64 rounds;

	g_return_val_if_fail(CLAWT_IS_DAEMON(self), NULL);

	/*
	 * Sent back to somebody who is not here, it answered "you will be
	 * asked again when it is finished" and nobody ever would (#1034).
	 */
	task = clawt_task_manager_get(self->tasks, task_id);
	if (!accept && task != NULL &&
	    clawt_task_get_state(task) == CLAWT_TASK_REVIEW &&
	    assignee_is_gone(self, task)) {
		g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_AGENT_STATE,
		            "%s, who did task %s, is not in the fleet, so nobody "
		            "would make the changes. Accept the result, or "
		            "cancel the task and delegate the work again",
		            clawt_task_get_assignee(task), task_id);
		return NULL;
	}

	rounds = clawt_config_get_int(self->config, "orchestration.review_rounds");
	outcome = clawt_task_manager_review(self->tasks, task_id, who, accept,
	                                    notes, (guint)MAX(rounds, 0), error);

	if (outcome == CLAWT_TASK_REVIEW_REFUSED)
		return NULL;

	task = clawt_task_manager_get(self->tasks, task_id);

	/* The other door closes: a verdict given here settles the inbox's. */
	if (outcome != CLAWT_TASK_REVIEW_ESCALATED)
		clawt_daemon_tasks_withdraw_review(self, task_id);

	clawt_daemon_tree_settled(self, task);

	switch (outcome) {
	case CLAWT_TASK_REVIEW_ACCEPTED:
		return g_strdup_printf("Accepted. Task %s is done.", task_id);

	case CLAWT_TASK_REVIEW_CHANGES: {
		g_autofree gchar *said = clawt_preamble_escape(notes);
		g_autofree gchar *title = clawt_fed_task_title(task);
		g_autofree gchar *body = g_strdup_printf(
			"[clawtilla] %s asked for changes to task %s (%s), round %u:"
			"\n\n%s\n\nMake them, then finish the task again "
			"(clawtilla_task_complete) -- it goes back for review.",
			g_strcmp0(who, "user") == 0 ? "The operator" : who, task_id,
			title, clawt_task_get_review_round(task), said);

		notice_about_task(self, task, clawt_task_get_assignee(task),
		                  g_strcmp0(who, "user") == 0
		                      ? clawt_task_get_origin(task) : who, 0, body);
		return g_strdup_printf("Sent back to %s with your notes; you will "
		                       "be asked again when it is finished.",
		                       clawt_task_get_assignee(task));
	}

	case CLAWT_TASK_REVIEW_ESCALATED:
		return g_strdup_printf(
			"Changes have been asked for %u times, so task %s is now the "
			"operator's to decide. Nothing more is needed from you.",
			clawt_task_get_review_round(task), task_id);

	case CLAWT_TASK_REVIEW_REFUSED:
		break;
	}

	return NULL;
}

gboolean
clawt_daemon_review_owns(
	const gchar *decision_id
){
	return g_str_has_prefix(decision_id, REVIEW_DECISION_PREFIX);
}

typedef struct {
	ClawtDaemon *daemon;    /* a reference */
	gchar       *task_id;
} AskAgain;

static void
ask_again_free(
	gpointer data
){
	AskAgain *again = data;

	g_object_unref(again->daemon);
	g_free(again->task_id);
	g_free(again);
}

/*
 * The operator's answer was refused, and answering closed the card: the
 * task is still in review, so it is put to them again.  From an idle, for
 * the clients to hear the old card settled before the new one is asked.
 */
static gboolean
on_ask_again(
	gpointer data
){
	AskAgain *again = data;
	ClawtDaemon *self = again->daemon;
	ClawtTask *task = self->tasks != NULL
		? clawt_task_manager_get(self->tasks, again->task_id) : NULL;

	if (self->running && task != NULL &&
	    clawt_task_get_state(task) == CLAWT_TASK_REVIEW &&
	    g_strcmp0(clawt_task_get_reviewer(task), "user") == 0)
		clawt_daemon_tasks_review_requested(self, task);

	return G_SOURCE_REMOVE;
}

/* The decision inbox's door: `accept`, or anything else as the notes. */
gboolean
clawt_daemon_review_settle(
	ClawtDaemon   *self,
	ClawtDecision *decision,
	const gchar   *how
){
	const gchar *id;
	const gchar *answer;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *said = NULL;

	g_return_val_if_fail(CLAWT_IS_DAEMON(self), FALSE);

	if (decision == NULL ||
	    !g_str_has_prefix(clawt_decision_get_id(decision),
	                      REVIEW_DECISION_PREFIX))
		return FALSE;

	if (g_strcmp0(how, "answered") != 0)
		return TRUE;

	id = clawt_decision_get_id(decision) + strlen(REVIEW_DECISION_PREFIX);
	answer = clawt_decision_get_answer(decision);

	said = clawt_daemon_tasks_review(
		self, "user", id,
		g_ascii_strcasecmp(answer != NULL ? answer : "", "accept") == 0,
		answer, &error);

	if (said == NULL) {
		g_autoptr(GSource) source = g_idle_source_new();
		AskAgain *again = g_new0(AskAgain, 1);

		g_warning("review %s: %s", id, error->message);

		again->daemon = g_object_ref(self);
		again->task_id = g_strdup(id);
		g_source_set_callback(source, on_ask_again, again, ask_again_free);
		g_source_attach(source, self->main_context);
	}

	return TRUE;
}

/* clawtilla_task_review's hook. */
gchar *
clawt_daemon_review_for_tools(
	const gchar  *reviewer,
	const gchar  *task_id,
	gboolean      accept,
	const gchar  *notes,
	gpointer      user_data,
	GError      **error
){
	return clawt_daemon_tasks_review(user_data, reviewer, task_id, accept,
	                                 notes, error);
}
