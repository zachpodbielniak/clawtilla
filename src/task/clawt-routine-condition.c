/*
 * clawt-routine-condition.c - Check a routine without waking its agent
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * A conditional routine is due on the same clock as a simple one (`every`,
 * or the cron it already had).  Being due evaluates the tree.  It wakes
 * the agent only when the firing policy says so, and a check that does
 * not wake queues no turn and records no usage.
 *
 * The edge, the for-N observations, the day's fire count and the log are
 * written before the function returns when a store was given, so a daemon
 * that dies between the check and the next tick does not wake the agent
 * again for a condition that was already true.
 */

#include "clawtilla.h"
#include "task/clawt-routine-runner-private.h"
#include "wait/clawt-condition-private.h"

#include <string.h>

typedef struct {
	ClawtRoutineRunner    *runner;
	gchar                 *id;
	ClawtCondition        *tree;
	ClawtConditionContext *ctx;
	JsonObject            *prior;
	gint64                 now_us;
	GCancellable          *cancel;     /* the job's own; stop cancels it */
	guint                  generation; /* the runner's, when it started */
} CondJob;

/*
 * How long clawt_routine_runner_stop() waits for checks on worker
 * threads to leave the evaluation once they are cancelled.  A host
 * command, a URL, a VENTURE request and a read through the main loop all
 * end at the cancel; a container's or a distrobox's exec does not, and
 * past this the stop goes on without it (see job_started()).
 */
#define DRAIN_WAIT_SECONDS (5)

/* ── Checks on worker threads ────────────────────────────────────── */

/*
 * A check that is about to go to a worker: counted, so a stop can wait
 * for it, and given a cancellable of its own that the stop cancels.
 * The daemon's query and command look at that cancellable before they
 * touch the daemon, so a worker the stop could not wait for still reads
 * nothing of it once the stop has begun.  Main thread.
 */
static GCancellable *
job_started(ClawtRoutineRunner *self)
{
	GCancellable *cancel = g_cancellable_new();

	g_ptr_array_add(self->job_cancels, g_object_ref(cancel));

	g_mutex_lock(&self->jobs_lock);
	self->jobs_running++;
	g_mutex_unlock(&self->jobs_lock);

	return cancel;
}

/* The worker has left the evaluation.  Worker thread. */
static void
job_left(ClawtRoutineRunner *self)
{
	g_mutex_lock(&self->jobs_lock);

	if (self->jobs_running > 0)
		self->jobs_running--;

	g_cond_broadcast(&self->jobs_cond);
	g_mutex_unlock(&self->jobs_lock);
}

/* The answer is back on the main thread: forget the cancellable. */
static void
job_finished(ClawtRoutineRunner *self, GCancellable *cancel)
{
	if (cancel != NULL)
		g_ptr_array_remove(self->job_cancels, cancel);
}

void
clawt_routine_runner_drain(ClawtRoutineRunner *self)
{
	gint64 deadline;
	guint i;
	guint left;

	g_return_if_fail(CLAWT_IS_ROUTINE_RUNNER(self));

	/*
	 * A check that finishes after this is one for a daemon that has
	 * stopped: its answer is dropped, never applied.
	 */
	self->generation++;

	for (i = 0; i < self->job_cancels->len; i++)
		g_cancellable_cancel(g_ptr_array_index(self->job_cancels, i));

	/*
	 * Waited for here, on the main thread, without the loop: a worker
	 * that needs the loop (a read through on_main() in
	 * daemon-condition-services.c) stops waiting for it at the cancel.
	 */
	deadline = g_get_monotonic_time() + DRAIN_WAIT_SECONDS * G_TIME_SPAN_SECOND;
	g_mutex_lock(&self->jobs_lock);

	while (self->jobs_running > 0) {
		if (!g_cond_wait_until(&self->jobs_cond, &self->jobs_lock, deadline))
			break;
	}

	left = self->jobs_running;
	g_mutex_unlock(&self->jobs_lock);

	if (left > 0)
		g_warning("routines: %u condition check%s still running after "
		          "%d seconds; %s cancelled and will read nothing more of "
		          "the daemon", left, left == 1 ? " is" : "s are",
		          DRAIN_WAIT_SECONDS, left == 1 ? "it is" : "they are");
}

gint64
clawt_routine_runner_now_us(ClawtRoutineRunner *self)
{
	if (self->clock_func != NULL)
		return self->clock_func(self->clock_data);

	return g_get_real_time();
}

static gboolean
is_conditional(ClawtRoutine *routine)
{
	return g_strcmp0(clawt_routine_get_string(routine, "kind"),
	                 "conditional") == 0;
}

static gboolean
state_flag(JsonObject *state, const gchar *key)
{
	if (state == NULL || !json_object_has_member(state, key))
		return FALSE;

	return json_object_get_boolean_member(state, key);
}

static gint64
state_int(JsonObject *state, const gchar *key)
{
	if (state == NULL || !json_object_has_member(state, key))
		return 0;

	return json_object_get_int_member(state, key);
}

static JsonObject *
state_load(ClawtRoutineRunner *self, const gchar *id)
{
	JsonObject *found;

	if (self->condition_store != NULL)
		return clawt_task_store_condition_get(self->condition_store, id);

	found = g_hash_table_lookup(self->cond_state, id);

	if (found != NULL)
		return json_object_ref(found);

	return json_object_new();
}

static void
state_save(ClawtRoutineRunner *self, const gchar *id, JsonObject *state)
{
	if (self->condition_store != NULL) {
		clawt_task_store_condition_put(self->condition_store, id, state,
		                               NULL);
		return;
	}

	g_hash_table_insert(self->cond_state, g_strdup(id),
	                    json_object_ref(state));
}

