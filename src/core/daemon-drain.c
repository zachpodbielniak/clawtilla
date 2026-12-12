/*
 * daemon-drain.c - Stopping without cutting the turns that are running
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * clawtillad used to quit the moment SIGTERM arrived, so every restart --
 * an upgrade, a config change that needs one, systemd stopping the user
 * session -- cut every turn in flight.  One November day had fourteen
 * restarts and twenty-nine tasks failed by them (VENTURE #230).  A drain
 * existed, but only on request: `clawtilla pause`, watch `draining` reach
 * zero, then restart.  The restart path did not use it.
 *
 * Now it does.  A stop request holds the whole fleet -- the same gate a
 * pause closes, set in memory only, so the next daemon does not start
 * held -- and quits when no agent is in a turn, or when
 * orchestration.restart_drain_seconds have passed.  At the cap the
 * operator is told which agents were cut; their turns are resumed or
 * rerun after the restart (daemon-replay.c), and a task left with
 * nothing carrying it is retried once (daemon-task.c).
 *
 * The drain is a state machine driven by the loop, never a wait:
 *
 *   RUNNING --request--> DRAINING --nothing busy--> quit
 *                            |  \
 *                            |   +--cap timeout--> notice, quit
 *                            +--second request / now--> quit
 *
 * "Nothing busy" is looked at again whenever an agent's activity or
 * state changes (clawt_daemon_drain_poke(), from the places that already
 * publish those), from an idle so the change has settled first.  The
 * loop keeps iterating the whole time, which is also what keeps the
 * systemd watchdog pinging: STOPPING=1 goes out when the drain begins,
 * and the pings carry on until the daemon really stops.
 */

#include "clawtilla.h"

#include "core/clawt-daemon.h"
#include "core/clawt-daemon-private.h"

#include <string.h>

/* Busy agents, by id, in the fleet's order; NULL when there are none. */
static GPtrArray *
busy_agents(
	ClawtDaemon *self
){
	GPtrArray *agents;
	GPtrArray *busy = NULL;
	guint i;

	if (self->agents == NULL)
		return NULL;

	/* transfer none: the manager's own list */
	agents = clawt_agent_manager_list(self->agents);

	for (i = 0; agents != NULL && i < agents->len; i++) {
		ClawtAgent *agent = g_ptr_array_index(agents, i);

		if (!clawt_agent_get_busy(agent))
			continue;

		if (busy == NULL)
			busy = g_ptr_array_new_with_free_func(g_free);
		g_ptr_array_add(busy, g_strdup(clawt_agent_get_id(agent)));
	}

	return busy;
}

/* Takes down both sources; the drain flag is the caller's. */
static void
drain_sources_clear(
	ClawtDaemon *self
){
	if (self->drain_cap != NULL) {
		g_source_destroy(self->drain_cap);
		g_clear_pointer(&self->drain_cap, g_source_unref);
	}

	if (self->drain_check != NULL) {
		g_source_destroy(self->drain_check);
		g_clear_pointer(&self->drain_check, g_source_unref);
	}
}

/* Ends the drain the one way it ends: by quitting the loop. */
static void
drain_finish(
	ClawtDaemon *self,
	const gchar *how
){
	gint64 waited = self->drain_started_at > 0
		? (g_get_monotonic_time() - self->drain_started_at) / G_USEC_PER_SEC
		: 0;

	g_message("daemon: stop drain over after %" G_GINT64_FORMAT " s (%s); "
	          "stopping", waited, how);

	drain_sources_clear(self);
	clawt_daemon_quit(self);
}

/*
 * The cap.  Says who was cut, as a notice the operator sees in every
 * client's list, before quitting: a drain that ran out is the one case
 * where the restart still costs turns, and the person who restarted
 * should hear which.
 */
static gboolean
on_drain_cap(
	gpointer user_data
){
	ClawtDaemon *self = user_data;
	g_autoptr(GPtrArray) busy = busy_agents(self);
	g_autofree gchar *names = NULL;
	g_autofree gchar *line = NULL;
	g_autoptr(ClawtEvent) event = NULL;

	g_clear_pointer(&self->drain_cap, g_source_unref);

	if (busy != NULL) {
		g_ptr_array_add(busy, NULL);
		names = g_strjoinv(", ", (gchar **)busy->pdata);
	}

	line = g_strdup_printf(
		"The daemon stopped after waiting %" G_GINT64_FORMAT " s for "
		"running turns to finish (orchestration.restart_drain_seconds); "
		"it cut %s. Those turns are resumed or rerun when it is back.",
		clawt_config_get_int(self->config,
		                     "orchestration.restart_drain_seconds"),
		names != NULL ? names : "nothing");

	g_message("daemon: %s", line);

	event = clawt_event_new("daemon.drain_timeout", "daemon");
	clawt_event_set_detail(event, "message", line);
	if (names != NULL)
		clawt_event_set_detail(event, "agents", names);
	clawt_event_bus_publish(self->bus, event);

	drain_finish(self, "the cap ran out");

	return G_SOURCE_REMOVE;
}

