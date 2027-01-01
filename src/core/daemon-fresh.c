/*
 * daemon-fresh.c - Fresh sessions, and when a session started
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * The router decides when an agent's session is dropped -- a new task
 * (agents.session.fresh_on_task) or a session past
 * agents.session.max_age_minutes (VENTURE #225) -- and holds the agent's
 * deliveries meanwhile.  This file is the daemon's side of both:
 *
 *   - the reset itself: the agent is stopped, its saved conversations
 *     are cleared, it is started again, and the router is told it may
 *     deliver (with the session brief) once that is over;
 *   - the session's start time, which the router notes at a session's
 *     first delivery and this keeps in `sessions/started-at`, so that a
 *     daemon restart -- which resumes the same session -- does not make
 *     an old session young.
 *
 * Every disk and database touch here runs on one worker thread
 * (self->session_io, a GThreadPool of one), never on the daemon's loop:
 * clearing the session rows opens the agent's SQLite database, and a
 * slow disk would otherwise stop every timer, request and delivery in
 * the fleet.  One thread, so the jobs run in the order they were asked
 * for -- a start time read at startup, written after a first turn, and
 * removed by a clear never overtake each other.  Each job owns what it
 * carries (a reference on the daemon, copies of the strings) and comes
 * back to the loop with clawt_store_writer_return(), where the router
 * is touched.  Not g_main_context_invoke_full(): on glib 2.88 that runs
 * the hand-back on the worker when the daemon's context is the global
 * default and nobody owns it (VENTURE #1153).
 */

#include "clawtilla.h"
#include "clawt-store-writer.h"

#include "core/clawt-daemon.h"
#include "core/clawt-daemon-private.h"
#include "agent/clawt-session-clear.h"

/* How long a stopping daemon waits for the disk to take session work. */
#define STOP_SESSIONS_WAIT_SECONDS (10)

typedef enum {
	SESSION_JOB_LOAD,    /* read the kept start time back */
	SESSION_JOB_KEEP,    /* keep a first turn's time, the older one winning */
	SESSION_JOB_CLEAR    /* drop the session: rows, sessions.yaml, start */
} SessionJobKind;

/*
 * One piece of disk work and what came of it.  Everything in it is owned
 * by the job: made on the loop, read and filled on the worker, read on
 * the loop again and freed there.
 */
typedef struct {
	SessionJobKind  kind;
	ClawtDaemon    *daemon;       /* a reference */
	gchar          *agent_id;
	gchar          *state_dir;
	gint64          started_at;   /* KEEP: the first turn's time */
	guint           generation;   /* LOAD/KEEP: the router's, when asked */
	gboolean        was_running;  /* CLEAR: start the agent again after */
	guint           delay_ms;     /* CLEAR: tests, a slow disk */

	/* Filled on the worker. */
	gint64          kept_at;      /* LOAD/KEEP: the start time on the disk */
	guint           cleared;      /* CLEAR: session rows removed */
	GError         *error;
} SessionJob;

static void
session_job_free(gpointer data)
{
	SessionJob *job = data;

	g_object_unref(job->daemon);
	g_free(job->agent_id);
	g_free(job->state_dir);
	g_clear_error(&job->error);
	g_free(job);
}

static SessionJob *
session_job_new(ClawtDaemon    *self,
                SessionJobKind  kind,
                const gchar    *agent_id)
{
	SessionJob *job = g_new0(SessionJob, 1);

	job->kind = kind;
	job->daemon = g_object_ref(self);
	job->agent_id = g_strdup(agent_id);
	job->state_dir = clawt_config_agent_state_dir(self->config, agent_id);

	return job;
}

/* ── Back on the loop ────────────────────────────────────────────── */

/*
 * A clear is over: say why the context went, start the agent again if
 * it was running, and let the router deliver -- the first delivery
 * opens with the session brief.  Called whether or not the clear worked:
 * an agent held forever because its disk failed would be worse than one
 * that resumes a session that was not fully cleared.
 */