static gchar *
local_day(gint64 now_us)
{
	g_autoptr(GDateTime) local = NULL;

	local = g_date_time_new_from_unix_local(now_us / G_USEC_PER_SEC);

	if (local == NULL)
		return g_strdup("");

	return g_date_time_format(local, "%Y-%m-%d");
}

static gboolean
date_passed(const gchar *text, gint64 now_us)
{
	gint year = 0;
	gint month = 0;
	gint day = 0;
	g_autoptr(GDateTime) local = NULL;
	gint now_year;
	gint now_month;
	gint now_day;

	if (text == NULL || *text == '\0')
		return FALSE;

	if (!clawt_condition_parse_date(text, &year, &month, &day, NULL))
		return FALSE;

	local = g_date_time_new_from_unix_local(now_us / G_USEC_PER_SEC);

	if (local == NULL)
		return FALSE;

	now_year = g_date_time_get_year(local);
	now_month = g_date_time_get_month(local);
	now_day = g_date_time_get_day_of_month(local);

	if (now_year != year)
		return now_year > year;

	if (now_month != month)
		return now_month > month;

	return now_day > day;
}

static gchar *
fence_values(JsonNode *node)
{
	g_autofree gchar *text = NULL;
	g_autofree gchar *capped = NULL;
	g_autofree gchar *fenced = NULL;

	text = (node != NULL) ? json_to_string(node, FALSE) : g_strdup("");
	capped = clawt_utf8_cap(text, CLAWT_CONDITION_PROMPT_CAP);
	fenced = clawt_incident_fence("untrusted-condition-output", capped);

	return g_strdup_printf("\n\n%s\n", fenced != NULL ? fenced : "");
}

static const gchar *
result_nick_of(JsonNode *node)
{
	JsonObject *object;

	if (node == NULL || !JSON_NODE_HOLDS_OBJECT(node))
		return "error";

	object = json_node_get_object(node);

	if (object == NULL || !json_object_has_member(object, "result"))
		return "error";

	return json_object_get_string_member(object, "result");
}

static ClawtConditionResult
result_of(JsonNode *node)
{
	ClawtConditionResult result = CLAWT_CONDITION_ERROR;

	if (!clawt_condition_result_from_nick(result_nick_of(node), &result))
		return CLAWT_CONDITION_ERROR;

	return result;
}

static JsonObject *
prior_from_state(JsonObject *state)
{
	JsonNode *node;
	g_autofree gchar *text = NULL;
	g_autoptr(JsonNode) parsed = NULL;

	if (state == NULL || !json_object_has_member(state, "prior"))
		return NULL;

	node = json_object_get_member(state, "prior");

	if (node == NULL || !JSON_NODE_HOLDS_OBJECT(node))
		return NULL;

	/*
	 * A copy, not the stored object: a leaf that wrote into the prior
	 * it was handed would change the edge before the check had decided
	 * whether to keep it.
	 */
	text = json_to_string(node, FALSE);
	parsed = json_from_string(text, NULL);

	if (parsed == NULL || !JSON_NODE_HOLDS_OBJECT(parsed))
		return NULL;

	return json_object_ref(json_node_get_object(parsed));
}

static void
keep_prior(JsonObject *state, JsonNode *eval)
{
	JsonObject *object;
	JsonNode *prior;

	if (state == NULL || eval == NULL || !JSON_NODE_HOLDS_OBJECT(eval))
		return;

	object = json_node_get_object(eval);
	prior = json_object_get_member(object, "prior");

	if (prior == NULL || !JSON_NODE_HOLDS_OBJECT(prior))
		return;

	json_object_set_object_member(state, "prior",
	                              json_object_ref(
	                                  json_node_get_object(prior)));
}

static void
annotate(JsonNode *node, gboolean fired, const gchar *suppress)
{
	JsonObject *object;

	if (node == NULL || !JSON_NODE_HOLDS_OBJECT(node))
		return;

	object = json_node_get_object(node);
	json_object_set_boolean_member(object, "fired", fired);

	if (suppress != NULL)
		json_object_set_string_member(object, "suppress", suppress);
}

static ClawtConditionContext *
make_context(ClawtRoutineRunner *self, const gchar *agent, gint64 now_us)
{
	ClawtConditionContext *ctx = NULL;

	if (self->context_func != NULL)
		ctx = self->context_func(self, agent, self->context_data);

	if (ctx == NULL)
		ctx = clawt_condition_context_new(agent);

	clawt_condition_context_set_now(ctx, now_us);
	clawt_condition_context_set_config(ctx, self->config);

	if (self->command_func != NULL)
		clawt_condition_context_set_command(ctx, self->command_func,
		                                    self->command_data);

	if (self->query_func != NULL)
		clawt_condition_context_set_query(ctx, self->query_func,
		                                  self->query_data);

	return ctx;
}

static gboolean
cron_is_due(ClawtRoutineRunner *self, ClawtRoutine *routine,
            gint64 last_check_us, gint64 now_us)
{
	g_autoptr(GError) error = NULL;
	g_autofree gchar *expression = NULL;
	g_autoptr(ClawtCron) cron = NULL;
	g_autoptr(GDateTime) since = NULL;
	g_autoptr(GDateTime) due = NULL;
	g_autoptr(GDateTime) now = NULL;
	gint64 since_s;

	expression = clawt_routine_get_cron(routine, &error);

	if (expression == NULL)
		return FALSE;

	cron = clawt_cron_parse(expression, &error);

	if (cron == NULL)
		return FALSE;

	now = g_date_time_new_from_unix_local(now_us / G_USEC_PER_SEC);

	/*
	 * The same first look a simple routine gets: a daily one added
	 * this afternoon is not checked for this morning.
	 */
	since_s = (last_check_us > 0)
		? last_check_us / G_USEC_PER_SEC
		: clawt_routine_runner_watched_since(self,
		                                     clawt_routine_get_id(routine),
		                                     now_us / G_USEC_PER_SEC);
	since = g_date_time_new_from_unix_local(since_s);
	due = clawt_cron_next(cron, since);

	if (due == NULL || now == NULL)
		return FALSE;

	return g_date_time_compare(due, now) <= 0;
}

