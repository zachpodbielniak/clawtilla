/*
 * clawt-roster.c - What a sidebar row says an agent is doing
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * See clawt-roster.h.  Every client's sidebar, the office view and the
 * CLI read an agent through these, so the rule and the words are written
 * once (VENTURE #198, #306).
 */

#include "clawtilla.h"
#include "task/clawt-roster.h"

#include <string.h>

/* The waiting mark's frames, in order; the empty one first. */
static const gchar *const roster_dots[CLAWT_ROSTER_DOTS_FRAMES] = {
	"", ".", "..", "...", "...."
};

/* ── Small readers over an agent object ───────────────────────────── */

/* A string member, or NULL when absent, null or not a string. */
static const gchar *
member_string(
	JsonObject  *object,
	const gchar *name
){
	JsonNode *node;

	if (object == NULL || !json_object_has_member(object, name))
		return NULL;

	node = json_object_get_member(object, name);

	if (node == NULL || JSON_NODE_TYPE(node) != JSON_NODE_VALUE ||
	    json_node_get_value_type(node) != G_TYPE_STRING)
		return NULL;

	return json_node_get_string(node);
}

/* A boolean member; FALSE when absent or not a boolean. */
static gboolean
member_bool(
	JsonObject  *object,
	const gchar *name
){
	JsonNode *node;

	if (object == NULL || !json_object_has_member(object, name))
		return FALSE;

	node = json_object_get_member(object, name);

	if (node == NULL || JSON_NODE_TYPE(node) != JSON_NODE_VALUE ||
	    json_node_get_value_type(node) != G_TYPE_BOOLEAN)
		return FALSE;

	return json_node_get_boolean(node);
}

/* An integer member; @fallback when absent or not an integer. */
static gint64
member_int(
	JsonObject  *object,
	const gchar *name,
	gint64       fallback
){
	JsonNode *node;

	if (object == NULL || !json_object_has_member(object, name))
		return fallback;

	node = json_object_get_member(object, name);

	if (node == NULL || JSON_NODE_TYPE(node) != JSON_NODE_VALUE ||
	    json_node_get_value_type(node) != G_TYPE_INT64)
		return fallback;

	return json_node_get_int(node);
}

/* ── The rule ─────────────────────────────────────────────────────── */

ClawtAgentActivity
clawt_roster_activity(
	gboolean turn_running,
	guint    waits_pending,
	guint    tasks_open
){
	/*
	 * A turn first: an agent in a turn is doing something now, and what
	 * it has in flight is a thing it will come back to.  That one order
	 * is what keeps working and waiting from both being true.
	 */
	if (turn_running)
		return CLAWT_AGENT_ACTIVITY_WORKING;

	/*
	 * Then work in flight: a wait it set (a gate running in its
	 * computer, a deploy) or a task it holds and has not finished.
	 * Either way it went quiet with something still open, which is not
	 * the same as having nothing to do.
	 */
	if (waits_pending > 0 || tasks_open > 0)
		return CLAWT_AGENT_ACTIVITY_WAITING;

	return CLAWT_AGENT_ACTIVITY_IDLE;
}

gchar *
clawt_roster_waiting_reason(
	guint        waits_pending,
	const gchar *wait_label,
	const gchar *task_id
){
	/*
	 * The wait first: it is the agent's own words for what it is waiting
	 * on, where an open task only says that something is unfinished.
	 */
	if (waits_pending > 0)
		return g_strdup_printf("wait: %s",
		                       (wait_label != NULL && *wait_label != '\0')
		                           ? wait_label : "something in the background");

	if (task_id != NULL && *task_id != '\0')
		return g_strdup_printf("task: %s", task_id);

	return NULL;
}

ClawtAgentActivity
clawt_roster_agent_activity(
	JsonObject *agent
){
	const gchar *activity;

	if (agent == NULL)
		return CLAWT_AGENT_ACTIVITY_IDLE;

	activity = member_string(agent, "activity");

	/* a turn wins, whichever member says so */
	if (member_bool(agent, "busy") || g_strcmp0(activity, "working") == 0)
		return CLAWT_AGENT_ACTIVITY_WORKING;

	/*
	 * `waiting` when the daemon says it (#198 #306).  A daemon from
	 * before it only had #71's nickname, which counted waits alone: a
	 * count of zero there is idle even if the nickname still says
	 * waiting.  With no count at all the nickname is all there is, and
	 * it is believed, as #71's web and CLI rows did.
	 */
	if (json_object_has_member(agent, "waiting"))
		return member_bool(agent, "waiting") ? CLAWT_AGENT_ACTIVITY_WAITING
		                                     : CLAWT_AGENT_ACTIVITY_IDLE;

	if (g_strcmp0(activity, "waiting") == 0 &&
	    (!json_object_has_member(agent, "waits_pending") ||
	     member_int(agent, "waits_pending", 0) > 0))
		return CLAWT_AGENT_ACTIVITY_WAITING;

	return CLAWT_AGENT_ACTIVITY_IDLE;
}

