/*
 * clawt-loop-guard.c - What stops agents talking to each other for ever
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 */

#include "clawtilla.h"
#include "chat/clawt-loop-guard.h"

typedef struct {
    GQueue *timestamps;   /* gint64*, monotonic microseconds, oldest first */
} RateWindow;

/*
 * One remembered message, and when it was seen.
 *
 * The timestamp is what makes "recently" in the refusal true.  Without
 * it the queue was trimmed by count alone, so how far back the check
 * looked was however long the room's last cycle_window messages had
 * taken -- ten messages in a quiet room is hours, and an agent
 * repeating one error string was silenced for all of them.  check_rate()
 * below has kept a timestamp per entry since it was written; this is the
 * same idea, arrived at from the other end.
 */
typedef struct {
    gchar  *fingerprint;
    gchar  *near;         /* the same, with every run of digits collapsed */
    gint64  at;           /* monotonic microseconds */
    gboolean refused;     /* a repeat of it was refused, and said so */
} CycleEntry;

static void
cycle_entry_free(gpointer data)
{
    CycleEntry *entry = data;

    g_free(entry->fingerprint);
    g_free(entry->near);
    g_free(entry);
}

/*
 * The same message with the numbers taken out.
 *
 * Two agents can loop while looking different every time: "finished run
 * 41", "finished run 42", "finished run 43".  The exact fingerprint sees
 * three distinct messages and the loop runs for ever, which is the case
 * an exact-match detector is blind to by construction.
 *
 * Every run of digits collapses to one `#`, so those three are one
 * message.  Numbers rather than words, because a number is the thing
 * that varies in a machine-generated line and a word is the thing that
 * varies in a person's.
 *
 * Two things keep this from silencing real work, which is the failure
 * that matters most here: a false positive stops an agent doing its job,
 * and unlike a loop it costs nothing visible and nobody notices.
 *
 *   - It takes %NEAR_REPEAT_LIMIT of them, not two.  "step 1 done",
 *     "step 2 done", "step 3 done" is progress through a short task and
 *     has to get through; counting to forty is not.
 *   - It never stalls a room.  A near match is a refusal the sender can
 *     wait out; only an exact repeat ends the exchange, because being
 *     wrong about a stall means somebody has to come and restart the
 *     conversation, and "deploy 3 servers" is a near match that is not a
 *     loop at all.
 */
/*
 * How many near-identical messages the window tolerates.
 *
 * Five rather than two, and it is the difference between catching a
 * counting loop and refusing an agent that is reporting progress through
 * a handful of steps.  A loop produces dozens; a task with four steps in
 * it produces four.
 */
#define NEAR_REPEAT_LIMIT (5)

static gchar *
near_fingerprint(ClawtMessage *message)
{
    const gchar *body = clawt_message_get_body(message);
    g_autoptr(GString) collapsed = NULL;
    g_autofree gchar *combined = NULL;
    const gchar *p;
    gboolean in_digits = FALSE;

    collapsed = g_string_new(NULL);

    for (p = (body != NULL) ? body : ""; *p != '\0'; p++) {
        if (g_ascii_isdigit(*p)) {
            if (!in_digits)
                g_string_append_c(collapsed, '#');

            in_digits = TRUE;
            continue;
        }

        in_digits = FALSE;
        g_string_append_c(collapsed, *p);
    }

    combined = g_strdup_printf(
        "%s\x1f%s\x1f%s\x1f%s",
        clawt_message_get_sender_id(message) != NULL
            ? clawt_message_get_sender_id(message) : "",
        clawt_message_get_room_id(message) != NULL
            ? clawt_message_get_room_id(message) : "",
        clawt_message_get_task_id(message) != NULL
            ? clawt_message_get_task_id(message) : "",
        collapsed->str);

    return g_compute_checksum_for_string(G_CHECKSUM_SHA256, combined, -1);
}

/*
 * An exchange this guard has ended.
 *
 * Held per room rather than per pair, because a room is what the mailbox
 * router resolves a message into and is therefore the one identifier
 * every send already has.
 */
typedef struct {
    ClawtStallReason reason;
    gchar           *detail;
} Stall;

static void
stall_free(gpointer data)
{
    Stall *stall = data;

    g_free(stall->detail);
    g_free(stall);
}

/*
 * One task tree's requests since anything in it last settled, and
 * whether its alert has gone out.  Keyed by root task id, because the
 * budget is per tree: one counter for the whole fleet would have the
 * busiest tree spending every other tree's allowance.
 */
typedef struct {
    guint    count;
    gboolean alerted;
} TreeCount;

/*
 * Two agents' requests to each other since a person last spoke to
 * either, or since the pair last went quiet.
 *
 * Every other count here can be started again by the agents themselves:
 * a hop count begins at zero on a daemon notice (a task settling, a wait
 * ending), and the tree budget renews when a task settles -- so "notice,
 * ask, answer, notice, ask, answer" ran for as long as both were
 * willing, with nothing ever refused.  This is the count nothing an
 * agent does can renew.
 *
 * A *round* rather than a message: every request one agent sends the
 * other from the same turn is one round, so a chief handing a worker
 * ten jobs at once has used one and a pair trading one job at a time
 * has used ten.  The turn is named by the sender's turn number, which
 * the caller supplies.
 */
typedef struct {
    guint    count;
    gboolean alerted;
    gint64   last_at;      /* monotonic microseconds */
    gchar   *last_sender;
    guint64  last_turn;
} PairCount;

static void
pair_count_free(gpointer data)
{
    PairCount *pair = data;

    g_free(pair->last_sender);
    g_free(pair);
}

enum {
    SIGNAL_STALLED,
    SIGNAL_TREE_EXHAUSTED,
    SIGNAL_PAIR_EXHAUSTED,
    N_SIGNALS
};

static guint signals[N_SIGNALS];

struct _ClawtLoopGuard {
    GObject parent_instance;

    guint   max_hops;
    guint   rate_per_minute;
    guint   cycle_window;
    guint   cycle_seconds;
    gdouble task_budget_usd;

    GHashTable *rates;         /* agent_id -> RateWindow */
    GHashTable *recent;        /* room_id -> GQueue of CycleEntry, oldest first */
    GHashTable *task_spend;    /* task_id -> gdouble* */
    GHashTable *spend_pending; /* task_id set: spend not read back yet;
                                * NULL when none is */
    GHashTable *stalls;        /* room_id -> Stall* */
    GHashTable *trees;         /* root task id -> TreeCount* */
    guint       tree_budget;
    GHashTable *pairs;         /* "a\x1fb", sorted -> PairCount* */
    guint       pair_budget;
    guint       pair_quiet_seconds;

    ClawtLoopGuardPeerFunc peer_func;
    gpointer               peer_data;
    GDestroyNotify         peer_notify;

    ClawtLoopGuardWaitFunc wait_func;
    gpointer               wait_data;
    GDestroyNotify         wait_notify;

    ClawtLoopGuardTreeFunc tree_func;
    gpointer               tree_data;
    GDestroyNotify         tree_notify;
};