GDateTime *
clawt_routine_runner_next_check(ClawtRoutineRunner *self, ClawtRoutine *routine,
                                GDateTime *after)
{
	g_autoptr(JsonObject) state = NULL;
	gint64 seconds = clawt_routine_get_interval(routine);
	gint64 last;
	gint64 due;

	if (seconds <= 0)
		return NULL;

	state = state_load(self, clawt_routine_get_id(routine));
	last = state_int(state, "last_check_us") / G_USEC_PER_SEC;

	/*
	 * Never checked, or checked at a time still to come, which the tick
	 * takes for a clock set back: the next tick, which is now.  So is an
	 * overdue one.
	 */
	due = (last > 0 &&
	       last <= g_date_time_to_unix(after) +
	               CLAWT_CLOCK_SLACK_USEC / G_USEC_PER_SEC)
		? last + seconds : 0;

	if (due <= g_date_time_to_unix(after))
		return g_date_time_ref(after);

	return g_date_time_new_from_unix_local(due);
}

static gboolean
check_is_due(ClawtRoutineRunner *self, ClawtRoutine *routine, gint64 now_us)
{
	const gchar *every;
	const gchar *id;
	gint64 seconds = 0;
	gint64 last;
	g_autoptr(JsonObject) state = NULL;

	every = clawt_routine_get_string(routine, "every");
	id = clawt_routine_get_id(routine);
	state = state_load(self, id);
	last = state_int(state, "last_check_us");

	/*
	 * Checked at a time still to come: the clock was set back, and
	 * waiting for it would leave the condition unwatched until then
	 * (VENTURE #1024).  One on an interval is checked now.  One on a
	 * schedule is stamped a minute ago, the first look at one never
	 * checked, and that is written down: a daily one would find the same
	 * again, and say so, every minute until its time.
	 */
	if (last > now_us + CLAWT_CLOCK_SLACK_USEC) {
		g_message("routine '%s' was last checked at a time still to come: "
		          "the clock was set back, so its checks count from now",
		          id);
		last = now_us - G_TIME_SPAN_MINUTE;
		json_object_set_int_member(state, "last_check_us", last);
		state_save(self, id, state);

		if (every != NULL && *every != '\0')
			return clawt_condition_parse_duration(every, &seconds, NULL);
	}

	if (every != NULL && *every != '\0') {
		if (!clawt_condition_parse_duration(every, &seconds, NULL))
			return FALSE;

		if (last <= 0)
			return TRUE;

		return now_us + CLAWT_ROUTINE_TICK_SLACK_US >=
		       last + seconds * G_USEC_PER_SEC;
	}

	return cron_is_due(self, routine, last, now_us);
}

static void
log_check(ClawtRoutineRunner *self, const gchar *id, gint64 now_us,
          JsonNode *eval, gboolean fired, const gchar *suppress)
{
	const gchar *result = result_nick_of(eval);
	g_autofree gchar *detail = NULL;
	GPtrArray *rows;
	JsonObject *row;

	detail = (eval != NULL) ? json_to_string(eval, FALSE) : g_strdup("{}");

	if (self->condition_store != NULL) {
		clawt_task_store_condition_log(self->condition_store, id, now_us,
		                               result, fired, suppress, detail,
		                               NULL);
		return;
	}

	rows = g_hash_table_lookup(self->cond_log, id);

	if (rows == NULL) {
		rows = g_ptr_array_new_with_free_func(
			(GDestroyNotify)json_object_unref);
		g_hash_table_insert(self->cond_log, g_strdup(id), rows);
	}

	row = json_object_new();
	json_object_set_int_member(row, "at", now_us);
	json_object_set_string_member(row, "result", result);
	json_object_set_boolean_member(row, "fired", fired);

	if (suppress != NULL)
		json_object_set_string_member(row, "suppress", suppress);

	if (eval != NULL && JSON_NODE_HOLDS_OBJECT(eval) &&
	    json_object_has_member(json_node_get_object(eval), "leaves"))
		json_object_set_member(
			row, "leaves",
			json_node_copy(json_object_get_member(
				json_node_get_object(eval), "leaves")));

	g_ptr_array_add(rows, row);

	while (rows->len > CLAWT_CONDITION_LOG_KEEP)
		g_ptr_array_remove_index(rows, 0);
}

static void
raise_incident(ClawtRoutineRunner *self, ClawtRoutine *routine,
               const gchar *id, gint streak)
{
	const gchar *agent = clawt_routine_get_string(routine, "agent");
	g_autofree gchar *reason = NULL;

	reason = g_strdup_printf(
		"routine '%s' checked ERROR %d times in a row; the agent was "
		"not woken", id, streak);

	if (self->incident_func != NULL)
		self->incident_func(self, id, agent, reason, self->incident_data);
}

/*
 * Fold one evaluation into the firing state.
 *
 * @persist is false for routine.test: the edge, the log and the agent
 * all stay where they were.  @may_wake is false for the same call.
 * A true result that is suppressed still records was_true, or the next
 * on_change check would look like an edge.
 */
