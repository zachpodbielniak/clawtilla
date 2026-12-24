/*
 * daemon-project.c - Projects: what work belongs to, and what it costs
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * - Placing a task: which project it belongs to (clawt_project_resolve()),
 *   the sentence its assignee is told, the project's reviewer when the
 *   delegation named none, and whether the project may take new work.
 * - A project's month: the spend of its tasks made this calendar month,
 *   summed from every agent's usage ledger, cached for a minute because
 *   every delegation into the project asks.
 * - The budget: a warning to the operator once a month at
 *   budget_warn_percent, and -- with budget_hard_stop -- new work refused
 *   past it, as the spending caps refuse (CLAWT_ERROR_LOOP_LIMIT).
 * - A best-of hold: N times task_budget_usd, in memory only.  It is
 *   subtracted by would_admit and never written to the ledger.  A
 *   restart starts the table at zero.
 * - project.list / project.create / project.set / project.remove.
 */

#include "clawtilla.h"
#include "core/clawt-daemon-private.h"
#include "usage/clawt-usage-private.h"

/* How long a project's month of spend is trusted before it is re-read. */
#define PROJECT_SPEND_TTL_SECONDS (60)

typedef struct {
	gint64 micros;
	gint64 read_at;
	gint64 month;
} ProjectSpend;

/*
 * Keeps @micros as @project_id's spend for this month, as read at @now.
 * Where every read lands; a test uses it to stand in for the ledgers.
 */
void
clawt_daemon_project_remember_spend(
	ClawtDaemon *self,
	const gchar *project_id,
	gint64       micros,
	gint64       now
){
	ProjectSpend *cached = g_new0(ProjectSpend, 1);

	g_return_if_fail(CLAWT_IS_DAEMON(self));

	if (self->project_spend == NULL)
		self->project_spend = g_hash_table_new_full(g_str_hash, g_str_equal,
		                                            g_free, g_free);

	cached->micros = micros;
	cached->read_at = now;
	cached->month = clawt_project_month_start(now);
	g_hash_table_replace(self->project_spend, g_strdup(project_id), cached);
}

/*
 * Every agent's state directory, for a read that runs elsewhere.  Only
 * the configuration is consulted -- no file is touched -- so this is
 * the part of a spend read that belongs on the main thread; turning the
 * directories into database paths (clawt_usage_database_paths() lists
 * each one, reset archives and all) is the worker's, and so is finding
 * those of agents no longer in the fleet (clawt_usage_spent_append()),
 * without which their part of the total is missing.
 */
GPtrArray *
clawt_daemon_agent_state_dirs(ClawtDaemon *self)
{
	GPtrArray *dirs = g_ptr_array_new_with_free_func(g_free);
	GPtrArray *agents;  /* transfer none: the manager's own list */
	guint i;

	g_return_val_if_fail(CLAWT_IS_DAEMON(self), dirs);

	agents = (self->agents != NULL)
		? clawt_agent_manager_list(self->agents) : NULL;

	for (i = 0; agents != NULL && i < agents->len; i++) {
		gchar *state_dir = clawt_config_agent_state_dir(self->config,
			clawt_agent_get_id(g_ptr_array_index(agents, i)));

		if (state_dir != NULL)
			g_ptr_array_add(dirs, state_dir);
	}

	return dirs;
}

/*
 * What a read of a project's month needs, gathered on the main thread so
 * the read itself can run anywhere: the store, and each agent's state
 * directory (VENTURE #242).  The directories are listed for their
 * databases by the read, not here: a reset archive is found by reading
 * the directory, and that is disk.
 */
typedef struct {
	ClawtTaskStore *store;      /* owned */
	gchar          *project_id;
	gint64          month;
	gint64          now;
	GPtrArray      *state_dirs; /* gchar *, owned */
	gchar          *daemon_dir; /* and where those of agents gone are */
	gint64          total;
	gchar          *error;      /* why the read is not the whole month */
} SpendRead;

static void
spend_read_free(SpendRead *read)
{
	g_object_unref(read->store);
	g_free(read->project_id);
	g_ptr_array_unref(read->state_dirs);
	g_free(read->daemon_dir);
	g_free(read->error);
	g_free(read);
}

static SpendRead *
spend_read_new(ClawtDaemon *self, const gchar *project_id, gint64 now)
{
	SpendRead *read = g_new0(SpendRead, 1);

	read->store = g_object_ref(self->task_store);
	read->project_id = g_strdup(project_id);
	read->month = clawt_project_month_start(now);
	read->now = now;
	read->state_dirs = clawt_daemon_agent_state_dirs(self);
	read->daemon_dir = g_strdup(self->state_dir);

	return read;
}

/*
 * The month's tasks, then what each agent's turns on them cost, the
 * turns in its reset archives included.  A task made late last month
 * that ran into this one counts towards last month: a month is the work
 * started in it.  Disk only, no daemon state: run on a worker thread,
 * or (before the cache is primed) waited for.
 *
 * What could not be read is said in @read->error; the total is then only
 * the part that was, and spend_read_land() does not take it for the
 * month.
 */
static void
spend_read_run(SpendRead *read)
{
	g_autoptr(GPtrArray) tasks = NULL;
	g_autoptr(GHashTable) ids = NULL;
	g_autoptr(GHashTable) spend = NULL;
	g_autoptr(GError) error = NULL;
	GHashTableIter iter;
	gpointer value;
	guint i;

	tasks = clawt_task_store_project_tasks(read->store, read->project_id,
	                                       read->month, &error);
	ids = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
	spend = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);

	for (i = 0; tasks != NULL && i < tasks->len; i++)
		g_hash_table_add(ids, g_strdup(clawt_task_get_id(
			g_ptr_array_index(tasks, i))));

	/* A turn on a task of this month was not taken before it. */
	if (error == NULL)
		clawt_usage_spent_append(read->daemon_dir, read->state_dirs,
		                         read->month);

	if (error == NULL)
		clawt_usage_agents_task_spend(read->state_dirs, ids, spend, &error);

	if (error != NULL)
		read->error = g_strdup(error->message);

	read->total = 0;
	g_hash_table_iter_init(&iter, spend);
	while (g_hash_table_iter_next(&iter, NULL, &value))
		read->total += (gint64)GPOINTER_TO_SIZE(value);
}

