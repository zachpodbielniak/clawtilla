/*
 * daemon-reply-parts.c - A turn's reply, when it arrives in parts
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * VENTURE #194.
 *
 * A CLI that runs its own tools -- Grok CLI was the first, and Claude
 * Code does it too (VENTURE #1075) -- writes a sentence, calls tools,
 * writes another, calls more, and ends with its answer.  ai-glib keeps
 * each stretch of text as its own block (splits_text_at_tool_use), and
 * since libreclaw a839f80 the turn's reply is sent as one message *per
 * block*, in order, after the typing indicator has dropped.  Nothing on
 * the wire says which message is the last.
 *
 * The daemon read the first as the turn's end.  In a task's thread that
 * completed the task with the turn's opening sentence -- "I'll read both
 * review reports..." -- and the closed-exchange rule then swallowed the
 * rest, the actual report among them.  In the room of two agents it
 * handed each part to the asker as the whole answer, one turn apiece.
 *
 * There is no end-of-turn frame to wait for instead.  At the pinned
 * libreclaw (a22eaa1) the order on the agent's socket is: the turn's
 * CHAT_STEP frames, drained before the answer is collected
 * (lc_session_process_message_finish -> step_drain_now); CHAT_TYPING
 * false (turn_typing_stop); then one CHAT_MESSAGE_OUT per part; then
 * nothing.  The usage it records after the parts goes to its own
 * database, and the daemon's agent.activity idle and turn.cost are
 * derived by the daemon itself, not read off the socket.
 *
 * What does tell the parts apart, in order on the same stream, is that
 * the turn has already said all but the last of them.  libreclaw
 * streams a stretch of prose as a step only at the moment a tool call
 * follows it (lc-session.c, on_ai_event, AI_EVENT_TOOL_STARTED) and
 * never streams the text that ends the turn, which no tool call
 * follows.  So every part of the reply but the answer arrived earlier,
 * as one or more prose steps of the same turn in the same room.  A
 * reply that is the next unmatched step(s) is an earlier part; one that
 * is none of them is the answer, decided on arrival with no timer.
 *
 * Four cases stay ambiguous, and only those wait:
 *
 *   - a reply that uses up the turn's *last* prose step.  It is an
 *     earlier part if an answer follows, and the answer itself if the
 *     turn ended on a tool call;
 *   - any reply after the CLI continued the turn by itself (VENTURE
 *     #58), because libreclaw discards the prose it had buffered at that
 *     boundary, so a part with no step is no longer proof of the end;
 *   - any reply after libreclaw dropped steps over its queue's cap
 *     ("N steps not shown"), for the same reason;
 *   - any reply of an agent whose steps are off (runtime.stream_steps).
 *
 * Such a part is held for orchestration.turn_reply_settle_ms, on a
 * G_PRIORITY_LOW timer: any further part already on the socket is read
 * before it can fire.  Another part arriving releases it as an earlier
 * one; the timer, or the agent's next turn in that room, releases it as
 * the answer.  The timer is the bounded fallback, not the main path.
 *
 * For the assignee of an open task, in that task's thread, and for an
 * agent answering another's request in the room the two share, or that
 * it shares with another fleet's agent; after its turn there has ended.
 * Everything else -- an operator's room, a group, a mid-turn note -- is
 * handled exactly as it was, part by part.
 */

#include "clawtilla.h"

#include <string.h>

#include "core/clawt-daemon.h"
#include "core/clawt-daemon-private.h"

/*
 * libreclaw's own cap on a prose step (LC_SESSION_STEP_TEXT_MAX): it
 * stops appending to the step once it holds this much, so a longer
 * stretch arrives as a step that is a prefix of the reply part.
 */
#define REPLY_PARTS_STEP_TEXT_MAX (2000)

/*
 * Bounds on what one turn keeps.  Far above any real turn; there so a
 * runaway stream cannot grow the table without limit.
 */
#define REPLY_PARTS_MAX_PROSE (256)