static void
apply_check(ClawtRoutineRunner *self, ClawtRoutine *routine, JsonNode *eval,
            gint64 now_us, gboolean persist, gboolean may_wake)
{
	const gchar *id = clawt_routine_get_id(routine);
	ClawtConditionResult result;
	g_autoptr(JsonObject) state = NULL;
	g_autofree gchar *day = NULL;
	const gchar *suppress = NULL;
	gboolean fired = FALSE;
	gboolean wake = FALSE;
	gint fires;
	gint limit;
	gint streak;
	gint64 cooldown_us = 0;
	ClawtRoutineFire fire = CLAWT_ROUTINE_FIRE_ON_CHANGE;
	gboolean once;
	gboolean locked;
	gboolean once_fired;
	gboolean expired;

	result = result_of(eval);
	annotate(eval, FALSE, NULL);

	if (!persist)
		return;

	state = state_load(self, id);
	day = local_day(now_us);
	fires = (gint)state_int(state, "fires_count");

	if (g_strcmp0(day, json_object_has_member(state, "fires_day")
	                       ? json_object_get_string_member(state, "fires_day")
	                       : NULL) != 0)
		fires = 0;

	{
		const gchar *cooldown = clawt_routine_get_string(routine, "cooldown");
		const gchar *fire_nick = clawt_routine_get_string(routine, "fire");
		gint64 seconds = 0;
		gint fire_value = CLAWT_ROUTINE_FIRE_ON_CHANGE;

		if (cooldown != NULL && *cooldown != '\0' &&
		    clawt_condition_parse_duration(cooldown, &seconds, NULL))
			cooldown_us = seconds * G_USEC_PER_SEC;

		if (clawt_enum_from_nick(CLAWT_TYPE_ROUTINE_FIRE, fire_nick,
		                         &fire_value))
			fire = (ClawtRoutineFire)fire_value;
	}

	once = clawt_routine_get_boolean(routine, "once");
	locked = clawt_routine_get_boolean(routine, "locked");
	once_fired = state_flag(state, "once_fired");
	expired = date_passed(clawt_routine_get_string(routine, "expires"),
	                      now_us);
	limit = (gint)clawt_routine_get_int(routine, "error_limit");

	if (result == CLAWT_CONDITION_TRUE && once && once_fired && !locked)
		suppress = "once";
	else if (may_wake &&
	         clawt_routine_get_boolean(routine, "enabled"))
		wake = clawt_condition_decide_fire(
			result, fire, state_flag(state, "was_true"), now_us,
			state_int(state, "last_fire_us"), cooldown_us, fires,
			(gint)clawt_routine_get_int(routine, "max_runs_per_day"),
			expired, locked && once && once_fired, &suppress);

	if (wake) {
		g_autoptr(GError) error = NULL;
		g_autofree gchar *extra = fence_values(eval);
		const gchar *task_id;

		task_id = clawt_routine_runner_wake(self, routine, extra, &error);
		fired = task_id != NULL;

		if (fired) {
			fires++;
			json_object_set_int_member(state, "last_fire_us", now_us);

			if (self->fired_func != NULL)
				self->fired_func(self, id,
				                 clawt_routine_get_string(routine, "agent"),
				                 eval, self->fired_data);

			if (once) {
				json_object_set_boolean_member(state, "once_fired", TRUE);

				if (!locked) {
					clawt_routine_set_boolean(routine, "enabled", FALSE);

					if (self->disable_func != NULL)
						self->disable_func(self, id,
						                   self->disable_data);
				}
			}
		}

		/*
		 * A wake that did not start still counts as having been true,
		 * below.  Counting the fire would let a failing start burn the
		 * day's cap without the agent ever seeing the turn.
		 */
		if (!fired)
			suppress = NULL;
	}

	/*
	 * Only FALSE re-arms the on_change edge.  ERROR says the check could
	 * not be judged, not that the condition stopped holding, so it
	 * leaves was_true where it was: TRUE, ERROR, TRUE is one edge and
	 * one wake.  Re-arming on ERROR would wake the agent again every
	 * time a flaky leaf failed once between two true checks.
	 */
	if (result == CLAWT_CONDITION_TRUE)
		json_object_set_boolean_member(state, "was_true", TRUE);
	else if (result == CLAWT_CONDITION_FALSE)
		json_object_set_boolean_member(state, "was_true", FALSE);

	streak = (gint)state_int(state, "consecutive_errors");

	if (result == CLAWT_CONDITION_ERROR) {
		streak++;

		if (limit > 0 && streak >= limit &&
		    !state_flag(state, "incident_open")) {
			json_object_set_boolean_member(state, "incident_open", TRUE);
			raise_incident(self, routine, id, streak);
		}
	} else {
		streak = 0;
		json_object_set_boolean_member(state, "incident_open", FALSE);
	}

	json_object_set_int_member(state, "consecutive_errors", streak);
	json_object_set_int_member(state, "fires_count", fires);
	json_object_set_string_member(state, "fires_day", day);
	json_object_set_int_member(state, "last_check_us", now_us);
	keep_prior(state, eval);
	state_save(self, id, state);
	annotate(eval, fired, fired ? NULL : suppress);
	log_check(self, id, now_us, eval, fired, fired ? NULL : suppress);
}

static JsonNode *
error_node(const gchar *message)
{
	JsonObject *object = json_object_new();
	JsonNode *node = json_node_new(JSON_NODE_OBJECT);

	json_object_set_string_member(object, "result", "error");
	json_object_set_string_member(object, "error",
	                              message != NULL ? message
	                                              : "the check did not run");
	json_object_set_array_member(object, "leaves", json_array_new());
	json_node_set_object(node, object);
	json_object_unref(object);
	return node;
}

