/*
 * daemon-relaunch.c - Taking an agent down to bring it up again
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * agent.restart and agent.reset are each a stop and then a start, with a
 * reset's files in between, and none of it waits on the daemon's loop.
 * So a second one can arrive at any point of the first: two clients, or a
 * button pressed twice.  Run side by side they undid each other -- the
 * later one's new process was killed by the earlier one's stop, a start
 * was refused because the other was still stopping, a session was moved
 * aside under the process that had just been started on it.
 *
 * Here each agent has one at a time.  One that arrives while the last in
 * line has not yet started the agent, and would do the same, is that one:
 * both are answered with it.  Anything else waits its turn.  A stop of
 * the agent by anybody else is the last word: what is under way ends with
 * it down, and what waits does not happen.
 *
 * Whoever asked is always answered, a stopping daemon's included.
 */

#include "clawtilla.h"
#include "core/clawt-daemon-private.h"
#include "agent/clawt-session-clear.h"

#include <glib/gstdio.h>

typedef struct {
	ClawtDaemon *daemon;      /* owned */
	gchar       *agent_id;
	gboolean     reset;       /* else a restart */
	GPtrArray   *pending;     /* ClawtIpcPending, answered at the end */

	gboolean     answered;
	gboolean     starting;    /* nobody can join it any more */
	gboolean     called_off;  /* stopped by somebody else meanwhile */
	gboolean     was_running;
	gboolean     clearing;    /* its files are with the worker */

	/* A reset's, for its worker. */
	gchar       *sessions;
	gchar       *db_path;
	gchar       *aside;       /* set by the worker */
	guint        cleared;     /* set by the worker */
	guint        delay_ms;    /* tests: a slow disk */
} Relaunch;

static void relaunch_begin(Relaunch *relaunch);

static void
relaunch_clear(gpointer data)
{
	Relaunch *relaunch = data;

	g_clear_pointer(&relaunch->pending, g_ptr_array_unref);
	g_free(relaunch->agent_id);
	g_free(relaunch->sessions);
	g_free(relaunch->db_path);
	g_free(relaunch->aside);
	g_object_unref(relaunch->daemon);
}

static void
relaunch_unref(gpointer data)
{
	g_rc_box_release_full(data, relaunch_clear);
}

static Relaunch *
relaunch_new(ClawtDaemon *self, const gchar *agent_id, gboolean reset)
{
	Relaunch *relaunch = g_rc_box_new0(Relaunch);

	relaunch->daemon = g_object_ref(self);
	relaunch->agent_id = g_strdup(agent_id);
	relaunch->reset = reset;
	relaunch->pending = g_ptr_array_new();

	if (reset) {
		g_autofree gchar *state_dir = clawt_config_agent_state_dir(
			self->config, agent_id);

		relaunch->sessions = g_build_filename(state_dir, "sessions", NULL);
		relaunch->db_path = clawt_usage_database_path(state_dir);
		relaunch->delay_ms = self->reset_delay_ms;
	}

	return relaunch;
}

/* ── What is answered ────────────────────────────────────────────── */

static JsonNode *
relaunch_reply(Relaunch *relaunch, JsonNode *request, const GError *error)
{
	g_autoptr(JsonBuilder) builder = NULL;

	if (error != NULL)
		return clawt_ipc_error_new(request, error->code, error->message);

	if (!relaunch->reset)
		return clawt_ipc_response_new(request, NULL);

	builder = json_builder_new();
	json_builder_begin_object(builder);
	json_builder_set_member_name(builder, "sessions_cleared");
	json_builder_add_int_value(builder, relaunch->cleared);
	json_builder_set_member_name(builder, "moved");
	json_builder_add_string_value(builder, relaunch->aside != NULL
		? relaunch->aside : "");
	json_builder_set_member_name(builder, "restarted");
	json_builder_add_boolean_value(builder, relaunch->was_running &&
		!relaunch->called_off);
	json_builder_end_object(builder);

	return clawt_ipc_response_new(request, json_builder_get_root(builder));
}