typedef struct {
    ClawtDaemon *daemon;          /* borrowed: the daemon owns the table */
    gchar       *agent_id;
    gchar       *room_id;

    /*
     * The turn's prose steps, squeezed (see squeeze()), in the order
     * they streamed; whether each was cut at libreclaw's cap; and how
     * many of them a reply part has matched so far.
     */
    GPtrArray   *prose;
    GArray      *capped;
    guint        matched;

    /*
     * The steps no longer account for every part: the CLI started
     * another turn by itself inside this run, or libreclaw dropped
     * steps it could not report in time.
     */
    gboolean     incomplete;

    /* A part held back while more may follow, and its timer. */
    gchar       *held_body;
    gchar       *held_thread;
    GSource     *timer;
} ReplyParts;

static void
reply_parts_free(gpointer data)
{
    ReplyParts *parts = data;

    if (parts->timer != NULL) {
        g_source_destroy(parts->timer);
        g_source_unref(parts->timer);
    }

    g_free(parts->agent_id);
    g_free(parts->room_id);
    g_ptr_array_unref(parts->prose);
    g_array_unref(parts->capped);
    g_free(parts->held_body);
    g_free(parts->held_thread);
    g_free(parts);
}

static gchar *
parts_key(const gchar *agent_id, const gchar *room_id)
{
    return g_strdup_printf("%s\n%s", agent_id, room_id);
}

static ReplyParts *
parts_lookup(ClawtDaemon *self, const gchar *agent_id, const gchar *room_id)
{
    g_autofree gchar *key = NULL;

    if (self->reply_parts == NULL || agent_id == NULL || room_id == NULL)
        return NULL;

    key = parts_key(agent_id, room_id);

    return g_hash_table_lookup(self->reply_parts, key);
}

static ReplyParts *
parts_ensure(ClawtDaemon *self, const gchar *agent_id, const gchar *room_id)
{
    ReplyParts *parts = parts_lookup(self, agent_id, room_id);

    if (parts != NULL || self->reply_parts == NULL)
        return parts;

    parts = g_new0(ReplyParts, 1);
    parts->daemon = self;
    parts->agent_id = g_strdup(agent_id);
    parts->room_id = g_strdup(room_id);
    parts->prose = g_ptr_array_new_with_free_func(g_free);
    parts->capped = g_array_new(FALSE, FALSE, sizeof(gboolean));

    g_hash_table_insert(self->reply_parts, parts_key(agent_id, room_id),
                        parts);

    return parts;
}

/* Forgets the turn: its steps, its matches and the entry itself. */
static void
parts_forget(ClawtDaemon *self, const gchar *agent_id, const gchar *room_id)
{
    g_autofree gchar *key = NULL;

    if (self->reply_parts == NULL)
        return;

    key = parts_key(agent_id, room_id);
    g_hash_table_remove(self->reply_parts, key);
}

/*
 * Takes the held part out of @parts, timer and all.  Returns whether
 * there was one; the body and thread are handed to the caller.
 */
static gboolean
parts_take_held(ReplyParts *parts, gchar **body, gchar **thread)
{
    if (parts->held_body == NULL)
        return FALSE;

    if (parts->timer != NULL) {
        g_source_destroy(parts->timer);
        g_clear_pointer(&parts->timer, g_source_unref);
    }

    *body = g_steal_pointer(&parts->held_body);
    *thread = g_steal_pointer(&parts->held_thread);

    return TRUE;
}

/*
 * Settles the held part of @agent_id's turn in @room_id as the turn's
 * answer, then forgets the turn.  The entry is removed *before* the
 * reply is handled, because handling it can start a new turn's
 * bookkeeping for the same pair (a settle notice, a routed reply) and
 * that must not find this one's leftovers.
 */
