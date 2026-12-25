/*
 * daemon-missing.c - Tasks that need an agent the fleet does not have
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * VENTURE #1034.  An agent leaves the fleet in two ways.  Somebody removes
 * it, through the daemon, and it is not coming back: what it had is settled
 * there and then (clawt_daemon_tasks_agent_gone()).  Or a reload, or a
 * start, does not find it in clawtilla.yaml -- and that is as often a file
 * somebody is halfway through editing as an ending.  A reload follows any
 * save the daemon refuses because the file changed under it, so nobody even
 * has to ask for one.  Settling at once failed that agent's work, and the
 * agent was back a minute later with nothing to do.
 *
 * So a missing agent is treated as a stopped one.  Each task that needs it
 * says so, with since when, and that is stored with the task, so the clock
 * runs on over a restart.  Back within orchestration.stopped_assignee_hours,
 * the agent gets its work again; after that, it is settled as a removal is.
 */

#include "clawtilla.h"
#include "core/clawt-daemon-private.h"

#include <string.h>

gboolean
clawt_daemon_agent_is_gone(
	ClawtDaemon *self,
	const gchar *who
){
	GHashTableIter iter;
	gpointer from;
	gpointer to;

	if (who == NULL || *who == '\0' || self->agents == NULL ||
	    clawt_sender_kind_of(who) != CLAWT_SENDER_AGENT ||
	    g_strcmp0(who, "operator") == 0 || strpbrk(who, "@:") != NULL ||
	    clawt_agent_manager_get(self->agents, who) != NULL)
		return FALSE;

	/*
	 * Its tasks have the new id as soon as the stores follow, and the
	 * manager has it only once the reload after that has run.
	 */
	if (self->renaming != NULL) {
		g_hash_table_iter_init(&iter, self->renaming);
		while (g_hash_table_iter_next(&iter, &from, &to))
			if (g_strcmp0(from, who) == 0 || g_strcmp0(to, who) == 0)
				return FALSE;
	}

	return TRUE;
}

/*
 * A skill test's agent, or a rehearsal's copy: made for one run, and in no
 * file for anybody to put it back in.
 */
static gboolean
is_throwaway(
	const gchar *agent_id
){
	guint i;

	if (g_str_has_prefix(agent_id, "skilltest-"))
		return TRUE;

	if (!g_str_has_prefix(agent_id, "rh") || strlen(agent_id) < 11)
		return FALSE;

	for (i = 2; i < 10; i++)
		if (!g_ascii_isxdigit(agent_id[i]))
			return FALSE;

	return agent_id[10] == '-';
}

/*
 * The agent @task cannot go on without that the fleet does not have, or
 * NULL.  Not who did it, once it is in review: its result can be accepted
 * without them.
 */
static const gchar *
missing_party(
	ClawtDaemon *self,
	ClawtTask   *task
){
	ClawtTaskState state = clawt_task_get_state(task);

	if (clawt_task_state_is_finished(state))
		return NULL;

	if (state != CLAWT_TASK_REVIEW &&
	    clawt_daemon_agent_is_gone(self, clawt_task_get_assignee(task)))
		return clawt_task_get_assignee(task);

	if (state == CLAWT_TASK_BLOCKED &&
	    clawt_daemon_agent_is_gone(self, clawt_task_get_waiting_on(task)))
		return clawt_task_get_waiting_on(task);

	if (clawt_daemon_agent_is_gone(self, clawt_task_get_reviewer(task)))
		return clawt_task_get_reviewer(task);

	return NULL;
}

/* ── Back again ──────────────────────────────────────────────────── */

/* The tasks that missed an agent, until it can be given them. */
typedef struct {
	GPtrArray *task_ids;
} Back;

static void
back_free(
	gpointer data
){
	Back *back = data;

	g_ptr_array_unref(back->task_ids);
	g_free(back);
}

/*
 * What @agent_id missed, now that it is here.  If it was added again, its
 * process ended when it went, and what it was working on is handed back as
 * after a stop.  Never otherwise: it is at work, or this is a start, which
 * hands work back itself, and it would do the same work twice.  A task
 * whose blockers completed meanwhile is released; and a result that came
 * in for it to review is put to it.
 */