static JsonNode *
evaluate_routine(ClawtRoutineRunner *self, ClawtRoutine *routine,
                 ClawtCondition *tree, gint64 now_us, gboolean persist,
                 gboolean may_wake, GError **error)
{
	const gchar *agent = clawt_routine_get_string(routine, "agent");
	g_autoptr(ClawtConditionContext) ctx = NULL;
	g_autoptr(JsonObject) state = NULL;
	g_autoptr(JsonObject) prior = NULL;
	JsonNode *eval;

	if (agent == NULL || *agent == '\0') {
		g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_CONFIG_INVALID,
		            "routine '%s' has no agent",
		            clawt_routine_get_id(routine));
		return NULL;
	}

	ctx = make_context(self, agent, now_us);
	state = state_load(self, clawt_routine_get_id(routine));
	prior = prior_from_state(state);
	eval = clawt_condition_evaluate(tree, ctx, prior, error);

	if (eval == NULL)
		return NULL;

	apply_check(self, routine, eval, now_us, persist, may_wake);
	return eval;
}

static void
cond_job_free(CondJob *job)
{
	if (job == NULL)
		return;

	g_clear_object(&job->runner);
	g_free(job->id);
	g_clear_pointer(&job->tree, clawt_condition_unref);
	g_clear_pointer(&job->ctx, clawt_condition_context_unref);
	g_clear_pointer(&job->prior, json_object_unref);
	g_clear_object(&job->cancel);
	g_free(job);
}

static void
cond_thread(GTask *task, gpointer source, gpointer data,
            GCancellable *cancellable)
{
	CondJob *job = data;
	g_autoptr(GError) error = NULL;
	JsonNode *node;

	(void)source;
	(void)cancellable;

	node = clawt_condition_evaluate(job->tree, job->ctx, job->prior, &error);
	job_left(job->runner);

	if (node == NULL)
		g_task_return_error(task, g_steal_pointer(&error));
	else
		g_task_return_pointer(task, node, (GDestroyNotify)json_node_unref);
}

static void
cond_done(GObject *source, GAsyncResult *result, gpointer data)
{
	CondJob *job = data;
	g_autoptr(GError) error = NULL;
	JsonNode *node;
	ClawtRoutine *routine;
	gboolean forgotten;

	(void)source;

	node = g_task_propagate_pointer(G_TASK(result), &error);
	forgotten = g_hash_table_lookup(job->runner->in_flight, job->id) != job;

	if (!forgotten)
		g_hash_table_remove(job->runner->in_flight, job->id);

	job_finished(job->runner, job->cancel);

	/*
	 * Started before the last stop: the wake it might ask for would go
	 * to a daemon that has stopped, or into the next generation of one.
	 * Or for a routine since removed: one added under its id meanwhile is
	 * another routine, and this answer is not about it.
	 */
	if (forgotten || job->generation != job->runner->generation) {
		if (node != NULL)
			json_node_unref(node);

		cond_job_free(job);
		return;
	}

	routine = (job->runner->config != NULL)
	          ? clawt_config_get_routine(job->runner->config, job->id)
	          : NULL;

	if (node == NULL)
		node = error_node(error != NULL ? error->message : NULL);

	if (routine != NULL)
		apply_check(job->runner, routine, node, job->now_us, TRUE, TRUE);

	json_node_unref(node);
	cond_job_free(job);
}

static void
launch_check(ClawtRoutineRunner *self, ClawtRoutine *routine, gint64 now_us)
{
	const gchar *id = clawt_routine_get_id(routine);
	const gchar *agent = clawt_routine_get_string(routine, "agent");
	g_autoptr(GError) error = NULL;
	g_autoptr(ClawtCondition) tree = NULL;
	g_autoptr(JsonObject) state = NULL;
	CondJob *job;
	GTask *task;

	tree = clawt_condition_from_routine(routine, &error);

	if (tree == NULL) {
		g_warning("routine '%s': %s", id,
		          error != NULL ? error->message : "no condition");
		return;
	}

	job = g_new0(CondJob, 1);
	job->runner = g_object_ref(self);
	job->id = g_strdup(id);
	job->tree = g_steal_pointer(&tree);
	job->ctx = make_context(self, agent, now_us);
	state = state_load(self, id);
	job->prior = prior_from_state(state);
	job->now_us = now_us;
	job->generation = self->generation;
	job->cancel = job_started(self);
	clawt_condition_context_set_cancellable(job->ctx, job->cancel);

	g_hash_table_insert(self->in_flight, g_strdup(id), job);

	task = g_task_new(NULL, NULL, cond_done, job);
	g_task_set_task_data(task, job, NULL);
	g_task_run_in_thread(task, cond_thread);
	g_object_unref(task);
}

void
clawt_routine_runner_consider(ClawtRoutineRunner *self, ClawtRoutine *routine)
{
	const gchar *id;
	gint64 now_us;

	if (routine == NULL || !is_conditional(routine))
		return;

	if (!clawt_routine_get_boolean(routine, "enabled"))
		return;

	id = clawt_routine_get_id(routine);

	if (id == NULL || g_hash_table_lookup(self->in_flight, id) != NULL)
		return;

	now_us = clawt_routine_runner_now_us(self);

	if (!check_is_due(self, routine, now_us))
		return;

	/*
	 * A test injects the clock and calls check_now.  The tick takes
	 * the same synchronous path then, so the test does not need a
	 * main loop to see the wake.  The daemon leaves the clock unset
	 * and the look runs off the loop.
	 */
	if (self->clock_func != NULL) {
		g_autoptr(GError) error = NULL;
		g_autoptr(ClawtCondition) tree = NULL;
		JsonNode *eval;

		tree = clawt_condition_from_routine(routine, &error);

		if (tree == NULL) {
			g_warning("routine '%s': %s", id,
			          error != NULL ? error->message : "no condition");
			return;
		}

		g_hash_table_insert(self->in_flight, g_strdup(id),
		                    GINT_TO_POINTER(1));
		eval = evaluate_routine(self, routine, tree, now_us, TRUE, TRUE,
		                        &error);
		g_hash_table_remove(self->in_flight, id);

		if (eval == NULL)
			g_warning("routine '%s': %s", id,
			          error != NULL ? error->message : "the check failed");
		else
			json_node_unref(eval);

		return;
	}

	launch_check(self, routine, now_us);
}

