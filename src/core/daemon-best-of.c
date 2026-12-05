/*
 * daemon-best-of.c - One brief, N attempts, a reasoned pick.
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * A best-of group is not delivered and is not finished by its assignee.
 * Its candidates are.  When every candidate has finished, one consult
 * goes to the reviewer; the operator's card (or auto_pick) chooses; one
 * settle notice folds every result for the delegator.  Candidates are
 * never told they are one of N, and their spend does not climb the tree.
 */

#include "clawtilla.h"

#include <string.h>

#include "core/clawt-daemon.h"
#include "core/clawt-daemon-private.h"

#define BEST_OF_DECISION_PREFIX "best-of-"
/* Same bound as the task.diff hold.  A ranking consult is a mailbox
 * message, not a tool result, so a larger diff is cut and named rather
 * than given a held-result id. */
#define BEST_OF_DIFF_MAX ((gsize)(512 * 1024))

typedef struct {
	ClawtDaemon *daemon;
	gchar       *group_id;
} BestOfTick;

typedef enum {
	BEST_OF_PICK_REJECT = 0,
	BEST_OF_PICK_ACCEPT,
	BEST_OF_PICK_CHILD
} BestOfPickKind;

static gint candidate_order(gconstpointer a, gconstpointer b);
static GPtrArray *sorted_children(ClawtDaemon *self, const gchar *group_id);
static gboolean children_settled(ClawtDaemon *self, ClawtTask *group,
                                 guint *out_live);
static void disarm(ClawtDaemon *self, const gchar *group_id);
static void arm(ClawtDaemon *self, ClawtTask *group);
static void cancel_stragglers(ClawtDaemon *self, ClawtTask *group,
                              const gchar *reason);
static gboolean post_card(ClawtDaemon *self, ClawtTask *group);
static gboolean send_consult(ClawtDaemon *self, ClawtTask *group);
static void begin_review(ClawtDaemon *self, ClawtTask *group);
static void maybe_rank(ClawtDaemon *self, ClawtTask *group);
static const gchar *chosen_child_id(ClawtDaemon *self, ClawtTask *group);
static gboolean apply_pick(ClawtDaemon *self, ClawtTask *group,
                           const gchar *child_id, GError **error);

static gint
candidate_order(
	gconstpointer a,
	gconstpointer b
){
	ClawtTask *left;
	ClawtTask *right;
	gint li;
	gint ri;

	left = *(ClawtTask **)a;
	right = *(ClawtTask **)b;
	li = clawt_task_get_candidate_index(left);
	ri = clawt_task_get_candidate_index(right);

	if (li < ri)
		return -1;
	if (li > ri)
		return 1;

	return 0;
}

static GPtrArray *
sorted_children(
	ClawtDaemon *self,
	const gchar *group_id
){
	GPtrArray *kids;

	kids = clawt_task_manager_list_children(self->tasks, group_id);

	if (kids == NULL)
		return g_ptr_array_new();

	g_ptr_array_sort(kids, candidate_order);

	return kids;
}

/*
 * A group is ready to rank when nothing it spawned is still open.
 * Zero children is not "ready": that group was never started properly
 * and resume fails it instead of asking a reviewer to pick from nothing.
 */
static gboolean
children_settled(
	ClawtDaemon *self,
	ClawtTask   *group,
	guint       *out_live
){
	g_autoptr(GPtrArray) kids = NULL;
	guint live;
	guint open;

	kids = sorted_children(self, clawt_task_get_id(group));
	live = kids->len;
	open = clawt_task_manager_count_unfinished_children(
		self->tasks, clawt_task_get_id(group));

	if (out_live != NULL)
		*out_live = live;

	return live > 0 && open == 0;
}

static void
disarm(
	ClawtDaemon *self,
	const gchar *group_id
){
	gpointer stolen_key = NULL;
	gpointer stolen_value = NULL;
	GSource *source;

	if (self->best_of_deadlines == NULL || group_id == NULL)
		return;

	if (!g_hash_table_steal_extended(self->best_of_deadlines, group_id,
	                                 &stolen_key, &stolen_value))
		return;

	source = stolen_value;
	g_free(stolen_key);

	/*
	 * The callback that is on the stack owns the dispatch.  Destroying
	 * that source here finalises it before it returns.  Dropping the
	 * hash's ref is enough; G_SOURCE_REMOVE destroys it on the way out.
	 */
	if (source != self->best_of_firing)
		g_source_destroy(source);

	g_source_unref(source);
}

static void
tick_free(
	gpointer data
){
	BestOfTick *tick = data;

	if (tick == NULL)
		return;

	/* The hash is the callback's.  Freeing the tick must not disarm. */
	g_free(tick->group_id);
	g_free(tick);
}

static gboolean
on_deadline(
	gpointer data
){
	BestOfTick *tick = data;
	ClawtDaemon *self;
	ClawtTask *group;
	g_autofree gchar *group_id = NULL;
	g_autofree gchar *reason = NULL;
	GSource *source;

	self = tick->daemon;
	group_id = g_strdup(tick->group_id);
	source = NULL;

	if (self->best_of_deadlines != NULL)
		source = g_hash_table_lookup(self->best_of_deadlines, group_id);

	self->best_of_firing = source;
	group = clawt_task_manager_get(self->tasks, group_id);

	if (group != NULL && clawt_task_is_best_of_group(group) &&
	    clawt_task_get_state(group) == CLAWT_TASK_RUNNING) {
		reason = g_strdup_printf(
			"the best-of deadline of %d seconds passed",
			clawt_task_get_deadline_seconds(group));
		cancel_stragglers(self, group, reason);
		group = clawt_task_manager_get(self->tasks, group_id);

		if (group != NULL &&
		    clawt_task_get_state(group) == CLAWT_TASK_RUNNING)
			maybe_rank(self, group);
	}

	disarm(self, group_id);
	self->best_of_firing = NULL;

	return G_SOURCE_REMOVE;
}