G_DEFINE_FINAL_TYPE(ClawtLoopGuard, clawt_loop_guard, G_TYPE_OBJECT)

static gboolean
sender_is_peer(ClawtLoopGuard *self, ClawtMessage *message)
{
    if (self->peer_func == NULL)
        return FALSE;

    return self->peer_func(clawt_message_get_sender_id(message),
                           self->peer_data);
}

void
clawt_loop_guard_set_peer_func(ClawtLoopGuard         *self,
                               ClawtLoopGuardPeerFunc  func,
                               gpointer                user_data,
                               GDestroyNotify          notify)
{
    g_return_if_fail(CLAWT_IS_LOOP_GUARD(self));

    if (self->peer_notify != NULL && self->peer_data != NULL)
        self->peer_notify(self->peer_data);

    self->peer_func = func;
    self->peer_data = user_data;
    self->peer_notify = notify;
}

void
clawt_loop_guard_set_wait_func(
	ClawtLoopGuard         *self,
	ClawtLoopGuardWaitFunc  func,
	gpointer                user_data,
	GDestroyNotify          notify
){
	g_return_if_fail(CLAWT_IS_LOOP_GUARD(self));

	if (self->wait_notify != NULL && self->wait_data != NULL)
		self->wait_notify(self->wait_data);

	self->wait_func = func;
	self->wait_data = user_data;
	self->wait_notify = notify;
}

static void
rate_window_free(gpointer data)
{
    RateWindow *window = data;

    g_queue_free_full(window->timestamps, g_free);
    g_free(window);
}

static void
fingerprint_queue_free(gpointer data)
{
    g_queue_free_full(data, cycle_entry_free);
}

ClawtLoopGuard *
clawt_loop_guard_new(void)
{
    return g_object_new(CLAWT_TYPE_LOOP_GUARD, NULL);
}

void
clawt_loop_guard_set_limits(ClawtLoopGuard *self,
                            guint           max_hops,
                            guint           rate_per_minute,
                            guint           cycle_window)
{
    g_return_if_fail(CLAWT_IS_LOOP_GUARD(self));

    self->max_hops = max_hops;
    self->rate_per_minute = rate_per_minute;
    self->cycle_window = cycle_window;
}

guint
clawt_loop_guard_get_max_hops(ClawtLoopGuard *self)
{
    g_return_val_if_fail(CLAWT_IS_LOOP_GUARD(self), 0);

    return self->max_hops;
}

void
clawt_loop_guard_set_cycle_seconds(ClawtLoopGuard *self, guint seconds)
{
    g_return_if_fail(CLAWT_IS_LOOP_GUARD(self));

    self->cycle_seconds = seconds;
}

void
clawt_loop_guard_set_task_budget(ClawtLoopGuard *self, gdouble budget_usd)
{
    g_return_if_fail(CLAWT_IS_LOOP_GUARD(self));

    self->task_budget_usd = budget_usd;
}

gboolean
clawt_loop_guard_depth_refused(ClawtLoopGuard *self, ClawtRoom *room,
                               gint depth, guint *out_limit)
{
    guint limit = (room != NULL) ? clawt_room_get_max_hops(room) : 0;

    g_return_val_if_fail(self == NULL || CLAWT_IS_LOOP_GUARD(self), FALSE);

    if (limit == 0 && self != NULL)
        limit = self->max_hops;

    if (out_limit != NULL)
        *out_limit = limit;

    return limit > 0 && depth >= (gint)limit;
}

static gboolean
check_hops(ClawtLoopGuard *self, ClawtMessage *message, guint limit,
           GError **error)
{
    gint depth = clawt_message_get_depth(message);

    /*
     * The room's own limit if it declared one, the fleet's otherwise.
     * Zero means "not set" in both, and in the fleet's case also means
     * no limit -- which is why a room of 0 has to fall through to the
     * fleet value rather than being taken as unlimited.
     */
    if (limit == 0)
        limit = self->max_hops;

    if (limit == 0 || depth < (gint)limit)
        return TRUE;

    /*
     * A task's waiting question and the one answer that settles it go
     * through at any depth.  Refused, the assignee was left blocked on
     * something nobody had been told about (VENTURE #931).  The depth
     * stays on the message, so nothing sent because of it starts a fresh
     * chain, and the pair budget still counts every question.
     */
    if (self->wait_func != NULL && self->wait_func(message, self->wait_data))
        return TRUE;

    /*
     * The message names the limit it hit, so the agent can say something
     * useful rather than reporting an unexplained failure -- and the
     * advice has to match what the agent was actually doing.
     *
     * "Answer directly rather than passing it on again" is right for a
     * delegation chain and useless for a *conversation*: three agents
     * in a room each reply one hop deeper, so an ordinary standup
     * reaches the ceiling on its own, and every one of them was already
     * answering directly.  An agent told to do the thing it is doing
     * has nothing to act on, which is how a refusal gets retried in a
     * different shape.
     *
     * A room id is the discriminator, because that is the one thing
     * that distinguishes broadcasting from handing work along.
     */
    if (clawt_message_get_room_id(message) != NULL &&
        !g_str_has_prefix(clawt_message_get_room_id(message), "dm:")) {
        g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_LOOP_LIMIT,
                    "this message is %d hops from the original request, "
                    "and the limit is %u. This is a room, so every reply "
                    "counts as a hop and a long exchange reaches the "
                    "ceiling on its own -- it does not mean anybody did "
                    "anything wrong. Say what you have concluded to the "
                    "person who asked, or raise this room's "
                    "rooms.max_hops -- or orchestration.max_hops -- if "
                    "conversations of this length are wanted.",
                    depth, limit);

        return FALSE;
    }

    g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_LOOP_LIMIT,
                "this message is %d hops from the original request, and the "
                "limit is %u. Delegation has gone deeper than intended; "
                "answer directly rather than passing it on again.",
                depth, limit);

    return FALSE;
}

static gboolean
check_rate(ClawtLoopGuard *self, ClawtMessage *message, GError **error)
{
    const gchar *sender = clawt_message_get_sender_id(message);
    RateWindow *window;
    gint64 now;
    gint64 cutoff;

    if (self->rate_per_minute == 0 || sender == NULL)
        return TRUE;

    now = g_get_monotonic_time();
    cutoff = now - (gint64)G_USEC_PER_SEC * 60;

    window = g_hash_table_lookup(self->rates, sender);
    if (window == NULL) {
        window = g_new0(RateWindow, 1);
        window->timestamps = g_queue_new();
        g_hash_table_insert(self->rates, g_strdup(sender), window);
    }

    /* A sliding window rather than a per-minute bucket: a bucket lets an
     * agent send its whole allowance twice across a boundary. */
    while (!g_queue_is_empty(window->timestamps)) {
        gint64 *oldest = g_queue_peek_head(window->timestamps);

        if (*oldest >= cutoff)
            break;

        g_free(g_queue_pop_head(window->timestamps));
    }

    if (g_queue_get_length(window->timestamps) >= self->rate_per_minute) {
        g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_LOOP_LIMIT,
                    "'%s' has sent %u messages in the last minute, which is "
                    "its limit. Something is looping; wait before sending "
                    "more.", sender, self->rate_per_minute);
        return FALSE;
    }

    {
        gint64 *stamp = g_new(gint64, 1);

        *stamp = now;
        g_queue_push_tail(window->timestamps, stamp);
    }

    return TRUE;
}