/* ── What a test and the operator call ───────────────────────────── */

static JsonNode *
check_existing(ClawtRoutineRunner *self, const gchar *routine_id,
               gboolean persist, gboolean may_wake, GError **error)
{
	ClawtRoutine *routine;
	g_autoptr(ClawtCondition) tree = NULL;
	gint64 now_us;
	JsonNode *eval;

	g_return_val_if_fail(CLAWT_IS_ROUTINE_RUNNER(self), NULL);

	if (routine_id == NULL || *routine_id == '\0') {
		g_set_error_literal(error, CLAWT_ERROR, CLAWT_ERROR_INVALID_ARGUMENT,
		                    "a routine id is required");
		return NULL;
	}

	routine = (self->config != NULL)
	          ? clawt_config_get_routine(self->config, routine_id) : NULL;

	if (routine == NULL) {
		g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_NOT_FOUND,
		            "there is no routine called '%s'", routine_id);
		return NULL;
	}

	if (!is_conditional(routine)) {
		g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_CONFIG_INVALID,
		            "routine '%s' is not conditional", routine_id);
		return NULL;
	}

	if (g_hash_table_lookup(self->in_flight, routine_id) != NULL) {
		g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_FAILED,
		            "routine '%s' is already being checked", routine_id);
		return NULL;
	}

	tree = clawt_condition_from_routine(routine, error);

	if (tree == NULL)
		return NULL;

	now_us = clawt_routine_runner_now_us(self);
	g_hash_table_insert(self->in_flight, g_strdup(routine_id),
	                    GINT_TO_POINTER(1));
	eval = evaluate_routine(self, routine, tree, now_us, persist, may_wake,
	                        error);
	g_hash_table_remove(self->in_flight, routine_id);
	return eval;
}

JsonNode *
clawt_routine_runner_check_now(ClawtRoutineRunner *self,
                               const gchar *routine_id, GError **error)
{
	return check_existing(self, routine_id, TRUE, TRUE, error);
}

/*
 * Everything routine.test decides before it evaluates: the tree, the
 * agent it runs as and the prior it reads.  Main thread, both forms.
 */
typedef struct {
	ClawtCondition        *tree;
	gchar                 *agent;
	ClawtConditionContext *ctx;
	JsonObject            *prior;
} TestPlan;

static void
test_plan_clear(TestPlan *plan)
{
	g_clear_pointer(&plan->tree, clawt_condition_unref);
	g_clear_pointer(&plan->agent, g_free);
	g_clear_pointer(&plan->ctx, clawt_condition_context_unref);
	g_clear_pointer(&plan->prior, json_object_unref);
}

static gboolean
test_plan(ClawtRoutineRunner *self, const gchar *routine_id, JsonNode *when,
          const gchar *agent_id, TestPlan *plan, GError **error)
{
	ClawtRoutine *routine = NULL;
	const gchar *agent = agent_id;
	g_autoptr(JsonObject) state = NULL;

	memset(plan, 0, sizeof(*plan));

	if (routine_id != NULL && self->config != NULL)
		routine = clawt_config_get_routine(self->config, routine_id);

	if (when == NULL) {
		if (routine == NULL && routine_id != NULL) {
			g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_NOT_FOUND,
			            "there is no routine %s", routine_id);
			return FALSE;
		}

		if (routine == NULL) {
			g_set_error_literal(error, CLAWT_ERROR,
			                    CLAWT_ERROR_INVALID_ARGUMENT,
			                    "routine.test needs a routine or a tree");
			return FALSE;
		}

		/*
		 * A routine with no `when` has no tree, and
		 * clawt_condition_from_routine() says so with a NULL and no
		 * error -- which reached g_task_return_error() as NULL, returned
		 * nothing, and left the deferred reply unsent: `routine test`
		 * hung for ever (VENTURE #447).  Said in the tool's words.
		 */
		plan->tree = clawt_condition_from_routine(routine, error);

		if (plan->tree == NULL) {
			if (error != NULL && *error == NULL)
				g_set_error(error, CLAWT_ERROR,
				            CLAWT_ERROR_INVALID_ARGUMENT,
				            "%s is not a conditional routine",
				            routine_id);
			return FALSE;
		}
	} else {
		plan->tree = clawt_condition_parse_json(when, "when", error);

		if (plan->tree == NULL)
			return FALSE;

		if (!clawt_condition_validate(plan->tree, "when", error)) {
			test_plan_clear(plan);
			return FALSE;
		}
	}

	if (agent == NULL && routine != NULL)
		agent = clawt_routine_get_string(routine, "agent");

	if (agent == NULL || *agent == '\0') {
		g_set_error_literal(error, CLAWT_ERROR, CLAWT_ERROR_INVALID_ARGUMENT,
		                    "routine.test needs an agent");
		test_plan_clear(plan);
		return FALSE;
	}

	plan->agent = g_strdup(agent);
	plan->ctx = make_context(self, agent, clawt_routine_runner_now_us(self));

	if (routine_id != NULL) {
		state = state_load(self, routine_id);
		plan->prior = prior_from_state(state);
	}

	return TRUE;
}

