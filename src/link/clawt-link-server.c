/*
 * clawt-link-server.c - Accepts agents dialling in
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 */

#include "clawtilla.h"
#include "link/clawt-link-server.h"
#include "clawt-descriptors.h"

#include <gio/gunixsocketaddress.h>
#include <glib/gstdio.h>
#include <errno.h>

/* Declared in clawt-link.c; internal to the link layer. */
void clawt_link_accept_identity(ClawtLink *self, const gchar *agent_id);

/*
 * How often keepalives go out, and how long silence is tolerated.
 *
 * An agent that has stopped answering is not merely quiet: its process may
 * be gone while the socket stays open, in which case messages routed to it
 * would vanish. The ping is what turns that into a detectable event.
 */
#define KEEPALIVE_INTERVAL_SECONDS 30
#define KEEPALIVE_DEADLINE_SECONDS 120

/*
 * How long a connection may go without saying who it is (VENTURE #828).
 *
 * Keepalives reach identified links only, so a connection that never
 * said hello used to be held in `pending` for as long as its peer kept
 * the socket open -- and the link socket is bound into every bwrap box.
 * A libreclaw child says hello in its first frame; thirty seconds is a
 * loaded machine's worth of slack.
 */
#define PENDING_HELLO_MS (30 * 1000)

/*
 * Where a reconnect stops being a reconnect.
 *
 * One connection displacing another is ordinary: an agent whose socket
 * dropped comes back, and its previous link may not have finished closing
 * yet.  A run of them in quick succession is not -- it is two live
 * processes serving one agent id, each taking the link from the other, so
 * that agent's messages go to whichever won most recently.
 *
 * Three inside a minute, because a genuine reconnect does not repeat: the
 * agent that came back has the link and keeps it.  The window matters as
 * much as the count -- an agent restarted three times over an afternoon
 * is healthy and must not be fenced for it.
 */
#define CONTEST_EVICTIONS      3
#define CONTEST_WINDOW_SECONDS 60

/*
 * What is remembered per agent id while it is being fought over.
 */
typedef struct {
    guint    count;      /* displacements inside the current window */
    gint64   opened;     /* monotonic seconds the window started */
    gboolean announced;  /* ::link-contested has been emitted for it */
} Eviction;

enum {
    SIGNAL_LINK_ADDED,
    SIGNAL_LINK_REMOVED,
    SIGNAL_MESSAGE,
    SIGNAL_TYPING,
    SIGNAL_STEP,
    SIGNAL_FAILOVER,
    SIGNAL_CHANNEL_TURN,
    SIGNAL_CHANNEL_WAITING,
    SIGNAL_STEERED,
    SIGNAL_DELTA,
    SIGNAL_CANCELLED,
    SIGNAL_REACTION,
    SIGNAL_SESSION_DROPPED,
    SIGNAL_SESSION_FORKED,
    SIGNAL_MATRIX_VERIFICATION,
    SIGNAL_MATRIX_VERIFY_RESULT,
    SIGNAL_MATRIX_TOOL_RESULT,
    SIGNAL_CALL,
    SIGNAL_LINK_CONTESTED,
    N_SIGNALS
};

static guint signals[N_SIGNALS];

struct _ClawtLinkServer {
    GObject parent_instance;

    gchar          *socket_path;
    GSocketService *service;

    GHashTable     *links;      /* agent_id -> ClawtLink (owned) */
    GHashTable     *evictions;  /* agent_id -> Eviction (owned) */

    /*
     * The agent whose link is being replaced right now, if any.
     *
     * Closing the incumbent runs on_link_closed() synchronously, and that
     * is where an agent's eviction record is forgotten -- correctly, when
     * the agent has actually gone away.  Without this the record would be
     * cleared by the very replacement that just added to it, and a
     * contest could never reach its threshold.
     */
    const gchar    *replacing;
    GPtrArray      *pending;    /* ClawtLink*, not yet identified */

    /*
     * Each pending link's deadline (ClawtLink* -> GSource*, owned), on
     * @context, removed with the link from @pending.
     */
    GHashTable     *pending_timers;
    guint           hello_timeout_ms;
    GMainContext   *context;

    ClawtLinkMediaHandler media_handler;
    gpointer              media_data;

    ClawtLinkAuthFunc auth_func;
    gpointer          auth_data;
    GDestroyNotify    auth_destroy;

    /*
     * Where the contest window's seconds come from.  NULL is the real
     * monotonic clock; a test supplies its own, because a window
     * measured in minutes cannot be reached by waiting and a test that
     * sleeps for it is a test that hangs.
     */
    ClawtLinkServerClockFunc clock;
    gpointer                 clock_data;
    GDestroyNotify           clock_notify;

    GSource *keepalive_source;
};

G_DEFINE_FINAL_TYPE(ClawtLinkServer, clawt_link_server, G_TYPE_OBJECT)

static void
on_link_message(ClawtLink   *link,
                const gchar *room_id,
                const gchar *body,
                const gchar *thread_id,
                gpointer     user_data)
{
    ClawtLinkServer *self = user_data;

    g_signal_emit(self, signals[SIGNAL_MESSAGE], 0,
                  clawt_link_get_agent_id(link), room_id, body, thread_id);
}

/*
 * Relays the agent's own typing indicator.
 *
 * libreclaw raises this the moment a turn starts and drops it when the
 * reply is posted, so it is the one signal that says "this agent is
 * working on it".  It was emitted by ClawtLink and connected by nobody,
 * which is why a client had no way to tell a thinking agent from a dead
 * one.
 */
static void
on_link_typing(ClawtLink   *link,
               const gchar *room_id,
               gboolean     typing,
               gpointer     user_data)
{
    ClawtLinkServer *self = user_data;

    g_signal_emit(self, signals[SIGNAL_TYPING], 0,
                  clawt_link_get_agent_id(link), room_id, typing);
}

/*
 * Relays one step of the turn the agent is running.
 *
 * The typing indicator says a turn is happening; this says what it is
 * doing.  Both come up the same link and neither is a message: nothing
 * downstream of here enqueues, routes or replies.
 */