gint64
clawt_loop_guard_rate_wait(ClawtLoopGuard *self, const gchar *sender)
{
    RateWindow *window;
    GList *l;
    gint64 cutoff;
    guint inside;

    g_return_val_if_fail(CLAWT_IS_LOOP_GUARD(self), 0);

    if (self->rate_per_minute == 0 || sender == NULL)
        return 0;

    window = g_hash_table_lookup(self->rates, sender);
    if (window == NULL)
        return 0;

    cutoff = g_get_monotonic_time() - (gint64)G_USEC_PER_SEC * 60;

    for (l = window->timestamps->head; l != NULL; l = l->next)
        if (*(gint64 *)l->data >= cutoff)
            break;

    inside = g_list_length(l);

    if (inside < self->rate_per_minute)
        return 0;

    l = g_list_nth(l, inside - self->rate_per_minute);

    return *(gint64 *)l->data - cutoff + 1;
}

static gboolean
check_cycle(ClawtLoopGuard *self, ClawtMessage *message, GError **error)
{
    const gchar *room = clawt_message_get_room_id(message);
    g_autofree gchar *fingerprint = NULL;
    g_autofree gchar *near = NULL;
    GQueue *history;
    GList *l;
    gint64 now;
    gint64 cutoff;
    guint near_seen;

    if (self->cycle_window == 0 || self->cycle_seconds == 0 || room == NULL)
        return TRUE;

    /*
     * A person's explicit action is not a loop.  A routine's Run now
     * sends the routine's prompt, which is the same text every time by
     * construction, so a second press inside the window was refused as
     * the conversation "going in circles" -- and filed as a broken run.
     * Not recorded either: a later message from an agent repeating the
     * prompt has not repeated anything an agent said.
     */
    if (clawt_message_get_by_hand(message))
        return TRUE;

    /*
     * Nor is clawtilla's own wording.  "B cannot go on with task T until
     * you answer" goes out in B's name every time B waits, so the second
     * honest question read as B repeating itself and ended the exchange
     * (VENTURE #916).  The pair budget is what bounds these.
     */
    if (clawt_message_get_wait_question(message))
        return TRUE;

    now = g_get_monotonic_time();
    cutoff = now - (gint64)G_USEC_PER_SEC * (gint64)self->cycle_seconds;

    fingerprint = clawt_message_body_fingerprint(message);

    /*
     * Handing a task on is worded by clawtilla, and in the task's own room
     * it is the delegator who says it, so a task that went on twice for
     * the same reason was the delegator repeating itself: the second was
     * refused and the task stayed where it was, and a third ended the
     * room (#1033).  Each opens another round of having the task, and that
     * is what tells them apart.  The near match below still counts them,
     * so a task that is only passed back and forth stops.
     */
    if (clawt_message_get_brief(message) > 1) {
        gchar *round = g_strdup_printf("%s round %u", fingerprint,
                                       clawt_message_get_brief(message));

        g_free(fingerprint);
        fingerprint = round;
    }
    near = near_fingerprint(message);

    history = g_hash_table_lookup(self->recent, room);
    if (history == NULL) {
        history = g_queue_new();
        g_hash_table_insert(self->recent, g_strdup(room), history);
    }

    /*
     * Anything older than the window is not evidence of a loop, so it
     * goes before the search rather than being skipped inside it: a
     * queue nothing ever drops from is also a leak in a room that stays
     * below its count bound.  Oldest first, so this stops at the first
     * entry still inside.
     */
    while (!g_queue_is_empty(history)) {
        CycleEntry *oldest = g_queue_peek_head(history);

        if (oldest->at >= cutoff)
            break;

        cycle_entry_free(g_queue_pop_head(history));
    }

    /*
     * The near matches are counted on the way past, so the exact match
     * below still short-circuits: an exact repeat is the cheaper and the
     * more certain finding, and it is the one that ends the exchange.
     */
    near_seen = 0;

    for (l = history->head; l != NULL; l = l->next) {
        CycleEntry *entry = l->data;

        if (g_strcmp0(entry->fingerprint, fingerprint) != 0) {
            if (g_strcmp0(entry->near, near) != 0)
                continue;

            if (++near_seen < NEAR_REPEAT_LIMIT)
                continue;

            /*
             * The same message with different numbers in it, enough
             * times that counting is all that is happening.  Refused,
             * and the exchange is deliberately *not* ended -- see
             * near_fingerprint().
             */
            g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_LOOP_LIMIT,
                        "this is the %d'th message to '%s' in the last %u "
                        "seconds that differs from the one before it only "
                        "in the numbers in it. Counting up is not "
                        "progress; say what has actually changed, or stop "
                        "and report.",
                        NEAR_REPEAT_LIMIT + 1, room, self->cycle_seconds);

            return FALSE;
        }

        /*
         * This is the case the hop limit misses entirely: two agents
         * alternating the same two replies, each message a fresh chain with
         * a depth of one, for ever.
         *
         * The duration is named because the previous wording -- "already
         * been sent recently" -- was not something the reader could act
         * on, and because it was not true: there was no clock in this
         * function at all, so "recently" meant "within the last
         * cycle_window messages", which in a quiet room was hours. A
         * refusal that cannot be waited out is a refusal that gets
         * retried.
         */
        /*
         * The first repeat is refused and stops nothing.  One is not a
         * loop: an agent that got no answer asks again, and ending the
         * exchange for it stopped work nobody was looping on
         * (VENTURE #916).  The refusal says what the next one costs.
         */
        if (sender_is_peer(self, message) && !entry->refused) {
            entry->refused = TRUE;

            g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_LOOP_LIMIT,
                        "this exact message has already gone to '%s' "
                        "within the last %u seconds, so this copy was not "
                        "sent. Nothing has been stopped. "
                        "Do not send it again: that ends the exchange. If "
                        "you are waiting for an answer, end your turn and "
                        "it will reach you; if something has changed, say "
                        "what.", room, self->cycle_seconds);

            return FALSE;
        }

        /*
         * And this is where an exchange between agents *ends* rather
         * than being refused one more time.
         *
         * The sender was told and sent the same text again, so another
         * refusal would be advice it has just shown it does not take,
         * and every one of those turns is paid for.  A pair that will
         * not stop has to be stopped.
         *
         * Only between agents.  A person repeating themselves is a
         * person, and clawtilla does not end their conversation.
         */
        if (sender_is_peer(self, message)) {
            clawt_loop_guard_stall_room(self, room,
                                        CLAWT_STALL_REPEATED_MESSAGE,
                                        clawt_message_get_body(message));

            g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_LOOP_LIMIT,
                        "this exact message has already gone to '%s' "
                        "within the last %u seconds and a repeat of it was "
                        "already refused, so the exchange has "
                        "been ended rather than refused again -- each "
                        "refusal was costing a turn. Report what you have "
                        "to whoever asked for it; a person restarting the "
                        "conversation in '%s' is what reopens it.",
                        room, self->cycle_seconds, room);

            return FALSE;
        }

        g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_LOOP_LIMIT,
                    "this exact message has already been sent to '%s' "
                    "within the last %u seconds. The conversation is going "
                    "in circles; say something different, or wait for the "
                    "window to pass if the repetition is genuinely what you "
                    "mean.", room, self->cycle_seconds);
        return FALSE;
    }

    {
        CycleEntry *entry = g_new0(CycleEntry, 1);

        entry->fingerprint = g_steal_pointer(&fingerprint);
        entry->near = g_steal_pointer(&near);
        entry->at = now;
        g_queue_push_tail(history, entry);
    }

    /*
     * And the count bound stays, now purely as a memory bound: a busy
     * room must not accumulate a fingerprint per message for the whole
     * duration of the window.
     */
    while (g_queue_get_length(history) > self->cycle_window)
        cycle_entry_free(g_queue_pop_head(history));

    return TRUE;
}