static void
arm(
	ClawtDaemon *self,
	ClawtTask   *group
){
	const gchar *id;
	gint64 now;
	gint64 at;
	gint64 left;
	gint seconds;
	BestOfTick *tick;
	GSource *source;

	if (group == NULL || clawt_task_get_state(group) != CLAWT_TASK_RUNNING)
		return;

	seconds = clawt_task_get_deadline_seconds(group);
	at = clawt_task_get_deadline_at(group);

	if (seconds <= 0 && at <= 0)
		return;

	id = clawt_task_get_id(group);

	if (self->best_of_deadlines != NULL &&
	    g_hash_table_contains(self->best_of_deadlines, id))
		return;

	now = g_get_real_time() / G_USEC_PER_SEC;

	if (at <= 0) {
		at = now + (gint64)seconds;
		clawt_task_set_deadline_at(group, at);
		clawt_task_manager_save(self->tasks, group,
		                        "best-of deadline armed");
	}

	left = at - now;

	if (left < 1)
		left = 1;

	if (left > G_MAXUINT)
		left = G_MAXUINT;

	if (self->best_of_deadlines == NULL)
		self->best_of_deadlines = g_hash_table_new_full(
			g_str_hash, g_str_equal, g_free, NULL);

	tick = g_new0(BestOfTick, 1);
	tick->daemon = self;
	tick->group_id = g_strdup(id);
	source = clawt_timeout_add_seconds_full((guint)left, on_deadline, tick,
	                                        tick_free);
	g_hash_table_insert(self->best_of_deadlines, g_strdup(id), source);
}

static void
cancel_stragglers(
	ClawtDaemon *self,
	ClawtTask   *group,
	const gchar *reason
){
	g_autoptr(GPtrArray) kids = NULL;
	guint i;

	kids = sorted_children(self, clawt_task_get_id(group));

	for (i = 0; i < kids->len; i++) {
		ClawtTask *child;

		child = g_ptr_array_index(kids, i);

		if (clawt_task_is_finished(child))
			continue;

		clawt_task_manager_cancel(self->tasks, clawt_task_get_id(child),
		                          reason, "clawtilla");
	}
}

static void
delete_decision(
	ClawtDaemon *self,
	ClawtTask   *group
){
	g_autofree gchar *id = NULL;

	if (self->decisions == NULL || group == NULL)
		return;

	id = g_strconcat(BEST_OF_DECISION_PREFIX, clawt_task_get_id(group),
	                 NULL);
	clawt_decision_store_delete(self->decisions, id, NULL);
}

static gdouble
candidate_spend(
	ClawtDaemon *self,
	ClawtTask   *task
){
	if (self->guard == NULL || task == NULL)
		return 0;

	return clawt_loop_guard_get_task_spend(self->guard,
	                                       clawt_task_get_id(task));
}

static gdouble
group_spend(
	ClawtDaemon *self,
	ClawtTask   *group
){
	g_autoptr(GPtrArray) kids = NULL;
	gdouble sum = 0;
	guint i;

	kids = sorted_children(self, clawt_task_get_id(group));

	for (i = 0; i < kids->len; i++)
		sum += candidate_spend(self, g_ptr_array_index(kids, i));

	return sum;
}

static gchar *
candidate_diffstat(
	ClawtTask *task
){
	const gchar *path;
	const gchar *base;
	g_autoptr(GError) error = NULL;
	gchar *stat;

	path = clawt_task_get_checkout_path(task);
	base = clawt_task_get_checkout_base(task);

	if (path == NULL || base == NULL)
		return g_strdup("");

	stat = clawt_task_checkout_diffstat_sync(path, base, &error);

	if (stat == NULL)
		return g_strdup("");

	return stat;
}

static gchar *
candidate_diff(
	ClawtTask *task,
	gboolean  *truncated
){
	const gchar *path;
	const gchar *base;
	g_autoptr(GError) error = NULL;

	if (truncated != NULL)
		*truncated = FALSE;

	path = clawt_task_get_checkout_path(task);
	base = clawt_task_get_checkout_base(task);

	if (path == NULL || base == NULL)
		return g_strdup("");

	return clawt_task_checkout_diff_sync(path, base, BEST_OF_DIFF_MAX,
	                                     truncated, &error);
}

static ClawtRoom *
review_room(
	ClawtDaemon *self,
	ClawtTask   *group,
	const gchar *reviewer
){
	ClawtRoom *room = NULL;
	const gchar *origin;
	const gchar *room_id;

	if (self->rooms == NULL || reviewer == NULL)
		return NULL;

	room_id = clawt_task_get_room(group);
	origin = clawt_task_get_origin(group);

	if (room_id != NULL)
		room = clawt_room_manager_get(self->rooms, room_id);

	if (room != NULL && !clawt_room_has_member(room, reviewer))
		room = NULL;

	if (room == NULL && origin != NULL &&
	    g_strcmp0(origin, reviewer) != 0)
		room = clawt_room_manager_get_direct(self->rooms, reviewer, origin);

	/* A reviewer who is the origin has no direct room with themselves. */
	if (room == NULL && room_id != NULL)
		room = clawt_room_manager_get(self->rooms, room_id);

	return room;
}

