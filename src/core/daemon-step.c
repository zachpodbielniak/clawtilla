/*
 * daemon-step.c - The steps of a turn, on their way to the clients
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#include "clawtilla.h"

#include <string.h>

#include "core/clawt-daemon.h"
#include "core/clawt-daemon-private.h"

/*
 * How many of a room's steps are kept, across turns rather than for the
 * running one.
 *
 * They are part of the conversation: the tools an agent reached for are
 * how its answer came about, so a reader scrolling back wants them
 * where they happened, not deleted the moment the answer landed.
 *
 * Bounded because a room's step count has no upper limit that anything
 * here controls, and the oldest go first -- refusing new ones once full
 * would freeze the view at the least useful moment.  A room busy enough
 * to roll steps off therefore shows them for its recent turns and not
 * its older ones, which is worth knowing when reading far back: an
 * older turn drawn with no tool calls may have made some.
 *
 * In memory only.  Steps do not survive the daemon stopping, and they
 * are deliberately not written to the transcript -- the last thing in a
 * thread is what a finished turn's task result is inferred from, and
 * "Ran 6 commands" must never become somebody's delegated outcome.
 */
#define ROOM_STEP_HISTORY 500

/*
 * How many rooms the daemon does not have may keep steps for one agent
 * (VENTURE #75).  Rooms it has are bounded by the rooms themselves, and
 * an agent can only post into ones it is a member of (the agent socket's
 * room rule); an id it does not know -- a turn on one of an agent's own
 * channels, or one a relay invented -- would otherwise be a new entry
 * each time, kept for the life of the daemon.
 *
 * Per agent, not fleet-wide: a shared allowance would let one agent
 * spend every slot and leave every other agent's channel turns with no
 * stored steps.  Generous for the channel rooms one agent really runs
 * turns in, and at ROOM_STEP_HISTORY steps each still bounded memory.
 */
#define ROOM_STEP_UNKNOWN_ROOMS 64

/* Whether @room_id is a room this daemon has. */
static gboolean
step_room_is_known(ClawtDaemon *self, const gchar *room_id)
{
    return self->rooms != NULL &&
           clawt_room_manager_get(self->rooms, room_id) != NULL;
}

/*
 * How many rooms this daemon does not have keep steps that @agent_id
 * opened -- the agent whose step made the room's entry.  A room that has
 * since become one the daemon has no longer counts.
 */
static guint
count_unknown_step_rooms(ClawtDaemon *self, const gchar *agent_id)
{
    GHashTableIter iter;
    gpointer key;
    gpointer value;
    guint unknown = 0;

    if (self->room_steps_opener == NULL)
        return 0;

    g_hash_table_iter_init(&iter, self->room_steps_opener);

    while (g_hash_table_iter_next(&iter, &key, &value)) {
        if (g_strcmp0(value, agent_id) == 0 &&
            !step_room_is_known(self, key))
            unknown++;
    }

    return unknown;
}

/*
 * Whether @agent_id is the agent whose step opened the history kept for
 * @room_id.  A history with no opener recorded -- one made while the
 * daemon had the room -- is nobody's.
 */
static gboolean
step_room_is_openers(
    ClawtDaemon *self,
    const gchar *room_id,
    const gchar *agent_id
){
    return self->room_steps_opener != NULL &&
           g_strcmp0(g_hash_table_lookup(self->room_steps_opener, room_id),
                     agent_id) == 0;
}

/**
 * clawt_daemon_forget_room_steps:
 * @self: the daemon
 * @room_id: a room that is being removed
 *
 * Drops the steps kept for @room_id and the record of which agent opened
 * them (VENTURE #88).  Left behind, they were served by room.steps to a
 * room made later under the same id.
 */
void
clawt_daemon_forget_room_steps(
    ClawtDaemon *self,
    const gchar *room_id
){
    g_return_if_fail(CLAWT_IS_DAEMON(self));
    g_return_if_fail(room_id != NULL);

    if (self->room_steps != NULL)
        g_hash_table_remove(self->room_steps, room_id);

    if (self->room_steps_opener != NULL)
        g_hash_table_remove(self->room_steps_opener, room_id);
}