gboolean
clawt_loop_guard_stall_room(ClawtLoopGuard   *self,
                            const gchar      *room_id,
                            ClawtStallReason  reason,
                            const gchar      *detail)
{
    Stall *stall;

    g_return_val_if_fail(CLAWT_IS_LOOP_GUARD(self), FALSE);

    if (room_id == NULL || reason == CLAWT_STALL_NONE)
        return FALSE;

    /*
     * The first reason is kept.  A room that stalled on a repeated
     * message and then hit the room budget while nobody was reading is
     * still a room that stalled on a repeated message, and overwriting
     * would leave the alert naming the consequence rather than the cause.
     */
    if (g_hash_table_lookup(self->stalls, room_id) != NULL)
        return FALSE;

    stall = g_new0(Stall, 1);
    stall->reason = reason;
    stall->detail = g_strdup(detail);

    g_hash_table_insert(self->stalls, g_strdup(room_id), stall);

    g_signal_emit(self, signals[SIGNAL_STALLED], 0, room_id, (guint)reason,
                  detail);

    return TRUE;
}

ClawtStallReason
clawt_loop_guard_get_stall_reason(ClawtLoopGuard *self, const gchar *room_id)
{
    Stall *stall;

    g_return_val_if_fail(CLAWT_IS_LOOP_GUARD(self), CLAWT_STALL_NONE);

    if (room_id == NULL)
        return CLAWT_STALL_NONE;

    stall = g_hash_table_lookup(self->stalls, room_id);

    return (stall != NULL) ? stall->reason : CLAWT_STALL_NONE;
}

const gchar *
clawt_loop_guard_get_stall_detail(ClawtLoopGuard *self, const gchar *room_id)
{
    Stall *stall;

    g_return_val_if_fail(CLAWT_IS_LOOP_GUARD(self), NULL);

    if (room_id == NULL)
        return NULL;

    stall = g_hash_table_lookup(self->stalls, room_id);

    return (stall != NULL) ? stall->detail : NULL;
}

gboolean
clawt_loop_guard_clear_stall(ClawtLoopGuard *self, const gchar *room_id)
{
    g_return_val_if_fail(CLAWT_IS_LOOP_GUARD(self), FALSE);

    if (room_id == NULL)
        return FALSE;

    /*
     * The fingerprints go too.  Leaving them would have the first
     * message after a person restarts the conversation matched against
     * whatever was going round before it, so restarting an exchange
     * would refuse the restart.
     */
    g_hash_table_remove(self->recent, room_id);

    return g_hash_table_remove(self->stalls, room_id);
}

/*
 * An exchange that has already been ended.
 *
 * First in the chain and by a long way the cheapest: it is the whole
 * point of stalling that the next message costs nothing.  A refusal from
 * one of the other four still arrives after the sender has taken a turn
 * to write the message, so a pair that will not stop is billed for every
 * refusal.
 *
 * A person writing into the room clears it.  Anything else would leave a
 * room permanently dead with no way back, and the person is precisely
 * who the stall was raised for.
 */
static gboolean
check_stall(ClawtLoopGuard *self, ClawtMessage *message, GError **error)
{
    const gchar *room = clawt_message_get_room_id(message);
    Stall *stall;

    if (room == NULL)
        return TRUE;

    stall = g_hash_table_lookup(self->stalls, room);

    if (stall == NULL)
        return TRUE;

    if (!sender_is_peer(self, message)) {
        clawt_loop_guard_clear_stall(self, room);
        return TRUE;
    }

    g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_LOOP_LIMIT,
                "this exchange was ended because it stopped making "
                "progress, and it stays ended until a person says "
                "something in '%s'. Do not try again; report what you "
                "have to whoever asked for it.", room);

    return FALSE;
}

/*
 * The task budget covers a task and everything under it.  The daemon
 * books each turn's spend on its task and on every ancestor
 * (clawt_daemon_tree_charge()), so a task's figure is its subtree's --
 * and the root's is the whole tree's, a superset of every figure under
 * it.  Checking the task and its root is therefore checking every
 * ancestor between them.  Before 0.65.2 only the task's own figure was
 * read, so a lead that handed out ten subtasks had ten budgets.
 */
static gboolean check_spent(ClawtLoopGuard *self, const gchar *sender_id,
                            const gchar *room_id, const gchar *task_id,
                            GError **error);

static gboolean
check_budget(ClawtLoopGuard *self, ClawtMessage *message, GError **error)
{
    const gchar *task_id = clawt_message_get_task_id(message);

    if (self->task_budget_usd <= 0.0 || task_id == NULL)
        return TRUE;

    /*
     * A restart is still reading back what this task (or the tree it is
     * in) had spent: there is no figure to hold an agent to yet, so its
     * message waits rather than being let through on a zero.  The read
     * is a worker's, and short; the agent is told to try again.
     *
     * Only an agent's own.  A person's, a routine's or a hand-over's is
     * checked against the figure as it stands: refusing those would fail
     * real work (a held task released in the window fails outright when
     * its hand-over is refused, and so does one handed back), and the
     * daemon sends the last two in the delegator's name, so the sender
     * does not tell them apart.  None of them is a turn -- the daemon
     * holds autostart until the read lands, the router holds every
     * delivery meanwhile (clawt_loop_guard_get_spend_pending()), and
     * each is checked again when it is delivered
     * (clawt_loop_guard_check_delivery()), against the figure that has
     * landed by then (VENTURE #311).
     */
    if (self->spend_pending != NULL && sender_is_peer(self, message) &&
        !clawt_message_get_redelivery(message) &&
        !clawt_message_get_hand_over(message)) {
        g_autofree gchar *pending_root = NULL;

        if (!g_hash_table_contains(self->spend_pending, task_id))
            pending_root = clawt_loop_guard_resolve_tree(self,
                clawt_message_get_sender_id(message),
                clawt_message_get_room_id(message), task_id);

        if (g_hash_table_contains(self->spend_pending, task_id) ||
            (pending_root != NULL &&
             g_hash_table_contains(self->spend_pending, pending_root))) {
            g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_LOOP_LIMIT,
                        "what this task has already spent is still being "
                        "read back after a restart, so its budget cannot be "
                        "checked yet. Try again in a moment.");
            return FALSE;
        }
    }

    return check_spent(self, clawt_message_get_sender_id(message),
                       clawt_message_get_room_id(message), task_id, error);
}