static void
spend_read_thread(GTask *task, gpointer source, gpointer data,
                  GCancellable *cancellable)
{
	(void)source;
	(void)cancellable;

	spend_read_run(data);
	g_task_return_boolean(task, TRUE);
}

/*
 * A read that is back.  One that failed is not a month that cost
 * nothing: remembering its zero opened a hard stop that was over its
 * budget (VENTURE #1002).  This month's last figure stands, raised to
 * what the read did find -- a part of the spend is at least that much --
 * and a project with no figure this month stays unknown.
 */
static void
spend_read_land(ClawtDaemon *self, SpendRead *read)
{
	ProjectSpend *cached;

	if (self->project_spend_reading != NULL)
		g_hash_table_remove(self->project_spend_reading, read->project_id);

	if (read->error == NULL) {
		if (self->project_spend_failed != NULL)
			g_hash_table_remove(self->project_spend_failed,
			                    read->project_id);
		clawt_daemon_project_remember_spend(self, read->project_id,
		                                    read->total, read->now);
		return;
	}

	if (self->project_spend_failed == NULL)
		self->project_spend_failed = g_hash_table_new_full(
			g_str_hash, g_str_equal, g_free, g_free);

	/* Said once, not on every delegation that asks. */
	if (g_strcmp0(g_hash_table_lookup(self->project_spend_failed,
	                                  read->project_id), read->error) != 0)
		g_warning("projects: could not read what %s has spent this month: "
		          "%s", read->project_id, read->error);

	g_hash_table_replace(self->project_spend_failed,
	                     g_strdup(read->project_id), g_strdup(read->error));

	cached = (self->project_spend != NULL)
		? g_hash_table_lookup(self->project_spend, read->project_id) : NULL;

	if (cached != NULL && cached->month == read->month)
		cached->micros = MAX(cached->micros, read->total);
}

static void
on_spend_read(GObject *source, GAsyncResult *result, gpointer data)
{
	g_autoptr(ClawtDaemon) self = data;
	SpendRead *read = g_task_get_task_data(G_TASK(result));

	(void)source;

	spend_read_land(self, read);
	clawt_daemon_tasks_release_deferred(self, read->error != NULL);
}

typedef struct {
	ClawtDaemon *self;
	gchar       *project_id;
	gint64       now;
} SpendKick;

static void
spend_kick_free(gpointer data)
{
	SpendKick *kick = data;

	g_free(kick->project_id);
	g_free(kick);
}

/*
 * Runs on the daemon context, one iteration after the caller asked.
 * A task.create that places a project queues the row with that project
 * before it returns, and does not iterate.  Starting the worker here
 * means that write is already on the store's single thread, ahead of
 * this read's listing (VENTURE #308).  The caller can also record the
 * turns it is about to count before this runs.
 */
static gboolean
spend_kick(gpointer data)
{
	SpendKick *kick = data;
	g_autoptr(GTask) task = NULL;

	/*
	 * NULL means the worker is out.  A source still stored is one that
	 * has not run; dispose destroys those.
	 */
	if (kick->self->project_spend_reading != NULL)
		g_hash_table_insert(kick->self->project_spend_reading,
		                    g_strdup(kick->project_id), NULL);

	if (kick->self->main_context != NULL)
		g_main_context_push_thread_default(kick->self->main_context);

	/*
	 * No source object: the worker drops its reference to the task, and
	 * that must never be the daemon's last.  The daemon rides along to
	 * the callback instead, on the main thread.
	 */
	task = g_task_new(NULL, NULL, on_spend_read, g_object_ref(kick->self));

	if (kick->self->main_context != NULL)
		g_main_context_pop_thread_default(kick->self->main_context);

	g_task_set_task_data(task,
	                     spend_read_new(kick->self, kick->project_id,
	                                    kick->now),
	                     (GDestroyNotify)spend_read_free);
	g_task_run_in_thread(task, spend_read_thread);
	return G_SOURCE_REMOVE;
}

/* A fresh read of @project_id's month, on a worker thread. */
static void
refresh_spend(ClawtDaemon *self, const gchar *project_id, gint64 now)
{
	SpendKick *kick;
	GSource *source;

	if (self->project_spend_reading == NULL)
		self->project_spend_reading = g_hash_table_new_full(
			g_str_hash, g_str_equal, g_free, NULL);

	/* One read at a time per project: every delegation asks. */
	if (g_hash_table_contains(self->project_spend_reading, project_id))
		return;

	kick = g_new0(SpendKick, 1);
	kick->self = self;
	kick->project_id = g_strdup(project_id);
	kick->now = now;

	source = g_timeout_source_new(0);
	g_source_set_callback(source, spend_kick, kick, spend_kick_free);
	g_source_set_static_name(source, "clawtilla project spend refresh");
	g_source_attach(source, self->main_context);
	/*
	 * The hash borrows the context's reference.  dispose destroys any
	 * source still stored, which is one that has not run yet.
	 */
	g_hash_table_insert(self->project_spend_reading,
	                    g_strdup(project_id), source);
	g_source_unref(source);
}

void
clawt_daemon_project_drop_pending_spend(ClawtDaemon *self)
{
	GHashTableIter iter;
	gpointer value;
	g_autoptr(GPtrArray) pending = NULL;
	guint i;

	g_return_if_fail(CLAWT_IS_DAEMON(self));

	if (self->project_spend_reading == NULL)
		return;

	pending = g_ptr_array_new();
	g_hash_table_iter_init(&iter, self->project_spend_reading);
	while (g_hash_table_iter_next(&iter, NULL, &value)) {
		if (value != NULL)
			g_ptr_array_add(pending, value);
	}

	for (i = 0; i < pending->len; i++)
		g_source_destroy(g_ptr_array_index(pending, i));
}