static void
give_back(
	ClawtDaemon *self,
	const gchar *agent_id,
	const Back  *back
){
	ClawtAgent *agent = clawt_agent_manager_get(self->agents, agent_id);
	guint i;

	if (agent == NULL || self->tasks == NULL)
		return;

	/* The turns it was cut in, which nobody could settle then. */
	if (self->missing_added != NULL &&
	    g_hash_table_contains(self->missing_added, agent_id)) {
		if (clawt_agent_get_link(agent) == NULL)
			clawt_daemon_turns_recover(self, agent_id);
		clawt_daemon_tasks_requeue_for_stop(self, agent_id);
	}

	for (i = 0; i < back->task_ids->len; i++) {
		const gchar *id = g_ptr_array_index(back->task_ids, i);
		ClawtTask *task = clawt_task_manager_get(self->tasks, id);

		if (task == NULL)
			continue;

		if (clawt_task_get_state(task) == CLAWT_TASK_BLOCKED &&
		    g_strcmp0(clawt_task_get_assignee(task), agent_id) == 0)
			clawt_daemon_tasks_release_ready(self, id);
		else if (clawt_task_get_state(task) == CLAWT_TASK_REVIEW &&
		         g_strcmp0(clawt_task_get_reviewer(task), agent_id) == 0 &&
		         !clawt_daemon_task_still_queued(self, agent_id, id))
			clawt_daemon_tasks_review_requested(self, task);
		else
			clawt_daemon_best_of_reviewer_changed(self, task);
	}
}

static void
on_mailbox_opened(
	ClawtMailbox *mailbox,
	gboolean      ok,
	const gchar  *error,
	gpointer      data
){
	(void)mailbox;
	(void)ok;
	(void)error;

	/* Not inside the mailbox's own signal, which has other handlers. */
	clawt_daemon_missing_check_soon(CLAWT_DAEMON(data));
}

/* Everybody who is back, but one whose mailbox is still being read. */
static void
give_back_ready(
	ClawtDaemon *self
){
	g_autoptr(GPtrArray) ready = g_ptr_array_new_with_free_func(g_free);
	GHashTableIter iter;
	gpointer agent_id;
	guint i;

	/* Added, and no task missed it: what it is given from now on is new. */
	if (self->missing_added != NULL) {
		g_hash_table_iter_init(&iter, self->missing_added);
		while (g_hash_table_iter_next(&iter, &agent_id, NULL))
			if (self->missing_back == NULL ||
			    !g_hash_table_contains(self->missing_back, agent_id))
				g_hash_table_iter_remove(&iter);
	}

	if (self->missing_back == NULL)
		return;

	g_hash_table_iter_init(&iter, self->missing_back);
	while (g_hash_table_iter_next(&iter, &agent_id, NULL)) {
		ClawtAgent *agent = clawt_agent_manager_get(self->agents, agent_id);
		ClawtMailbox *mailbox = agent != NULL
			? clawt_agent_get_mailbox(agent) : NULL;

		if (mailbox != NULL && clawt_mailbox_is_loading(mailbox)) {
			if (g_object_get_data(G_OBJECT(mailbox),
			                      "clawt-missing-watch") == NULL) {
				g_signal_connect_object(mailbox, "opened",
					G_CALLBACK(on_mailbox_opened), self, 0);
				g_object_set_data(G_OBJECT(mailbox), "clawt-missing-watch",
				                  self);
			}
			continue;
		}

		g_ptr_array_add(ready, g_strdup(agent_id));
	}

	for (i = 0; i < ready->len; i++) {
		g_autofree gchar *key = NULL;
		gpointer stolen_key = NULL;
		gpointer stolen = NULL;

		if (!g_hash_table_steal_extended(self->missing_back,
		                                 g_ptr_array_index(ready, i),
		                                 &stolen_key, &stolen))
			continue;

		key = stolen_key;
		give_back(self, key, stolen);
		if (self->missing_added != NULL)
			g_hash_table_remove(self->missing_added, key);
		back_free(stolen);
	}
}

/* ── The check ───────────────────────────────────────────────────── */

/* @task misses @who from now on, and its history says so. */
static void
mark_missing(
	ClawtDaemon *self,
	ClawtTask   *task,
	const gchar *who,
	gint64       now,
	gint64       hours
){
	g_autoptr(GString) what = g_string_new(NULL);
	g_autofree gchar *note = NULL;

	clawt_task_set_missing(task, who, now);
	note = clawt_task_dup_missing_note(task);

	g_string_append(what, note != NULL ? note : "an agent is missing");
	if (hours > 0)
		g_string_append_printf(what,
			"; nobody removed it, so it has %" G_GINT64_FORMAT " hour%s to "
			"be back in clawtilla.yaml (orchestration."
			"stopped_assignee_hours)", hours, hours == 1 ? "" : "s");

	clawt_task_manager_save(self->tasks, task, what->str);
}