static void
append_candidate_for(
	ClawtDaemon *self,
	GString     *body,
	ClawtTask   *child,
	guint        index,
	guint        total
){
	g_autofree gchar *result = NULL;
	g_autofree gchar *stat = NULL;
	g_autofree gchar *diff = NULL;
	g_autofree gchar *escaped = NULL;
	gboolean truncated = FALSE;
	const gchar *nick;

	nick = clawt_enum_to_nick(CLAWT_TYPE_TASK_STATE,
	                          clawt_task_get_state(child));
	result = clawt_preamble_escape(clawt_task_get_result(child));
	stat = candidate_diffstat(child);
	diff = candidate_diff(child, &truncated);

	g_string_append_printf(
		body,
		"Candidate %u of %u: %s, assignee %s, model %s, state %s, "
		"spent $%.4f%s.\n",
		index, total, clawt_task_get_id(child),
		clawt_task_get_assignee(child) != NULL
			? clawt_task_get_assignee(child) : "nobody",
		clawt_task_get_model(child) != NULL
			? clawt_task_get_model(child) : "(unset)",
		nick != NULL ? nick : "unknown",
		candidate_spend(self, child),
		clawt_task_get_result_inferred(child)
			? ", result inferred from the turn ending" : "");

	if (result != NULL && *result != '\0')
		g_string_append_printf(body, "Result:\n%s\n", result);
	else
		g_string_append(body, "Result: (nothing written)\n");

	if (stat != NULL && *stat != '\0')
		g_string_append_printf(body, "Diffstat:\n%s\n", stat);

	if (diff != NULL && *diff != '\0') {
		escaped = clawt_preamble_escape_all(diff);
		g_string_append_printf(body, "Diff:\n%s\n", escaped);
	}

	if (truncated)
		g_string_append(body,
			"The diff was cut. Read the rest with task.diff.\n");

	g_string_append_c(body, '\n');
}

static gboolean
send_consult(
	ClawtDaemon *self,
	ClawtTask   *group
){
	const gchar *reviewer;
	ClawtRoom *room;
	g_autoptr(GPtrArray) kids = NULL;
	g_autoptr(GString) body = NULL;
	g_autoptr(ClawtMessage) message = NULL;
	g_autoptr(GError) error = NULL;
	guint i;

	reviewer = clawt_task_get_reviewer(group);

	if (self->router == NULL || reviewer == NULL)
		return FALSE;

	room = review_room(self, group, reviewer);

	if (room == NULL)
		return FALSE;

	kids = sorted_children(self, clawt_task_get_id(group));
	body = g_string_new("");
	g_string_append_printf(
		body,
		"[clawtilla] Best-of %s (%s) is ready for you to rank. "
		"Rank the candidates and name the one to keep with "
		"clawtilla_rank_candidates. pick is a candidate id, accept, "
		"or reject. A diff longer than the message was cut; task.diff "
		"has the rest.\n\n",
		clawt_task_get_id(group), clawt_task_get_title(group));

	for (i = 0; i < kids->len; i++)
		append_candidate_for(self, body, g_ptr_array_index(kids, i),
		                     i + 1, kids->len);

	message = clawt_message_new(clawt_room_get_id(room), CLAWT_SYSTEM_SENDER,
	                            body->str);
	clawt_message_set_consult(message, CLAWT_CONSULT_ASKED);
	clawt_message_set_task_id(message, clawt_task_get_id(group));
	clawt_message_set_composed(message, TRUE);
	clawt_message_set_depth(message, 0);
	clawt_message_set_invites_reply(message, TRUE);
	clawt_message_set_only_for(message, reviewer);

	if (clawt_mailbox_router_send(self->router, message, &error) < 0) {
		g_warning("best-of %s: could not ask %s: %s",
		          clawt_task_get_id(group), reviewer,
		          error != NULL ? error->message : "unknown");
		return FALSE;
	}

	return TRUE;
}