/*
 * Every project's month, read at start (VENTURE #718).
 *
 * It was read inline, before anything was served, so that the cache
 * was never empty: and the read is the task store and every agent's
 * ledger, a SQLite file each, so on a slow disk it was most of a
 * start that systemd's timeout then killed.  The reads go to a worker
 * now, all projects in one, and autostart waits for them as it waits
 * for the restored tasks' spend (spend_prime_pending): no agent takes
 * a turn before its project's budget has a figure.  What can run in
 * the window -- the operator, a routine, a trigger -- finds the
 * project "still being read" where it has a hard stop, and is told to
 * try again, as for a project added since start; and the project is
 * marked as being read, so a budget check in the window does not start
 * a second read beside this one.
 */
typedef struct {
	GPtrArray *reads;   /* SpendRead *, owned */
	guint      serial;
} PrimeRead;

static void
prime_read_free(gpointer data)
{
	PrimeRead *prime = data;

	g_ptr_array_unref(prime->reads);
	g_free(prime);
}

static void
prime_read_thread(GTask *task, gpointer source, gpointer data,
                  GCancellable *cancellable)
{
	PrimeRead *prime = data;
	guint i;

	(void)source;
	(void)cancellable;

	for (i = 0; i < prime->reads->len; i++)
		spend_read_run(g_ptr_array_index(prime->reads, i));

	g_task_return_boolean(task, TRUE);
}

static void
on_prime_read(GObject *source, GAsyncResult *result, gpointer data)
{
	g_autoptr(ClawtDaemon) self = data;
	PrimeRead *prime = g_task_get_task_data(G_TASK(result));
	gboolean failed = FALSE;
	guint i;

	(void)source;

	/* Overtaken by a stop. */
	if (prime->serial != self->spend_prime_serial ||
	    !self->spend_prime_pending)
		return;

	for (i = 0; i < prime->reads->len; i++) {
		SpendRead *read = g_ptr_array_index(prime->reads, i);

		spend_read_land(self, read);
		failed = failed || read->error != NULL;
	}

	self->spend_prime_pending = FALSE;

	/* What the restart's reconcile could not judge without a figure. */
	clawt_daemon_tasks_release_deferred(self, failed);
	clawt_daemon_autostart_after_seed(self);
}

void
clawt_daemon_project_prime_spend(
	ClawtDaemon *self,
	GPtrArray   *project_ids,
	gint64       now
){
	g_autoptr(GTask) task = NULL;
	PrimeRead *prime;
	guint i;

	g_return_if_fail(CLAWT_IS_DAEMON(self));

	if (project_ids == NULL || project_ids->len == 0 ||
	    self->task_store == NULL)
		return;

	if (self->project_spend_reading == NULL)
		self->project_spend_reading = g_hash_table_new_full(
			g_str_hash, g_str_equal, g_free, NULL);

	prime = g_new0(PrimeRead, 1);
	prime->reads = g_ptr_array_new_with_free_func(
		(GDestroyNotify)spend_read_free);

	for (i = 0; i < project_ids->len; i++) {
		const gchar *id = g_ptr_array_index(project_ids, i);

		g_ptr_array_add(prime->reads, spend_read_new(self, id, now));
		/* NULL: the worker is out (refresh_spend()) */
		g_hash_table_insert(self->project_spend_reading, g_strdup(id),
		                    NULL);
	}

	prime->serial = ++self->spend_prime_serial;
	self->spend_prime_pending = TRUE;

	/*
	 * No source object, as for spend_kick(): the daemon rides along to
	 * the callback, on its own context.
	 */
	if (self->main_context != NULL)
		g_main_context_push_thread_default(self->main_context);

	task = g_task_new(NULL, NULL, on_prime_read, g_object_ref(self));

	if (self->main_context != NULL)
		g_main_context_pop_thread_default(self->main_context);

	g_task_set_task_data(task, prime, prime_read_free);
	g_task_run_in_thread(task, prime_read_thread);
}

void
clawt_daemon_project_prime_cancel(
	ClawtDaemon *self
){
	g_return_if_fail(CLAWT_IS_DAEMON(self));

	if (!self->spend_prime_pending)
		return;

	/* The read still lands, and finds its serial stale. */
	self->spend_prime_serial++;
	self->spend_prime_pending = FALSE;
}

gboolean
clawt_daemon_project_spend_known(
	ClawtDaemon *self,
	const gchar *project_id,
	gint64       now,
	gint64      *out_micros
){
	ProjectSpend *cached;
	gint64 month;

	g_return_val_if_fail(CLAWT_IS_DAEMON(self), FALSE);

	if (out_micros != NULL)
		*out_micros = 0;

	if (project_id == NULL || self->task_store == NULL)
		return TRUE;

	month = clawt_project_month_start(now);

	cached = (self->project_spend != NULL)
		? g_hash_table_lookup(self->project_spend, project_id) : NULL;

	if (cached != NULL && cached->month == month &&
	    !clawt_clock_is_due(now * G_USEC_PER_SEC,
	                        (cached->read_at + PROJECT_SPEND_TTL_SECONDS) *
	                        G_USEC_PER_SEC,
	                        (gint64)PROJECT_SPEND_TTL_SECONDS *
	                        G_USEC_PER_SEC)) {
		if (out_micros != NULL)
			*out_micros = cached->micros;
		return TRUE;
	}

	/*
	 * Read on a worker thread (VENTURE #242): the store and every agent's
	 * ledger are disk, and this is asked on every delegation.  Until it
	 * lands the last figure stands -- it was already up to a minute old.
	 * A month just begun starts at nothing.
	 *
	 * A project never read at all -- one added after start, by
	 * project.create or a reload -- has no figure to stand on.  It used
	 * to be read here and now, on the main loop; it is read on a worker
	 * like the rest (VENTURE #311), and until that lands its figure is
	 * not known: %FALSE, and a hard stop asks the caller to try again
	 * rather than admit work on a zero.
	 */
	refresh_spend(self, project_id, now);

	if (cached == NULL)
		return FALSE;

	/* A new month whose reads fail has not cost nothing: not known. */
	if (cached->month != month && self->project_spend_failed != NULL &&
	    g_hash_table_contains(self->project_spend_failed, project_id))
		return FALSE;

	if (out_micros != NULL)
		*out_micros = (cached->month == month) ? cached->micros : 0;
	return TRUE;
}