static void
clear_done(ClawtDaemon *self, SessionJob *job)
{
	if (job->error != NULL)
		g_warning("agent %s: its session was not fully cleared for a fresh "
		          "one: %s", job->agent_id, job->error->message);
	else
		g_message("agent %s: fresh session (%u session row(s) cleared; "
		          "agents.session.fresh_on_task or max_age_minutes)",
		          job->agent_id, job->cleared);

	/*
	 * Started again the way the routine guard restarts an agent: its
	 * computer comes up on a worker, not under this loop, and a failure
	 * is logged there ("agent ... did not start").  The old fresh path
	 * used the synchronous clawt_daemon_start_agent(), which waited for
	 * the computer here.  Deliveries wait for the agent's link either
	 * way.  Not after the daemon itself stopped: nothing to start.
	 */
	if (job->was_running && self->running && self->agents != NULL &&
	    clawt_agent_manager_get(self->agents, job->agent_id) != NULL)
		clawt_daemon_start_agent_background(self, job->agent_id);

	if (self->router != NULL)
		clawt_mailbox_router_fresh_session_done(self->router, job->agent_id);
}

static gboolean
session_job_done(gpointer user_data)
{
	SessionJob *job = user_data;
	ClawtDaemon *self = job->daemon;

	self->session_jobs--;

	switch (job->kind) {
	case SESSION_JOB_LOAD:
	case SESSION_JOB_KEEP:
		/*
		 * What the disk holds goes back to the router, which takes it
		 * only for the session it was asked for and only if older than
		 * what it has.  A write that failed was logged on the worker;
		 * the router keeps its own time and the next restart resets
		 * the age, which is the safe direction.
		 */
		if (self->router != NULL && job->kept_at > 0)
			clawt_mailbox_router_restore_session_started(self->router,
				job->agent_id, job->kept_at, job->generation);
		break;

	case SESSION_JOB_CLEAR:
		clear_done(self, job);
		break;

	default:
		break;
	}

	return G_SOURCE_REMOVE;
}

/* ── On the worker ───────────────────────────────────────────────── */

static void
session_job_run(gpointer data, gpointer pool_data)
{
	SessionJob *job = data;

	(void)pool_data;

	switch (job->kind) {
	case SESSION_JOB_LOAD:
		job->kept_at = clawt_session_started_read(job->state_dir);
		break;

	case SESSION_JOB_KEEP:
		job->kept_at = clawt_session_started_keep(job->state_dir,
		                                          job->started_at,
		                                          &job->error);
		/*
		 * A state directory that went away meanwhile -- the agent was
		 * removed, or the fleet's directory torn down after a stop --
		 * is not a fault: there is no session left to date.  Anything
		 * else is, and the cost is said: the age restarts at the next
		 * daemon start.
		 */
		if (g_error_matches(job->error, G_FILE_ERROR, G_FILE_ERROR_NOENT))
			g_debug("agent %s: not keeping when its session started: %s",
			        job->agent_id, job->error->message);
		else if (job->error != NULL)
			g_warning("agent %s: could not keep when its session started "
			          "(its age restarts at the next daemon start): %s",
			          job->agent_id, job->error->message);
		break;

	case SESSION_JOB_CLEAR:
		/* A test's stand-in for a slow disk under the database. */
		if (job->delay_ms > 0)
			g_usleep((gulong)job->delay_ms * 1000);

		job->cleared = clawt_session_clear(job->state_dir, &job->error);
		break;

	default:
		break;
	}

	clawt_store_writer_return(job->daemon->main_context, session_job_done,
	                          job, session_job_free);
}

/*
 * Hands @job to the one session worker, made on first use.  It is never
 * refused: g_thread_pool_new() with one thread and exclusive FALSE only
 * fails for a bad argument, and push only fails when a thread cannot be
 * made -- in which case the job runs here rather than being lost, since
 * a lost CLEAR would hold the agent's deliveries forever.
 */
static void
session_job_push(ClawtDaemon *self, SessionJob *job)
{
	g_autoptr(GError) error = NULL;

	/* Answered in session_job_done(), on the loop, which counts it off. */
	self->session_jobs++;

	if (self->session_io == NULL)
		self->session_io = g_thread_pool_new(session_job_run, NULL, 1,
		                                     FALSE, NULL);

	if (self->session_io != NULL &&
	    g_thread_pool_push(self->session_io, job, &error))
		return;

	g_warning("session worker unavailable (%s); doing agent %s's session "
	          "work in place", error != NULL ? error->message : "no pool",
	          job->agent_id);
	session_job_run(job, NULL);
}