/* Looks again once a change has settled; quits when nobody is busy. */
static gboolean
on_drain_check(
	gpointer user_data
){
	ClawtDaemon *self = user_data;
	g_autoptr(GPtrArray) busy = NULL;

	g_clear_pointer(&self->drain_check, g_source_unref);

	if (!self->stop_draining)
		return G_SOURCE_REMOVE;

	busy = busy_agents(self);

	if (busy == NULL)
		drain_finish(self, "no turn was running");

	return G_SOURCE_REMOVE;
}

void
clawt_daemon_drain_poke(
	ClawtDaemon *self
){
	g_return_if_fail(CLAWT_IS_DAEMON(self));

	if (!self->stop_draining || self->drain_check != NULL)
		return;

	self->drain_check = g_idle_source_new();
	g_source_set_name(self->drain_check, "clawt-drain-check");
	g_source_set_callback(self->drain_check, on_drain_check, self, NULL);
	g_source_attach(self->drain_check, self->main_context);
}

gboolean
clawt_daemon_is_draining(
	ClawtDaemon *self
){
	g_return_val_if_fail(CLAWT_IS_DAEMON(self), FALSE);

	return self->stop_draining;
}

void
clawt_daemon_request_stop(
	ClawtDaemon *self,
	gboolean     now
){
	gint64 cap;

	g_return_if_fail(CLAWT_IS_DAEMON(self));

	/*
	 * A second request is the person saying "now": the first one is
	 * already draining, and asking again is the only way they have to
	 * say they would rather lose the turns than wait.
	 */
	if (now || self->stop_draining) {
		if (self->stop_draining)
			drain_finish(self, now ? "asked to stop now"
			                       : "asked to stop a second time");
		else
			clawt_daemon_quit(self);
		return;
	}

	cap = self->config != NULL
		? clawt_config_get_int(self->config,
		                       "orchestration.restart_drain_seconds")
		: 0;

	/* Never started, or told not to wait: the old behaviour. */
	if (!self->running || cap <= 0) {
		clawt_daemon_quit(self);
		return;
	}

	self->stop_draining = TRUE;
	self->drain_started_at = g_get_monotonic_time();

	/*
	 * The gate, on every runtime: nothing new is handed to any agent.
	 * In memory only -- the hold record on disk is the operator's, and
	 * writing this into it would bring the next daemon up held.
	 */
	clawt_daemon_hold_reapply(self);

	/*
	 * STOPPING=1 now, while the watchdog goes on pinging from the loop:
	 * systemd shows the service as deactivating and does not kill it as
	 * hung while it drains (VENTURE #211's watchdog).
	 */
	clawt_sd_notify_draining(self->sd_notify);

	{
		g_autoptr(GPtrArray) busy = busy_agents(self);

		g_message("daemon: stopping; waiting up to %" G_GINT64_FORMAT " s "
		          "for %u running turn(s) to finish (a second SIGTERM or "
		          "SIGINT stops at once)", cap,
		          busy != NULL ? busy->len : 0);
	}

	clawt_event_bus_emit(self->bus, "daemon.draining", NULL);

	/* Milliseconds: a seconds source is coalesced and can fire early. */
	self->drain_cap = g_timeout_source_new(
		(guint)MIN(cap * 1000, (gint64)G_MAXUINT));
	g_source_set_name(self->drain_cap, "clawt-drain-cap");
	g_source_set_callback(self->drain_cap, on_drain_cap, self, NULL);
	g_source_attach(self->drain_cap, self->main_context);

	/* Perhaps nobody is busy at all; that is decided on the loop too. */
	clawt_daemon_drain_poke(self);
}

void
clawt_daemon_drain_cancel(
	ClawtDaemon *self
){
	g_return_if_fail(CLAWT_IS_DAEMON(self));

	gboolean was = self->stop_draining;

	drain_sources_clear(self);
	self->stop_draining = FALSE;
	self->drain_started_at = 0;

	/*
	 * The gate comes off the runtimes with the flag: a runtime outlives
	 * a stop, and an embedded daemon started again would otherwise come
	 * up with every agent held by a drain that is over.
	 */
	if (was)
		clawt_daemon_hold_reapply(self);
}