gint64
clawt_daemon_project_spend(
	ClawtDaemon *self,
	const gchar *project_id,
	gint64       now
){
	gint64 micros = 0;

	g_return_val_if_fail(CLAWT_IS_DAEMON(self), 0);

	clawt_daemon_project_spend_known(self, project_id, now, &micros);
	return micros;
}

/*
 * Once a month, at the warning line: a notification, so the operator
 * hears before the stop rather than from it.
 */
static void
warn_once(
	ClawtDaemon      *self,
	ClawtProjectSpec *spec,
	gint64            micros,
	gint64            now
){
	g_autoptr(GDateTime) at = g_date_time_new_from_unix_local(now);
	g_autofree gchar *month = g_date_time_format(at, "%Y-%m");
	g_autofree gchar *key = g_strdup_printf("%s:%s", spec->id, month);
	g_autofree gchar *spent = clawt_usage_format_cost(micros);
	g_autofree gchar *body = NULL;
	g_autoptr(ClawtNotification) notification = NULL;

	if (self->project_warned == NULL)
		self->project_warned = g_hash_table_new_full(g_str_hash, g_str_equal,
		                                             g_free, NULL);

	if (g_hash_table_contains(self->project_warned, key))
		return;

	g_hash_table_add(self->project_warned, g_steal_pointer(&key));

	body = g_strdup_printf(
		"Project %s has spent %s of its $%.2f budget this month%s.",
		spec->id, spent, spec->monthly_budget_usd,
		spec->budget_hard_stop
			? "; new work is refused once it is all spent" : "");
	g_message("projects: %s", body);

	if (self->notifier == NULL)
		return;

	notification = clawt_notification_new(CLAWT_NOTIFY_EVENTS_BUDGET, NULL,
	                                      NULL, "project budget", body);
	clawt_daemon_notify(self, notification);
}

gboolean
clawt_daemon_project_budget_unread(
	ClawtDaemon *self,
	const gchar *project_id
){
	g_autoptr(ClawtProjectSpec) spec = NULL;

	g_return_val_if_fail(CLAWT_IS_DAEMON(self), FALSE);

	if (project_id == NULL)
		return FALSE;

	spec = clawt_config_get_project(self->config, project_id);

	if (spec == NULL || spec->monthly_budget_usd <= 0 ||
	    !spec->budget_hard_stop)
		return FALSE;

	return !clawt_daemon_project_spend_known(self, project_id,
		g_get_real_time() / G_USEC_PER_SEC, NULL);
}

gboolean
clawt_daemon_project_admit(
	ClawtDaemon  *self,
	const gchar  *project_id,
	GError      **error
){
	g_autoptr(ClawtProjectSpec) spec = NULL;
	gint64 now = g_get_real_time() / G_USEC_PER_SEC;
	gint64 micros;
	gint64 budget;

	g_return_val_if_fail(CLAWT_IS_DAEMON(self), FALSE);

	if (project_id == NULL)
		return TRUE;

	spec = clawt_config_get_project(self->config, project_id);

	if (spec == NULL || spec->monthly_budget_usd <= 0)
		return TRUE;

	if (!clawt_daemon_project_spend_known(self, project_id, now, &micros)) {
		const gchar *failed = (self->project_spend_failed != NULL)
			? g_hash_table_lookup(self->project_spend_failed, project_id)
			: NULL;

		/* not read yet (a project new since start): no figure, no warning */
		if (!spec->budget_hard_stop)
			return TRUE;

		if (failed != NULL) {
			g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_LOOP_LIMIT,
			            "what project %s has spent this month could not be "
			            "read (%s), so its budget cannot be checked, and it "
			            "takes no new work until it can (budget_hard_stop). "
			            "It is being read again.", project_id, failed);
			return FALSE;
		}

		g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_LOOP_LIMIT,
		            "what project %s has spent this month is still being "
		            "read, so its budget cannot be checked yet. Try again "
		            "in a moment.", project_id);
		return FALSE;
	}
	budget = (gint64)(spec->monthly_budget_usd * 1000000.0);

	if (micros * 100 >= budget * spec->budget_warn_percent)
		warn_once(self, spec, micros, now);

	if (spec->budget_hard_stop && micros >= budget) {
		g_autofree gchar *spent = clawt_usage_format_cost(micros);

		g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_LOOP_LIMIT,
		            "project %s has spent %s of its $%.2f budget this "
		            "month, and it stops there (budget_hard_stop); raise "
		            "the budget or wait for next month", project_id, spent,
		            spec->monthly_budget_usd);
		return FALSE;
	}

	return TRUE;
}

/*
 * One best-of admission, held until each candidate is charged or
 * settles and until the group finishes.  Not persisted.  The hash key
 * is a separate copy of token: GLib does not promise to free the key
 * before the value.
 */
typedef struct {
	gchar      *token;
	gchar      *project_id;
	gchar      *group_id;
	gint64      remaining_micros;
	gint        slots_left;
	gint64      slot_micros;
	GHashTable *released;
	GHashTable *charged;    /* candidate id -> gint64*: what it has spent */
} BestOfBudgetHold;

static void
best_of_hold_free(gpointer data)
{
	BestOfBudgetHold *hold = data;

	if (hold == NULL)
		return;

	g_free(hold->token);
	g_free(hold->project_id);
	g_free(hold->group_id);

	if (hold->released != NULL)
		g_hash_table_unref(hold->released);
	if (hold->charged != NULL)
		g_hash_table_unref(hold->charged);

	g_free(hold);
}

static void
best_of_holds_ensure(ClawtDaemon *self)
{
	if (self->best_of_budget_holds == NULL)
		self->best_of_budget_holds = g_hash_table_new_full(
			g_str_hash, g_str_equal, g_free, best_of_hold_free);

	if (self->best_of_budget_by_group == NULL)
		self->best_of_budget_by_group = g_hash_table_new_full(
			g_str_hash, g_str_equal, g_free, NULL);
}