/* Everybody who asked for it, once: later calls find nobody. */
static void
relaunch_answer(Relaunch *relaunch, const GError *error)
{
	g_autoptr(GPtrArray) pending = NULL;
	guint i;

	if (relaunch->answered)
		return;
	relaunch->answered = TRUE;
	pending = g_steal_pointer(&relaunch->pending);

	if (pending->len == 0 && error != NULL && relaunch->daemon->running)
		g_warning("agent %s: not restarted: %s", relaunch->agent_id,
			error->message);

	for (i = 0; i < pending->len; i++) {
		ClawtIpcPending *one = g_ptr_array_index(pending, i);

		clawt_ipc_pending_respond(one, relaunch_reply(relaunch,
			clawt_ipc_pending_get_request(one), error));
	}
}

static void
relaunch_refuse(Relaunch *relaunch, const gchar *format)
{
	g_autofree gchar *text = g_strdup_printf("%s %s", relaunch->agent_id,
		format);
	g_autoptr(GError) error = g_error_new_literal(CLAWT_ERROR,
		CLAWT_ERROR_AGENT_STATE, text);

	relaunch_answer(relaunch, error);
}

/* ── One after another ───────────────────────────────────────────── */

static GQueue *
relaunches_of(ClawtDaemon *self, const gchar *agent_id)
{
	return self->relaunches != NULL && agent_id != NULL
		? g_hash_table_lookup(self->relaunches, agent_id) : NULL;
}

/*
 * @relaunch, the first in line, is over: answered already, or it is now.
 * Safe to call again, as the release of a start that was dropped does.
 */
static void
relaunch_end(Relaunch *relaunch)
{
	g_autoptr(ClawtDaemon) self = g_object_ref(relaunch->daemon);
	g_autofree gchar *agent_id = g_strdup(relaunch->agent_id);
	GQueue *line = relaunches_of(self, agent_id);
	Relaunch *next;

	relaunch_refuse(relaunch, "was not started again: the daemon is "
		"stopping");

	if (line == NULL || g_queue_peek_head(line) != relaunch)
		return;

	g_queue_pop_head(line);
	next = g_queue_peek_head(line);
	if (next == NULL)
		g_hash_table_remove(self->relaunches, agent_id);

	relaunch_unref(relaunch);

	if (next != NULL)
		relaunch_begin(next);
	else
		clawt_daemon_start_the_waiting(self);
}

static void
line_free(gpointer data)
{
	g_queue_free_full(data, relaunch_unref);
}

/*
 * One more of them, joined to the last in line when that one has not
 * started the agent yet and would do the same.
 */
static void
relaunch_add(ClawtDaemon *self, const gchar *agent_id, gboolean reset,
             ClawtIpcPending *pending)
{
	GQueue *line = relaunches_of(self, agent_id);
	Relaunch *last = line != NULL ? g_queue_peek_tail(line) : NULL;

	if (last != NULL && last->reset == reset && !last->starting &&
		!last->called_off && !last->answered) {
		if (pending != NULL)
			g_ptr_array_add(last->pending, pending);
		return;
	}

	last = relaunch_new(self, agent_id, reset);
	if (pending != NULL)
		g_ptr_array_add(last->pending, pending);

	if (line != NULL) {
		g_queue_push_tail(line, last);
		return;
	}

	if (self->relaunches == NULL)
		self->relaunches = g_hash_table_new_full(g_str_hash, g_str_equal,
			g_free, line_free);
	line = g_queue_new();
	g_queue_push_tail(line, last);
	g_hash_table_insert(self->relaunches, g_strdup(agent_id), line);
	relaunch_begin(last);
}

void
clawt_daemon_relaunch_call_off(ClawtDaemon *self, const gchar *agent_id)
{
	GQueue *line;
	Relaunch *relaunch;

	g_return_if_fail(CLAWT_IS_DAEMON(self));

	line = relaunches_of(self, agent_id);
	if (line == NULL)
		return;

	((Relaunch *)g_queue_peek_head(line))->called_off = TRUE;

	while (g_queue_get_length(line) > 1) {
		relaunch = g_queue_pop_tail(line);
		relaunch_refuse(relaunch, "was stopped before its turn to be "
			"restarted came");
		relaunch_unref(relaunch);
	}
}