/*
 * The tools a turn *stops* with, for the progress hold: a note, a
 * result, a wait or a schedule set or removed, work handed on, a message
 * sent or a question asked -- clawtilla_ask_agent is message_agent's
 * shape, its answer arriving later as a turn of its own -- or a reaction
 * put on (or taken back), which is saying something, not work.  A
 * turn that ends on these after a progress note is the turn the hold is
 * for.  Named, not "every clawtilla tool": clawtilla_computer_exec is a
 * confined agent's whole shell, and the browser, display and web tools
 * are its work as much as a host agent's own shell is.  ToolSearch is a
 * CLI loading one of these before it calls it.
 */
static const gchar *const turn_stop_tools[] = {
    "clawtilla_task_progress",
    "clawtilla_task_complete",
    "clawtilla_wait_until",
    "clawtilla_routine_add",
    "clawtilla_routine_update",
    "clawtilla_routine_remove",
    "clawtilla_delegate",
    "clawtilla_ephemeral_spawn",
    "clawtilla_handoff",
    "clawtilla_message_agent",
    "clawtilla_ask_agent",
    "clawtilla_message_user",
    "clawtilla_post_room",
    "clawtilla_mailbox_reply",
    "clawtilla_react",
    "clawtilla_unreact",
    "clawtilla_ask_decision",
    "clawtilla_grok_dispatch",
    "ToolSearch",
    "search_tool",
    NULL
};

/*
 * A tool name without the CLI's MCP prefix: the part after the last
 * "__", so mcp__clawtilla__clawtilla_wait_until (Claude Code) and
 * clawtilla__clawtilla_wait_until (Grok CLI) both read as
 * clawtilla_wait_until.  Borrowed from @tool.
 */
static const gchar *
step_bare_tool_name(const gchar *tool)
{
    const gchar *name = tool;
    const gchar *sep;

    if (name == NULL)
        return NULL;

    while ((sep = strstr(name, "__")) != NULL && sep[2] != '\0')
        name = sep + 2;

    return name;
}

/*
 * The tool a step actually ran, by its bare name.
 *
 * Grok CLI gives its model MCP tools only through two meta-tools
 * (VENTURE #194): search_tool, which looks a schema up, and use_tool,
 * which calls the tool named in its `tool_name` argument.  So every
 * clawtilla call a Grok agent makes streams as a step named "use_tool",
 * and the name of what it called is only in the step's detail --
 * libreclaw's preview of the arguments, whose first string member is
 * that `tool_name`.  Read as "use_tool", clawtilla_task_progress counted
 * as the turn carrying on after the note it had just armed, and released
 * the hold it was making: a Grok agent's progress note never held its
 * task open.
 *
 * A use_tool step whose detail names nothing stays "use_tool", which is
 * work -- the conservative reading, as before.
 */
static const gchar *
step_tool_called(const gchar *tool, const gchar *detail)
{
    const gchar *name = step_bare_tool_name(tool);

    if (g_strcmp0(name, "use_tool") == 0 && detail != NULL &&
        *detail != '\0' && strchr(detail, ' ') == NULL)
        return step_bare_tool_name(detail);

    return name;
}

/*
 * Whether a tool step is the turn going on with its work, for the
 * progress hold.  Everything is, except the tools above, matched on the
 * tool the step called (step_tool_called()), so neither a CLI's MCP
 * prefix nor Grok's use_tool wrapper hides which one it was.
 */
static gboolean
step_carries_the_turn_on(const gchar *tool, const gchar *detail)
{
    const gchar *name;
    guint i;

    if (tool == NULL)
        return TRUE;

    name = step_tool_called(tool, detail);

    for (i = 0; turn_stop_tools[i] != NULL; i++) {
        if (g_strcmp0(name, turn_stop_tools[i]) == 0)
            return FALSE;
    }

    return TRUE;
}