/* Copy the keys first.  Removing the hold frees it. */
static void
best_of_hold_drop(ClawtDaemon *self, BestOfBudgetHold *hold)
{
	g_autofree gchar *token = NULL;
	g_autofree gchar *group_id = NULL;

	if (self == NULL || hold == NULL)
		return;

	token = g_strdup(hold->token);
	group_id = g_strdup(hold->group_id);

	if (group_id != NULL && self->best_of_budget_by_group != NULL)
		g_hash_table_remove(self->best_of_budget_by_group, group_id);

	if (token != NULL && self->best_of_budget_holds != NULL)
		g_hash_table_remove(self->best_of_budget_holds, token);
}

static gint64
best_of_reserved(ClawtDaemon *self, const gchar *project_id)
{
	GHashTableIter iter;
	gpointer value;
	gint64 total = 0;

	if (self == NULL || project_id == NULL ||
	    self->best_of_budget_holds == NULL)
		return 0;

	g_hash_table_iter_init(&iter, self->best_of_budget_holds);

	while (g_hash_table_iter_next(&iter, NULL, &value)) {
		BestOfBudgetHold *hold = value;

		if (g_strcmp0(hold->project_id, project_id) == 0)
			total += hold->remaining_micros;
	}

	return total;
}

/* Returns: (transfer full): the token the caller binds or drops. */
static gchar *
best_of_hold_record(
	ClawtDaemon *self,
	const gchar *project_id,
	gint         count,
	gint64       estimate
){
	BestOfBudgetHold *hold;
	gchar *token;

	best_of_holds_ensure(self);
	self->best_of_hold_seq++;
	token = g_strdup_printf("boh-%" G_GUINT64_FORMAT,
	                        self->best_of_hold_seq);

	hold = g_new0(BestOfBudgetHold, 1);
	hold->token = g_strdup(token);
	hold->project_id = g_strdup(project_id);
	hold->remaining_micros = estimate;
	hold->slots_left = count;
	hold->slot_micros = (count > 0) ? estimate / count : estimate;
	hold->released = g_hash_table_new_full(g_str_hash, g_str_equal,
	                                       g_free, NULL);
	hold->charged = g_hash_table_new_full(g_str_hash, g_str_equal,
	                                      g_free, g_free);
	g_hash_table_insert(self->best_of_budget_holds, g_strdup(token), hold);

	return token;
}

static gboolean best_of_product_fits(ClawtDaemon *self, ClawtProjectSpec *spec,
                                    gint count, gint64 reserved,
                                    gint64 *out_estimate, GError **error);

gboolean
clawt_daemon_project_place(
	ClawtDaemon  *self,
	ClawtTask    *task,
	const gchar  *named,
	const gchar  *repository,
	gboolean      review_given,
	GError      **error
){
	g_autoptr(ClawtProjectSpec) spec = NULL;
	g_autofree gchar *brief = NULL;
	const gchar *parent_project = NULL;

	g_return_val_if_fail(CLAWT_IS_DAEMON(self), FALSE);
	g_return_val_if_fail(task != NULL, FALSE);

	if (clawt_task_get_parent_id(task) != NULL) {
		ClawtTask *parent = clawt_task_manager_get(
			self->tasks, clawt_task_get_parent_id(task));

		parent_project = (parent != NULL) ? clawt_task_get_project(parent)
		                                  : NULL;
	}

	if (repository == NULL)
		repository = clawt_task_get_checkout_repo(task);

	spec = clawt_project_resolve(self->config, named, parent_project,
	                             repository, error);

	if (spec == NULL)
		return (error == NULL || *error == NULL);

	if (!clawt_daemon_project_admit(self, spec->id, error))
		return FALSE;

	/*
	 * A best-of group is N attempts, each allowed its own
	 * task_budget_usd.  Admit only notices a budget that is already
	 * spent; this is the check that the product would pass a hard stop
	 * before any candidate is made.  It does not charge.  reserved is
	 * 0 here on purpose: would_admit already recorded this group's
	 * hold, and counting it again would refuse the group just admitted.
	 */
	if (clawt_task_get_best_of(task) &&
	    !best_of_product_fits(self, spec, clawt_task_get_best_of_count(task),
	                          0, NULL, error))
		return FALSE;

	brief = clawt_project_spec_brief(spec);

	/*
	 * Its VENTURE milestone and goal, as the mirror last read them --
	 * from tasks.db, never the network: placing a task waits on nothing.
	 */
	if (self->task_store != NULL &&
	    (spec->venture_milestone_id > 0 || spec->venture_goal_id > 0)) {
		g_autofree gchar *line = clawt_venture_mirror_context_line(
			self->task_store, spec->venture_milestone_id,
			spec->venture_goal_id);

		if (line != NULL) {
			gchar *more = g_strdup_printf("%s In VENTURE: %s.", brief, line);

			g_free(brief);
			brief = more;
		}
	}

	clawt_task_set_project(task, spec->id, brief);

	/*
	 * The project's reviewer, when the delegation did not name one: the
	 * project's rule beats the assignee's habit.  Resolved as any other
	 * spelling is, so it is never the assignee.
	 */
	if (!review_given && spec->review_by != NULL) {
		g_autoptr(GError) review_error = NULL;
		g_autofree gchar *reviewer = clawt_task_resolve_default_reviewer(
			self->config, task, spec->review_by,
			clawt_task_get_origin(task), &review_error);

		if (review_error != NULL)
			g_warning("project %s: review_by '%s' names nobody usable: %s",
			          spec->id, spec->review_by, review_error->message);
		else
			clawt_task_set_reviewer(task, reviewer);
	}

	return TRUE;
}

/*
 * The N x task_budget_usd estimate.  Shared by place() and the check
 * that runs before the group exists, so a refusal leaves nothing to
 * cancel.
 */