gboolean
clawt_daemon_relaunch_refusal(ClawtDaemon *self, const gchar *agent_id,
                              GError **error)
{
	GQueue *line;
	Relaunch *first;

	g_return_val_if_fail(CLAWT_IS_DAEMON(self), FALSE);

	line = relaunches_of(self, agent_id);
	first = line != NULL ? g_queue_peek_head(line) : NULL;
	if (first == NULL || first->starting)
		return FALSE;

	g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_AGENT_STATE,
		"%s is being %s; try again once that is done", agent_id,
		first->reset ? "reset" : "restarted");
	return TRUE;
}

gboolean
clawt_daemon_relaunch_holds_machine(ClawtDaemon *self, const gchar *agent_id)
{
	GQueue *line;
	Relaunch *first;

	g_return_val_if_fail(CLAWT_IS_DAEMON(self), FALSE);

	line = relaunches_of(self, agent_id);
	first = line != NULL ? g_queue_peek_head(line) : NULL;
	return first != NULL && first->clearing && first->was_running;
}

void
clawt_daemon_relaunch_teardown(ClawtDaemon *self)
{
	GHashTableIter iter;
	gpointer line;

	g_return_if_fail(CLAWT_IS_DAEMON(self));

	if (self->relaunches == NULL)
		return;

	/*
	 * Answered, not removed: the first of each line is with a stop, a
	 * worker or a start, and ends itself when that lets go of it.
	 */
	g_hash_table_iter_init(&iter, self->relaunches);
	while (g_hash_table_iter_next(&iter, NULL, &line)) {
		Relaunch *relaunch;

		while (g_queue_get_length(line) > 1) {
			relaunch = g_queue_pop_tail(line);
			relaunch_refuse(relaunch, "was not restarted: the daemon is "
				"stopping");
			relaunch_unref(relaunch);
		}

		relaunch = g_queue_peek_head(line);
		if (relaunch != NULL)
			relaunch_refuse(relaunch, "was not started again: the daemon "
				"is stopping");
	}
}

/* ── A reset's files (VENTURE #244) ──────────────────────────────── */

/*
 * The sessions moved aside and their rows cleared.  Disk only, and
 * nothing of the daemon's: run on a worker thread, or in-process waited
 * for.
 */
static void
reset_files(Relaunch *relaunch)
{
	if (relaunch->delay_ms > 0)
		g_usleep((gulong)relaunch->delay_ms * 1000);

	/*
	 * The tags still queued for this agent's ledger are written first,
	 * into the ledger they describe.  The ledger is renamed with the
	 * directory below, and its writer reopens a ledger by path: a tag
	 * queued before the rename and written after it landed in the new
	 * sessions' ledger, whose row ids start again at 1, so the next
	 * turn inherited the old turn's label and the old row stayed
	 * untagged (VENTURE #907).  On this worker, so the wait holds no
	 * loop.
	 */
	clawt_usage_ledger_flush();

	/*
	 * Moved aside rather than deleted. A reset is what you reach for
	 * when something is wedged, which is exactly when you might want
	 * to look at what it was doing.
	 */
	if (g_file_test(relaunch->sessions, G_FILE_TEST_IS_DIR)) {
		relaunch->aside = g_strdup_printf("%s.reset-%" G_GINT64_FORMAT,
			relaunch->sessions, g_get_real_time() / G_USEC_PER_SEC);

		if (g_rename(relaunch->sessions, relaunch->aside) != 0) {
			g_clear_pointer(&relaunch->aside, g_free);
		} else {
			g_autoptr(GError) error = NULL;

			/* Its rows' labels go with them, wherever the two are kept. */
			if (!clawt_agent_store_ledger_follow(relaunch->sessions,
			                                     relaunch->aside, &error))
				g_warning("agent %s: its usage labels did not go with its "
				          "sessions: %s", relaunch->agent_id,
				          error->message);
		}
	}

	/*
	 * And the database rows, because libreclaw restores a session from
	 * either place -- clearing only the files leaves the agent resuming
	 * the same CLI session from sqlite and looking like the reset did
	 * nothing.  Through libreclaw's own API rather than by opening its
	 * schema: the agent is stopped, so this is the code it would run.
	 * The path is clawt_usage_database_path(), where libreclaw's sqlite
	 * backend puts it.
	 *
	 * Where the database is now (VENTURE #215).  The rename above has
	 * just taken it into the aside directory, so asking at db_path found
	 * no file and reported 0 cleared every time.  The rows are cleared,
	 * and counted, where they went; the agent's next database is a new
	 * one anyway.
	 */
	{
		g_autoptr(GError) error = NULL;
		g_autofree gchar *base = g_path_get_basename(relaunch->db_path);
		g_autofree gchar *moved_db = relaunch->aside != NULL
			? g_build_filename(relaunch->aside, base, NULL) : NULL;

		relaunch->cleared = clawt_session_clear_rows(
			moved_db != NULL ? moved_db : relaunch->db_path, &error);

		if (error != NULL)
			g_message("agent %s: could not clear its session rows: %s",
				relaunch->agent_id, error->message);
	}
}