/* ── The reset ───────────────────────────────────────────────────── */

/*
 * A fresh session for an agent the router decided should have one: its
 * process is stopped, the session it would resume is cleared, and it is
 * started again.  The router has held its mailbox meanwhile, and opens
 * it again with a session brief once
 * clawt_mailbox_router_fresh_session_done() is called.
 *
 * Not clawt_daemon_stop_agent(), on purpose.  That one puts every task
 * the agent was working on back in its queue to be handed over again
 * at its next start (VENTURE #219) -- the task that asked for this
 * session among them; it also announces agent.stopped, which closes the
 * agent's browser and runs every plugin hook on a stop.  The agent is
 * not stopping: it is changing sessions, between turns, with its tasks
 * and its machine kept.  The usage database is kept too, so the spend
 * watermark stays valid.
 *
 * The stop is here, on the loop, because the process and its link are
 * the loop's; the clear is on the session worker, once the process has
 * gone.  Neither waits here (VENTURE #1023).
 */
typedef struct {
	ClawtDaemon *daemon;
	gchar       *agent_id;
	SessionJob  *clear;     /* until the process has gone */
} FreshSessionJob;

static void
fresh_session_job_free(gpointer data)
{
	FreshSessionJob *job = data;

	/*
	 * The idle counts as session work until it is gone: it has queued
	 * its clear by then (which counts itself), so the count never shows
	 * 0 between "drop this session" and the clear.
	 */
	job->daemon->session_jobs--;
	g_object_unref(job->daemon);
	g_free(job->agent_id);
	g_free(job);
}

/* Its process has gone, and with it what held the session's files. */
static void
on_fresh_session_stopped(GObject *source, GAsyncResult *result,
                         gpointer user_data)
{
	FreshSessionJob *fresh = user_data;
	ClawtDaemon *self = fresh->daemon;
	SessionJob *job = g_steal_pointer(&fresh->clear);

	clawt_agent_stop_finish(CLAWT_AGENT(source), result);
	self->stops_waiting--;

	/* Stopped by somebody meanwhile: it is not this that starts it. */
	if (self->stopping != NULL &&
	    g_hash_table_contains(self->stopping, fresh->agent_id))
		job->was_running = FALSE;

	session_job_push(self, job);
	fresh_session_job_free(fresh);
}

static gboolean
on_fresh_session_idle(gpointer user_data)
{
	FreshSessionJob *fresh = user_data;
	ClawtDaemon *self = fresh->daemon;
	ClawtAgent *agent = self->agents != NULL
	                    ? clawt_agent_manager_get(self->agents, fresh->agent_id)
	                    : NULL;
	SessionJob *job;
	gboolean up;

	if (agent == NULL || self->agents == NULL) {
		if (self->router != NULL)
			clawt_mailbox_router_fresh_session_done(self->router,
			                                        fresh->agent_id);
		return G_SOURCE_REMOVE;
	}

	job = session_job_new(self, SESSION_JOB_CLEAR, fresh->agent_id);
	up = clawt_agent_get_state(agent) != CLAWT_AGENT_STATE_STOPPED;

	/*
	 * One that is on its way down already is waited for like any other,
	 * and is not this one's to start again.  Asked here, because whoever
	 * is stopping it is told first, and has let go of it by the time
	 * on_fresh_session_stopped() could ask.
	 */
	job->was_running = up &&
		!(self->stopping != NULL &&
		  g_hash_table_contains(self->stopping, fresh->agent_id));
	job->delay_ms = self->fresh_clear_delay_ms;

	/* Stopped first: the process holds its session files and database. */
	if (up) {
		FreshSessionJob *waiting = g_new0(FreshSessionJob, 1);

		waiting->daemon = g_object_ref(self);
		waiting->agent_id = g_strdup(fresh->agent_id);
		waiting->clear = job;
		self->session_jobs++;
		self->stops_waiting++;

		clawt_daemon_agent_socket_close(self, fresh->agent_id);
		if (self->main_context != NULL)
			g_main_context_push_thread_default(self->main_context);
		clawt_agent_stop_async(agent, on_fresh_session_stopped, waiting);
		if (self->main_context != NULL)
			g_main_context_pop_thread_default(self->main_context);
		return G_SOURCE_REMOVE;
	}

	session_job_push(self, job);

	return G_SOURCE_REMOVE;
}