/*
 * One step, from the agent that produced it to the clients.
 *
 * Three things happen here and the order matters.  The text is redacted
 * first, because everything after this point either stores it or sends
 * it somewhere; then it is kept for the room, so a client arriving late
 * can be caught up; then it is published.
 *
 * What does *not* happen here is any part of message delivery.  A step
 * is not enqueued, not routed, and not written to the transcript --
 * there is no call into ClawtMailboxRouter in this file, and that is
 * the property to preserve.  Delivery is what starts a turn, and an
 * agent that started a turn for every step of a peer's turn would
 * answer its own answers for ever; libreclaw's "Still working..." notes
 * were removed for a milder version of the same thing.
 */
/*
 * A turn boundary the runtime reported inside one run (VENTURE #58).
 *
 * Here and not in the turn code because it arrives as a step -- the only
 * thing the runtime sends while a turn is still going -- and because it
 * has to be acted on *then*: the reply that ends the run comes after it,
 * and by the time that reply is judged the hold an earlier turn armed
 * must already be spent, or the task must already have failed.
 *
 * Only a status step can carry a marker, and only the runtime writes a
 * status step's detail.
 */
static void
note_turn_boundary(ClawtDaemon   *self,
                   ClawtTurnStep *step,
                   const gchar   *agent_id,
                   const gchar   *room_id,
                   const gchar   *text)
{
    const gchar *marker;
    const gchar *task_id;
    ClawtAgent *agent;
    gboolean continued;

    if (clawt_turn_step_get_kind(step) != CLAWT_STEP_STATUS)
        return;

    marker = clawt_turn_step_get_detail(step);
    continued = g_strcmp0(marker, CLAWT_STEP_DETAIL_TURN_CONTINUED) == 0;

    if (!continued &&
        g_strcmp0(marker, CLAWT_STEP_DETAIL_BACKGROUND_ABANDONED) != 0)
        return;

    if (self->agents == NULL || self->tasks == NULL)
        return;

    agent = clawt_agent_manager_get(self->agents, agent_id);
    task_id = agent != NULL
        ? clawt_agent_get_turn_task_id_in(agent, room_id) : NULL;

    if (task_id == NULL)
        return;

    if (continued) {
        if (clawt_task_manager_note_turn_continued(self->tasks, task_id,
                                                   agent_id, text))
            g_info("daemon: %s's CLI started another turn on %s, so the "
                   "progress hold of the turn before it was spent",
                   agent_id, task_id);
    } else if (clawt_task_manager_abandon_background(self->tasks, task_id,
                                                     agent_id, text)) {
        g_message("daemon: %s ended a turn on %s with background work its "
                  "runtime gave up waiting for; the task has failed: %s",
                  agent_id, task_id, text != NULL ? text : "");
    }
}