gchar *
clawt_roster_agent_reason(
	JsonObject *agent
){
	const gchar *reason = member_string(agent, "waiting_reason");
	gint64 pending;

	if (reason != NULL && *reason != '\0')
		return g_strdup(reason);

	/* a daemon from before `waiting_reason`: its wait, if it has one */
	pending = member_int(agent, "waits_pending", 0);

	if (pending <= 0)
		return NULL;

	return clawt_roster_waiting_reason((guint)pending,
	                                   member_string(agent, "wait_label"),
	                                   NULL);
}

gchar *
clawt_roster_waiting_tip(
	const gchar *reason,
	gint64       since,
	gint64       now
){
	g_autofree gchar *age = NULL;

	/* the age only when it is known, and never a negative one */
	if (since > 0)
		age = clawt_board_duration_label(MAX(now - since, 0));

	if (age != NULL && reason != NULL)
		return g_strdup_printf("waiting %s: %s", age, reason);

	if (age != NULL)
		return g_strdup_printf("waiting %s", age);

	if (reason != NULL)
		return g_strdup_printf("waiting: %s", reason);

	return g_strdup("waiting");
}

gchar *
clawt_roster_agent_tip(
	JsonObject *agent,
	gint64      now
){
	g_autofree gchar *reason = NULL;

	switch (clawt_roster_agent_activity(agent)) {
	case CLAWT_AGENT_ACTIVITY_WORKING:
		return g_strdup("taking a turn");
	case CLAWT_AGENT_ACTIVITY_WAITING:
		reason = clawt_roster_agent_reason(agent);
		return clawt_roster_waiting_tip(reason,
		                                member_int(agent, "waiting_since", 0),
		                                now);
	case CLAWT_AGENT_ACTIVITY_IDLE:
	default:
		return NULL;
	}
}

gchar *
clawt_roster_agent_waiting_label(
	JsonObject *agent,
	gint64      now
){
	g_autofree gchar *base = NULL;
	gint64 pending;
	gint64 since;

	if (clawt_roster_agent_activity(agent) != CLAWT_AGENT_ACTIVITY_WAITING)
		return NULL;

	pending = member_int(agent, "waits_pending", 0);
	since = member_int(agent, "waiting_since", 0);

	/* the wait's own words while one is pending; else the reason */
	if (pending > 0) {
		base = clawt_board_waiting_label(member_string(agent, "wait_label"),
		                                 since, now);
	} else {
		g_autofree gchar *reason = clawt_roster_agent_reason(agent);

		base = clawt_board_waiting_label(reason, since, now);
	}

	/* the label is the newest wait's: how many more are behind it */
	if (pending > 1)
		return g_strdup_printf("%s +%" G_GINT64_FORMAT, base, pending - 1);

	return g_steal_pointer(&base);
}

const gchar *
clawt_roster_dots_frame(
	guint tick
){
	return roster_dots[tick % CLAWT_ROSTER_DOTS_FRAMES];
}

gboolean
clawt_roster_any_waiting(
	JsonArray *agents
){
	guint i;

	for (i = 0; agents != NULL && i < json_array_get_length(agents); i++) {
		if (clawt_roster_agent_activity(
		        json_array_get_object_element(agents, i)) ==
		    CLAWT_AGENT_ACTIVITY_WAITING)
			return TRUE;
	}

	return FALSE;
}

void
clawt_roster_team_tally(
	JsonArray   *agents,
	const gchar *team_id,
	guint       *working,
	guint       *waiting
){
	const gchar *wanted = (team_id != NULL) ? team_id : "";
	guint i;

	g_return_if_fail(working != NULL && waiting != NULL);

	*working = 0;
	*waiting = 0;

	for (i = 0; agents != NULL && i < json_array_get_length(agents); i++) {
		JsonObject *agent = json_array_get_object_element(agents, i);
		const gchar *team;

		if (agent == NULL)
			continue;

		/* absent and empty are the same team, as clawt_team_tally() has it */
		team = member_string(agent, "team");

		if (g_strcmp0(team != NULL ? team : "", wanted) != 0)
			continue;

		switch (clawt_roster_agent_activity(agent)) {
		case CLAWT_AGENT_ACTIVITY_WORKING:
			(*working)++;
			break;
		case CLAWT_AGENT_ACTIVITY_WAITING:
			(*waiting)++;
			break;
		case CLAWT_AGENT_ACTIVITY_IDLE:
		default:
			break;
		}
	}
}

gchar *
clawt_roster_team_text(
	guint working,
	guint waiting
){
	if (working > 0 && waiting > 0)
		return g_strdup_printf("%u working, %u waiting", working, waiting);

	if (working > 0)
		return g_strdup_printf("%u working", working);

	if (waiting > 0)
		return g_strdup_printf("%u waiting", waiting);

	return NULL;
}