static void
parts_settle_held(ClawtDaemon *self, const gchar *agent_id,
                  const gchar *room_id)
{
    ReplyParts *parts = parts_lookup(self, agent_id, room_id);
    g_autofree gchar *body = NULL;
    g_autofree gchar *thread = NULL;
    g_autofree gchar *agent = NULL;
    g_autofree gchar *room = NULL;

    if (parts == NULL || !parts_take_held(parts, &body, &thread))
        return;

    agent = g_strdup(agent_id);
    room = g_strdup(room_id);
    parts_forget(self, agent, room);

    g_info("daemon: %s's reply in %s had no further part, so the part it "
           "held is the turn's answer", agent, room);

    clawt_daemon_link_reply(self, agent, room, body, thread,
                            CLAWT_REPLY_PART_FINAL);
}

typedef struct {
    ClawtDaemon *daemon;
    gchar       *agent_id;
    gchar       *room_id;
} SettleTimer;

static void
settle_timer_free(gpointer data)
{
    SettleTimer *timer = data;

    g_free(timer->agent_id);
    g_free(timer->room_id);
    g_free(timer);
}

static gboolean
on_settle_timer(gpointer data)
{
    SettleTimer *timer = data;
    ReplyParts *parts = parts_lookup(timer->daemon, timer->agent_id,
                                     timer->room_id);

    /*
     * The source is about to be destroyed by returning REMOVE, so the
     * entry's pointer to it is dropped first: parts_take_held() would
     * otherwise destroy it from inside its own dispatch.
     */
    if (parts != NULL && parts->timer != NULL)
        g_clear_pointer(&parts->timer, g_source_unref);

    parts_settle_held(timer->daemon, timer->agent_id, timer->room_id);

    return G_SOURCE_REMOVE;
}

/* Holds @body as a part that may be the turn's answer. */
static void
parts_hold(ReplyParts *parts, const gchar *body, const gchar *thread_id,
           guint settle_ms)
{
    ClawtDaemon *self = parts->daemon;
    SettleTimer *timer;

    g_free(parts->held_body);
    g_free(parts->held_thread);
    parts->held_body = g_strdup(body);
    parts->held_thread = g_strdup(thread_id);

    timer = g_new0(SettleTimer, 1);
    timer->daemon = self;
    timer->agent_id = g_strdup(parts->agent_id);
    timer->room_id = g_strdup(parts->room_id);

    /*
     * Low priority, below the link's socket sources at the default: a
     * part already written by libreclaw is read and judged before this
     * can fire, however late the main loop got round to either.
     */
    parts->timer = g_timeout_source_new(settle_ms);
    g_source_set_priority(parts->timer, G_PRIORITY_LOW);
    g_source_set_callback(parts->timer, on_settle_timer, timer,
                          settle_timer_free);
    g_source_attach(parts->timer, self->main_context);
}

/* Whether prose step @i stopped filling at libreclaw's cap. */
static gboolean
parts_step_capped(ReplyParts *parts, guint i)
{
    return g_array_index(parts->capped, gboolean, i);
}

/*
 * @text with every whitespace character taken out.  What a part and its
 * steps are compared as: libreclaw strips a step, splits a stretch of
 * prose into two steps where reasoning interrupts it (the reply keeps
 * it as one block), and the joins in between are whitespace that may
 * differ.  The words themselves never do.
 */
static gchar *
squeeze(const gchar *text)
{
    GString *out = g_string_sized_new(strlen(text));
    const gchar *p;

    for (p = text; *p != '\0'; p++) {
        if (!g_ascii_isspace(*p))
            g_string_append_c(out, *p);
    }

    return g_string_free(out, FALSE);
}

/*
 * How many of @parts's unmatched prose steps reply part @body is, or 0
 * when it is none of them.  @body is squeezed, as the steps are.
 *
 * The part is one step, or several consecutive ones joined (prose that
 * reasoning interrupted).  A step libreclaw stopped filling at its cap
 * matches any part that begins with it, and ends the run: the rest of
 * that stretch was never streamed.  Never a looser prefix match than
 * that: a reply libreclaw could not split (a filter rewrote its body) is
 * every part joined, and it *starts* with the first step while being
 * the answer.
 */