static void
on_link_step(ClawtLink     *link,
             ClawtTurnStep *step,
             gpointer       user_data)
{
    ClawtLinkServer *self = user_data;

    (void)link;

    g_signal_emit(self, signals[SIGNAL_STEP], 0, step);
}

static void
on_link_failover(ClawtLink  *link,
                 JsonObject *payload,
                 gpointer    user_data)
{
    ClawtLinkServer *self = user_data;

    g_signal_emit(self, signals[SIGNAL_FAILOVER], 0,
                  clawt_link_get_agent_id(link), payload);
}

static void
on_link_channel_turn(ClawtLink   *link,
                     const gchar *turn_id,
                     const gchar *room_id,
                     const gchar *sender,
                     gpointer     user_data)
{
    ClawtLinkServer *self = user_data;

    g_signal_emit(self, signals[SIGNAL_CHANNEL_TURN], 0,
                  clawt_link_get_agent_id(link), turn_id, room_id, sender);
}

static void
on_link_channel_waiting(ClawtLink   *link,
                        const gchar *turn_id,
                        gpointer     user_data)
{
    ClawtLinkServer *self = user_data;

    g_signal_emit(self, signals[SIGNAL_CHANNEL_WAITING], 0,
                  clawt_link_get_agent_id(link), turn_id);
}

/* Relays what became of a steer, with the agent the link belongs to. */
static void
on_link_delta(ClawtLink   *link,
              const gchar *room_id,
              const gchar *message_id,
              const gchar *kind,
              gint         block,
              const gchar *text,
              gpointer     user_data)
{
    g_signal_emit(user_data, signals[SIGNAL_DELTA], 0,
                  clawt_link_get_agent_id(link), room_id, message_id, kind,
                  block, text);
}

static void
on_link_cancelled(ClawtLink   *link,
                  const gchar *id,
                  const gchar *room_id,
                  const gchar *message_id,
                  const gchar *outcome,
                  gpointer     user_data)
{
    g_signal_emit(user_data, signals[SIGNAL_CANCELLED], 0,
                  clawt_link_get_agent_id(link), id, room_id, message_id,
                  outcome);
}

static void
on_link_steered(ClawtLink   *link,
                const gchar *room_id,
                const gchar *message_id,
                const gchar *outcome,
                const gchar *reason,
                gboolean     asked,
                gpointer     user_data)
{
    ClawtLinkServer *self = user_data;

    g_signal_emit(self, signals[SIGNAL_STEERED], 0,
                  clawt_link_get_agent_id(link), room_id, message_id,
                  outcome, reason, asked);
}

/* Relays an agent's reaction, with the agent the link belongs to. */
static void
on_link_reaction(ClawtLink   *link,
                 const gchar *room_id,
                 const gchar *message_id,
                 const gchar *key,
                 gboolean     added,
                 gpointer     user_data)
{
    ClawtLinkServer *self = user_data;

    g_signal_emit(self, signals[SIGNAL_REACTION], 0,
                  clawt_link_get_agent_id(link), room_id, message_id, key,
                  added);
}

/* Relays one chat.session_dropped, with the agent the link belongs to. */
static void
on_link_session_dropped(ClawtLink   *link,
                        const gchar *envelope_id,
                        const gchar *session_key,
                        gboolean     dropped,
                        const gchar *reason,
                        const gchar *error_text,
                        gpointer     user_data)
{
    ClawtLinkServer *self = user_data;

    g_signal_emit(self, signals[SIGNAL_SESSION_DROPPED], 0,
                  clawt_link_get_agent_id(link), envelope_id, session_key,
                  dropped, reason, error_text);
}

/* Relays one chat.session_forked, with the agent the link belongs to. */
static void
on_link_session_forked(ClawtLink   *link,
                       const gchar *envelope_id,
                       const gchar *from_key,
                       const gchar *at_message,
                       const gchar *new_key,
                       const gchar *mode,
                       const gchar *reason,
                       const gchar *error_text,
                       gpointer     user_data)
{
    ClawtLinkServer *self = user_data;

    (void)from_key;
    (void)at_message;

    g_signal_emit(self, signals[SIGNAL_SESSION_FORKED], 0,
                  clawt_link_get_agent_id(link), envelope_id, new_key,
                  mode, reason, error_text);
}

/* Relays one matrix.verification, with the agent the link belongs to. */
static void
on_link_matrix_verification(ClawtLink  *link,
                            JsonObject *payload,
                            gpointer    user_data)
{
    ClawtLinkServer *self = user_data;

    g_signal_emit(self, signals[SIGNAL_MATRIX_VERIFICATION], 0,
                  clawt_link_get_agent_id(link), payload);
}

/* Relays one matrix.verify_result, with the agent the link belongs to. */
static void
on_link_matrix_verify_result(ClawtLink   *link,
                             const gchar *envelope_id,
                             JsonObject  *payload,
                             gpointer     user_data)
{
    ClawtLinkServer *self = user_data;

    g_signal_emit(self, signals[SIGNAL_MATRIX_VERIFY_RESULT], 0,
                  clawt_link_get_agent_id(link), envelope_id, payload);
}

/* Relays one matrix.tool_result, with the agent the link belongs to. */
static void
on_link_matrix_tool_result(ClawtLink   *link,
                           const gchar *envelope_id,
                           JsonObject  *payload,
                           gpointer     user_data)
{
    ClawtLinkServer *self = user_data;

    g_signal_emit(self, signals[SIGNAL_MATRIX_TOOL_RESULT], 0,
                  clawt_link_get_agent_id(link), envelope_id, payload);
}

/* Relays a ring or a call's state, with the agent the link belongs to. */
static void
on_link_call(ClawtLink   *link,
             const gchar *kind,
             JsonObject  *payload,
             gpointer     user_data)
{
    ClawtLinkServer *self = user_data;

    g_signal_emit(self, signals[SIGNAL_CALL], 0,
                  clawt_link_get_agent_id(link), kind, payload);
}

/*
 * Records that a live link for @agent_id is about to be displaced, and
 * answers whether the newcomer may have it.
 *
 * Returns: %TRUE to let the replacement proceed, %FALSE when the id is
 * contested and must be fenced instead.
 */