static gboolean
post_card(
	ClawtDaemon *self,
	ClawtTask   *group
){
	g_autofree gchar *id = NULL;
	g_autoptr(ClawtDecision) existing = NULL;
	g_autoptr(ClawtDecision) decision = NULL;
	g_autoptr(GPtrArray) options = NULL;
	g_autoptr(GPtrArray) kids = NULL;
	g_autoptr(GString) question = NULL;
	g_autofree gchar *stored = NULL;
	const gchar *pick;
	const gchar *reasons;
	const gchar *order;
	guint i;
	gboolean waiting;

	if (self->decisions == NULL || group == NULL)
		return FALSE;

	id = g_strconcat(BEST_OF_DECISION_PREFIX, clawt_task_get_id(group),
	                 NULL);
	existing = clawt_decision_store_get(self->decisions, id);

	if (existing != NULL)
		return TRUE;

	waiting = !clawt_task_is_finished(group);
	pick = clawt_task_get_rank_pick(group);
	reasons = clawt_task_get_rank_reasons(group);
	order = clawt_task_get_rank_order(group);
	options = g_ptr_array_new_with_free_func(g_free);
	kids = sorted_children(self, clawt_task_get_id(group));
	question = g_string_new("");

	g_string_append_printf(
		question,
		"Best-of %s (%s). %s\n\n"
		"Accept the pick, choose another, or reject all. "
		"Each id below can be read with task.diff.\n",
		clawt_task_get_id(group), clawt_task_get_title(group),
		waiting ? "Nothing is chosen until you answer."
		        : "The pick already stands; this card records it.");

	if (order != NULL && *order != '\0')
		g_string_append_printf(question, "\nRanking: %s\n", order);

	if (pick != NULL && *pick != '\0')
		g_string_append_printf(question, "Recommended pick: %s\n", pick);

	if (reasons != NULL && *reasons != '\0')
		g_string_append_printf(question, "Reasons: %s\n", reasons);

	if (clawt_task_get_rank_merge(group) != NULL)
		g_string_append_printf(question, "Merge suggestion: %s\n",
		                       clawt_task_get_rank_merge(group));

	g_string_append_c(question, '\n');

	if (pick != NULL && *pick != '\0')
		g_ptr_array_add(options, g_strdup("accept"));

	for (i = 0; i < kids->len; i++) {
		ClawtTask *child;
		ClawtTaskState state;
		const gchar *nick;

		child = g_ptr_array_index(kids, i);
		state = clawt_task_get_state(child);
		nick = clawt_enum_to_nick(CLAWT_TYPE_TASK_STATE, state);

		/*
		 * After a settle the winner is chosen and the rest not-chosen.
		 * The card still has to name them, or an answer of the winner's
		 * id cannot match.
		 */
		if (state != CLAWT_TASK_COMPLETED && state != CLAWT_TASK_CHOSEN &&
		    state != CLAWT_TASK_NOT_CHOSEN)
			continue;

		g_ptr_array_add(options, g_strdup(clawt_task_get_id(child)));
		g_string_append_printf(
			question, "%s  %s  %s  $%.4f\n",
			clawt_task_get_id(child),
			clawt_task_get_assignee(child) != NULL
				? clawt_task_get_assignee(child) : "nobody",
			nick != NULL ? nick : "unknown",
			candidate_spend(self, child));
	}

	g_ptr_array_add(options, g_strdup("reject"));
	g_ptr_array_add(options, NULL);

	decision = clawt_decision_new(id, clawt_task_get_origin(group) != NULL
	                                  ? clawt_task_get_origin(group) : "user",
	                              question->str);
	clawt_decision_set_options(decision,
	                           (const gchar * const *)options->pdata);
	clawt_decision_set_task(decision, clawt_task_get_id(group));

	if (waiting)
		clawt_decision_set_default(
			decision, "reject",
			"nothing is chosen until you answer; rejecting leaves every "
			"attempt as it finished");
	else
		clawt_decision_set_default(
			decision, "accept",
			"the pick already stands; answering confirms it");

	stored = clawt_decision_store_post(self->decisions, decision, NULL);

	if (stored == NULL)
		return FALSE;

	clawt_daemon_publish_decision_asked(self, decision);

	return TRUE;
}

static void
begin_review(
	ClawtDaemon *self,
	ClawtTask   *group
){
	const gchar *reviewer;

	if (group == NULL || clawt_task_get_rank_sent(group))
		return;

	if (clawt_task_get_state(group) != CLAWT_TASK_RANKING)
		return;

	reviewer = clawt_task_get_reviewer(group);

	/*
	 * No model turn for the operator.  auto_pick does not invent a
	 * pick the reviewer never made; the card is the verdict.
	 */
	if (reviewer == NULL || g_strcmp0(reviewer, "user") == 0) {
		if (post_card(self, group)) {
			clawt_task_set_rank_sent(group, TRUE);
			clawt_task_manager_save(self->tasks, group,
			                        "best-of card posted");
		}

		clawt_task_manager_best_of_set(self->tasks, clawt_task_get_id(group),
		                               CLAWT_TASK_AWAITING_PICK, NULL, NULL);
		return;
	}

	if (!send_consult(self, group))
		return;

	clawt_task_set_rank_sent(group, TRUE);
	clawt_task_manager_save(self->tasks, group, "best-of ranking asked");
}

static void
maybe_rank(
	ClawtDaemon *self,
	ClawtTask   *group
){
	guint live = 0;

	if (group == NULL || !clawt_task_is_best_of_group(group))
		return;

	if (clawt_task_get_state(group) != CLAWT_TASK_RUNNING)
		return;

	if (!children_settled(self, group, &live)) {
		if (live == 0 && clawt_task_get_best_of_count(group) == 0)
			clawt_task_manager_best_of_set(
				self->tasks, clawt_task_get_id(group),
				CLAWT_TASK_FAILED, NULL,
				"best-of group has no candidates");
		return;
	}

	clawt_task_manager_best_of_set(self->tasks, clawt_task_get_id(group),
	                               CLAWT_TASK_RANKING, NULL, NULL);
}

static void
on_group_state(
	ClawtDaemon *self,
	ClawtTask   *group
){
	ClawtTaskState state;
	guint live = 0;

	state = clawt_task_get_state(group);

	if (state != CLAWT_TASK_RUNNING)
		disarm(self, clawt_task_get_id(group));

	if (state == CLAWT_TASK_FAILED || state == CLAWT_TASK_CANCELLED)
		delete_decision(self, group);

	if (state == CLAWT_TASK_RUNNING) {
		if (children_settled(self, group, &live))
			maybe_rank(self, group);
		else if (live == 0 && clawt_task_get_best_of_count(group) == 0)
			maybe_rank(self, group);
		else
			arm(self, group);
		return;
	}

	if (state == CLAWT_TASK_RANKING)
		begin_review(self, group);
}

void
clawt_daemon_best_of_on_changed(
	ClawtDaemon *self,
	ClawtTask   *task
){
	ClawtTask *group;

	if (self == NULL || task == NULL || self->tasks == NULL)
		return;

	if (clawt_task_is_best_of_group(task)) {
		on_group_state(self, task);
		return;
	}

	if (!clawt_task_is_best_of_candidate(task))
		return;

	group = clawt_task_manager_get(self->tasks, clawt_task_get_parent_id(task));

	if (group == NULL || !clawt_task_is_best_of_group(group))
		return;

	if (clawt_task_get_state(group) != CLAWT_TASK_RUNNING)
		return;

	maybe_rank(self, group);
}