/* ── The ticker ───────────────────────────────────────────────────── */

struct _ClawtRosterTicker {
	GObject       parent_instance;

	guint         interval_ms;
	guint         frame;
	GSource      *source;
	GMainContext *context;   /* the one it was made for, or NULL */
	GMainContext *attached;  /* the one the running source is on */
};

G_DEFINE_FINAL_TYPE(ClawtRosterTicker, clawt_roster_ticker, G_TYPE_OBJECT)

enum {
	SIGNAL_TICK,
	N_SIGNALS
};

static guint ticker_signals[N_SIGNALS];

/*
 * One frame on.  No I/O and no daemon call: the frame counter moves and
 * the handlers redraw labels from it.
 */
static gboolean
on_ticker_timeout(
	gpointer user_data
){
	ClawtRosterTicker *self = CLAWT_ROSTER_TICKER(user_data);

	self->frame = (self->frame + 1) % CLAWT_ROSTER_DOTS_FRAMES;
	g_signal_emit(self, ticker_signals[SIGNAL_TICK], 0, self->frame);

	return G_SOURCE_CONTINUE;
}

/* Takes the timeout off its context, if it is on one. */
static void
ticker_stop(
	ClawtRosterTicker *self
){
	if (self->source == NULL)
		return;

	g_source_destroy(self->source);
	g_clear_pointer(&self->source, g_source_unref);
	g_clear_pointer(&self->attached, g_main_context_unref);
}

static void
clawt_roster_ticker_dispose(
	GObject *object
){
	ClawtRosterTicker *self = CLAWT_ROSTER_TICKER(object);

	ticker_stop(self);
	g_clear_pointer(&self->context, g_main_context_unref);

	G_OBJECT_CLASS(clawt_roster_ticker_parent_class)->dispose(object);
}

static void
clawt_roster_ticker_class_init(
	ClawtRosterTickerClass *klass
){
	G_OBJECT_CLASS(klass)->dispose = clawt_roster_ticker_dispose;

	/**
	 * ClawtRosterTicker::tick:
	 * @self: the ticker
	 * @frame: the new frame, 0 to %CLAWT_ROSTER_DOTS_FRAMES - 1
	 *
	 * A frame passed.  Redraw the dots labels from
	 * clawt_roster_dots_frame() of @frame, and nothing else.
	 */
	ticker_signals[SIGNAL_TICK] =
		g_signal_new("tick", CLAWT_TYPE_ROSTER_TICKER,
		             G_SIGNAL_RUN_LAST, 0, NULL, NULL, NULL,
		             G_TYPE_NONE, 1, G_TYPE_UINT);
}

static void
clawt_roster_ticker_init(
	ClawtRosterTicker *self
){
	self->interval_ms = CLAWT_ROSTER_DOTS_INTERVAL_MS;
}

ClawtRosterTicker *
clawt_roster_ticker_new(
	GMainContext *context,
	guint         interval_ms
){
	ClawtRosterTicker *self = g_object_new(CLAWT_TYPE_ROSTER_TICKER, NULL);

	if (context != NULL)
		self->context = g_main_context_ref(context);

	if (interval_ms > 0)
		self->interval_ms = interval_ms;

	return self;
}

void
clawt_roster_ticker_set_wanted(
	ClawtRosterTicker *self,
	gboolean           wanted
){
	g_return_if_fail(CLAWT_IS_ROSTER_TICKER(self));

	if (!wanted) {
		ticker_stop(self);
		return;
	}

	if (self->source != NULL)
		return;

	/*
	 * On the client's own context when it named one (the libregnum
	 * client runs its own), else the thread-default one, which is the
	 * main context for a client calling from its UI thread.  The source
	 * holds no reference to the ticker: dispose removes it first.
	 */
	self->frame = 0;
	self->attached = (self->context != NULL)
	                 ? g_main_context_ref(self->context)
	                 : g_main_context_ref_thread_default();
	self->source = g_timeout_source_new(self->interval_ms);
	g_source_set_callback(self->source, on_ticker_timeout, self, NULL);
	g_source_set_static_name(self->source, "clawt-roster-ticker");
	g_source_attach(self->source, self->attached);
}

gboolean
clawt_roster_ticker_is_running(
	ClawtRosterTicker *self
){
	g_return_val_if_fail(CLAWT_IS_ROSTER_TICKER(self), FALSE);

	return self->source != NULL;
}

guint
clawt_roster_ticker_get_frame(
	ClawtRosterTicker *self
){
	g_return_val_if_fail(CLAWT_IS_ROSTER_TICKER(self), 0);

	return self->frame;
}

const gchar *
clawt_roster_ticker_get_text(
	ClawtRosterTicker *self
){
	g_return_val_if_fail(CLAWT_IS_ROSTER_TICKER(self), "");

	return clawt_roster_dots_frame(self->frame);
}