/*
 * Whether @task_id, or the tree it is in, has spent its budget -- the
 * figure as it stands.  Shared by the admission check above and the
 * delivery check (clawt_loop_guard_check_delivery()), so a message is
 * held to one rule at both ends.
 */
static gboolean
check_spent(ClawtLoopGuard *self, const gchar *sender_id,
            const gchar *room_id, const gchar *task_id, GError **error)
{
    g_autofree gchar *root = NULL;
    gdouble *spent;
    gdouble *tree_spent;

    spent = g_hash_table_lookup(self->task_spend, task_id);
    if (spent != NULL && *spent >= self->task_budget_usd) {
        g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_LOOP_LIMIT,
                    "this task has spent $%.2f, which is its budget of $%.2f. "
                    "Stop and report what you have.",
                    *spent, self->task_budget_usd);
        return FALSE;
    }

    root = clawt_loop_guard_resolve_tree(self, sender_id, room_id, task_id);
    if (root == NULL || g_strcmp0(root, task_id) == 0)
        return TRUE;

    tree_spent = g_hash_table_lookup(self->task_spend, root);
    if (tree_spent == NULL || *tree_spent < self->task_budget_usd)
        return TRUE;

    g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_LOOP_LIMIT,
                "the work this task is part of (task %s and everything under "
                "it) has spent $%.2f, which is its budget of $%.2f. "
                "Stop and report what you have.",
                root, *tree_spent, self->task_budget_usd);

    return FALSE;
}

/* ── The tree budget ───────────────────────────────────────────── */

void
clawt_loop_guard_set_tree_func(
	ClawtLoopGuard         *self,
	ClawtLoopGuardTreeFunc  func,
	gpointer                user_data,
	GDestroyNotify          notify
){
	g_return_if_fail(CLAWT_IS_LOOP_GUARD(self));

	if (self->tree_notify != NULL && self->tree_data != NULL)
		self->tree_notify(self->tree_data);

	self->tree_func = func;
	self->tree_data = user_data;
	self->tree_notify = notify;
}

void
clawt_loop_guard_set_tree_budget(
	ClawtLoopGuard *self,
	guint           budget
){
	g_return_if_fail(CLAWT_IS_LOOP_GUARD(self));

	self->tree_budget = budget;
}

guint
clawt_loop_guard_get_tree_budget(
	ClawtLoopGuard *self
){
	g_return_val_if_fail(CLAWT_IS_LOOP_GUARD(self), 0);

	return self->tree_budget;
}

gchar *
clawt_loop_guard_resolve_tree(
	ClawtLoopGuard *self,
	const gchar    *sender_id,
	const gchar    *room_id,
	const gchar    *task_id
){
	g_return_val_if_fail(CLAWT_IS_LOOP_GUARD(self), NULL);

	if (self->tree_func == NULL)
		return NULL;

	return self->tree_func(sender_id, room_id, task_id, self->tree_data);
}

guint
clawt_loop_guard_get_tree_count(
	ClawtLoopGuard *self,
	const gchar    *root_id
){
	TreeCount *tree;

	g_return_val_if_fail(CLAWT_IS_LOOP_GUARD(self), 0);

	if (root_id == NULL)
		return 0;

	tree = g_hash_table_lookup(self->trees, root_id);

	return (tree != NULL) ? tree->count : 0;
}

gboolean
clawt_loop_guard_tree_exhausted(
	ClawtLoopGuard *self,
	const gchar    *root_id
){
	g_return_val_if_fail(CLAWT_IS_LOOP_GUARD(self), FALSE);

	if (self->tree_budget == 0 || root_id == NULL)
		return FALSE;

	return clawt_loop_guard_get_tree_count(self, root_id) >=
	       self->tree_budget;
}

void
clawt_loop_guard_renew_tree(
	ClawtLoopGuard *self,
	const gchar    *root_id
){
	g_return_if_fail(CLAWT_IS_LOOP_GUARD(self));

	/*
	 * Removed rather than zeroed, so a fleet that runs for months does
	 * not keep an entry for every tree it ever had: a tree whose work
	 * all settled has nothing left to count.
	 */
	if (root_id != NULL)
		g_hash_table_remove(self->trees, root_id);
}

gchar *
clawt_loop_guard_tree_alert_text(
	const gchar *tree,
	guint        count,
	guint        limit
){
	return g_strdup_printf(
		"The task tree %s has sent %u request%s since anything in it last "
		"settled, which is its budget of %u "
		"(orchestration.tree_message_budget). Its agents can still answer "
		"and finish their own work, but cannot message each other again "
		"until a task in the tree settles.",
		(tree != NULL && *tree != '\0') ? tree : "(unnamed)",
		count, count == 1 ? "" : "s", limit);
}

/*
 * Whether @message is a *request*: something an agent chose to send
 * that asks for another agent's time.  An answer is not -- it closes an
 * exchange somebody else opened, and refusing it would strand the
 * delegator waiting on work that is finished -- and neither is anything
 * a person, a routine, a trigger or the daemon sent: the follow-up turn
 * a delegator is owed when its work settles starts with the daemon's
 * own notice, so it is never counted and never refused.
 */
static gboolean
is_request(ClawtLoopGuard *self, ClawtMessage *message)
{
	if (!sender_is_peer(self, message))
		return FALSE;

	return clawt_message_get_invites_reply(message) ||
	       clawt_message_get_one_way(message);
}

/* The tree @message would be counted against, or %NULL. */
static gchar *
message_tree(ClawtLoopGuard *self, ClawtMessage *message)
{
	const gchar *task_id = clawt_message_get_task_id(message);

	if (self->tree_budget == 0 || !is_request(self, message))
		return NULL;

	/*
	 * The task the message names, then the one the question was asked
	 * from, then -- in the resolver -- whatever the sender's turn in
	 * this room is working on.  A delegation names the child it
	 * created, whose root is the delegator's root, so a fan-out is
	 * counted against the tree it fans out of.
	 */
	if (task_id == NULL)
		task_id = clawt_message_get_request_task(message);

	return clawt_loop_guard_resolve_tree(self,
		clawt_message_get_sender_id(message),
		clawt_message_get_room_id(message), task_id);
}

static gboolean
check_tree(ClawtLoopGuard *self, const gchar *root, GError **error)
{
	guint count;

	if (root == NULL || !clawt_loop_guard_tree_exhausted(self, root))
		return TRUE;

	count = clawt_loop_guard_get_tree_count(self, root);

	/*
	 * What to do instead, not only no: a refusal that only says no is
	 * retried in a different shape.  The way out is the thing the budget
	 * wants -- finish something, so the tree settles and renews.
	 */
	g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_LOOP_LIMIT,
	            "the task tree this belongs to (%s) has sent %u requests "
	            "since anything in it last settled, which is its budget. "
	            "Do what you can with what you have, and report it or "
	            "complete your task -- the budget renews as soon as any "
	            "task in the tree settles.", root, count);

	return FALSE;
}