/*
 * The database that comes back is a new one, numbering its rows from 1
 * again.  A watermark from the old one would suppress every row in it,
 * so the agent would appear to spend nothing ever again.
 */
static void
reset_forget_usage(Relaunch *relaunch)
{
	if (relaunch->daemon->usage != NULL)
		clawt_usage_forget(relaunch->daemon->usage, relaunch->agent_id);
}

/* ── Down, then up ───────────────────────────────────────────────── */

static void
on_relaunch_started(ClawtDaemon *self, const gchar *agent_id,
                    const GError *error, gpointer data)
{
	(void)self;
	(void)agent_id;

	relaunch_answer(data, error);
}

/* The start is over, told or dropped with the daemon. */
static void
on_relaunch_released(gpointer data)
{
	relaunch_end(data);
	relaunch_unref(data);
}

static void
relaunch_start(Relaunch *relaunch)
{
	ClawtDaemon *self = relaunch->daemon;

	/* Nothing starts into a stopped daemon; the end answers that. */
	if (!self->running) {
		relaunch_end(relaunch);
		return;
	}

	/* Down it stays, and a reset has done what it was asked besides. */
	if (relaunch->reset && (!relaunch->was_running || relaunch->called_off)) {
		relaunch_answer(relaunch, NULL);
		relaunch_end(relaunch);
		return;
	}

	if (relaunch->called_off) {
		relaunch_refuse(relaunch, "was stopped while it was being "
			"restarted");
		relaunch_end(relaunch);
		return;
	}

	/* Started without holding the loop, and answered from there. */
	relaunch->starting = TRUE;
	clawt_daemon_start_agent_then(self, relaunch->agent_id,
		on_relaunch_started, g_rc_box_acquire(relaunch),
		on_relaunch_released);
}

static void
reset_thread(GTask *task, gpointer source, gpointer data,
             GCancellable *cancellable)
{
	(void)source;
	(void)cancellable;

	reset_files(data);
	g_task_return_boolean(task, TRUE);
}

static void
on_reset_files_done(GObject *source, GAsyncResult *result, gpointer data)
{
	Relaunch *relaunch = data;

	(void)source;
	(void)result;

	relaunch->clearing = FALSE;
	reset_forget_usage(relaunch);
	relaunch_start(relaunch);
	relaunch_unref(relaunch);
}

static void
on_relaunch_stopped(ClawtDaemon *self, const gchar *agent_id,
                    gboolean was_running, gpointer data)
{
	Relaunch *relaunch = data;
	g_autoptr(GTask) task = NULL;

	(void)was_running;

	if (!relaunch->reset || !self->running) {
		relaunch_start(relaunch);
		return;
	}

	/* Every conversation ends here, and so do its directories (#213). */
	clawt_daemon_session_dirs_release_agent(self, agent_id);

	/* The rename and the row clearing are disk work: on a worker. */
	if (self->main_context != NULL)
		g_main_context_push_thread_default(self->main_context);
	task = g_task_new(NULL, NULL, on_reset_files_done,
		g_rc_box_acquire(relaunch));
	if (self->main_context != NULL)
		g_main_context_pop_thread_default(self->main_context);

	relaunch->clearing = TRUE;
	g_task_set_task_data(task, relaunch, NULL);
	g_task_run_in_thread(task, reset_thread);
}