static gboolean
best_of_product_fits(
	ClawtDaemon      *self,
	ClawtProjectSpec *spec,
	gint              count,
	gint64            reserved,
	gint64           *out_estimate,
	GError          **error
){
	gdouble unit;
	gint64 now_us;
	gint64 micros;
	gint64 cap;
	gdouble product;
	gint64 estimate;
	g_autofree gchar *spent = NULL;
	g_autofree gchar *held = NULL;

	if (out_estimate != NULL)
		*out_estimate = 0;

	if (spec == NULL || !spec->budget_hard_stop ||
	    spec->monthly_budget_usd <= 0.0)
		return TRUE;

	unit = (self->config != NULL)
		? clawt_config_get_double(self->config,
		                          "orchestration.task_budget_usd")
		: 0.0;

	if (count <= 0 || unit <= 0.0)
		return TRUE;

	now_us = g_get_real_time() / G_USEC_PER_SEC;
	if (!clawt_daemon_project_spend_known(self, spec->id, now_us, &micros)) {
		g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_LOOP_LIMIT,
		            "what project %s has spent this month is still being "
		            "read, so its budget cannot be checked yet. Try again "
		            "in a moment.", spec->id);
		return FALSE;
	}
	cap = (gint64)(spec->monthly_budget_usd * 1000000.0);
	product = (gdouble)count * unit;
	estimate = (gint64)(product * 1000000.0);

	if (out_estimate != NULL)
		*out_estimate = estimate;

	if (micros + reserved + estimate <= cap)
		return TRUE;

	spent = clawt_usage_format_cost(micros);

	/*
	 * reserved == 0 keeps the sentence the hard-stop test matches.
	 * A hold already on the books is a different refusal: the ledger
	 * alone would still have admitted this group.
	 */
	if (reserved > 0) {
		held = clawt_usage_format_cost(reserved);
		g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_LOOP_LIMIT,
		            "best-of of %d attempts at $%.2f each is "
		            "$%.2f, and project %s already holds %s for "
		            "best-of groups still open on top of %s spent "
		            "of its $%.2f budget; that would pass the hard stop",
		            count, unit, product, spec->id, held, spent,
		            spec->monthly_budget_usd);
		return FALSE;
	}

	g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_LOOP_LIMIT,
	            "best-of of %d attempts at $%.2f each is "
	            "$%.2f, and project %s has spent %s of its "
	            "$%.2f budget; that would pass the hard stop",
	            count, unit, product, spec->id, spent,
	            spec->monthly_budget_usd);

	return FALSE;
}

/* clawtilla_delegate's hook. */
gboolean
clawt_daemon_project_place_for_tools(
	ClawtTask    *task,
	const gchar  *named,
	gboolean      review_given,
	gpointer      user_data,
	GError      **error
){
	return clawt_daemon_project_place(user_data, task, named, NULL,
	                                  review_given, error);
}

gboolean
clawt_daemon_project_would_admit_best_of(
	ClawtDaemon  *self,
	const gchar  *named,
	const gchar  *repository,
	gint          count,
	gboolean      review_given,
	const gchar  *origin,
	gchar       **out_reviewer,
	gchar       **out_hold,
	GError      **error
){
	g_autoptr(ClawtProjectSpec) spec = NULL;
	gint64 reserved = 0;
	gint64 estimate = 0;

	g_return_val_if_fail(CLAWT_IS_DAEMON(self), FALSE);

	if (out_reviewer != NULL)
		*out_reviewer = NULL;

	if (out_hold != NULL)
		*out_hold = NULL;

	spec = clawt_project_resolve(self->config, named, NULL, repository,
	                             error);

	if (spec == NULL)
		return (error == NULL || *error == NULL);

	if (!clawt_daemon_project_admit(self, spec->id, error))
		return FALSE;

	reserved = best_of_reserved(self, spec->id);

	if (!best_of_product_fits(self, spec, count, reserved, &estimate,
	                          error))
		return FALSE;

	/*
	 * Early TRUE (no hard stop, no unit) leaves estimate at 0 and
	 * records nothing.  A refusal above did not record either.
	 * out_hold NULL still records: the caller then has no token,
	 * which is only safe when it binds by some other means.  The
	 * tool always passes the out parameter.
	 */
	if (estimate > 0) {
		gchar *token = best_of_hold_record(self, spec->id, count,
		                                   estimate);

		if (out_hold != NULL)
			*out_hold = token;
		else
			g_free(token);
	}

	if (!review_given && out_reviewer != NULL && spec->review_by != NULL) {
		g_autoptr(GError) review_error = NULL;

		*out_reviewer = clawt_task_resolve_reviewer(
			self->config, spec->review_by, origin, origin,
			&review_error);
	}

	return TRUE;
}

void
clawt_daemon_project_best_of_bind(
	ClawtDaemon *self,
	const gchar *token,
	const gchar *group_id
){
	BestOfBudgetHold *hold;

	if (self == NULL || token == NULL || group_id == NULL ||
	    self->best_of_budget_holds == NULL)
		return;

	hold = g_hash_table_lookup(self->best_of_budget_holds, token);

	if (hold == NULL)
		return;

	if (hold->group_id != NULL) {
		if (g_strcmp0(hold->group_id, group_id) == 0)
			return;

		if (self->best_of_budget_by_group != NULL)
			g_hash_table_remove(self->best_of_budget_by_group,
			                    hold->group_id);

		g_clear_pointer(&hold->group_id, g_free);
	}

	best_of_holds_ensure(self);
	hold->group_id = g_strdup(group_id);
	g_hash_table_insert(self->best_of_budget_by_group, g_strdup(group_id),
	                    hold);
}

void
clawt_daemon_project_best_of_drop(
	ClawtDaemon *self,
	const gchar *token
){
	BestOfBudgetHold *hold;

	if (self == NULL || token == NULL ||
	    self->best_of_budget_holds == NULL)
		return;

	hold = g_hash_table_lookup(self->best_of_budget_holds, token);

	if (hold == NULL)
		return;

	best_of_hold_drop(self, hold);
}

/* What @candidate_id has been charged so far against its slot. */
static gint64
candidate_charged(BestOfBudgetHold *hold, const gchar *candidate_id)
{
	gint64 *spent = g_hash_table_lookup(hold->charged, candidate_id);

	return spent != NULL ? *spent : 0;
}