/* Counts one request against @root, and raises the alert at the limit. */
static void
count_tree(ClawtLoopGuard *self, const gchar *root)
{
	TreeCount *tree;

	if (root == NULL)
		return;

	tree = g_hash_table_lookup(self->trees, root);

	if (tree == NULL) {
		tree = g_new0(TreeCount, 1);
		g_hash_table_insert(self->trees, g_strdup(root), tree);
	}

	tree->count++;

	/*
	 * Once per exhaustion, at the moment the tools go away rather than
	 * at the first refusal: by then the tree has already stopped
	 * talking, and a person told only when an agent tried anyway would
	 * hear nothing about a tree that went quiet obediently.
	 */
	if (tree->count >= self->tree_budget && !tree->alerted) {
		tree->alerted = TRUE;
		g_signal_emit(self, signals[SIGNAL_TREE_EXHAUSTED], 0, root,
		              tree->count, self->tree_budget);
	}
}

/* ── The pair budget ───────────────────────────────────────────── */

void
clawt_loop_guard_set_pair_budget(
	ClawtLoopGuard *self,
	guint           budget,
	guint           quiet_seconds
){
	g_return_if_fail(CLAWT_IS_LOOP_GUARD(self));

	self->pair_budget = budget;
	self->pair_quiet_seconds = quiet_seconds;
}

guint
clawt_loop_guard_get_pair_budget(
	ClawtLoopGuard *self
){
	g_return_val_if_fail(CLAWT_IS_LOOP_GUARD(self), 0);

	return self->pair_budget;
}

/* The pair's key: the two ids in order, so a-to-b and b-to-a are one. */
static gchar *
pair_key(const gchar *a, const gchar *b)
{
	if (g_strcmp0(a, b) > 0) {
		const gchar *swap = a;

		a = b;
		b = swap;
	}

	return g_strdup_printf("%s\x1f%s", a, b);
}

/*
 * The pair's count, with a pair that has been quiet for long enough
 * started again first.  Quiet is the second way a count ends, and the
 * one that keeps this from being a trap: a fleet driven from somewhere
 * the daemon cannot see -- a Matrix room, a webhook -- never shows it a
 * person, and without this two agents that had ever done twelve rounds
 * of honest work could not talk again until somebody opened a chat.  A
 * loop is never quiet, so it does not get this; once it is stopped it
 * is quiet, and by then nothing is left running to start it again.
 */
static PairCount *
pair_lookup(ClawtLoopGuard *self, const gchar *a, const gchar *b)
{
	g_autofree gchar *key = NULL;
	PairCount *pair;

	if (a == NULL || b == NULL)
		return NULL;

	key = pair_key(a, b);
	pair = g_hash_table_lookup(self->pairs, key);

	if (pair != NULL && self->pair_quiet_seconds > 0 &&
		g_get_monotonic_time() - pair->last_at >
			(gint64)self->pair_quiet_seconds * G_USEC_PER_SEC) {
		g_hash_table_remove(self->pairs, key);
		return NULL;
	}

	return pair;
}

/* Whether @sender's turn @turn is the one the pair last counted. */
static gboolean
pair_same_turn(PairCount *pair, const gchar *sender, guint64 turn)
{
	return pair != NULL && turn != 0 && pair->last_turn == turn &&
	       g_strcmp0(pair->last_sender, sender) == 0;
}

guint
clawt_loop_guard_get_pair_count(
	ClawtLoopGuard *self,
	const gchar    *a,
	const gchar    *b
){
	PairCount *pair;

	g_return_val_if_fail(CLAWT_IS_LOOP_GUARD(self), 0);

	pair = pair_lookup(self, a, b);

	return (pair != NULL) ? pair->count : 0;
}

gboolean
clawt_loop_guard_check_pair(
	ClawtLoopGuard  *self,
	const gchar     *sender,
	const gchar     *peer,
	guint64          turn,
	GError         **error
){
	PairCount *pair;

	g_return_val_if_fail(CLAWT_IS_LOOP_GUARD(self), FALSE);

	if (self->pair_budget == 0 || sender == NULL || peer == NULL)
		return TRUE;

	pair = pair_lookup(self, sender, peer);

	/* More from a turn already counted is the same round. */
	if (pair == NULL || pair->count < self->pair_budget ||
		pair_same_turn(pair, sender, turn))
		return TRUE;

	/*
	 * What to do instead and what reopens it, because a refusal that
	 * only says no is retried in another shape: the way out is to stop
	 * and tell whoever asked.
	 */
	if (self->pair_quiet_seconds > 0)
		g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_LOOP_LIMIT,
		            "you and '%s' have sent each other %u rounds of "
		            "requests with no person in between, which is the "
		            "limit (orchestration.pair_message_budget). It stops "
		            "here: finish with what you have and say so to whoever "
		            "asked for it. It opens again when a person writes to "
		            "either of you, or after %u minutes with nothing "
		            "between you.",
		            peer, pair->count, self->pair_quiet_seconds / 60);
	else
		g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_LOOP_LIMIT,
		            "you and '%s' have sent each other %u rounds of "
		            "requests with no person in between, which is the "
		            "limit (orchestration.pair_message_budget). It stops "
		            "here: finish with what you have and say so to whoever "
		            "asked for it. It opens again when a person writes to "
		            "either of you.", peer, pair->count);

	return FALSE;
}

void
clawt_loop_guard_count_pair(
	ClawtLoopGuard *self,
	const gchar    *sender,
	const gchar    *peer,
	guint64         turn
){
	PairCount *pair;

	g_return_if_fail(CLAWT_IS_LOOP_GUARD(self));

	if (self->pair_budget == 0 || sender == NULL || peer == NULL)
		return;

	pair = pair_lookup(self, sender, peer);

	if (pair == NULL) {
		pair = g_new0(PairCount, 1);
		g_hash_table_insert(self->pairs, pair_key(sender, peer), pair);
	}

	pair->last_at = g_get_monotonic_time();

	if (pair_same_turn(pair, sender, turn))
		return;

	g_free(pair->last_sender);
	pair->last_sender = g_strdup(sender);
	pair->last_turn = turn;
	pair->count++;

	/* Once per exhaustion, when the pair stops, as the tree's is. */
	if (pair->count >= self->pair_budget && !pair->alerted) {
		pair->alerted = TRUE;
		g_signal_emit(self, signals[SIGNAL_PAIR_EXHAUSTED], 0, sender, peer,
		              pair->count, self->pair_budget);
	}
}