static guint
part_matches_steps(ReplyParts *parts, const gchar *body)
{
    gsize body_len = strlen(body);
    gsize at = 0;
    guint i;

    for (i = parts->matched; i < parts->prose->len; i++) {
        const gchar *step = g_ptr_array_index(parts->prose, i);
        gsize step_len = strlen(step);

        /* A capped step: the part need only begin, here, with it. */
        if (parts_step_capped(parts, i)) {
            if (step_len <= body_len - at &&
                strncmp(body + at, step, step_len) == 0)
                return i - parts->matched + 1;

            return 0;
        }

        if (step_len > body_len - at ||
            strncmp(body + at, step, step_len) != 0)
            return 0;

        at += step_len;

        if (at == body_len)
            return i - parts->matched + 1;
    }

    return 0;
}

void
clawt_daemon_reply_parts_setup(ClawtDaemon *self)
{
    g_return_if_fail(CLAWT_IS_DAEMON(self));

    if (self->reply_parts != NULL)
        return;

    self->reply_parts = g_hash_table_new_full(g_str_hash, g_str_equal,
                                              g_free, reply_parts_free);
}

void
clawt_daemon_reply_parts_flush(ClawtDaemon *self)
{
    g_autoptr(GPtrArray) pairs = NULL;
    GHashTableIter iter;
    gpointer value;
    guint i;

    g_return_if_fail(CLAWT_IS_DAEMON(self));

    if (self->reply_parts == NULL)
        return;

    /*
     * Collected first: settling a part handles a reply, which can change
     * the table under an iterator.
     */
    pairs = g_ptr_array_new_with_free_func(g_free);
    g_hash_table_iter_init(&iter, self->reply_parts);

    while (g_hash_table_iter_next(&iter, NULL, &value)) {
        ReplyParts *parts = value;

        if (parts->held_body != NULL) {
            g_ptr_array_add(pairs, g_strdup(parts->agent_id));
            g_ptr_array_add(pairs, g_strdup(parts->room_id));
        }
    }

    for (i = 0; i + 1 < pairs->len; i += 2)
        parts_settle_held(self, g_ptr_array_index(pairs, i),
                          g_ptr_array_index(pairs, i + 1));
}

void
clawt_daemon_reply_parts_teardown(ClawtDaemon *self)
{
    g_return_if_fail(CLAWT_IS_DAEMON(self));

    if (self->reply_parts == NULL)
        return;

    /*
     * A held part is an answer nobody has heard yet.  Settled while the
     * tasks, the router and the agents are all still here -- the stop
     * path calls this before it stops any of them -- rather than lost
     * with the table.
     */
    if (self->tasks != NULL && self->agents != NULL)
        clawt_daemon_reply_parts_flush(self);

    g_clear_pointer(&self->reply_parts, g_hash_table_unref);
}

/*
 * Whether @step is libreclaw's note that it dropped steps over its
 * queue's cap (lc-session.c, step_drain_now(): "N steps not shown --
 * this turn produced them faster than they could be reported.").  It
 * carries no detail to tell it by, so the text is what is matched; a
 * libreclaw that rewords it costs only the ordered judgement, never an
 * answer, because a missed note leaves a part with no step judged the
 * answer -- the same as before VENTURE #194.
 */
static gboolean
step_reports_dropped(ClawtTurnStep *step)
{
    const gchar *text = clawt_turn_step_get_text(step);

    return text != NULL &&
           strstr(text, "not shown -- this turn produced them faster") != NULL;
}