static gint64
monotonic_seconds(ClawtLinkServer *self)
{
    if (self->clock != NULL)
        return self->clock(self->clock_data);

    return g_get_monotonic_time() / G_USEC_PER_SEC;
}

/*
 * The record standing against @agent_id right now, or %NULL once its
 * window has passed.
 *
 * The window is applied here rather than only where evictions are
 * counted, because a contest ends by nothing happening: the losing
 * process goes away and no further hello arrives to reset anything.  A
 * record left at its final count then answered
 * clawt_link_server_is_contested() with TRUE for ever -- so an agent
 * that had been healthy for hours still read as contested to anything
 * that asked, while the fence itself had long since stopped refusing
 * anyone.  A stale yes is worse than no answer here: it describes a
 * second process that is not there, and sends whoever reads it looking
 * for one.
 */
static Eviction *
live_eviction(ClawtLinkServer *self, const gchar *agent_id)
{
    Eviction *record = g_hash_table_lookup(self->evictions, agent_id);

    if (record == NULL)
        return NULL;

    if (monotonic_seconds(self) - record->opened > CONTEST_WINDOW_SECONDS)
        return NULL;

    return record;
}

static gboolean
note_eviction(ClawtLinkServer *self, const gchar *agent_id)
{
    Eviction *record;
    gint64    now = monotonic_seconds(self);

    record = g_hash_table_lookup(self->evictions, agent_id);

    if (record == NULL) {
        record = g_new0(Eviction, 1);
        record->opened = now;
        g_hash_table_insert(self->evictions, g_strdup(agent_id), record);
    }

    /* A quiet minute ends the contest and starts the counting again. */
    if (now - record->opened > CONTEST_WINDOW_SECONDS) {
        record->count     = 0;
        record->opened    = now;
        record->announced = FALSE;
    }

    record->count++;

    if (record->count < CONTEST_EVICTIONS)
        return TRUE;

    /*
     * Once per window, not once per connection and not once ever.
     *
     * The incident this comes from flapped every five seconds for
     * forty-five minutes: a line per eviction would have buried the
     * fact in its own volume, and a single line at the start would have
     * scrolled away long before anybody looked.  Once per window is
     * about forty-five lines for that incident, and it keeps saying so
     * while it is still true -- which matters, because a contest is not
     * over until somebody ends the second process.
     *
     * It also means the fence is a rate limit rather than a ban.  A
     * rival that never gives up is let in twice per window and refused
     * for the rest of it, so delivery goes from alternating every few
     * seconds to twice a minute.  Deliberate: an incumbent whose process
     * has died in a way that never closed the socket must not be able to
     * lock its own replacement out for ever.
     */
    if (!record->announced) {
        record->announced = TRUE;

        g_warning("link server: '%s' has had its link taken %u times in "
                  "under %d seconds. That is two processes serving one "
                  "agent id, not one reconnecting, so further connections "
                  "claiming it are being refused and the current link is "
                  "being kept. Check for a second process against that "
                  "agent's config.yaml",
                  agent_id, record->count, CONTEST_WINDOW_SECONDS);

        g_signal_emit(self, signals[SIGNAL_LINK_CONTESTED], 0, agent_id);
    }

    return FALSE;
}

static void
forget_evictions(ClawtLinkServer *self, const gchar *agent_id)
{
    /*
     * Not while the record is being added to by a replacement in
     * progress -- see ClawtLinkServer.replacing.
     */
    if (self->replacing != NULL && g_strcmp0(self->replacing, agent_id) == 0)
        return;

    g_hash_table_remove(self->evictions, agent_id);
}

/*
 * Takes @link out of `pending`, with its deadline.  The deadline goes
 * first: dropping the array's reference may finalize the link.
 */
static void
pending_drop(ClawtLinkServer *self, ClawtLink *link)
{
    if (self->pending_timers != NULL)
        g_hash_table_remove(self->pending_timers, link);

    if (self->pending != NULL)
        g_ptr_array_remove(self->pending, link);
}

static void
on_link_closed(ClawtLink *link, gpointer user_data)
{
    ClawtLinkServer *self = user_data;
    const gchar *agent_id = clawt_link_get_agent_id(link);

    pending_drop(self, link);

    if (agent_id == NULL)
        return;

    /*
     * Only drop it from the table if it is still the current link for that
     * agent.  An agent that reconnected before its old connection finished
     * closing would otherwise have the new link removed by the old one's
     * teardown, and end up unreachable while appearing connected.
     */
    if (g_hash_table_lookup(self->links, agent_id) == link) {
        g_object_ref(link);
        g_hash_table_remove(self->links, agent_id);
        forget_evictions(self, agent_id);
        g_signal_emit(self, signals[SIGNAL_LINK_REMOVED], 0, agent_id);
        g_object_unref(link);
    }
}

static void
on_link_hello(ClawtLink   *link,
              const gchar *agent_id,
              const gchar *token,
              gpointer     user_data)
{
    ClawtLinkServer *self = user_data;
    g_autoptr(GError) error = NULL;
    ClawtLink *existing;

    if (self->auth_func != NULL &&
        !self->auth_func(agent_id, token, self->auth_data)) {
        g_info("link server: refused a connection claiming to be '%s'",
               agent_id);
        clawt_link_send_error(link, 403, "not authorised for that agent");
        clawt_link_close(link, "not authorised");
        return;
    }

    /*
     * A reconnect replaces the old link.  Keeping both would mean messages
     * going to whichever the table happened to hold, and the stale one
     * never noticing it had been superseded.
     *
     * Which is exactly what happened anyway when the displacement was
     * unconditional: two libreclaw processes on one agent's config each
     * took the link from the other roughly every five seconds for
     * forty-five minutes, delivery alternated between them, and the only
     * trace was a g_info per swap.  `agent list` read running and linked
     * throughout, because both halves of the flap are individually
     * normal.
     *
     * A single hello cannot tell the two apart -- same id, same token,
     * live incumbent -- so the pattern is what decides.  Below the
     * threshold this stays a reconnect and behaves as it always did.
     */
    existing = g_hash_table_lookup(self->links, agent_id);
    if (existing != NULL && existing != link) {
        if (!note_eviction(self, agent_id)) {
            clawt_link_send_error(link, 409,
                                  "that agent already has a live link; "
                                  "another process is serving it");
            clawt_link_close(link, "the agent id is contested");
            return;
        }

        /*
         * Still info, and deliberately: one reconnect is ordinary and
         * this line is correct about it.  What was missing is not a
         * louder version of this -- it is the line above, said once when
         * the reconnects stop looking like reconnects.
         */
        g_info("link server: '%s' reconnected; closing the previous link "
               "(%u in the last %d seconds)",
               agent_id,
               clawt_link_server_count_evictions(self, agent_id),
               CONTEST_WINDOW_SECONDS);

        self->replacing = agent_id;
        clawt_link_close(existing, "replaced by a newer connection");
        self->replacing = NULL;
    }

    clawt_link_accept_identity(link, agent_id);

    /* Referenced by the table first, so dropping it from pending is safe. */
    g_hash_table_insert(self->links, g_strdup(agent_id), g_object_ref(link));
    pending_drop(self, link);

    if (!clawt_link_send_welcome(link, &error)) {
        g_warning("link server: could not welcome '%s': %s",
                  agent_id, error->message);
        clawt_link_close(link, NULL);
        return;
    }

    g_info("link server: agent '%s' connected", agent_id);
    g_signal_emit(self, signals[SIGNAL_LINK_ADDED], 0, agent_id);
}