/*
 * A charge of a candidate's (VENTURE #195): its share of the hold goes
 * down by what it spent, never past its slot, because that spend is now
 * on the ledger and admission counts it there.  Before, the candidate's
 * first charge -- a cent, say -- released its whole slot, so a second
 * group was admitted while the first's attempts could still spend up to
 * a task budget each.  What is left of the slot is released only when the
 * candidate settles or is cancelled (..._release_candidate()).
 */
void
clawt_daemon_project_best_of_charge_candidate(
	ClawtDaemon *self,
	const gchar *group_id,
	const gchar *candidate_id,
	gint64       micros
){
	BestOfBudgetHold *hold;
	gint64 before;
	gint64 counted;
	gint64 *spent;

	if (self == NULL || group_id == NULL || candidate_id == NULL ||
	    micros <= 0 || self->best_of_budget_by_group == NULL)
		return;

	hold = g_hash_table_lookup(self->best_of_budget_by_group, group_id);

	if (hold == NULL || g_hash_table_contains(hold->released, candidate_id))
		return;

	before = candidate_charged(hold, candidate_id);
	counted = MIN(micros, MAX(hold->slot_micros - before, 0));

	spent = g_new(gint64, 1);
	*spent = before + micros;
	g_hash_table_replace(hold->charged, g_strdup(candidate_id), spent);

	hold->remaining_micros -= counted;
	if (hold->remaining_micros < 0)
		hold->remaining_micros = 0;
}

void
clawt_daemon_project_best_of_release_candidate(
	ClawtDaemon *self,
	const gchar *group_id,
	const gchar *candidate_id
){
	BestOfBudgetHold *hold;
	gint64 left;

	if (self == NULL || group_id == NULL || candidate_id == NULL ||
	    self->best_of_budget_by_group == NULL)
		return;

	hold = g_hash_table_lookup(self->best_of_budget_by_group, group_id);

	if (hold == NULL)
		return;

	if (g_hash_table_contains(hold->released, candidate_id))
		return;

	g_hash_table_add(hold->released, g_strdup(candidate_id));

	/* What its charges have not already taken off the hold. */
	left = MAX(hold->slot_micros - candidate_charged(hold, candidate_id), 0);

	if (hold->slots_left <= 1) {
		hold->remaining_micros = 0;
		hold->slots_left = 0;
	} else {
		hold->remaining_micros -= left;

		if (hold->remaining_micros < 0)
			hold->remaining_micros = 0;

		hold->slots_left--;
	}

	if (hold->remaining_micros <= 0 || hold->slots_left <= 0)
		best_of_hold_drop(self, hold);
}

void
clawt_daemon_project_best_of_release_group(
	ClawtDaemon *self,
	const gchar *group_id
){
	BestOfBudgetHold *hold;

	if (self == NULL || group_id == NULL ||
	    self->best_of_budget_by_group == NULL)
		return;

	hold = g_hash_table_lookup(self->best_of_budget_by_group, group_id);

	if (hold == NULL)
		return;

	best_of_hold_drop(self, hold);
}

/* ── IPC ─────────────────────────────────────────────────────────── */

static void
add_project_object(
	ClawtDaemon      *self,
	JsonBuilder      *builder,
	ClawtProjectSpec *spec,
	gint64            now
){
	gint64 micros = clawt_daemon_project_spend(self, spec->id, now);
	guint i;

	json_builder_begin_object(builder);
	clawt_daemon_add_string_member(builder, "id", spec->id);
	clawt_daemon_add_string_member(builder, "name",
		spec->name != NULL ? spec->name : spec->id);
	clawt_daemon_add_string_member(builder, "directory", spec->directory);
	clawt_daemon_add_string_member(builder, "goal", spec->goal);
	clawt_daemon_add_string_member(builder, "review_by", spec->review_by);

	json_builder_set_member_name(builder, "agents");
	json_builder_begin_array(builder);
	for (i = 0; spec->agents != NULL && spec->agents[i] != NULL; i++)
		json_builder_add_string_value(builder, spec->agents[i]);
	json_builder_end_array(builder);

	json_builder_set_member_name(builder, "monthly_budget_usd");
	json_builder_add_double_value(builder, spec->monthly_budget_usd);
	json_builder_set_member_name(builder, "budget_warn_percent");
	json_builder_add_int_value(builder, spec->budget_warn_percent);
	json_builder_set_member_name(builder, "budget_hard_stop");
	json_builder_add_boolean_value(builder, spec->budget_hard_stop);
	json_builder_set_member_name(builder, "venture_repo_id");
	json_builder_add_int_value(builder, spec->venture_repo_id);
	json_builder_set_member_name(builder, "venture_milestone_id");
	json_builder_add_int_value(builder, spec->venture_milestone_id);
	json_builder_set_member_name(builder, "venture_goal_id");
	json_builder_add_int_value(builder, spec->venture_goal_id);
	json_builder_set_member_name(builder, "month_spend_usd");
	json_builder_add_double_value(builder, (gdouble)micros / 1000000.0);
	json_builder_set_member_name(builder, "stopped");
	json_builder_add_boolean_value(builder,
		spec->budget_hard_stop && spec->monthly_budget_usd > 0 &&
		micros >= (gint64)(spec->monthly_budget_usd * 1000000.0));
	json_builder_end_object(builder);
}

/*
 * The agents' PROJECTS.org lists the projects, so a change rewrites
 * them, as team.set does for a team's description.
 */