void
clawt_daemon_note_step(ClawtDaemon *self, ClawtTurnStep *step)
{
    ClawtEvent *event;
    GPtrArray *history;
    const gchar *room_id;
    const gchar *agent_id;
    g_autofree gchar *text = NULL;
    g_autofree gchar *detail = NULL;

    g_return_if_fail(CLAWT_IS_DAEMON(self));
    g_return_if_fail(step != NULL);

    room_id  = clawt_turn_step_get_room_id(step);
    agent_id = clawt_turn_step_get_agent_id(step);

    if (room_id == NULL || agent_id == NULL)
        return;

    /*
     * The parts of the turn's reply, before anything is redacted
     * (VENTURE #194): a prose step is compared with a reply part later,
     * and the reply is not redacted, so the step must not be either.
     * Kept in memory only, for the length of the turn.
     */
    clawt_daemon_reply_parts_note_step(self, step);

    /*
     * Redacted on the way *out*, which is the half that has been got
     * wrong here before: the log ring carried a comment saying it
     * redacted on the way in, directly above a signal emission of the
     * raw line.  A step's detail is a preview of a tool's arguments,
     * which is precisely where a token handed to a shell shows up --
     * and from here it reaches a transcript pane, an SSE stream and
     * whatever a plugin has subscribed to.
     */
    text   = clawt_redact_secrets(clawt_turn_step_get_text(step));
    detail = clawt_redact_secrets(clawt_turn_step_get_detail(step));

    /*
     * Into the provenance ledger when it can change a file (VENTURE
     * #149).  Queued, never written here: the ledger's own thread
     * writes it, so a slow disk does not stretch this turn.  The ledger
     * redacts the detail itself.
     */
    clawt_daemon_provenance_note_step(self, step);

    /*
     * Kept for the room.  A copy, because the caller owns the step for
     * the duration of its signal emission only -- and the copy carries
     * the redacted text, so nothing unredacted is retained anywhere.
     */
    if (self->room_steps != NULL) {
        g_autoptr(ClawtTurnStep) kept = clawt_turn_step_new(
            clawt_turn_step_get_kind(step), agent_id, room_id, text,
            clawt_turn_step_get_tool_name(step), detail,
            clawt_turn_step_get_failed(step));

        clawt_turn_step_set_app(kept, clawt_turn_step_get_app_id(step),
                                clawt_turn_step_get_app_url(step),
                                clawt_turn_step_get_app_title(step));

        history = g_hash_table_lookup(self->room_steps, room_id);

        /*
         * A room this daemon does not have -- a channel's, or an id a
         * relay made up -- is kept only while fewer than
         * ROOM_STEP_UNKNOWN_ROOMS such rooms are kept for this agent
         * (VENTURE #75).  Every
         * new id was an entry for the life of the daemon, so a process
         * that could send connector.result_trimmed with a fresh room each
         * time grew this without bound.  Past the cap the step is still
         * announced below; only its copy for the room is not kept.
         *
         * Once such a room has a history, only the agent that opened it
         * adds to it (VENTURE #88).  Anybody who knew the id could
         * otherwise append, and at ROOM_STEP_HISTORY steps each append
         * dropped one of the opener's.
         */
        if (history != NULL && !step_room_is_known(self, room_id) &&
            !step_room_is_openers(self, room_id, agent_id)) {
            g_info("daemon: not keeping %s's step for room '%s': this "
                   "daemon does not have the room, and another agent "
                   "opened its steps", agent_id, room_id);
            g_clear_pointer(&kept, clawt_turn_step_free);
        } else if (history == NULL && !step_room_is_known(self, room_id)) {
            if (count_unknown_step_rooms(self, agent_id) >=
                ROOM_STEP_UNKNOWN_ROOMS) {
                g_info("daemon: not keeping %s's step for room '%s': %u "
                       "rooms this daemon does not have already keep its "
                       "steps", agent_id, room_id,
                       (guint)ROOM_STEP_UNKNOWN_ROOMS);
                g_clear_pointer(&kept, clawt_turn_step_free);
            } else if (self->room_steps_opener != NULL) {
                g_hash_table_replace(self->room_steps_opener,
                                     g_strdup(room_id), g_strdup(agent_id));
            }
        }

        if (kept != NULL) {
            if (history == NULL) {
                history = g_ptr_array_new_with_free_func(
                    (GDestroyNotify)clawt_turn_step_free);
                g_hash_table_insert(self->room_steps, g_strdup(room_id),
                                    history);
            }

            while (history->len >= ROOM_STEP_HISTORY)
                g_ptr_array_remove_index(history, 0);

            g_ptr_array_add(history, g_steal_pointer(&kept));
        }
    }

    /*
     * A step is proof of life, which is what the turn watchdogs are
     * looking for.  Before this, activity meant "sent a message", so a
     * turn spending twenty minutes in tool calls looked identical to
     * one that had wedged -- the watchdog could not tell them apart
     * because nothing told it.
     */
    clawt_daemon_turn_activity(self, agent_id);

    /* And it is not silent any more: a rescue offer is withdrawn. */
    clawt_daemon_rescue_life(self, agent_id, room_id);

    /*
     * And a sign of life for the task the turn is on, which is what the
     * agent board's quiet rule reads (any step, a note's included: the
     * turn is visibly moving).  Memory only and silent.
     */
    if (self->tasks != NULL && self->agents != NULL) {
        ClawtAgent *stepper = clawt_agent_manager_get(self->agents, agent_id);

        if (stepper != NULL)
            clawt_task_manager_note_activity(
                self->tasks, clawt_agent_get_turn_task_id_in(stepper, room_id),
                agent_id, clawt_turn_step_get_timestamp(step));
    }

    /* A turn that moved on, or gave up waiting, inside one run. */
    note_turn_boundary(self, step, agent_id, room_id, text);

	/*
	 * And evidence of what the turn did.  A tool step is a command run,
	 * a file read or written, a message sent -- anything that makes the
	 * turn's closing text more than a reply -- so the acknowledgement
	 * check reads this count before it considers skipping a wake.
	 */
	if (clawt_turn_step_get_kind(step) == CLAWT_STEP_TOOL &&
		self->agents != NULL) {
		ClawtAgent *agent = clawt_agent_manager_get(self->agents, agent_id);

		if (agent != NULL) {
			const gchar *tool = clawt_turn_step_get_tool_name(step);
			gboolean failed = clawt_turn_step_get_failed(step);

			clawt_agent_note_turn_tool(agent, room_id);

			/*
			 * And for the progress hold: the turn carrying on after a
			 * progress note says the note was not where it stopped.
			 * Failed or not -- a command that failed is still the turn
			 * working.  The step's own time, not now, because it can
			 * reach here after the note that came later.
			 */
			if (self->tasks != NULL &&
				step_carries_the_turn_on(tool,
					clawt_turn_step_get_detail(step)))
				clawt_task_manager_note_turn_work(self->tasks,
					clawt_agent_get_turn_task_id_in(agent, room_id),
					agent_id, clawt_turn_step_get_timestamp(step));

			/*
			 * And for the task progress guard, which wants work rather
			 * than activity: a progress note is the assignee saying it
			 * is still going, not evidence that it is, and a failure is
			 * kept by its text so three identical ones can be seen.
			 */
			if (failed) {
				const gchar *why = (detail != NULL && *detail != '\0')
					? detail : text;
				g_autofree gchar *error = NULL;
				g_autofree gchar *clipped = NULL;

				/*
				 * One that says nothing about itself is no error to
				 * compare: three different calls would read as the same
				 * failure, and end work that was moving (VENTURE #1036).
				 */
				if (why != NULL && *why != '\0') {
					error = g_strdup_printf("%s: %s",
						tool != NULL ? tool : "a tool", why);
					clipped = clawt_utf8_truncate(error, 200, FALSE);
				}

				clawt_agent_note_turn_work(agent, room_id, FALSE, clipped);
			} else {
				/* Observed either way; only work that is not a note counts. */
				const gchar *called = step_tool_called(tool,
					clawt_turn_step_get_detail(step));

				clawt_agent_note_turn_work(agent, room_id,
					called == NULL ||
					strstr(called, "clawtilla_task_progress") == NULL, NULL);
			}
		}
	}

    event = clawt_event_new("turn.step", agent_id);

    clawt_event_set_detail(event, CLAWT_STEP_MEMBER_KIND,
                           clawt_enum_to_nick(CLAWT_TYPE_STEP_KIND,
                                              clawt_turn_step_get_kind(step)));
    clawt_event_set_detail(event, CLAWT_STEP_MEMBER_ROOM, room_id);

    if (text != NULL && text[0] != '\0')
        clawt_event_set_detail(event, CLAWT_STEP_MEMBER_TEXT, text);

    if (clawt_turn_step_get_tool_name(step) != NULL)
        clawt_event_set_detail(event, CLAWT_STEP_MEMBER_TOOL,
                               clawt_turn_step_get_tool_name(step));

    if (detail != NULL && detail[0] != '\0')
        clawt_event_set_detail(event, CLAWT_STEP_MEMBER_DETAIL, detail);

    clawt_event_set_detail_int(event, CLAWT_STEP_MEMBER_FAILED,
                               clawt_turn_step_get_failed(step) ? 1 : 0);

    /*
     * When, so a client rebuilding a conversation can put the step back
     * where it happened.  Messages and steps are fetched separately and
     * merged on time; without this every step in a room's history would
     * pile up at the bottom, under answers it came before.
     */
    clawt_event_set_detail_int(event, CLAWT_STEP_MEMBER_TS,
                               clawt_turn_step_get_timestamp(step));

    if (clawt_turn_step_get_app_id(step) != NULL)
        clawt_event_set_detail(event, CLAWT_STEP_MEMBER_APP,
                               clawt_turn_step_get_app_id(step));

    if (clawt_turn_step_get_app_url(step) != NULL)
        clawt_event_set_detail(event, CLAWT_STEP_MEMBER_APP_URL,
                               clawt_turn_step_get_app_url(step));

    if (clawt_turn_step_get_app_title(step) != NULL)
        clawt_event_set_detail(event, CLAWT_STEP_MEMBER_APP_TITLE,
                               clawt_turn_step_get_app_title(step));

    clawt_event_bus_publish(self->bus, event);
    clawt_event_free(event);
}