JsonNode *
clawt_routine_runner_test(ClawtRoutineRunner *self, const gchar *routine_id,
                          JsonNode *when, const gchar *agent_id,
                          GError **error)
{
	TestPlan plan;
	JsonNode *eval;

	g_return_val_if_fail(CLAWT_IS_ROUTINE_RUNNER(self), NULL);

	if (!test_plan(self, routine_id, when, agent_id, &plan, error))
		return NULL;

	eval = clawt_condition_evaluate(plan.tree, plan.ctx, plan.prior, error);
	test_plan_clear(&plan);

	if (eval == NULL)
		return NULL;

	/*
	 * Look, do not touch.  The edge, the log and the agent stay as
	 * they were; fired is false so a caller cannot mistake it for a
	 * wake.
	 */
	annotate(eval, FALSE, NULL);
	return eval;
}

/* ── routine.test off the main loop ──────────────────────────────── */

/*
 * One routine.test on a worker.  `outer` is the caller's task and is
 * answered from test_done() on the main thread, after the caps are
 * given back; the worker only evaluates.  The runner is held by both
 * tasks (their source object), so it outlives the job.
 */
typedef struct {
	ClawtRoutineRunner *runner;  /* not owned: the tasks hold it */
	GTask              *outer;   /* owned */
	TestPlan            plan;
	GCancellable       *cancel;  /* owned: stop and the caller cancel it */
	GCancellable       *caller;  /* owned, nullable */
	gulong              linked;  /* on caller, or 0 */
} TestJob;

static void
test_job_free(TestJob *job)
{
	if (job->linked != 0)
		g_cancellable_disconnect(job->caller, job->linked);

	g_clear_object(&job->caller);
	g_clear_object(&job->cancel);
	g_clear_object(&job->outer);
	test_plan_clear(&job->plan);
	g_free(job);
}

/* The caller gave up: so does the evaluation. */
static void
on_test_caller_cancelled(GCancellable *caller, gpointer data)
{
	GCancellable *cancel = data;

	(void)caller;

	g_cancellable_cancel(cancel);
}

static void
test_thread(GTask *task, gpointer source, gpointer data,
            GCancellable *cancellable)
{
	TestJob *job = data;
	g_autoptr(GError) error = NULL;
	JsonNode *node;

	(void)source;
	(void)cancellable;

	node = clawt_condition_evaluate(job->plan.tree, job->plan.ctx,
	                                job->plan.prior, &error);
	job_left(job->runner);

	if (node == NULL)
		g_task_return_error(task, g_steal_pointer(&error));
	else
		g_task_return_pointer(task, node, (GDestroyNotify)json_node_unref);
}

/* Main thread: give the caps back, then answer the caller. */
static void
test_done(GObject *source, GAsyncResult *result, gpointer data)
{
	TestJob *job = data;
	ClawtRoutineRunner *self = job->runner;
	g_autoptr(GError) error = NULL;
	JsonNode *node;
	guint count;

	(void)source;

	node = g_task_propagate_pointer(G_TASK(result), &error);
	job_finished(self, job->cancel);

	count = GPOINTER_TO_UINT(g_hash_table_lookup(self->tests_by_agent,
	                                             job->plan.agent));

	if (count <= 1)
		g_hash_table_remove(self->tests_by_agent, job->plan.agent);
	else
		g_hash_table_insert(self->tests_by_agent, g_strdup(job->plan.agent),
		                    GUINT_TO_POINTER(count - 1));

	if (self->tests_running > 0)
		self->tests_running--;

	if (node != NULL) {
		annotate(node, FALSE, NULL);
		g_task_return_pointer(job->outer, node,
		                      (GDestroyNotify)json_node_unref);
	} else {
		g_task_return_error(job->outer, g_steal_pointer(&error));
	}

	test_job_free(job);
}

void
clawt_routine_runner_test_async(ClawtRoutineRunner  *self,
                                const gchar         *routine_id,
                                JsonNode            *when,
                                const gchar         *agent_id,
                                GCancellable        *cancellable,
                                GAsyncReadyCallback  callback,
                                gpointer             user_data)
{
	g_autoptr(GTask) outer = NULL;
	g_autoptr(GTask) inner = NULL;
	g_autoptr(GError) error = NULL;
	TestJob *job;
	guint mine;

	g_return_if_fail(CLAWT_IS_ROUTINE_RUNNER(self));

	outer = g_task_new(self, cancellable, callback, user_data);
	g_task_set_source_tag(outer, clawt_routine_runner_test_async);

	job = g_new0(TestJob, 1);
	job->runner = self;

	if (!test_plan(self, routine_id, when, agent_id, &job->plan, &error)) {
		test_job_free(job);
		g_task_return_error(outer, g_steal_pointer(&error));
		return;
	}

	/*
	 * A plain refusal, never a queue: a test is somebody waiting at a
	 * prompt, and a queued one would answer a question asked minutes
	 * ago.  One per agent, because each can hold a worker for its
	 * leaves' whole timeout; a few in all, because the workers are the
	 * same ones every scheduled check runs on.
	 */
	mine = GPOINTER_TO_UINT(g_hash_table_lookup(self->tests_by_agent,
	                                            job->plan.agent));

	if (mine >= CLAWT_ROUTINE_TEST_PER_AGENT) {
		g_task_return_new_error(outer, CLAWT_ERROR, CLAWT_ERROR_LOOP_LIMIT,
		                        "a routine test is already running as %s; "
		                        "one at a time per agent, so wait for its "
		                        "answer before asking again",
		                        job->plan.agent);
		test_job_free(job);
		return;
	}

	if (self->tests_running >= CLAWT_ROUTINE_TEST_MAX) {
		g_task_return_new_error(outer, CLAWT_ERROR, CLAWT_ERROR_LOOP_LIMIT,
		                        "%u routine tests are already running, the "
		                        "most there may be at once; try again when "
		                        "one has answered",
		                        (guint)CLAWT_ROUTINE_TEST_MAX);
		test_job_free(job);
		return;
	}

	g_hash_table_insert(self->tests_by_agent, g_strdup(job->plan.agent),
	                    GUINT_TO_POINTER(mine + 1));
	self->tests_running++;

	job->outer = g_steal_pointer(&outer);
	job->cancel = job_started(self);
	clawt_condition_context_set_cancellable(job->plan.ctx, job->cancel);

	if (cancellable != NULL) {
		job->caller = g_object_ref(cancellable);
		job->linked = g_cancellable_connect(
			cancellable, G_CALLBACK(on_test_caller_cancelled),
			job->cancel, NULL);
	}

	/*
	 * Completes on the thread-default context of this call, as the
	 * outer task does: the caller pushes the daemon's own around it.
	 */
	inner = g_task_new(self, NULL, test_done, job);
	g_task_set_source_tag(inner, clawt_routine_runner_test_async);
	g_task_set_task_data(inner, job, NULL);
	g_task_run_in_thread(inner, test_thread);
}