void
clawt_daemon_reply_parts_note_step(ClawtDaemon   *self,
                                   ClawtTurnStep *step)
{
    const gchar *agent_id;
    const gchar *room_id;
    ReplyParts *parts;

    g_return_if_fail(CLAWT_IS_DAEMON(self));
    g_return_if_fail(step != NULL);

    if (self->reply_parts == NULL)
        return;

    agent_id = clawt_turn_step_get_agent_id(step);
    room_id = clawt_turn_step_get_room_id(step);

    if (agent_id == NULL || room_id == NULL)
        return;

    switch (clawt_turn_step_get_kind(step)) {
    case CLAWT_STEP_TEXT: {
        const gchar *text = clawt_turn_step_get_text(step);
        g_autofree gchar *stripped = NULL;
        gboolean capped;

        if (text == NULL)
            return;

        stripped = g_strstrip(g_strdup(text));

        if (*stripped == '\0')
            return;

        parts = parts_ensure(self, agent_id, room_id);

        if (parts == NULL)
            return;

        /*
         * Past the bound, the steps stop accounting for the parts, and
         * a part no step matches proves nothing any more.
         */
        if (parts->prose->len >= REPLY_PARTS_MAX_PROSE) {
            parts->incomplete = TRUE;
            return;
        }

        capped = strlen(stripped) >= REPLY_PARTS_STEP_TEXT_MAX;
        g_ptr_array_add(parts->prose, squeeze(stripped));
        g_array_append_val(parts->capped, capped);
        return;
    }

    case CLAWT_STEP_STATUS:
        /*
         * The CLI went on to another turn inside one run.  libreclaw
         * drops the prose it had buffered at that boundary -- the
         * earlier turn's closing text -- yet that text is still one of
         * the reply's parts, so from here on a part with no step proves
         * nothing about being the last.
         */
        if (g_strcmp0(clawt_turn_step_get_detail(step),
                      CLAWT_STEP_DETAIL_TURN_CONTINUED) == 0 ||
            step_reports_dropped(step)) {
            parts = parts_ensure(self, agent_id, room_id);

            if (parts != NULL)
                parts->incomplete = TRUE;
        }
        return;

    case CLAWT_STEP_THINKING:
    case CLAWT_STEP_TOOL:
    default:
        /* Reasoning is never a part of the reply; a tool call is not text. */
        return;
    }
}

void
clawt_daemon_reply_parts_turn_began(ClawtDaemon *self,
                                    const gchar *agent_id,
                                    const gchar *room_id)
{
    g_return_if_fail(CLAWT_IS_DAEMON(self));

    if (agent_id == NULL || room_id == NULL)
        return;

    /*
     * The last turn's held part first: it was that turn's answer, and it
     * is judged against that turn's state, which the new turn is about
     * to replace.
     */
    parts_settle_held(self, agent_id, room_id);
    parts_forget(self, agent_id, room_id);
}

/*
 * Whether @thread_id is an open task @agent_id is doing: what its turn
 * ends with is the result.
 */
static gboolean
answers_a_task(ClawtDaemon *self, const gchar *agent_id,
               const gchar *thread_id)
{
    ClawtTask *task = thread_id != NULL
        ? clawt_task_manager_get(self->tasks, thread_id) : NULL;

    return task != NULL &&
           clawt_task_state_is_active(clawt_task_get_state(task)) &&
           g_strcmp0(clawt_task_get_assignee(task), agent_id) == 0;
}

/*
 * Whether @agent's turn in @room_id took another agent's request, which
 * is owed one answer.  In a group each part stays a message of its own:
 * any of them may name a member, and is read by everybody.
 */
static gboolean
answers_a_request(ClawtAgent *agent, const gchar *room_id)
{
    ClawtMailboxItem *input = clawt_agent_get_turn_input_in(agent, room_id);
    const gchar *asker;

    if (input == NULL || !clawt_mailbox_item_get_invites_reply(input) ||
        clawt_mailbox_item_get_task_id(input) != NULL ||
        g_strcmp0(clawt_mailbox_item_get_room(input), room_id) != 0)
        return FALSE;

    asker = clawt_mailbox_item_get_from(input);

    switch (clawt_sender_kind_of(asker)) {
    case CLAWT_SENDER_AGENT:
        return g_str_has_prefix(room_id, "dm:");

    case CLAWT_SENDER_REMOTE:
        /* A person over there reads every part, as one here does. */
        return g_str_has_prefix(room_id, "fed:") &&
               !g_str_has_suffix(asker, ":user");

    case CLAWT_SENDER_OPERATOR:
    case CLAWT_SENDER_SYSTEM:
    case CLAWT_SENDER_INTEGRATION:
        break;
    }

    return FALSE;
}