void
clawt_loop_guard_renew_pairs_of(
	ClawtLoopGuard *self,
	const gchar    *agent_id
){
	GHashTableIter iter;
	gpointer key;
	gsize length;

	g_return_if_fail(CLAWT_IS_LOOP_GUARD(self));

	if (agent_id == NULL)
		return;

	length = strlen(agent_id);
	g_hash_table_iter_init(&iter, self->pairs);

	while (g_hash_table_iter_next(&iter, &key, NULL)) {
		const gchar *name = key;
		const gchar *second = strchr(name, '\x1f');

		if ((strncmp(name, agent_id, length) == 0 && name[length] == '\x1f') ||
			(second != NULL && g_strcmp0(second + 1, agent_id) == 0))
			g_hash_table_iter_remove(&iter);
	}
}

void
clawt_loop_guard_age_pairs(
	ClawtLoopGuard *self,
	guint           seconds
){
	GHashTableIter iter;
	gpointer value;

	g_return_if_fail(CLAWT_IS_LOOP_GUARD(self));

	g_hash_table_iter_init(&iter, self->pairs);

	while (g_hash_table_iter_next(&iter, NULL, &value))
		((PairCount *)value)->last_at -= (gint64)seconds * G_USEC_PER_SEC;
}

gchar *
clawt_loop_guard_pair_alert_text(
	const gchar *first,
	const gchar *second,
	guint        count,
	guint        limit
){
	return g_strdup_printf(
		"%s and %s have sent each other %u round%s of requests with no "
		"person in between, which is the limit of %u "
		"(orchestration.pair_message_budget). They can still answer and "
		"finish their own work, but cannot ask each other anything more "
		"until you write to either of them, or they have been quiet for "
		"a while.",
		(first != NULL && *first != '\0') ? first : "(unnamed)",
		(second != NULL && *second != '\0') ? second : "(unnamed)",
		count, count == 1 ? "" : "s", limit);
}

gboolean
clawt_loop_guard_check(ClawtLoopGuard  *self,
                       ClawtMessage    *message,
                       GError         **error)
{
    return clawt_loop_guard_check_in_room(self, message, 0, TRUE, error);
}

gboolean
clawt_loop_guard_check_in_room(ClawtLoopGuard  *self,
                               ClawtMessage    *message,
                               guint            room_max_hops,
                               gboolean         reaches_anybody,
                               GError         **error)
{
    g_autofree gchar *root = NULL;

    g_return_val_if_fail(CLAWT_IS_LOOP_GUARD(self), FALSE);
    g_return_val_if_fail(message != NULL, FALSE);

    /*
     * The system's own messages pass unmeasured.  Every limit below is
     * about agent behaviour, and each one refuses a settle notice for
     * the wrong reason: the budget check would swallow the notice that
     * a task spent its budget, the stall check would swallow the notice
     * that an exchange was ended, and the rate window would count a
     * cancel cascade's notices against a sender that is not an agent.
     * They are bounded by what produces them -- one per task settle,
     * and a settle is one-shot -- not by this arithmetic.  Skipping the
     * stall check also means a notice does not *clear* a stall the way
     * a person speaking does: the room stays ended for the peers it was
     * ended against.
     */
    if (clawt_message_is_from_system(message))
        return TRUE;

    /*
     * Ordered cheapest first, and the ones with no side effects before the
     * ones that record.  A message refused on hops must not have consumed
     * part of its sender's rate allowance.
     *
     * The stall check is ahead of all four because it is the only one
     * that can be true of a room rather than of a message: once an
     * exchange has been ended there is nothing left to measure.
     */
    if (!check_stall(self, message, error))
        return FALSE;

    if (!check_hops(self, message, room_max_hops, error))
        return FALSE;

    if (!check_budget(self, message, error))
        return FALSE;

    /*
     * The last two are about *cost*, so a message that reaches nobody is
     * not measured by them.
     *
     * In a room that requires mentions most messages reach nobody by
     * design -- a member thinking out loud, agreeing, noting something.
     * The rate limit counts what a sender spends of other agents' time,
     * and the cycle detector ends an exchange between two of them: one
     * member writing "Acknowledged." twice inside cycle_seconds would
     * otherwise stall a whole standup over two remarks nobody received.
     *
     * The three above still run, and that is the half the caller used to
     * get wrong.  This was a `recipients->len > 0` test around the whole
     * predicate, which also skipped the stall check -- so a room that had
     * been ended went on accepting posts into its transcript, invisibly
     * -- and the hop check, so a message past max_hops that named nobody
     * was recorded instead of refused.  The rule is about which limits a
     * costless message escapes, so it belongs in the function that knows
     * what each limit is for.
     */
    if (!reaches_anybody)
        return TRUE;

    /*
     * Nor is work the daemon hands back in the original sender's name
     * (clawt_message_set_redelivery()): the tree budget, the rate and
     * the cycle window measure what a sender does, and this the sender
     * did not do.  Counted, it was the delegator's seventh message of
     * the minute when its workers were stopped together, and the task
     * failed (VENTURE #437).  It is bounded by the tasks that exist,
     * each handed back once per stop.  The stall, hop and budget checks
     * above still apply: a room a person ended stays ended, and a task
     * that spent its budget is not given more by being handed back.
     */
    if (clawt_message_get_redelivery(message))
        return TRUE;

    /*
     * The tree budget is about cost too -- a request is a turn somebody
     * else takes -- so it sits behind the same gate, and before the two
     * that record.  Resolved once: the check and the count must be
     * about the same tree.
     */
    root = message_tree(self, message);

    if (!check_tree(self, root, error))
        return FALSE;

    /*
     * Rate before cycle, because the cycle check records as a side
     * effect.  A message refused on rate used to have its fingerprint
     * written into the cycle window anyway, so re-sending that same text
     * later -- legitimately, after the throttle cleared -- was flagged as
     * going in circles.
     */
    if (!check_rate(self, message, error))
        return FALSE;

    if (!check_cycle(self, message, error))
        return FALSE;

    /*
     * Counted last, once the message is certain to go: a request refused
     * on rate or cycle has not cost anybody a turn.  One call is one
     * message here however many members it reaches, which is what makes
     * a post to a room of five one request rather than five.
     */
    count_tree(self, root);

    return TRUE;
}

void
clawt_loop_guard_record_spend(ClawtLoopGuard *self,
                              const gchar    *task_id,
                              gdouble         amount_usd)
{
    gdouble *spent;

    g_return_if_fail(CLAWT_IS_LOOP_GUARD(self));

    if (task_id == NULL)
        return;

    spent = g_hash_table_lookup(self->task_spend, task_id);

    if (spent == NULL) {
        spent = g_new0(gdouble, 1);
        g_hash_table_insert(self->task_spend, g_strdup(task_id), spent);
    }

    *spent += amount_usd;
}

void
clawt_loop_guard_set_spend_pending(ClawtLoopGuard *self, GHashTable *task_ids)
{
    GHashTableIter iter;
    gpointer key;

    g_return_if_fail(CLAWT_IS_LOOP_GUARD(self));

    g_clear_pointer(&self->spend_pending, g_hash_table_unref);

    if (task_ids == NULL || g_hash_table_size(task_ids) == 0)
        return;

    /* A copy: the caller's set is the reader's, and goes to a worker. */
    self->spend_pending = g_hash_table_new_full(g_str_hash, g_str_equal,
                                                g_free, NULL);
    g_hash_table_iter_init(&iter, task_ids);
    while (g_hash_table_iter_next(&iter, &key, NULL))
        g_hash_table_add(self->spend_pending, g_strdup(key));
}