JsonNode *
clawt_routine_runner_test_finish(ClawtRoutineRunner  *self,
                                 GAsyncResult        *result,
                                 GError             **error)
{
	g_return_val_if_fail(CLAWT_IS_ROUTINE_RUNNER(self), NULL);
	g_return_val_if_fail(g_task_is_valid(result, self), NULL);

	return g_task_propagate_pointer(G_TASK(result), error);
}

guint
clawt_routine_runner_tests_running(ClawtRoutineRunner *self)
{
	g_return_val_if_fail(CLAWT_IS_ROUTINE_RUNNER(self), 0);

	return self->tests_running;
}

static void
add_check_row(JsonBuilder *builder, JsonObject *row)
{
	JsonNode *node;

	node = json_node_new(JSON_NODE_OBJECT);
	json_node_init_object(node, row);
	json_builder_add_value(builder, node);
}

JsonNode *
clawt_routine_runner_history(ClawtRoutineRunner *self,
                             const gchar *routine_id, guint limit)
{
	g_autoptr(JsonBuilder) builder = NULL;
	g_autoptr(GPtrArray) stored = NULL;
	GPtrArray *rows;
	guint i;
	guint start;

	g_return_val_if_fail(CLAWT_IS_ROUTINE_RUNNER(self), NULL);
	g_return_val_if_fail(routine_id != NULL, NULL);

	if (limit == 0 || limit > CLAWT_CONDITION_LOG_KEEP)
		limit = CLAWT_CONDITION_LOG_KEEP;

	builder = json_builder_new();
	json_builder_begin_object(builder);
	json_builder_set_member_name(builder, "id");
	json_builder_add_string_value(builder, routine_id);
	json_builder_set_member_name(builder, "checks");
	json_builder_begin_array(builder);

	if (self->condition_store != NULL) {
		stored = clawt_task_store_condition_history(self->condition_store,
		                                            routine_id, limit);

		for (i = 0; stored != NULL && i < stored->len; i++)
			add_check_row(builder, g_ptr_array_index(stored, i));
	} else {
		rows = g_hash_table_lookup(self->cond_log, routine_id);
		start = 0;

		if (rows != NULL && rows->len > limit)
			start = rows->len - limit;

		for (i = start; rows != NULL && i < rows->len; i++)
			add_check_row(builder, g_ptr_array_index(rows, i));
	}

	json_builder_end_array(builder);
	json_builder_end_object(builder);
	return json_builder_get_root(builder);
}

void
clawt_routine_runner_set_clock(ClawtRoutineRunner *self,
                               ClawtRoutineClockFunc func, gpointer user_data)
{
	g_return_if_fail(CLAWT_IS_ROUTINE_RUNNER(self));

	self->clock_func = func;
	self->clock_data = user_data;
}

void
clawt_routine_runner_set_context_func(ClawtRoutineRunner *self,
                                      ClawtRoutineContextFunc func,
                                      gpointer user_data)
{
	g_return_if_fail(CLAWT_IS_ROUTINE_RUNNER(self));

	self->context_func = func;
	self->context_data = user_data;
}

void
clawt_routine_runner_set_command(ClawtRoutineRunner *self,
                                 ClawtConditionCommandFunc func,
                                 gpointer user_data)
{
	g_return_if_fail(CLAWT_IS_ROUTINE_RUNNER(self));

	self->command_func = func;
	self->command_data = user_data;
}

void
clawt_routine_runner_set_query(ClawtRoutineRunner *self,
                               ClawtConditionQueryFunc func,
                               gpointer user_data)
{
	g_return_if_fail(CLAWT_IS_ROUTINE_RUNNER(self));

	self->query_func = func;
	self->query_data = user_data;
}

void
clawt_routine_runner_set_store(ClawtRoutineRunner *self, ClawtTaskStore *store)
{
	g_return_if_fail(CLAWT_IS_ROUTINE_RUNNER(self));

	self->condition_store = store;
}

void
clawt_routine_runner_set_incident_func(ClawtRoutineRunner *self,
                                       ClawtRoutineIncidentFunc func,
                                       gpointer user_data)
{
	g_return_if_fail(CLAWT_IS_ROUTINE_RUNNER(self));

	self->incident_func = func;
	self->incident_data = user_data;
}

void
clawt_routine_runner_set_disable_func(ClawtRoutineRunner *self,
                                      ClawtRoutineDisableFunc func,
                                      gpointer user_data)
{
	g_return_if_fail(CLAWT_IS_ROUTINE_RUNNER(self));

	self->disable_func = func;
	self->disable_data = user_data;
}

void
clawt_routine_runner_set_fired_func(ClawtRoutineRunner *self,
                                    ClawtRoutineFiredFunc func,
                                    gpointer user_data)
{
	g_return_if_fail(CLAWT_IS_ROUTINE_RUNNER(self));

	self->fired_func = func;
	self->fired_data = user_data;
}