static void
pending_timer_free(gpointer data)
{
    GSource *timer = data;

    g_source_destroy(timer);
    g_source_unref(timer);
}

typedef struct {
    ClawtLinkServer *server;   /* unowned: the timer goes before it does */
    ClawtLink       *link;     /* unowned: held by `pending` meanwhile */
} PendingDeadline;

/* A connection that has not said who it is in time. */
static gboolean
on_pending_deadline(gpointer user_data)
{
    PendingDeadline *deadline = user_data;
    ClawtLinkServer *self = deadline->server;
    g_autoptr(ClawtLink) link = g_object_ref(deadline->link);

    g_hash_table_remove(self->pending_timers, link);

    g_info("link server: a connection said nothing that identified it "
           "within %u ms; closed", self->hello_timeout_ms);
    clawt_link_close(link, "no hello");

    /* A close that did not reach on_link_closed() still frees the slot. */
    pending_drop(self, link);

    return G_SOURCE_REMOVE;
}

static gboolean
on_incoming(GSocketService    *service,
            GSocketConnection *connection,
            GObject           *source,
            gpointer           user_data)
{
    ClawtLinkServer *self = user_data;
    ClawtLink *link;

    (void)service;
    (void)source;

    link = clawt_link_new(connection);

    g_signal_connect(link, "hello", G_CALLBACK(on_link_hello), self);
    g_signal_connect(link, "message", G_CALLBACK(on_link_message), self);
    g_signal_connect(link, "typing", G_CALLBACK(on_link_typing), self);
    g_signal_connect(link, "step", G_CALLBACK(on_link_step), self);
    g_signal_connect(link, "failover", G_CALLBACK(on_link_failover), self);
    g_signal_connect(link, "channel-turn", G_CALLBACK(on_link_channel_turn),
                     self);
    g_signal_connect(link, "channel-waiting",
                     G_CALLBACK(on_link_channel_waiting), self);
    g_signal_connect(link, "steered", G_CALLBACK(on_link_steered), self);
    g_signal_connect(link, "delta", G_CALLBACK(on_link_delta), self);
    g_signal_connect(link, "cancelled", G_CALLBACK(on_link_cancelled), self);
    g_signal_connect(link, "reaction", G_CALLBACK(on_link_reaction), self);
    g_signal_connect(link, "session-dropped",
                     G_CALLBACK(on_link_session_dropped), self);
    g_signal_connect(link, "session-forked",
                     G_CALLBACK(on_link_session_forked), self);
    g_signal_connect(link, "matrix-verification",
                     G_CALLBACK(on_link_matrix_verification), self);
    g_signal_connect(link, "matrix-verify-result",
                     G_CALLBACK(on_link_matrix_verify_result), self);
    g_signal_connect(link, "matrix-tool-result",
                     G_CALLBACK(on_link_matrix_tool_result), self);
    g_signal_connect(link, "call", G_CALLBACK(on_link_call), self);
    g_signal_connect(link, "closed", G_CALLBACK(on_link_closed), self);
    clawt_link_set_media_handler(link, self->media_handler, self->media_data);

    /*
     * Held in `pending` until it says who it is.  Without this the link is
     * unreferenced the moment this function returns and is finalized before
     * its first frame arrives.
     */
    g_ptr_array_add(self->pending, link);

    {
        PendingDeadline *deadline = g_new0(PendingDeadline, 1);
        GSource *timer = g_timeout_source_new(self->hello_timeout_ms);

        deadline->server = self;
        deadline->link = link;
        g_source_set_callback(timer, on_pending_deadline, deadline, g_free);
        g_source_attach(timer, self->context);
        g_hash_table_insert(self->pending_timers, link, timer);
    }

    clawt_link_start(link);

    return TRUE;
}

/*
 * Pings every link, and drops those that have gone quiet for too long.
 *
 * A socket can stay open long after the process behind it has stopped
 * responding, and messages routed to such an agent would simply vanish.
 */
static gboolean
on_keepalive(gpointer user_data)
{
    ClawtLinkServer *self = user_data;
    g_autoptr(GList) agents = g_hash_table_get_keys(self->links);
    GList *l;

    for (l = agents; l != NULL; l = l->next) {
        ClawtLink *link = g_hash_table_lookup(self->links, l->data);

        if (link == NULL)
            continue;

        if (clawt_link_seconds_since_seen(link) > KEEPALIVE_DEADLINE_SECONDS) {
            g_info("link server: '%s' stopped answering; closing its link",
                   (const gchar *)l->data);
            clawt_link_close(link, "no response to keepalives");
            continue;
        }

        clawt_link_ping(link);
    }

    return G_SOURCE_CONTINUE;
}

ClawtLinkServer *
clawt_link_server_new(const gchar *socket_path)
{
    ClawtLinkServer *self;

    g_return_val_if_fail(socket_path != NULL, NULL);

    self = g_object_new(CLAWT_TYPE_LINK_SERVER, NULL);
    self->socket_path = clawt_expand_path(socket_path);

    return self;
}