static void
resume_one(
	ClawtDaemon *self,
	ClawtTask   *group
){
	ClawtTaskState state;
	gint64 now;
	guint live = 0;

	state = clawt_task_get_state(group);
	now = g_get_real_time() / G_USEC_PER_SEC;

	if (state == CLAWT_TASK_RUNNING) {
		if (children_settled(self, group, &live)) {
			clawt_task_manager_best_of_set(
				self->tasks, clawt_task_get_id(group),
				CLAWT_TASK_RANKING, NULL, NULL);
			return;
		}

		if (live == 0 && clawt_task_get_best_of_count(group) == 0) {
			clawt_task_manager_best_of_set(
				self->tasks, clawt_task_get_id(group),
				CLAWT_TASK_FAILED, NULL,
				"best-of group has no candidates");
			return;
		}

		if (clawt_task_get_deadline_at(group) > 0 &&
		    clawt_task_get_deadline_at(group) <= now) {
			g_autofree gchar *reason = g_strdup_printf(
				"the best-of deadline of %d seconds passed",
				clawt_task_get_deadline_seconds(group));

			cancel_stragglers(self, group, reason);

			if (clawt_task_get_state(group) == CLAWT_TASK_RUNNING)
				maybe_rank(self, group);
			return;
		}

		arm(self, group);
		return;
	}

	if (state == CLAWT_TASK_RANKING && !clawt_task_get_rank_sent(group)) {
		begin_review(self, group);
		return;
	}

	if (state == CLAWT_TASK_AWAITING_PICK)
		post_card(self, group);

	if (state == CLAWT_TASK_FAILED || state == CLAWT_TASK_CANCELLED)
		delete_decision(self, group);
}

void
clawt_daemon_best_of_resume(
	ClawtDaemon *self
){
	g_autoptr(GPtrArray) tasks = NULL;
	guint i;

	if (self == NULL || self->tasks == NULL)
		return;

	tasks = clawt_task_manager_list(self->tasks, NULL, FALSE);

	for (i = 0; tasks != NULL && i < tasks->len; i++) {
		ClawtTask *task;

		task = g_ptr_array_index(tasks, i);

		if (clawt_task_is_best_of_group(task))
			resume_one(self, task);
	}
}

void
clawt_daemon_best_of_stop(
	ClawtDaemon *self
){
	g_autoptr(GList) keys = NULL;
	GList *key;

	if (self == NULL || self->best_of_deadlines == NULL)
		return;

	keys = g_hash_table_get_keys(self->best_of_deadlines);

	for (key = keys; key != NULL; key = key->next)
		disarm(self, key->data);

	g_hash_table_destroy(self->best_of_deadlines);
	self->best_of_deadlines = NULL;
	self->best_of_firing = NULL;
}

gboolean
clawt_daemon_best_of_describe_settle(
	ClawtDaemon *self,
	ClawtTask   *task,
	gint         state,
	GString     *body
){
	g_autoptr(GPtrArray) kids = NULL;
	const gchar *nick;
	guint i;

	if (self == NULL || task == NULL || body == NULL)
		return FALSE;

	if (!clawt_task_is_best_of_group(task))
		return FALSE;

	if (!clawt_task_state_is_finished((ClawtTaskState)state))
		return FALSE;

	nick = clawt_enum_to_nick(CLAWT_TYPE_TASK_STATE, state);
	kids = sorted_children(self, clawt_task_get_id(task));

	g_string_append_printf(
		body,
		"Best-of %s is %s. %u attempts, one result.\n",
		clawt_task_get_id(task),
		nick != NULL ? nick : "finished",
		kids->len);

	if (clawt_task_get_rank_pick(task) != NULL)
		g_string_append_printf(body, "Chosen: %s\n",
		                       clawt_task_get_rank_pick(task));

	if (clawt_task_get_rank_merge(task) != NULL &&
	    *clawt_task_get_rank_merge(task) != '\0') {
		g_autofree gchar *merge = clawt_preamble_escape(
			clawt_task_get_rank_merge(task));

		g_string_append_printf(body, "Merge suggestion:\n%s\n", merge);
	}

	for (i = 0; i < kids->len; i++) {
		ClawtTask *child;
		g_autofree gchar *text = NULL;
		g_autofree gchar *label = NULL;
		const gchar *child_nick;
		const gchar *raw;

		child = g_ptr_array_index(kids, i);
		child_nick = clawt_enum_to_nick(CLAWT_TYPE_TASK_STATE,
		                                clawt_task_get_state(child));
		raw = clawt_task_get_result(child);

		if (raw == NULL || *raw == '\0')
			raw = clawt_task_get_reason(child);

		text = clawt_preamble_escape(raw);
		label = g_strdup_printf("%s, %s, %s",
		                        clawt_task_get_id(child),
		                        clawt_task_get_assignee(child) != NULL
		                            ? clawt_task_get_assignee(child)
		                            : "nobody",
		                        child_nick != NULL ? child_nick : "finished");
		clawt_merge_append_section(body, i + 1, kids->len, label,
		                           text != NULL ? text : "");
	}

	return TRUE;
}

static const gchar *
chosen_child_id(
	ClawtDaemon *self,
	ClawtTask   *group
){
	g_autoptr(GPtrArray) kids = NULL;
	const gchar *pick;
	guint i;

	pick = clawt_task_get_rank_pick(group);
	kids = sorted_children(self, clawt_task_get_id(group));

	for (i = 0; i < kids->len; i++) {
		ClawtTask *child;

		child = g_ptr_array_index(kids, i);

		if (clawt_task_get_state(child) == CLAWT_TASK_CHOSEN)
			return clawt_task_get_id(child);
	}

	return pick;
}