gboolean
clawt_loop_guard_get_spend_pending(ClawtLoopGuard *self)
{
    g_return_val_if_fail(CLAWT_IS_LOOP_GUARD(self), FALSE);

    return self->spend_pending != NULL && self->task_budget_usd > 0.0;
}

gboolean
clawt_loop_guard_check_delivery(ClawtLoopGuard  *self,
                                const gchar     *sender_id,
                                const gchar     *room_id,
                                const gchar     *task_id,
                                GError         **error)
{
    g_return_val_if_fail(CLAWT_IS_LOOP_GUARD(self), FALSE);

    /* The system's own notices pass, as they do at admission. */
    if (g_strcmp0(sender_id, CLAWT_SYSTEM_SENDER) == 0)
        return TRUE;

    if (self->task_budget_usd <= 0.0 || task_id == NULL)
        return TRUE;

    return check_spent(self, sender_id, room_id, task_id, error);
}

gdouble
clawt_loop_guard_get_task_spend(ClawtLoopGuard *self, const gchar *task_id)
{
    gdouble *spent;

    g_return_val_if_fail(CLAWT_IS_LOOP_GUARD(self), 0.0);

    if (task_id == NULL)
        return 0.0;

    spent = g_hash_table_lookup(self->task_spend, task_id);

    return (spent != NULL) ? *spent : 0.0;
}

void
clawt_loop_guard_forget_task(ClawtLoopGuard *self, const gchar *task_id)
{
    g_return_if_fail(CLAWT_IS_LOOP_GUARD(self));

    if (task_id != NULL)
        g_hash_table_remove(self->task_spend, task_id);
}

void
clawt_loop_guard_reset(ClawtLoopGuard *self)
{
    g_return_if_fail(CLAWT_IS_LOOP_GUARD(self));

    g_hash_table_remove_all(self->rates);
    g_hash_table_remove_all(self->recent);
    g_hash_table_remove_all(self->task_spend);
    g_hash_table_remove_all(self->stalls);
    g_hash_table_remove_all(self->trees);
    g_hash_table_remove_all(self->pairs);
}

static void
clawt_loop_guard_finalize(GObject *object)
{
    ClawtLoopGuard *self = CLAWT_LOOP_GUARD(object);

    if (self->peer_notify != NULL && self->peer_data != NULL)
        self->peer_notify(self->peer_data);

    if (self->tree_notify != NULL && self->tree_data != NULL)
        self->tree_notify(self->tree_data);

    if (self->wait_notify != NULL && self->wait_data != NULL)
        self->wait_notify(self->wait_data);

    g_clear_pointer(&self->trees, g_hash_table_unref);
    g_clear_pointer(&self->pairs, g_hash_table_unref);
    g_clear_pointer(&self->rates, g_hash_table_unref);
    g_clear_pointer(&self->recent, g_hash_table_unref);
    g_clear_pointer(&self->task_spend, g_hash_table_unref);
    g_clear_pointer(&self->spend_pending, g_hash_table_unref);
    g_clear_pointer(&self->stalls, g_hash_table_unref);

    G_OBJECT_CLASS(clawt_loop_guard_parent_class)->finalize(object);
}

static void
clawt_loop_guard_class_init(ClawtLoopGuardClass *klass)
{
    G_OBJECT_CLASS(klass)->finalize = clawt_loop_guard_finalize;

    /**
     * ClawtLoopGuard::stalled:
     * @self: the guard
     * @room_id: the exchange that was ended
     * @reason: a #ClawtStallReason, as a guint
     * @detail: (nullable): what was repeating
     *
     * A signal rather than a callback: what to do about a stall -- move
     * the task, raise the alert, tell both clients -- belongs to the
     * daemon, and this object has to stay testable without one.
     */
    signals[SIGNAL_STALLED] =
        g_signal_new("stalled", CLAWT_TYPE_LOOP_GUARD, G_SIGNAL_RUN_LAST,
                     0, NULL, NULL, NULL, G_TYPE_NONE, 3,
                     G_TYPE_STRING, G_TYPE_UINT, G_TYPE_STRING);

    /**
     * ClawtLoopGuard::tree-exhausted:
     * @self: the guard
     * @root_id: the root task of the tree
     * @count: how many requests it has sent
     * @limit: the budget it reached
     *
     * Emitted once when a task tree reaches
     * `orchestration.tree_message_budget`, and not again until
     * clawt_loop_guard_renew_tree().  The daemon turns it into the
     * `task.tree_budget` alert, naming the tree.
     */
    signals[SIGNAL_TREE_EXHAUSTED] =
        g_signal_new("tree-exhausted", CLAWT_TYPE_LOOP_GUARD,
                     G_SIGNAL_RUN_LAST, 0, NULL, NULL, NULL, G_TYPE_NONE, 3,
                     G_TYPE_STRING, G_TYPE_UINT, G_TYPE_UINT);

    /**
     * ClawtLoopGuard::pair-exhausted:
     * @self: the guard
     * @sender: the agent whose request was the last one allowed
     * @peer: the agent it was sent to
     * @count: how many rounds the two have had
     * @limit: the budget they reached
     *
     * Emitted once when two agents reach
     * `orchestration.pair_message_budget`, and not again until the
     * pair's count has started over.  The daemon turns it into the
     * `crosstalk.pair_budget` alert.
     *
     * Since: 0.34
     */
    signals[SIGNAL_PAIR_EXHAUSTED] =
        g_signal_new("pair-exhausted", CLAWT_TYPE_LOOP_GUARD,
                     G_SIGNAL_RUN_LAST, 0, NULL, NULL, NULL, G_TYPE_NONE, 4,
                     G_TYPE_STRING, G_TYPE_STRING, G_TYPE_UINT, G_TYPE_UINT);
}

static void
clawt_loop_guard_init(ClawtLoopGuard *self)
{
    self->max_hops = 8;
    self->rate_per_minute = 30;
    self->cycle_window = 10;
    self->cycle_seconds = 300;
    self->task_budget_usd = 5.0;
    self->pair_budget = 12;
    self->pair_quiet_seconds = 30 * 60;

    self->rates = g_hash_table_new_full(g_str_hash, g_str_equal,
                                        g_free, rate_window_free);
    self->recent = g_hash_table_new_full(g_str_hash, g_str_equal,
                                         g_free, fingerprint_queue_free);
    self->task_spend = g_hash_table_new_full(g_str_hash, g_str_equal,
                                             g_free, g_free);
    self->stalls = g_hash_table_new_full(g_str_hash, g_str_equal,
                                         g_free, stall_free);
    self->trees = g_hash_table_new_full(g_str_hash, g_str_equal,
                                        g_free, g_free);
    self->pairs = g_hash_table_new_full(g_str_hash, g_str_equal,
                                        g_free, pair_count_free);
}