void
clawt_link_server_set_media_handler(ClawtLinkServer       *self,
                                    ClawtLinkMediaHandler  handler,
                                    gpointer               user_data)
{
    guint i;

    g_return_if_fail(CLAWT_IS_LINK_SERVER(self));

    self->media_handler = handler;
    self->media_data = user_data;
    /* One that has said nothing yet may still ask. */
    for (i = 0; self->pending != NULL && i < self->pending->len; i++)
        clawt_link_set_media_handler(g_ptr_array_index(self->pending, i),
                                     handler, user_data);
}

void
clawt_link_server_set_auth_func(ClawtLinkServer   *self,
                                ClawtLinkAuthFunc  func,
                                gpointer           user_data,
                                GDestroyNotify     destroy)
{
    g_return_if_fail(CLAWT_IS_LINK_SERVER(self));

    if (self->auth_destroy != NULL && self->auth_data != NULL)
        self->auth_destroy(self->auth_data);

    self->auth_func = func;
    self->auth_data = user_data;
    self->auth_destroy = destroy;
}

/*
 * Removes a socket left behind by a daemon that did not shut down cleanly.
 *
 * Only after checking that nothing is listening on it.  Unlinking a live
 * socket would leave the running daemon's agents connected to a path that
 * no longer exists, and silently steal every new connection from it -- two
 * daemons quietly fighting over one fleet.
 */
static gboolean
clear_stale_socket(const gchar *path, GError **error)
{
    g_autoptr(GSocketClient) client = NULL;
    g_autoptr(GSocketAddress) address = NULL;
    g_autoptr(GSocketConnection) probe = NULL;
    g_autoptr(GError) probe_error = NULL;

    if (!g_file_test(path, G_FILE_TEST_EXISTS))
        return TRUE;

    address = g_unix_socket_address_new(path);
    client = g_socket_client_new();
    probe = g_socket_client_connect(client, G_SOCKET_CONNECTABLE(address),
                                    NULL, &probe_error);

    if (probe != NULL) {
        g_io_stream_close(G_IO_STREAM(probe), NULL, NULL);
        g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_ALREADY_EXISTS,
                    "another clawtilla daemon is already listening on %s",
                    path);
        return FALSE;
    }

    if (g_unlink(path) != 0) {
        g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_FAILED,
                    "could not remove the stale socket %s: %s",
                    path, g_strerror(errno));
        return FALSE;
    }

    g_info("link server: removed a stale socket at %s", path);
    return TRUE;
}

gboolean
clawt_link_server_start(ClawtLinkServer *self, GError **error)
{
    g_autoptr(GSocketAddress) address = NULL;
    g_autofree gchar *dir = NULL;

    g_return_val_if_fail(CLAWT_IS_LINK_SERVER(self), FALSE);

    if (self->service != NULL)
        return TRUE;

    if (!clawt_check_socket_path(self->socket_path, error))
        return FALSE;

    dir = g_path_get_dirname(self->socket_path);
    if (!clawt_ensure_dir(dir, 0700, error))
        return FALSE;

    if (!clear_stale_socket(self->socket_path, error))
        return FALSE;

    self->service = clawt_accept_service_new();
    address = g_unix_socket_address_new(self->socket_path);

    if (!g_socket_listener_add_address(G_SOCKET_LISTENER(self->service),
                                       address, G_SOCKET_TYPE_STREAM,
                                       G_SOCKET_PROTOCOL_DEFAULT,
                                       NULL, NULL, error)) {
        g_clear_object(&self->service);
        g_prefix_error(error, "listening on %s: ", self->socket_path);
        return FALSE;
    }

    /*
     * 0600 on the socket itself.  Everything an agent may do -- read its
     * mail, message its peers, run commands on its computer -- goes through
     * here, so the file permissions are the outer gate and the token the
     * inner one.
     */
    if (g_chmod(self->socket_path, 0600) != 0) {
        g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_FAILED,
                    "could not restrict %s to the owner: %s",
                    self->socket_path, g_strerror(errno));
        clawt_link_server_stop(self);
        return FALSE;
    }

    /* Where the pending deadlines run: the context the service accepts on. */
    if (self->context == NULL)
        self->context = g_main_context_ref_thread_default();

    g_signal_connect(self->service, "incoming", G_CALLBACK(on_incoming), self);
    clawt_accept_start(self->service, TRUE);

    /*
     * Attached to the thread-default context, which for an embedded
     * daemon is the host's.  g_timeout_add_seconds() would put it on the
     * global default, where nothing iterates it -- so a link whose agent
     * had died was never pinged and never dropped, and messages routed to
     * it vanished while the agent still showed as connected.
     */
    self->keepalive_source = clawt_timeout_add_seconds(
        KEEPALIVE_INTERVAL_SECONDS, on_keepalive, self);

    g_info("link server: listening on %s", self->socket_path);

    return TRUE;
}

void
clawt_link_server_stop(ClawtLinkServer *self)
{
    g_autoptr(GList) agents = NULL;
    g_autoptr(GPtrArray) pending = NULL;
    GList *l;
    guint i;

    g_return_if_fail(CLAWT_IS_LINK_SERVER(self));

    if (self->keepalive_source != NULL) {
        g_source_destroy(self->keepalive_source);
        g_clear_pointer(&self->keepalive_source, g_source_unref);
    }

    if (self->service != NULL) {
        clawt_accept_stop(self->service);
        g_socket_listener_close(G_SOCKET_LISTENER(self->service));
        g_clear_object(&self->service);
    }

    /*
     * Told, not just dropped.  An agent that sees a bye knows the daemon
     * went away deliberately and can reconnect calmly, rather than treating
     * it as a crash.
     */
    agents = g_hash_table_get_keys(self->links);
    for (l = agents; l != NULL; l = l->next) {
        ClawtLink *link = g_hash_table_lookup(self->links, l->data);

        if (link != NULL)
            clawt_link_close(link, "the daemon is shutting down");
    }

    /*
     * Taken out of the server first.  Closing a link emits its "closed",
     * and that handler drops it from `pending`: walking the array itself
     * moved the next link into the slot just passed, so every other one
     * was never closed (VENTURE #1002).
     */
    pending = self->pending;
    self->pending = g_ptr_array_new_with_free_func(g_object_unref);
    g_hash_table_remove_all(self->pending_timers);
    for (i = 0; i < pending->len; i++)
        clawt_link_close(g_ptr_array_index(pending, i), NULL);

    g_hash_table_remove_all(self->links);

    if (self->socket_path != NULL)
        g_unlink(self->socket_path);
}