static gboolean
apply_pick(
	ClawtDaemon  *self,
	ClawtTask    *group,
	const gchar  *child_id,
	GError      **error
){
	ClawtTask *winner;
	g_autoptr(GPtrArray) kids = NULL;
	g_autoptr(GString) result = NULL;
	guint i;

	winner = clawt_task_manager_get(self->tasks, child_id);

	if (winner == NULL ||
	    g_strcmp0(clawt_task_get_parent_id(winner),
	              clawt_task_get_id(group)) != 0) {
		g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_NOT_FOUND,
		            "%s is not a candidate of %s",
		            child_id != NULL ? child_id : "(none)",
		            clawt_task_get_id(group));
		return FALSE;
	}

	if (clawt_task_get_state(winner) != CLAWT_TASK_COMPLETED) {
		g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_INVALID_ARGUMENT,
		            "only a completed candidate can be chosen; %s is %s",
		            child_id,
		            clawt_enum_to_nick(CLAWT_TYPE_TASK_STATE,
		                               clawt_task_get_state(winner)));
		return FALSE;
	}

	kids = sorted_children(self, clawt_task_get_id(group));

	for (i = 0; i < kids->len; i++) {
		ClawtTask *child;
		ClawtTaskState next;

		child = g_ptr_array_index(kids, i);

		if (clawt_task_get_state(child) != CLAWT_TASK_COMPLETED)
			continue;

		next = (child == winner) ? CLAWT_TASK_CHOSEN : CLAWT_TASK_NOT_CHOSEN;
		clawt_task_manager_best_of_set(self->tasks, clawt_task_get_id(child),
		                               next, NULL, NULL);
	}

	/*
	 * The group's one VENTURE link is the winning branch.  Copied
	 * before the group is completed, so the settle and the mirror both
	 * see it.
	 */
	clawt_task_set_checkout(group,
	                        clawt_task_get_checkout_repo(winner),
	                        clawt_task_get_checkout_path(winner),
	                        clawt_task_get_checkout_branch(winner),
	                        clawt_task_get_checkout_base(winner),
	                        clawt_task_get_checkout_mode(winner));
	clawt_task_set_checkout_guest(group,
	                              clawt_task_get_checkout_guest(winner));
	clawt_task_set_rank_pick(group, child_id);

	result = g_string_new("");

	if (clawt_task_get_result(winner) != NULL)
		g_string_append(result, clawt_task_get_result(winner));

	if (clawt_task_get_rank_merge(group) != NULL &&
	    *clawt_task_get_rank_merge(group) != '\0') {
		if (result->len > 0)
			g_string_append(result, "\n\n");

		g_string_append_printf(result, "Merge suggestion:\n%s",
		                       clawt_task_get_rank_merge(group));
	}

	clawt_task_manager_best_of_set(
		self->tasks, clawt_task_get_id(group), CLAWT_TASK_COMPLETED,
		result->len > 0 ? result->str : NULL, NULL);

	return TRUE;
}

static gboolean
finish_reject(
	ClawtDaemon *self,
	ClawtTask   *group
){
	clawt_task_manager_best_of_set(
		self->tasks, clawt_task_get_id(group), CLAWT_TASK_FAILED, NULL,
		"every candidate was rejected");

	return TRUE;
}

static gboolean
already_settled(
	ClawtDaemon      *self,
	ClawtTask        *group,
	BestOfPickKind    kind,
	const gchar      *pick,
	GError          **error
){
	const gchar *chosen;
	gboolean same;

	if (!clawt_task_is_finished(group))
		return FALSE;

	chosen = chosen_child_id(self, group);
	same = FALSE;

	if (kind == BEST_OF_PICK_REJECT &&
	    clawt_task_get_state(group) == CLAWT_TASK_FAILED)
		same = TRUE;
	else if (kind == BEST_OF_PICK_ACCEPT && chosen != NULL)
		same = TRUE;
	else if (kind == BEST_OF_PICK_CHILD && chosen != NULL &&
	         g_strcmp0(pick, chosen) == 0)
		same = TRUE;

	if (same)
		return TRUE;

	g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_INVALID_ARGUMENT,
	            "the pick already stands");

	return TRUE;
}

static void
record_ranking(
	ClawtDaemon *self,
	ClawtTask   *group,
	const gchar *pick,
	const gchar *ranking,
	const gchar *reasons,
	const gchar *merge_suggestion,
	BestOfPickKind kind
){
	if (ranking != NULL)
		clawt_task_set_rank_order(group, ranking);

	if (reasons != NULL)
		clawt_task_set_rank_reasons(group, reasons);

	if (merge_suggestion != NULL)
		clawt_task_set_rank_merge(group, merge_suggestion);

	if (kind == BEST_OF_PICK_CHILD && pick != NULL)
		clawt_task_set_rank_pick(group, pick);

	clawt_task_manager_save(self->tasks, group, "best-of ranking recorded");
}

