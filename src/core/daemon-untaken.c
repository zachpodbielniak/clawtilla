/*
 * daemon-untaken.c - Deliveries the agent never took (VENTURE #429)
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * A delivery is acknowledged when its frame reaches the agent's socket:
 * libreclaw has no frame for "received", and the first thing the daemon
 * hears of a message it took is the typing indicator of the turn it
 * starts.  So a frame written into a link that went before libreclaw
 * read it -- the channel's read timing out every fifteen seconds did
 * exactly that, VENTURE #429 -- was lost with nothing anywhere saying
 * so: the router had marked the agent working for its sender, the turn
 * record stayed open, the process lived on, and the agent sat "working"
 * until somebody restarted it.  Turn recovery (daemon-replay.c) runs
 * when a process ends, and this process had not.
 *
 * Two answers, one for each way it can be noticed:
 *
 *   - The link goes, or a new one replaces it: every delivery no turn
 *     has taken goes back to the mailbox (clawt_agent_return_untaken()),
 *     and the next link is handed it by the drain every new link gets.
 *     Only while no turn is running -- a delivery made mid-turn may be
 *     in libreclaw's queue, which survives a link, and would run twice.
 *   - The link stays up and still nothing takes it: once a delivery has
 *     waited orchestration.untaken_delivery_seconds for a turn, it is
 *     said once, as a `turn.untaken` event -- an error in every client's
 *     notification list and a line in the daemon log -- instead of the
 *     agent reading as working on it for ever.  Reported, not retried:
 *     with the link up, handing it over again could run it twice.
 *
 * No sweep.  One timer per agent with a delivery waiting, armed on
 * `mailbox.delivered` and re-armed only while something is still due.
 */

#include "clawtilla.h"
#include "core/clawt-daemon-private.h"

/* The budget's key, and how often a busy agent is asked again. */
#define UNTAKEN_KEY "orchestration.untaken_delivery_seconds"

/* The budget, in microseconds; 0 when the report is off. */
static gint64
untaken_budget_usec(
	ClawtDaemon *self
){
	gint64 seconds;

	if (self->untaken_budget_ms > 0)
		return (gint64)self->untaken_budget_ms * 1000;

	seconds = clawt_config_get_int(self->config, UNTAKEN_KEY);

	return seconds > 0 ? seconds * G_USEC_PER_SEC : 0;
}

/* One untaken delivery, said once. */
static void
report_untaken(
	ClawtDaemon *self,
	const gchar *agent_id,
	const gchar *room_id,
	gint64       budget_usec
){
	g_autoptr(ClawtEvent) event = NULL;
	g_autofree gchar *line = NULL;
	g_autofree gchar *where = NULL;
	ClawtAgent *agent = clawt_agent_manager_get(self->agents, agent_id);
	gint64 seconds = (budget_usec + G_USEC_PER_SEC - 1) / G_USEC_PER_SEC;
	gboolean linked = agent != NULL && clawt_agent_get_link(agent) != NULL;

	/*
	 * Says what is known and what to do: the message reached the socket
	 * and no turn took it, so the person who sent it is not going to get
	 * an answer by waiting.
	 */
	where = room_id != NULL && *room_id != '\0'
		? g_strdup_printf(" in %s", room_id) : g_strdup("");
	line = g_strdup_printf("%s was handed a message%s %" G_GINT64_FORMAT
		" s ago and has not started a turn on it%s. Restart the agent, or "
		"send it again.", agent_id, where, seconds,
		linked ? "" : " (its link is down)");

	/* the log line; the event is what every client shows */
	g_message("agent %s: %s", agent_id, line);

	if (self->bus == NULL)
		return;

	event = clawt_event_new("turn.untaken", agent_id);
	clawt_event_set_detail(event, "agent", agent_id);
	if (room_id != NULL && *room_id != '\0')
		clawt_event_set_detail(event, "room", room_id);
	clawt_event_set_detail_int(event, "seconds", seconds);
	clawt_event_set_detail(event, "message", line);
	clawt_event_bus_publish(self->bus, event);
}

static void arm_for(ClawtDaemon *self, const gchar *agent_id, gint64 delay_usec);

/* The table's value: the source taken down and our reference dropped. */
static void
source_drop(
	gpointer data
){
	g_source_destroy(data);
	g_source_unref(data);
}

typedef struct {
	ClawtDaemon *daemon;     /* not owned: the table dies with it */
	gchar       *agent_id;
} UntakenTimer;

static void
untaken_timer_free(
	gpointer data
){
	UntakenTimer *timer = data;

	g_free(timer->agent_id);
	g_free(timer);
}