static JsonNode *
saved_and_rendered(
	ClawtDaemon *self,
	JsonNode    *request,
	JsonBuilder *builder,
	const gchar *project_id
){
	g_autoptr(GError) error = NULL;

	if (!clawt_config_save(self->config, &error))
		return clawt_ipc_error_new(request, error->code, error->message);

	/*
	 * The figure is read again on the next question -- made stale, not
	 * forgotten (VENTURE #311): a forgotten one used to be read inline on
	 * the main loop, and is now unknown until a worker's read lands,
	 * which a hard stop would refuse.  The month's figure stands
	 * meanwhile, as a stale one always does; a project just made stands
	 * on the zero project.create remembered.
	 */
	if (self->project_spend != NULL) {
		ProjectSpend *cached = g_hash_table_lookup(self->project_spend,
		                                           project_id);

		if (cached != NULL)
			cached->read_at = G_MININT64 / 2;
	}

	clawt_daemon_render_fleet_queue(self);
	clawt_event_bus_emit(self->bus, "project.changed", project_id);

	json_builder_begin_object(builder);
	clawt_daemon_add_string_member(builder, "project", project_id);
	clawt_daemon_add_render_refusals(builder, NULL);
	json_builder_end_object(builder);

	return clawt_ipc_response_new(request, json_builder_get_root(builder));
}

/*
 * Whether the agents a project's @key names are in the fleet.  One it
 * already lists may stay whatever became of it.
 */
static gboolean
project_names_known(
	ClawtDaemon  *self,
	const gchar  *project_id,
	const gchar  *key,
	const gchar  *value,
	GError      **error
){
	g_autoptr(ClawtProjectSpec) spec = NULL;
	g_auto(GStrv) wanted = NULL;

	if (value == NULL || *value == '\0')
		return TRUE;

	if (project_id != NULL)
		spec = clawt_config_get_project(self->config, project_id);

	if (g_strcmp0(key, "review_by") == 0)
		return (spec != NULL && g_strcmp0(spec->review_by, value) == 0) ||
		       clawt_daemon_reviewer_known(self, value, NULL, error);

	if (g_strcmp0(key, "agents") != 0)
		return TRUE;

	/* split as clawt_config_set_project_value() splits it */
	wanted = g_strsplit_set(value, ", ", -1);

	return clawt_daemon_agents_known(self, (const gchar *const *)wanted,
		spec != NULL ? (const gchar *const *)spec->agents : NULL, error);
}

JsonNode *
clawt_daemon_handle_project(
	ClawtDaemon  *self,
	const gchar  *kind,
	JsonNode     *request,
	JsonObject   *payload,
	gboolean     *handled
){
	g_autoptr(JsonBuilder) builder = json_builder_new();
	g_autoptr(GError) error = NULL;
	const gchar *project_id = clawt_ipc_payload_string(payload, "project");

	*handled = TRUE;

	if (g_strcmp0(kind, "project.list") == 0) {
		g_autoptr(GPtrArray) projects = clawt_config_get_projects(
			self->config);
		gint64 now = g_get_real_time() / G_USEC_PER_SEC;
		guint i;

		json_builder_begin_object(builder);
		json_builder_set_member_name(builder, "projects");
		json_builder_begin_array(builder);
		for (i = 0; i < projects->len; i++)
			add_project_object(self, builder,
			                   g_ptr_array_index(projects, i), now);
		json_builder_end_array(builder);
		json_builder_end_object(builder);

		return clawt_ipc_response_new(request, json_builder_get_root(builder));
	}

	if (g_strcmp0(kind, "project.create") == 0) {
		const gchar *team = clawt_ipc_payload_string(payload, "agents");
		const gchar *reviewer = clawt_ipc_payload_string(payload,
		                                                 "review_by");

		if (!clawt_daemon_text_ok(payload, &error) ||
		    !project_names_known(self, NULL, "agents", team, &error) ||
		    !project_names_known(self, NULL, "review_by", reviewer,
		                         &error) ||
		    !clawt_config_add_project(self->config, project_id, &error))
			return clawt_ipc_error_new(request, error->code, error->message);

		/* The fields given with it, in one request. */
		{
			static const gchar *const fields[] = {
				"name", "directory", "goal", "review_by", "agents",
				"monthly_budget_usd", "budget_warn_percent",
				"budget_hard_stop", "venture_repo_id",
				"venture_milestone_id", "venture_goal_id", NULL
			};
			guint i;

			for (i = 0; fields[i] != NULL; i++) {
				g_autofree gchar *value = NULL;

				if (!clawt_daemon_payload_text(payload, fields[i], &value,
				                               &error) ||
				    (value != NULL &&
				     !clawt_config_set_project_value(self->config,
				                                     project_id, fields[i],
				                                     value, &error))) {
					clawt_config_remove_project(self->config, project_id);
					return clawt_ipc_error_new(request, error->code,
					                           error->message);
				}
			}
		}

		/*
		 * A new project has spent nothing yet: known as such at once, so
		 * the first delegation into it reads no ledger here (VENTURE #242).
		 * The minute's refresh reads the real figure behind it.
		 */
		clawt_daemon_project_remember_spend(self, project_id, 0,
		                                    g_get_real_time() / G_USEC_PER_SEC);

		return saved_and_rendered(self, request, builder, project_id);
	}

	if (g_strcmp0(kind, "project.set") == 0) {
		const gchar *key = clawt_ipc_payload_string(payload, "key");
		g_autofree gchar *value = NULL;

		if (project_id == NULL || key == NULL)
			return clawt_ipc_error_new(request, CLAWT_ERROR_INVALID_ARGUMENT,
			                           "project and key are both required");

		if (!clawt_daemon_text_ok(payload, &error) ||
		    !clawt_daemon_payload_text(payload, "value", &value, &error))
			return clawt_ipc_error_new(request, error->code, error->message);

		if (!project_names_known(self, project_id, key, value, &error))
			return clawt_ipc_error_new(request, error->code, error->message);

		if (!clawt_config_set_project_value(self->config, project_id, key,
		                                    value, &error))
			return clawt_ipc_error_new(request, error->code, error->message);

		return saved_and_rendered(self, request, builder, project_id);
	}

	if (g_strcmp0(kind, "project.remove") == 0) {
		if (!clawt_config_remove_project(self->config, project_id))
			return clawt_ipc_error_new(request, CLAWT_ERROR_NOT_FOUND,
			                           "no such project");

		return saved_and_rendered(self, request, builder, project_id);
	}

	*handled = FALSE;
	return NULL;
}