gchar *
clawt_daemon_tasks_rank(
	ClawtDaemon  *self,
	const gchar  *who,
	const gchar  *group_id,
	const gchar  *pick,
	const gchar  *ranking,
	const gchar  *reasons,
	const gchar  *merge_suggestion,
	GError      **error
){
	ClawtTask *group;
	const gchar *reviewer;
	BestOfPickKind kind;
	const gchar *child_id;
	gboolean user;
	ClawtTaskState state;

	g_return_val_if_fail(CLAWT_IS_DAEMON(self), NULL);

	if (group_id == NULL || *group_id == '\0') {
		g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_INVALID_ARGUMENT,
		            "which best-of group?");
		return NULL;
	}

	group = clawt_task_manager_get(self->tasks, group_id);

	if (group == NULL || !clawt_task_is_best_of_group(group)) {
		g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_NOT_FOUND,
		            "no best-of group %s", group_id);
		return NULL;
	}

	if (who == NULL || *who == '\0') {
		g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_INVALID_ARGUMENT,
		            "who is ranking %s?", group_id);
		return NULL;
	}

	if (pick == NULL || *pick == '\0') {
		g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_INVALID_ARGUMENT,
		            "name a candidate, accept, or reject");
		return NULL;
	}

	if (g_strcmp0(pick, "reject") == 0) {
		kind = BEST_OF_PICK_REJECT;
		child_id = NULL;
	} else if (g_strcmp0(pick, "accept") == 0) {
		kind = BEST_OF_PICK_ACCEPT;
		child_id = clawt_task_get_rank_pick(group);
	} else {
		kind = BEST_OF_PICK_CHILD;
		child_id = pick;
	}

	if (already_settled(self, group, kind, pick, error)) {
		if (error != NULL && *error != NULL)
			return NULL;

		return g_strdup("already settled");
	}

	state = clawt_task_get_state(group);
	user = g_strcmp0(who, "user") == 0;
	reviewer = clawt_task_get_reviewer(group);

	if (state != CLAWT_TASK_RANKING && state != CLAWT_TASK_AWAITING_PICK) {
		g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_INVALID_ARGUMENT,
		            "best-of %s is %s; it is not ready to pick",
		            group_id,
		            clawt_enum_to_nick(CLAWT_TYPE_TASK_STATE, state));
		return NULL;
	}

	if (!user) {
		if (g_strcmp0(who, reviewer) != 0) {
			g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_INVALID_ARGUMENT,
			            "only %s or the operator can rank %s",
			            reviewer != NULL ? reviewer : "the reviewer",
			            group_id);
			return NULL;
		}

		if (state != CLAWT_TASK_RANKING) {
			g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_INVALID_ARGUMENT,
			            "the reviewer ranks %s while it is ranking; "
			            "the operator picks from here",
			            group_id);
			return NULL;
		}
	}

	if (kind == BEST_OF_PICK_ACCEPT &&
	    (child_id == NULL || *child_id == '\0')) {
		g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_INVALID_ARGUMENT,
		            "accept needs a recommended pick, and %s has none",
		            group_id);
		return NULL;
	}

	record_ranking(self, group, pick, ranking, reasons, merge_suggestion,
	               kind);

	if (kind == BEST_OF_PICK_ACCEPT)
		child_id = clawt_task_get_rank_pick(group);

	/*
	 * The reviewer records a recommendation.  It stands immediately
	 * only when auto_pick is on.  The operator's answer always stands.
	 * Reject fails the group and leaves each attempt in the state it
	 * finished in.
	 */
	if (!user && !clawt_task_get_auto_pick(group)) {
		if (post_card(self, group)) {
			clawt_task_set_rank_sent(group, TRUE);
			clawt_task_manager_save(self->tasks, group,
			                        "best-of card posted");
		}

		clawt_task_manager_best_of_set(self->tasks, group_id,
		                               CLAWT_TASK_AWAITING_PICK, NULL, NULL);

		return g_strdup_printf("Best-of %s is waiting for a pick.",
		                       group_id);
	}

	if (kind == BEST_OF_PICK_REJECT) {
		finish_reject(self, group);
		return g_strdup_printf("Best-of %s rejected every candidate.",
		                       group_id);
	}

	if (!apply_pick(self, group, child_id, error))
		return NULL;

	if (clawt_task_get_auto_pick(group))
		post_card(self, group);

	return g_strdup_printf("Best-of %s chose %s.", group_id, child_id);
}

gboolean
clawt_daemon_best_of_settle(
	ClawtDaemon   *self,
	ClawtDecision *decision,
	const gchar   *how
){
	const gchar *full;
	const gchar *id;
	const gchar *answer;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *said = NULL;

	g_return_val_if_fail(CLAWT_IS_DAEMON(self), FALSE);

	if (decision == NULL)
		return FALSE;

	full = clawt_decision_get_id(decision);

	if (full == NULL || !g_str_has_prefix(full, BEST_OF_DECISION_PREFIX))
		return FALSE;

	if (g_strcmp0(how, "answered") != 0)
		return TRUE;

	id = full + strlen(BEST_OF_DECISION_PREFIX);
	answer = clawt_decision_get_answer(decision);
	said = clawt_daemon_tasks_rank(self, "user", id, answer, NULL, NULL,
	                               NULL, &error);

	if (said == NULL)
		g_warning("best-of %s: %s", id,
		          error != NULL ? error->message : "no reason given");

	return TRUE;
}

static void
add_candidate_json(
	ClawtDaemon *self,
	JsonBuilder *builder,
	ClawtTask   *child
){
	g_autofree gchar *stat = NULL;
	const gchar *nick;

	nick = clawt_enum_to_nick(CLAWT_TYPE_TASK_STATE,
	                          clawt_task_get_state(child));
	stat = candidate_diffstat(child);

	json_builder_begin_object(builder);
	json_builder_set_member_name(builder, "id");
	json_builder_add_string_value(builder, clawt_task_get_id(child));
	json_builder_set_member_name(builder, "index");
	json_builder_add_int_value(builder, clawt_task_get_candidate_index(child));
	json_builder_set_member_name(builder, "assignee");
	json_builder_add_string_value(builder,
		clawt_task_get_assignee(child) != NULL
			? clawt_task_get_assignee(child) : "");
	json_builder_set_member_name(builder, "model");
	json_builder_add_string_value(builder,
		clawt_task_get_model(child) != NULL
			? clawt_task_get_model(child) : "");
	json_builder_set_member_name(builder, "state");
	json_builder_add_string_value(builder, nick != NULL ? nick : "");
	json_builder_set_member_name(builder, "spend_usd");
	json_builder_add_double_value(builder, candidate_spend(self, child));
	json_builder_set_member_name(builder, "result_inferred");
	json_builder_add_boolean_value(builder,
	                               clawt_task_get_result_inferred(child));
	json_builder_set_member_name(builder, "diffstat");
	json_builder_add_string_value(builder, stat != NULL ? stat : "");
	json_builder_set_member_name(builder, "branch");
	json_builder_add_string_value(builder,
		clawt_task_get_checkout_branch(child) != NULL
			? clawt_task_get_checkout_branch(child) : "");
	json_builder_end_object(builder);
}