/*
 * Stopped first, and not only to be tidy: the agent holds its own session
 * files and its own sqlite connection open, and clearing either underneath
 * a running process is how you get a half-reset session that resumes
 * anyway.  Whatever its state says: a start on its way leaves it STOPPED,
 * and would come up on the sessions being cleared (VENTURE #1001).
 *
 * A restart takes its machine down too, and a reset leaves it up.
 */
static void
relaunch_begin(Relaunch *relaunch)
{
	ClawtDaemon *self = relaunch->daemon;
	ClawtAgent *agent;

	if (!self->running) {
		relaunch_end(relaunch);
		return;
	}

	/* Running, or on its way up -- and nobody is stopping it already. */
	agent = clawt_agent_manager_get(self->agents, relaunch->agent_id);
	relaunch->was_running =
		!clawt_daemon_stop_underway(self, relaunch->agent_id) &&
		((agent != NULL &&
		  clawt_agent_get_state(agent) != CLAWT_AGENT_STATE_STOPPED) ||
		 clawt_daemon_start_pending(self, relaunch->agent_id) ||
		 (self->starts_waiting != NULL &&
		  g_hash_table_contains(self->starts_waiting,
			relaunch->agent_id)));

	clawt_daemon_stop_agent_to_relaunch(self, relaunch->agent_id,
		!relaunch->reset, on_relaunch_stopped, relaunch);
}

/* ── The requests ────────────────────────────────────────────────── */

JsonNode *
clawt_daemon_restart_agent_answering(ClawtDaemon *self, JsonNode *request,
                                     const gchar *agent_id)
{
	g_return_val_if_fail(CLAWT_IS_DAEMON(self), NULL);

	if (agent_id == NULL)
		return clawt_ipc_error_new(request, CLAWT_ERROR_INVALID_ARGUMENT,
			"restarting an agent needs its id");

	relaunch_add(self, agent_id, FALSE,
		clawt_ipc_server_defer(self->ipc_server, request));
	return NULL;
}

void
clawt_daemon_restart_agent(ClawtDaemon *self, const gchar *agent_id)
{
	g_return_if_fail(CLAWT_IS_DAEMON(self));
	g_return_if_fail(agent_id != NULL);

	relaunch_add(self, agent_id, FALSE, NULL);
}

/* In-process, with nobody to answer later: every step waited for. */
static JsonNode *
reset_here(ClawtDaemon *self, JsonNode *request, const gchar *agent_id)
{
	Relaunch *relaunch = relaunch_new(self, agent_id, TRUE);
	g_autoptr(GError) error = NULL;
	JsonNode *reply;

	relaunch->was_running = clawt_daemon_stop_agent(self, agent_id, FALSE);
	clawt_daemon_session_dirs_release_agent(self, agent_id);
	reset_files(relaunch);
	reset_forget_usage(relaunch);

	if (relaunch->was_running)
		clawt_daemon_start_agent(self, agent_id, &error);

	reply = relaunch_reply(relaunch, request, error);
	relaunch_unref(relaunch);
	return reply;
}

JsonNode *
clawt_daemon_reset_agent_answering(ClawtDaemon *self, JsonNode *request,
                                   const gchar *agent_id)
{
	g_return_val_if_fail(CLAWT_IS_DAEMON(self), NULL);
	g_return_val_if_fail(agent_id != NULL, NULL);

	if (self->ipc_server == NULL ||
		!clawt_ipc_server_can_defer(self->ipc_server))
		return reset_here(self, request, agent_id);

	relaunch_add(self, agent_id, TRUE,
		clawt_ipc_server_defer(self->ipc_server, request));
	return NULL;
}