ClawtReplyPart
clawt_daemon_reply_parts_consider(ClawtDaemon *self,
                                  const gchar *agent_id,
                                  const gchar *room_id,
                                  const gchar *body,
                                  const gchar *thread_id)
{
    ClawtAgent *agent;
    ReplyParts *parts;
    g_autofree gchar *earlier_body = NULL;
    g_autofree gchar *earlier_thread = NULL;
    g_autofree gchar *squeezed = NULL;
    gint64 settle_ms;
    guint matched;

    g_return_val_if_fail(CLAWT_IS_DAEMON(self), CLAWT_REPLY_PART_FINAL);

    if (self->reply_parts == NULL || agent_id == NULL || room_id == NULL ||
        body == NULL || self->tasks == NULL ||
        self->agents == NULL)
        return CLAWT_REPLY_PART_FINAL;

    /*
     * Only a turn that has ended, and that somebody is owed one answer
     * from.  A reply while the room is still typing is a mid-turn note
     * and has its own rule in clawt_daemon_link_reply().
     */
    agent = clawt_agent_manager_get(self->agents, agent_id);

    if (agent == NULL || clawt_agent_is_typing_in(agent, room_id) ||
        (!answers_a_task(self, agent_id, thread_id) &&
         !answers_a_request(agent, room_id)))
        return CLAWT_REPLY_PART_FINAL;

    parts = parts_lookup(self, agent_id, room_id);

    /* With its steps off, a turn has no way to say what it had said. */
    if (parts == NULL &&
        !clawt_agent_config_get_boolean(clawt_agent_get_config(agent),
                                        "runtime.stream_steps")) {
        parts = parts_ensure(self, agent_id, room_id);
        if (parts != NULL)
            parts->incomplete = TRUE;
    }

    if (parts == NULL)
        return CLAWT_REPLY_PART_FINAL;

    /*
     * A part was held and here is another: so the held one was not the
     * last.  It goes on the record as an earlier part, before this one
     * is judged, which keeps the room in the order the turn wrote them.
     */
    if (parts_take_held(parts, &earlier_body, &earlier_thread)) {
        clawt_daemon_link_reply(self, agent_id, room_id, earlier_body,
                                earlier_thread, CLAWT_REPLY_PART_INTERIM);

        /* Handling it may have changed the table. */
        parts = parts_lookup(self, agent_id, room_id);

        if (parts == NULL)
            return CLAWT_REPLY_PART_FINAL;
    }

    squeezed = squeeze(body);
    matched = part_matches_steps(parts, squeezed);
    parts->matched += matched;

    /*
     * A part the turn already streamed, with more streamed after it:
     * those are still to come, so this is certainly not the last.
     */
    if (matched > 0 && parts->matched < parts->prose->len)
        return CLAWT_REPLY_PART_INTERIM;

    /*
     * A part no step accounts for is the text that ended the turn --
     * unless the steps are incomplete (a continuation, dropped steps),
     * which leaves parts with no step.
     */
    if (matched == 0 && !parts->incomplete) {
        parts_forget(self, agent_id, room_id);
        return CLAWT_REPLY_PART_FINAL;
    }

    /*
     * Ambiguous: the last streamed stretch (an answer may or may not
     * follow it), or anything after a continuation.  Held, unless the
     * operator turned the wait off, in which case it settles as it
     * always did.
     */
    settle_ms = clawt_config_get_int(self->config,
                                     "orchestration.turn_reply_settle_ms");

    if (settle_ms <= 0) {
        parts_forget(self, agent_id, room_id);
        return CLAWT_REPLY_PART_FINAL;
    }

    parts_hold(parts, body, thread_id,
               (guint)MIN(settle_ms, (gint64)G_MAXUINT));

    return CLAWT_REPLY_PART_HELD;
}