static void
add_reasons_json(
	JsonBuilder *builder,
	const gchar *reasons
){
	g_autoptr(JsonParser) parser = NULL;
	JsonNode *root;

	if (reasons == NULL || *reasons == '\0')
		return;

	parser = json_parser_new();

	if (!json_parser_load_from_data(parser, reasons, -1, NULL))
		return;

	root = json_parser_get_root(parser);

	if (root == NULL || !JSON_NODE_HOLDS_OBJECT(root))
		return;

	json_builder_set_member_name(builder, "reasons");
	json_builder_add_value(builder, json_node_copy(root));
}

void
clawt_daemon_best_of_add_group(
	ClawtDaemon *self,
	JsonBuilder *builder,
	ClawtTask   *task
){
	ClawtTask *group;
	g_autoptr(GPtrArray) kids = NULL;
	g_auto(GStrv) order = NULL;
	const gchar *nick;
	guint i;

	if (self == NULL || builder == NULL || task == NULL)
		return;

	if (clawt_task_is_best_of_group(task))
		group = task;
	else if (clawt_task_is_best_of_candidate(task))
		group = clawt_task_manager_get(self->tasks,
		                               clawt_task_get_parent_id(task));
	else
		return;

	if (group == NULL || !clawt_task_is_best_of_group(group))
		return;

	nick = clawt_enum_to_nick(CLAWT_TYPE_TASK_STATE,
	                          clawt_task_get_state(group));
	kids = sorted_children(self, clawt_task_get_id(group));

	json_builder_set_member_name(builder, "group");
	json_builder_begin_object(builder);
	json_builder_set_member_name(builder, "best_of");
	json_builder_add_boolean_value(builder, TRUE);
	json_builder_set_member_name(builder, "state");
	json_builder_add_string_value(builder, nick != NULL ? nick : "");
	json_builder_set_member_name(builder, "auto_pick");
	json_builder_add_boolean_value(builder, clawt_task_get_auto_pick(group));
	json_builder_set_member_name(builder, "ranking");
	json_builder_begin_array(builder);

	if (clawt_task_get_rank_order(group) != NULL)
		order = g_strsplit(clawt_task_get_rank_order(group), ",", -1);

	for (i = 0; order != NULL && order[i] != NULL; i++) {
		g_strstrip(order[i]);

		if (*order[i] != '\0')
			json_builder_add_string_value(builder, order[i]);
	}

	json_builder_end_array(builder);
	json_builder_set_member_name(builder, "pick");
	json_builder_add_string_value(builder,
		clawt_task_get_rank_pick(group) != NULL
			? clawt_task_get_rank_pick(group) : "");
	add_reasons_json(builder, clawt_task_get_rank_reasons(group));
	json_builder_set_member_name(builder, "merge_suggestion");
	json_builder_add_string_value(builder,
		clawt_task_get_rank_merge(group) != NULL
			? clawt_task_get_rank_merge(group) : "");
	json_builder_set_member_name(builder, "spend_usd");
	json_builder_add_double_value(builder, group_spend(self, group));
	json_builder_set_member_name(builder, "candidates");
	json_builder_begin_array(builder);

	for (i = 0; i < kids->len; i++)
		add_candidate_json(self, builder, g_ptr_array_index(kids, i));

	json_builder_end_array(builder);
	json_builder_end_object(builder);
}

JsonNode *
clawt_daemon_best_of_rank_frame(
	ClawtDaemon *self,
	JsonNode    *request,
	JsonObject  *payload
){
	const gchar *task_id;
	const gchar *pick;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *said = NULL;
	g_autoptr(JsonBuilder) builder = NULL;

	task_id = clawt_ipc_payload_string(payload, "task");
	pick = clawt_ipc_payload_string(payload, "pick");

	if (task_id == NULL || pick == NULL)
		return clawt_ipc_error_new(request, CLAWT_ERROR_INVALID_ARGUMENT,
		                           "which group, and which pick?");

	said = clawt_daemon_tasks_rank(
		self, "user", task_id, pick,
		clawt_ipc_payload_string(payload, "ranking"),
		clawt_ipc_payload_string(payload, "reasons"),
		clawt_ipc_payload_string(payload, "merge_suggestion"),
		&error);

	if (said == NULL)
		return clawt_ipc_error_new(request,
		                           error != NULL ? error->code
		                                         : CLAWT_ERROR_FAILED,
		                           error != NULL ? error->message
		                                         : "could not rank");

	builder = json_builder_new();
	json_builder_begin_object(builder);
	clawt_daemon_add_string_member(builder, "said", said);
	json_builder_set_member_name(builder, "task");
	clawt_daemon_add_task_object(builder,
	                             clawt_task_manager_get(self->tasks, task_id));
	json_builder_end_object(builder);

	return clawt_ipc_response_new(request, json_builder_get_root(builder));
}

gchar *
clawt_daemon_rank_for_tools(
	const gchar  *who,
	const gchar  *group_id,
	const gchar  *pick,
	const gchar  *ranking,
	const gchar  *reasons,
	const gchar  *merge_suggestion,
	gpointer      user_data,
	GError      **error
){
	return clawt_daemon_tasks_rank(user_data, who, group_id, pick, ranking,
	                               reasons, merge_suggestion, error);
}