void
clawt_daemon_missing_check(
	ClawtDaemon *self,
	gint64       now,
	gboolean     starting
){
	g_autoptr(GPtrArray) live = NULL;
	g_autoptr(GHashTable) over = NULL;
	GHashTableIter iter;
	gpointer agent_id;
	gint64 hours;
	guint i;

	g_return_if_fail(CLAWT_IS_DAEMON(self));

	if (self->tasks == NULL || self->agents == NULL)
		return;

	hours = clawt_config_get_int(self->config,
	                             "orchestration.stopped_assignee_hours");
	over = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
	live = clawt_task_manager_list(self->tasks, NULL, FALSE);

	for (i = 0; live != NULL && i < live->len; i++) {
		ClawtTask *task = g_ptr_array_index(live, i);
		const gchar *id = clawt_task_get_id(task);
		const gchar *was = clawt_task_get_missing_agent(task);
		const gchar *who = missing_party(self, task);

		if (who == NULL && was == NULL)
			continue;

		if (who != NULL && g_strcmp0(who, was) == 0) {
			gint64 since = clawt_task_get_missing_since(task);

			/*
			 * The clock was set back.  Counted from a time yet to come,
			 * it had that much longer to be back in.
			 */
			if (now < since) {
				since = now;
				clawt_task_set_missing(task, who, since);
				clawt_task_manager_save(self->tasks, task,
					"the clock was set back; the time its agent has been "
					"missing is counted from now");
			}

			if (is_throwaway(who) ||
			    (hours > 0 && now - since >= hours * 60 * 60))
				g_hash_table_add(over, g_strdup(who));
			continue;
		}

		/* Back, or no longer needed: whichever, the wait is over. */
		if (was != NULL &&
		    clawt_agent_manager_get(self->agents, was) != NULL) {
			Back *back;

			if (self->missing_back == NULL)
				self->missing_back = g_hash_table_new_full(
					g_str_hash, g_str_equal, g_free,
					back_free);

			back = g_hash_table_lookup(self->missing_back, was);
			if (back == NULL) {
				back = g_new0(Back, 1);
				back->task_ids = g_ptr_array_new_with_free_func(g_free);
				g_hash_table_insert(self->missing_back, g_strdup(was),
				                    back);
			}
			g_ptr_array_add(back->task_ids, g_strdup(id));
		}

		if (who != NULL) {
			mark_missing(self, task, who, now, hours);
			if (is_throwaway(who))
				g_hash_table_add(over, g_strdup(who));
		} else {
			g_autofree gchar *what = g_strdup_printf(
				clawt_agent_manager_get(self->agents, was) != NULL
					? "%s is in the fleet again"
					: "it no longer needs %s, who is not in the fleet", was);

			clawt_task_set_missing(task, NULL, 0);
			clawt_task_manager_save(self->tasks, task, what);
		}
	}

	g_hash_table_iter_init(&iter, over);
	while (g_hash_table_iter_next(&iter, &agent_id, NULL)) {
		g_autofree gchar *why = is_throwaway(agent_id)
			? g_strdup("the agent handling this was made for one run, which "
			           "is over")
			: g_strdup_printf(
				"the agent handling this has not been in clawtilla.yaml for "
				"%" G_GINT64_FORMAT " hour%s (orchestration."
				"stopped_assignee_hours)", hours, hours == 1 ? "" : "s");

		clawt_daemon_tasks_agent_gone(self, agent_id, why);
	}

	/* A start has more to restore first. */
	if (starting && self->missing_back != NULL)
		clawt_daemon_missing_check_soon(self);
	else
		give_back_ready(self);
}

static gboolean
on_check_soon(
	gpointer data
){
	ClawtDaemon *self = data;

	g_clear_pointer(&self->missing_soon, g_source_unref);
	if (self->running)
		clawt_daemon_missing_check(self, g_get_real_time() / G_USEC_PER_SEC,
		                           FALSE);

	return G_SOURCE_REMOVE;
}

void
clawt_daemon_missing_check_soon(
	ClawtDaemon *self
){
	g_return_if_fail(CLAWT_IS_DAEMON(self));

	if (self->missing_soon != NULL)
		return;

	self->missing_soon = g_idle_source_new();
	g_source_set_callback(self->missing_soon, on_check_soon, self, NULL);
	g_source_attach(self->missing_soon, self->main_context);
}

void
clawt_daemon_missing_added(
	ClawtDaemon *self,
	const gchar *agent_id
){
	g_return_if_fail(CLAWT_IS_DAEMON(self));
	g_return_if_fail(agent_id != NULL);

	if (self->missing_added == NULL)
		self->missing_added = g_hash_table_new_full(g_str_hash, g_str_equal,
		                                            g_free, NULL);
	g_hash_table_add(self->missing_added, g_strdup(agent_id));

	clawt_daemon_missing_check_soon(self);
}

void
clawt_daemon_missing_removed(
	ClawtDaemon *self,
	const gchar *agent_id
){
	g_return_if_fail(CLAWT_IS_DAEMON(self));

	if (self->missing_added != NULL && agent_id != NULL)
		g_hash_table_remove(self->missing_added, agent_id);
}

void
clawt_daemon_missing_stop(
	ClawtDaemon *self
){
	if (self->missing_soon != NULL) {
		g_source_destroy(self->missing_soon);
		g_clear_pointer(&self->missing_soon, g_source_unref);
	}

	g_clear_pointer(&self->missing_back, g_hash_table_unref);
	g_clear_pointer(&self->missing_added, g_hash_table_unref);
}