void
clawt_link_server_set_hello_timeout(ClawtLinkServer *self, guint timeout_ms)
{
    g_return_if_fail(CLAWT_IS_LINK_SERVER(self));

    self->hello_timeout_ms = (timeout_ms > 0) ? timeout_ms : PENDING_HELLO_MS;
}

void
clawt_link_server_set_clock(ClawtLinkServer          *self,
                            ClawtLinkServerClockFunc  clock,
                            gpointer                  user_data,
                            GDestroyNotify            notify)
{
    g_return_if_fail(CLAWT_IS_LINK_SERVER(self));

    if (self->clock_notify != NULL && self->clock_data != NULL)
        self->clock_notify(self->clock_data);

    self->clock        = clock;
    self->clock_data   = user_data;
    self->clock_notify = notify;
}

guint
clawt_link_server_count_evictions(ClawtLinkServer *self,
                                  const gchar     *agent_id)
{
    Eviction *record;

    g_return_val_if_fail(CLAWT_IS_LINK_SERVER(self), 0);
    g_return_val_if_fail(agent_id != NULL, 0);

    record = live_eviction(self, agent_id);

    return (record != NULL) ? record->count : 0;
}

gboolean
clawt_link_server_is_contested(ClawtLinkServer *self, const gchar *agent_id)
{
    Eviction *record;

    g_return_val_if_fail(CLAWT_IS_LINK_SERVER(self), FALSE);
    g_return_val_if_fail(agent_id != NULL, FALSE);

    record = live_eviction(self, agent_id);

    return record != NULL && record->count >= CONTEST_EVICTIONS;
}

ClawtLink *
clawt_link_server_get_link(ClawtLinkServer *self, const gchar *agent_id)
{
    g_return_val_if_fail(CLAWT_IS_LINK_SERVER(self), NULL);
    g_return_val_if_fail(agent_id != NULL, NULL);

    return g_hash_table_lookup(self->links, agent_id);
}

const gchar *
clawt_link_server_get_socket_path(ClawtLinkServer *self)
{
    g_return_val_if_fail(CLAWT_IS_LINK_SERVER(self), NULL);
    return self->socket_path;
}

guint
clawt_link_server_count_links(ClawtLinkServer *self)
{
    g_return_val_if_fail(CLAWT_IS_LINK_SERVER(self), 0);
    return g_hash_table_size(self->links);
}

static void
clawt_link_server_dispose(GObject *object)
{
    ClawtLinkServer *self = CLAWT_LINK_SERVER(object);

    clawt_link_server_stop(self);

    if (self->auth_destroy != NULL && self->auth_data != NULL) {
        self->auth_destroy(self->auth_data);
        self->auth_destroy = NULL;
        self->auth_data = NULL;
    }

    if (self->clock_notify != NULL && self->clock_data != NULL)
        self->clock_notify(self->clock_data);

    self->clock        = NULL;
    self->clock_data   = NULL;
    self->clock_notify = NULL;

    g_clear_pointer(&self->links, g_hash_table_unref);
    g_clear_pointer(&self->evictions, g_hash_table_unref);
    g_clear_pointer(&self->pending_timers, g_hash_table_unref);
    g_clear_pointer(&self->pending, g_ptr_array_unref);
    g_clear_pointer(&self->context, g_main_context_unref);

    G_OBJECT_CLASS(clawt_link_server_parent_class)->dispose(object);
}

static void
clawt_link_server_finalize(GObject *object)
{
    ClawtLinkServer *self = CLAWT_LINK_SERVER(object);

    g_clear_pointer(&self->socket_path, g_free);

    G_OBJECT_CLASS(clawt_link_server_parent_class)->finalize(object);
}