/*
 * The steps this room has seen, oldest first, across turns.
 *
 * Empty is the ordinary answer and does not mean anything is wrong: a
 * room nothing has run in yet has no steps, and neither does one whose
 * agent has not reached a tool.
 *
 * Returns: (transfer container) (element-type ClawtTurnStep): the steps
 */
GPtrArray *
clawt_daemon_room_steps(ClawtDaemon *self, const gchar *room_id)
{
    GPtrArray *history;

    g_return_val_if_fail(CLAWT_IS_DAEMON(self), NULL);

    if (room_id == NULL || self->room_steps == NULL)
        return g_ptr_array_new();

    history = g_hash_table_lookup(self->room_steps, room_id);

    if (history == NULL)
        return g_ptr_array_new();

    return g_ptr_array_ref(history);
}

/*
 * One step as room.steps and activity.list both send it: the member
 * names clawt_turn_step_new_from_object() reads, from the same
 * constants, so a client parses either reply with one function.
 */
void
clawt_daemon_add_step_object(JsonBuilder *builder, ClawtTurnStep *step)
{
    json_builder_begin_object(builder);

    json_builder_set_member_name(builder, CLAWT_STEP_MEMBER_KIND);
    json_builder_add_string_value(
        builder, clawt_enum_to_nick(CLAWT_TYPE_STEP_KIND,
                                    clawt_turn_step_get_kind(step)));

    json_builder_set_member_name(builder, CLAWT_STEP_MEMBER_ROOM);
    json_builder_add_string_value(builder,
                                  clawt_turn_step_get_room_id(step));

    if (clawt_turn_step_get_text(step) != NULL) {
        json_builder_set_member_name(builder, CLAWT_STEP_MEMBER_TEXT);
        json_builder_add_string_value(builder,
                                      clawt_turn_step_get_text(step));
    }

    if (clawt_turn_step_get_tool_name(step) != NULL) {
        json_builder_set_member_name(builder, CLAWT_STEP_MEMBER_TOOL);
        json_builder_add_string_value(
            builder, clawt_turn_step_get_tool_name(step));
    }

    if (clawt_turn_step_get_detail(step) != NULL) {
        json_builder_set_member_name(builder,
                                     CLAWT_STEP_MEMBER_DETAIL);
        json_builder_add_string_value(
            builder, clawt_turn_step_get_detail(step));
    }

    json_builder_set_member_name(builder, CLAWT_STEP_MEMBER_FAILED);
    json_builder_add_boolean_value(builder,
                                   clawt_turn_step_get_failed(step));

    json_builder_set_member_name(builder, CLAWT_STEP_MEMBER_TS);
    json_builder_add_int_value(builder,
                               clawt_turn_step_get_timestamp(step));

    if (clawt_turn_step_get_app_id(step) != NULL) {
        json_builder_set_member_name(builder, CLAWT_STEP_MEMBER_APP);
        json_builder_add_string_value(builder,
                                      clawt_turn_step_get_app_id(step));
    }

    if (clawt_turn_step_get_app_url(step) != NULL) {
        json_builder_set_member_name(builder, CLAWT_STEP_MEMBER_APP_URL);
        json_builder_add_string_value(builder,
                                      clawt_turn_step_get_app_url(step));
    }

    if (clawt_turn_step_get_app_title(step) != NULL) {
        json_builder_set_member_name(builder, CLAWT_STEP_MEMBER_APP_TITLE);
        json_builder_add_string_value(builder,
                                      clawt_turn_step_get_app_title(step));
    }

    json_builder_set_member_name(builder, "agent");
    json_builder_add_string_value(builder,
                                  clawt_turn_step_get_agent_id(step));

    json_builder_end_object(builder);
}