/*
 * Called from inside the router's drain, so the work is moved to an
 * idle: stopping a process and starting another under a drain that is
 * still walking the mailbox is not something to do in place.
 */
void
clawt_daemon_fresh_session(ClawtDaemon *self, const gchar *agent_id)
{
	FreshSessionJob *job;
	GSource *source;

	g_return_if_fail(CLAWT_IS_DAEMON(self));
	g_return_if_fail(agent_id != NULL);

	job = g_new0(FreshSessionJob, 1);
	source = g_idle_source_new();
	job->daemon = g_object_ref(self);
	job->agent_id = g_strdup(agent_id);
	self->session_jobs++;
	g_source_set_callback(source, on_fresh_session_idle, job,
	                      fresh_session_job_free);
	g_source_attach(source, self->main_context);
	g_source_unref(source);
}

static void
on_fresh_session_wanted(ClawtMailboxRouter *router, const gchar *agent_id,
                        gpointer user_data)
{
	(void)router;

	clawt_daemon_fresh_session(CLAWT_DAEMON(user_data), agent_id);
}

/* ── When a session started ──────────────────────────────────────── */

/* A session's first turn: kept on the disk, on the worker. */
static void
on_session_started(ClawtMailboxRouter *router,
                   const gchar        *agent_id,
                   gint64              started_at,
                   guint               generation,
                   gpointer            user_data)
{
	ClawtDaemon *self = CLAWT_DAEMON(user_data);
	SessionJob *job;

	(void)router;

	job = session_job_new(self, SESSION_JOB_KEEP, agent_id);
	job->started_at = started_at;
	job->generation = generation;
	session_job_push(self, job);
}

/*
 * A stop used to return with this work still on its worker, and the
 * process exits next: a session begun just before a restart lost its
 * start, so it was young again, and one being dropped was not, so the
 * agent went on with the conversation it had been taken out of.
 */
void
clawt_daemon_fresh_quiesce(ClawtDaemon *self)
{
	GMainContext *context;
	gint64 deadline;

	g_return_if_fail(CLAWT_IS_DAEMON(self));

	context = self->main_context != NULL
	          ? self->main_context : g_main_context_default();
	deadline = g_get_monotonic_time() +
	           STOP_SESSIONS_WAIT_SECONDS * G_USEC_PER_SEC;

	while (self->session_jobs > 0 && g_get_monotonic_time() < deadline) {
		if (!g_main_context_iteration(context, FALSE))
			g_usleep(1000);
	}

	if (self->session_jobs > 0)
		g_warning("stopping with session work unfinished after %d s: an "
		          "agent may resume a session that was being dropped, or "
		          "count its session's age from the next start",
		          STOP_SESSIONS_WAIT_SECONDS);
}

void
clawt_daemon_fresh_setup(ClawtDaemon *self)
{
	GPtrArray *agents;
	guint i;

	g_return_if_fail(CLAWT_IS_DAEMON(self));
	g_return_if_fail(self->router != NULL);

	clawt_mailbox_router_set_fresh_session_func(self->router,
	                                            on_fresh_session_wanted,
	                                            self);
	clawt_mailbox_router_set_session_start_func(self->router,
	                                            on_session_started, self);

	/*
	 * Every agent's kept start time, read back on the worker.  A first
	 * turn that beats the read is fine: the router keeps the older of
	 * the two whichever lands first, and the disk keeps the older too.
	 */
	agents = clawt_agent_manager_list(self->agents);

	for (i = 0; agents != NULL && i < agents->len; i++) {
		ClawtAgent *agent = g_ptr_array_index(agents, i);
		const gchar *agent_id = clawt_agent_get_id(agent);
		SessionJob *job = session_job_new(self, SESSION_JOB_LOAD, agent_id);

		job->generation =
			clawt_mailbox_router_get_session_generation(self->router,
			                                            agent_id);
		session_job_push(self, job);
	}
}