static void
clawt_link_server_class_init(ClawtLinkServerClass *klass)
{
    GObjectClass *object_class = G_OBJECT_CLASS(klass);

    object_class->dispose = clawt_link_server_dispose;
    object_class->finalize = clawt_link_server_finalize;

    /**
     * ClawtLinkServer::link-added:
     * @self: the server
     * @agent_id: the agent that connected
     */
    signals[SIGNAL_LINK_ADDED] =
        g_signal_new("link-added", CLAWT_TYPE_LINK_SERVER, G_SIGNAL_RUN_LAST,
                     0, NULL, NULL, NULL, G_TYPE_NONE, 1, G_TYPE_STRING);

    /**
     * ClawtLinkServer::link-removed:
     * @self: the server
     * @agent_id: the agent that went away
     */
    signals[SIGNAL_LINK_REMOVED] =
        g_signal_new("link-removed", CLAWT_TYPE_LINK_SERVER,
                     G_SIGNAL_RUN_LAST, 0, NULL, NULL, NULL,
                     G_TYPE_NONE, 1, G_TYPE_STRING);

    /**
     * ClawtLinkServer::message:
     * @self: the server
     * @agent_id: who sent it
     * @room_id: (nullable): the room
     * @body: the message
     * @thread_id: (nullable): the thread
     */
    signals[SIGNAL_MESSAGE] =
        g_signal_new("message", CLAWT_TYPE_LINK_SERVER, G_SIGNAL_RUN_LAST,
                     0, NULL, NULL, NULL, G_TYPE_NONE, 4,
                     G_TYPE_STRING, G_TYPE_STRING, G_TYPE_STRING,
                     G_TYPE_STRING);

    /**
     * ClawtLinkServer::typing:
     * @self: the server
     * @agent_id: the agent
     * @room_id: (nullable): the room the agent is composing in
     * @typing: %TRUE while a turn is in flight
     */
    signals[SIGNAL_TYPING] =
        g_signal_new("typing", CLAWT_TYPE_LINK_SERVER, G_SIGNAL_RUN_LAST,
                     0, NULL, NULL, NULL, G_TYPE_NONE, 3,
                     G_TYPE_STRING, G_TYPE_STRING, G_TYPE_BOOLEAN);

    /**
     * ClawtLinkServer::step:
     * @self: the server
     * @step: (type ClawtTurnStep): what the agent just did
     *
     * Emitted for each step of a running turn.  The step names its own
     * agent and room, so unlike ::typing this carries no separate id
     * arguments -- one object rather than four parameters that a later
     * field would have to become a fifth of.
     */
    signals[SIGNAL_STEP] =
        g_signal_new("step", CLAWT_TYPE_LINK_SERVER, G_SIGNAL_RUN_LAST,
                     0, NULL, NULL, NULL, G_TYPE_NONE, 1,
                     CLAWT_TYPE_TURN_STEP);

    /**
     * ClawtLinkServer::failover:
     * @self: the server
     * @agent_id: the agent
     * @payload: (type Json.Object): the `agent.failover` payload
     *
     * The agent moved to a fallback backend, or came back to its own
     * (see #ClawtLink::failover).
     */
    signals[SIGNAL_FAILOVER] =
        g_signal_new("failover", CLAWT_TYPE_LINK_SERVER, G_SIGNAL_RUN_LAST,
                     0, NULL, NULL, NULL, G_TYPE_NONE, 2,
                     G_TYPE_STRING, JSON_TYPE_OBJECT);

    /**
     * ClawtLinkServer::channel-turn:
     * @self: the server
     * @agent_id: the agent
     * @turn_id: the agent's own name for the turn
     * @room_id: (nullable): the room it runs in, or %NULL when it is over
     * @sender: (nullable): who wrote the message it answers
     *
     * A turn started on another channel of the agent's began or ended
     * (see #ClawtLink::channel-turn).
     *
     * Since: 0.110.4
     */
    signals[SIGNAL_CHANNEL_TURN] =
        g_signal_new("channel-turn", CLAWT_TYPE_LINK_SERVER,
                     G_SIGNAL_RUN_LAST, 0, NULL, NULL, NULL, G_TYPE_NONE, 4,
                     G_TYPE_STRING, G_TYPE_STRING, G_TYPE_STRING,
                     G_TYPE_STRING);

    /**
     * ClawtLinkServer::channel-waiting:
     * @self: the server
     * @agent_id: the agent
     * @turn_id: the agent's own name for the message, and for its turn
     *
     * A message from another channel of the agent's waits in it (see
     * #ClawtLink::channel-waiting).
     *
     * Since: 0.110.11
     */
    signals[SIGNAL_CHANNEL_WAITING] =
        g_signal_new("channel-waiting", CLAWT_TYPE_LINK_SERVER,
                     G_SIGNAL_RUN_LAST, 0, NULL, NULL, NULL, G_TYPE_NONE, 2,
                     G_TYPE_STRING, G_TYPE_STRING);

    /**
     * ClawtLinkServer::steered:
     * @self: the server
     * @agent_id: the agent
     * @room_id: (nullable): the room
     * @message_id: the daemon's id for the message
     * @outcome: "delivered", "indeterminate" or "refused"
     * @reason: (nullable): why it was refused
     * @asked: whether the agent's engine was asked
     *
     * See #ClawtLink::steered.  Since: 0.28.0
     */
    signals[SIGNAL_STEERED] =
        g_signal_new("steered", CLAWT_TYPE_LINK_SERVER, G_SIGNAL_RUN_LAST,
                     0, NULL, NULL, NULL, G_TYPE_NONE, 6,
                     G_TYPE_STRING, G_TYPE_STRING, G_TYPE_STRING,
                     G_TYPE_STRING, G_TYPE_STRING, G_TYPE_BOOLEAN);

    /**
     * ClawtLinkServer::delta:
     * @self: the server
     * @agent_id: the agent
     * @room_id: the room being answered
     * @message_id: the daemon's id for the message it answers
     * @kind: "text", "tool", "tool_end" or "retract"
     * @block: which block of the reply; 0 for a tool
     * @text: (nullable): the words, or the tool's name
     *
     * See #ClawtLink::delta.  Since: 0.107.0
     */
    signals[SIGNAL_DELTA] =
        g_signal_new("delta", CLAWT_TYPE_LINK_SERVER, G_SIGNAL_RUN_LAST,
                     0, NULL, NULL, NULL, G_TYPE_NONE, 6,
                     G_TYPE_STRING, G_TYPE_STRING, G_TYPE_STRING,
                     G_TYPE_STRING, G_TYPE_INT, G_TYPE_STRING);

    /**
     * ClawtLinkServer::cancelled:
     * @self: the server
     * @agent_id: the agent
     * @id: (nullable): the request
     * @room_id: the room
     * @message_id: (nullable): the message
     * @outcome: what became of its turn
     *
     * See #ClawtLink::cancelled.  Since: 0.107.0
     */
    signals[SIGNAL_CANCELLED] =
        g_signal_new("cancelled", CLAWT_TYPE_LINK_SERVER, G_SIGNAL_RUN_LAST,
                     0, NULL, NULL, NULL, G_TYPE_NONE, 5,
                     G_TYPE_STRING, G_TYPE_STRING, G_TYPE_STRING,
                     G_TYPE_STRING, G_TYPE_STRING);

    /**
     * ClawtLinkServer::reaction:
     * @self: the server
     * @agent_id: the agent that reacted
     * @room_id: the room
     * @message_id: the message
     * @key: the emoji
     * @added: %FALSE when taken back
     *
     * See #ClawtLink::reaction.  Since: 0.83.0
     */
    signals[SIGNAL_REACTION] =
        g_signal_new("reaction", CLAWT_TYPE_LINK_SERVER, G_SIGNAL_RUN_LAST,
                     0, NULL, NULL, NULL, G_TYPE_NONE, 5,
                     G_TYPE_STRING, G_TYPE_STRING, G_TYPE_STRING,
                     G_TYPE_STRING, G_TYPE_BOOLEAN);

    /**
     * ClawtLinkServer::session-dropped:
     * @self: the server
     * @agent_id: the agent
     * @envelope_id: the id of the chat.session_drop this answers
     * @session_key: the key the agent echoed
     * @dropped: whether a conversation was forgotten
     * @reason: (nullable): absent, busy, invalid, unsupported or failed
     * @error_text: (nullable): the error member
     *
     * See #ClawtLink::session-dropped.  Since: 0.82.0
     */
    signals[SIGNAL_SESSION_DROPPED] =
        g_signal_new("session-dropped", CLAWT_TYPE_LINK_SERVER,
                     G_SIGNAL_RUN_LAST, 0, NULL, NULL, NULL, G_TYPE_NONE, 6,
                     G_TYPE_STRING, G_TYPE_STRING, G_TYPE_STRING,
                     G_TYPE_BOOLEAN, G_TYPE_STRING, G_TYPE_STRING);

    /**
     * ClawtLinkServer::session-forked:
     * @self: the server
     * @agent_id: the agent
     * @envelope_id: the id of the chat.session_fork this answers
     * @new_key: (nullable): the new session's key, echoed
     * @mode: (nullable): native or unavailable
     * @reason: (nullable): why it is unavailable
     * @error_text: (nullable): the error member
     *
     * See #ClawtLink::session-forked.  Since: 0.82.0
     */
    signals[SIGNAL_SESSION_FORKED] =
        g_signal_new("session-forked", CLAWT_TYPE_LINK_SERVER,
                     G_SIGNAL_RUN_LAST, 0, NULL, NULL, NULL, G_TYPE_NONE, 6,
                     G_TYPE_STRING, G_TYPE_STRING, G_TYPE_STRING,
                     G_TYPE_STRING, G_TYPE_STRING, G_TYPE_STRING);

    /**
     * ClawtLinkServer::link-contested:
     * @self: the server
     * @agent_id: the agent whose link is being fought over
     *
     * Emitted once when connections claiming @agent_id have displaced
     * each other often enough, and fast enough, to be two live processes
     * rather than one reconnecting.  While contested the id is fenced:
     * further connections are refused and the incumbent keeps the link.
     *
     * The daemon publishes it as an ~agent.contested~ event rather than
     * moving the agent to ERROR: on the link that survived the fence the
     * agent answers normally, and marking it broken would stop delivery
     * to something that is working.  What is broken is a second process
     * outside it.
     *
     * It has to arrive on its own, because every other surface reports
     * such an agent as healthy -- it has a link, it is running, and its
     * messages go to whichever process last won.
     */
    /**
     * ClawtLinkServer::matrix-verification:
     * @self: the server
     * @agent_id: the agent
     * @payload: the frame's payload, borrowed for the emission
     *
     * See #ClawtLink::matrix-verification.  Since: 0.94.0
     */
    signals[SIGNAL_MATRIX_VERIFICATION] =
        g_signal_new("matrix-verification", CLAWT_TYPE_LINK_SERVER,
                     G_SIGNAL_RUN_LAST, 0, NULL, NULL, NULL, G_TYPE_NONE, 2,
                     G_TYPE_STRING,
                     JSON_TYPE_OBJECT | G_SIGNAL_TYPE_STATIC_SCOPE);

    /**
     * ClawtLinkServer::matrix-verify-result:
     * @self: the server
     * @agent_id: the agent
     * @envelope_id: the id of the matrix.verify this answers
     * @payload: the frame's payload, borrowed for the emission
     *
     * See #ClawtLink::matrix-verify-result.  Since: 0.94.0
     */
    signals[SIGNAL_MATRIX_VERIFY_RESULT] =
        g_signal_new("matrix-verify-result", CLAWT_TYPE_LINK_SERVER,
                     G_SIGNAL_RUN_LAST, 0, NULL, NULL, NULL, G_TYPE_NONE, 3,
                     G_TYPE_STRING, G_TYPE_STRING,
                     JSON_TYPE_OBJECT | G_SIGNAL_TYPE_STATIC_SCOPE);

    /**
     * ClawtLinkServer::matrix-tool-result:
     * @self: the server
     * @agent_id: the agent
     * @envelope_id: the id of the matrix.tool this answers
     * @payload: the frame's payload, borrowed for the emission
     *
     * See #ClawtLink::matrix-tool-result.  Since: 0.95.0
     */
    signals[SIGNAL_MATRIX_TOOL_RESULT] =
        g_signal_new("matrix-tool-result", CLAWT_TYPE_LINK_SERVER,
                     G_SIGNAL_RUN_LAST, 0, NULL, NULL, NULL, G_TYPE_NONE, 3,
                     G_TYPE_STRING, G_TYPE_STRING,
                     JSON_TYPE_OBJECT | G_SIGNAL_TYPE_STATIC_SCOPE);

    /**
     * ClawtLinkServer::call:
     * @self: the server
     * @agent_id: the agent
     * @kind: `ring` or `state`
     * @payload: the frame's payload, borrowed for the emission
     *
     * See #ClawtLink::call.  Since: 0.109.0
     */
    signals[SIGNAL_CALL] =
        g_signal_new("call", CLAWT_TYPE_LINK_SERVER,
                     G_SIGNAL_RUN_LAST, 0, NULL, NULL, NULL, G_TYPE_NONE, 3,
                     G_TYPE_STRING, G_TYPE_STRING,
                     JSON_TYPE_OBJECT | G_SIGNAL_TYPE_STATIC_SCOPE);

    signals[SIGNAL_LINK_CONTESTED] =
        g_signal_new("link-contested", CLAWT_TYPE_LINK_SERVER,
                     G_SIGNAL_RUN_LAST, 0, NULL, NULL, NULL,
                     G_TYPE_NONE, 1, G_TYPE_STRING);
}

static void
clawt_link_server_init(ClawtLinkServer *self)
{
    self->links = g_hash_table_new_full(g_str_hash, g_str_equal,
                                        g_free, g_object_unref);
    self->evictions = g_hash_table_new_full(g_str_hash, g_str_equal,
                                            g_free, g_free);
    self->pending = g_ptr_array_new_with_free_func(g_object_unref);
    self->pending_timers = g_hash_table_new_full(g_direct_hash,
                                                 g_direct_equal, NULL,
                                                 pending_timer_free);
    self->hello_timeout_ms = PENDING_HELLO_MS;
}