/* An agent's timer: says what is overdue and waits for what is next. */
static gboolean
on_untaken_due(
	gpointer data
){
	UntakenTimer *timer = data;
	ClawtDaemon *self = timer->daemon;
	g_autofree gchar *agent_id = g_strdup(timer->agent_id);
	g_autoptr(GPtrArray) rooms = NULL;
	ClawtAgent *agent;
	gint64 budget = untaken_budget_usec(self);
	gint64 now = g_get_monotonic_time();
	gint64 next = 0;
	guint i;

	/* the source is going: forget it before anything re-arms one */
	g_hash_table_remove(self->untaken_timers, agent_id);

	agent = self->agents != NULL
		? clawt_agent_manager_get(self->agents, agent_id) : NULL;

	if (agent == NULL || budget == 0)
		return G_SOURCE_REMOVE;

	rooms = clawt_agent_take_untaken_overdue(agent, now, budget, &next);

	for (i = 0; i < rooms->len; i++)
		report_untaken(self, agent_id, g_ptr_array_index(rooms, i), budget);

	if (next > 0)
		arm_for(self, agent_id, MAX(next - now, 1000));

	return G_SOURCE_REMOVE;
}

/* Arms @agent_id's timer for @delay_usec unless one is already armed. */
static void
arm_for(
	ClawtDaemon *self,
	const gchar *agent_id,
	gint64       delay_usec
){
	UntakenTimer *timer;
	GSource *source;

	if (g_hash_table_contains(self->untaken_timers, agent_id))
		return;

	timer = g_new0(UntakenTimer, 1);
	timer->daemon = self;
	timer->agent_id = g_strdup(agent_id);

	/*
	 * Milliseconds, on the daemon's own context: a test's budget is a
	 * fraction of a second, and an ambient-context source would be
	 * dispatched by nobody in an embedded daemon.
	 */
	source = g_timeout_source_new((guint)MIN((delay_usec + 999) / 1000,
		(gint64)G_MAXUINT / 2));
	g_source_set_callback(source, on_untaken_due, timer, untaken_timer_free);
	g_source_attach(source, self->main_context);
	g_hash_table_insert(self->untaken_timers, g_strdup(agent_id), source);
}

static void
on_bus_event(
	ClawtEventBus *bus,
	ClawtEvent    *event,
	gpointer       user_data
){
	ClawtDaemon *self = user_data;
	const gchar *agent_id;
	gint64 budget;

	(void)bus;

	if (g_strcmp0(clawt_event_get_kind(event), "mailbox.delivered") != 0)
		return;

	agent_id = clawt_event_get_subject(event);
	budget = untaken_budget_usec(self);

	if (agent_id == NULL || budget == 0)
		return;

	arm_for(self, agent_id, budget);
}

guint
clawt_daemon_untaken_link_lost(
	ClawtDaemon *self,
	const gchar *agent_id
){
	ClawtAgent *agent;
	guint returned;

	g_return_val_if_fail(CLAWT_IS_DAEMON(self), 0);

	agent = (self->agents != NULL && agent_id != NULL)
		? clawt_agent_manager_get(self->agents, agent_id) : NULL;

	if (agent == NULL)
		return 0;

	returned = clawt_agent_return_untaken(agent);

	if (returned == 0)
		return 0;

	g_message("agent %s: its link went before it took %u delivered "
		"message%s; back in its queue for the next link", agent_id,
		returned, returned == 1 ? "" : "s");

	/* it is no longer working for the sender it lost the message of */
	clawt_daemon_activity_refresh(self, agent_id);

	return returned;
}

void
clawt_daemon_untaken_setup(
	ClawtDaemon *self
){
	g_return_if_fail(CLAWT_IS_DAEMON(self));

	if (self->untaken_timers == NULL)
		self->untaken_timers = g_hash_table_new_full(g_str_hash,
			g_str_equal, g_free, source_drop);

	if (self->bus != NULL && self->untaken_bus_handler == 0)
		self->untaken_bus_handler = g_signal_connect(self->bus, "event",
			G_CALLBACK(on_bus_event), self);
}

void
clawt_daemon_untaken_teardown(
	ClawtDaemon *self
){
	g_return_if_fail(CLAWT_IS_DAEMON(self));

	if (self->untaken_bus_handler != 0 && self->bus != NULL)
		g_signal_handler_disconnect(self->bus, self->untaken_bus_handler);
	self->untaken_bus_handler = 0;

	g_clear_pointer(&self->untaken_timers, g_hash_table_unref);
}

void
clawt_daemon_untaken_set_budget_ms(
	ClawtDaemon *self,
	guint        milliseconds
){
	g_return_if_fail(CLAWT_IS_DAEMON(self));

	self->untaken_budget_ms = milliseconds;
}
