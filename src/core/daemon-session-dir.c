/*
 * daemon-session-dir.c - Each room's own directory, made and cleaned up
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * VENTURE #213.  Every room an agent talks in gets a directory of its own
 * under the agent's workspace (clawt-session-dir.h), which the turn's CLI
 * sees as CLAWT_SESSION_DIR.  This file is the daemon's side of it:
 *
 * - *Made before the room's first delivery.*  The router asks for the
 *   directory before it hands a turn over
 *   (clawt_mailbox_router_set_session_dir_func()).  The first time, the
 *   directory is made on a worker and the router holds the item; once
 *   it is there the agent is drained again and the turn goes, naming it.
 *
 * - *Cleaned up when the room's session ends*: its task finished, its
 *   libreclaw conversation was dropped (a session reset, archived or
 *   deleted), or the agent was reset.  On a worker: the directory is
 *   checked for work git would lose and moved to the trash if it has
 *   none, kept and logged if it has.
 *
 * - *Swept at start*, once tasks and sessions are back: a directory whose
 *   room is a task that is over, or a session room that no longer
 *   exists, is cleaned up the same way.  Every other room's directory is
 *   left -- a direct room, a trigger's, a channel's -- because nothing
 *   says its conversation ended.
 *
 * One operation at a time per room, decided here on the main context: a
 * release asked while the directory is being made waits for the make,
 * and a delivery that arrives while it is being released waits for the
 * release and then makes it again.  Different rooms run side by side.
 * Nothing in this file touches the disk on the main context; every
 * mkdir, readdir, git run and trash is in a GTask's thread function.
 */

#include "clawtilla.h"

#include <string.h>

#include "core/clawt-daemon.h"
#include "core/clawt-daemon-private.h"
#include "agent/clawt-session-dir.h"
#include "chat/clawt-session-store.h"

/* How long one git command in the dirty check may take. */
#define SESSION_DIR_GIT_TIMEOUT_MS (10000)

/* A directory that could not be made is tried again after this. */
#define SESSION_DIR_RETRY_SECONDS (60)

typedef enum {
	DIR_MAKING = 0,
	DIR_READY,
	DIR_FAILED,
	DIR_RELEASING
} DirState;

/*
 * How long a delivery waits for its room's directory before it goes
 * without one.  A make is one mkdir and normally answers in well under a
 * millisecond; this is for a filesystem that hangs, so a turn is late by
 * a few seconds at most and never stuck behind it.
 */
#define SESSION_DIR_WAIT_MS (5000)

/* What the daemon knows of one room's directory. */
typedef struct {
	ClawtDaemon *daemon;        /* not a reference: it owns the table */
	gchar    *agent;
	gchar    *room;
	gchar    *path;           /* on the host */
	DirState  state;
	gint64    failed_at;      /* monotonic seconds, for DIR_FAILED */
	guint     failures;       /* makes failed in a row; logged once */
	gboolean  release_after;  /* a release asked during the make */
	gboolean  make_after;     /* a delivery asked during the release */

	/*
	 * Whether deliveries wait for the operation under way.  FALSE for a
	 * retry after a failure (it runs in the background) and once the
	 * wait timer has fired; both reset when the operation ends.
	 */
	gboolean  holds;
	GSource  *wait_timer;     /* the bound on a held delivery's wait */
} SessionDir;

/*
 * A record with every member its operations read.  One place makes them:
 * a release of a directory this daemon had not seen made its own, left
 * @daemon unset, and a delivery held during that release was then settled
 * through a NULL.
 */
static SessionDir *
session_dir_new(
	ClawtDaemon *self,
	const gchar *agent_id,
	const gchar *room_id,
	const gchar *path
){
	SessionDir *dir = g_new0(SessionDir, 1);

	dir->daemon = self;
	dir->agent = g_strdup(agent_id);
	dir->room = g_strdup(room_id);
	dir->path = g_strdup(path);

	return dir;
}

static void
wait_timer_clear(
	SessionDir *dir
){
	if (dir->wait_timer == NULL)
		return;

	g_source_destroy(dir->wait_timer);
	g_clear_pointer(&dir->wait_timer, g_source_unref);
}

static void
session_dir_free(
	gpointer data
){
	SessionDir *dir = data;

	if (dir == NULL)
		return;

	wait_timer_clear(dir);
	g_free(dir->agent);
	g_free(dir->room);
	g_free(dir->path);
	g_free(dir);
}

static gchar *
dir_table_key(
	const gchar *agent_id,
	const gchar *room_id
){
	return g_strconcat(agent_id, "\x1f", room_id, NULL);
}

/* ── Jobs on a worker ─────────────────────────────────────────────── */

typedef enum {
	JOB_MAKE = 0,
	JOB_RELEASE,
	JOB_LIST
} JobKind;

/*
 * One worker's share: copies only, so the thread function touches
 * nothing of the daemon's.
 */
typedef struct {
	JobKind    kind;
	gchar     *agent;
	gchar     *room;
	gchar     *workspace;
	gchar     *root;
	gchar     *path;
	gboolean   all_over;  /* JOB_LIST: every directory found is over */

	/* Filled in on the worker. */
	gboolean   ok;
	gboolean   kept;
	gchar     *why;
	GPtrArray *keys;      /* JOB_LIST */
} DirJob;

static void
dir_job_free(
	gpointer data
){
	DirJob *job = data;

	g_free(job->agent);
	g_free(job->room);
	g_free(job->workspace);
	g_free(job->root);
	g_free(job->path);
	g_free(job->why);
	g_clear_pointer(&job->keys, g_ptr_array_unref);
	g_free(job);
}

/* The disk part of each job.  Never on the daemon's main context. */
static void
dir_job_in_thread(
	GTask        *task,
	gpointer      source,
	gpointer      task_data,
	GCancellable *cancellable
){
	DirJob *job = task_data;
	g_autoptr(GError) error = NULL;

	(void)source;
	(void)cancellable;

	switch (job->kind) {
	case JOB_MAKE: {
		g_autofree gchar *key = g_path_get_basename(job->path);

		job->ok = clawt_session_dir_make(job->workspace, job->root, key,
		                                 &error);
		if (!job->ok)
			job->why = g_strdup(error->message);
		break;
	}

	case JOB_RELEASE:
		/* Kept, and said, whenever git would lose something. */
		if (clawt_session_dir_holds_work(job->path,
		                                 SESSION_DIR_GIT_TIMEOUT_MS,
		                                 &job->why)) {
			job->kept = TRUE;
			job->ok = TRUE;
			break;
		}

		job->ok = clawt_session_dir_trash(job->workspace, job->path,
		                                  &error);
		if (!job->ok) {
			job->kept = TRUE;
			job->why = g_strdup_printf("it could not be moved to the "
			                           "trash: %s", error->message);
		}
		break;

	case JOB_LIST:
		job->keys = clawt_session_dir_list_keys(job->root);
		job->ok = TRUE;
		break;
	}

	g_task_return_boolean(task, TRUE);
}

static void sweep_room(ClawtDaemon *self, const gchar *agent_id,
                       const gchar *room_id);
static void on_dir_job_done(GObject *source, GAsyncResult *result,
                            gpointer user_data);

/*
 * Starts @job on a worker, its answer on the daemon's context: the
 * router can ask from an idle that pushed nothing, and g_task_new()
 * takes whatever is thread-default.
 */
static void
dir_job_start(
	ClawtDaemon *self,
	DirJob      *job
){
	g_autoptr(GTask) task = NULL;

	if (self->main_context != NULL)
		g_main_context_push_thread_default(self->main_context);

	task = g_task_new(self, NULL, on_dir_job_done, NULL);
	g_task_set_source_tag(task, dir_job_start);
	g_task_set_task_data(task, job, dir_job_free);
	self->session_dirs_busy++;
	g_task_run_in_thread(task, dir_job_in_thread);

	if (self->main_context != NULL)
		g_main_context_pop_thread_default(self->main_context);
}

/* A job for @dir, with @agent's workspace and root as they are now. */
static DirJob *
dir_job_new(
	JobKind           kind,
	ClawtAgentConfig *config,
	SessionDir       *dir
){
	DirJob *job = g_new0(DirJob, 1);

	job->kind = kind;
	job->agent = g_strdup(dir->agent);
	job->room = g_strdup(dir->room);
	job->workspace = clawt_agent_config_get_workspace(config);
	job->root = clawt_session_dir_root_for(config);
	job->path = g_strdup(dir->path);

	return job;
}

/* ── The per-room state machine (main context) ───────────────────── */

static ClawtAgentConfig *
agent_config(
	ClawtDaemon *self,
	const gchar *agent_id
){
	if (self->config == NULL || agent_id == NULL)
		return NULL;

	return clawt_config_get_agent(self->config, agent_id);
}

static guint
wait_ms(
	ClawtDaemon *self
){
	return self->session_dirs_wait_ms != 0 ? self->session_dirs_wait_ms
	                                       : SESSION_DIR_WAIT_MS;
}

static guint
retry_seconds(
	ClawtDaemon *self
){
	return self->session_dirs_retry_seconds != 0
	       ? self->session_dirs_retry_seconds : SESSION_DIR_RETRY_SECONDS;
}

/*
 * @holds: whether deliveries wait for this make -- FALSE for a retry
 * after a failure, which runs in the background.
 */
static void
start_make(
	ClawtDaemon      *self,
	ClawtAgentConfig *config,
	SessionDir       *dir,
	gboolean          holds
){
	dir->state = DIR_MAKING;
	dir->make_after = FALSE;
	dir->holds = holds;
	dir_job_start(self, dir_job_new(JOB_MAKE, config, dir));
}

static void
start_release(
	ClawtDaemon      *self,
	ClawtAgentConfig *config,
	SessionDir       *dir
){
	dir->state = DIR_RELEASING;
	dir->release_after = FALSE;
	dir->holds = TRUE;
	dir_job_start(self, dir_job_new(JOB_RELEASE, config, dir));
}

/*
 * The bound on a held delivery: the operation is still on its worker
 * (a hung filesystem, a slow git in a release), so the deliveries stop
 * waiting for it and the agent is drained -- the turn goes without the
 * directory.  The operation itself carries on, and the turns after it
 * ends are told the directory as usual.
 */
static gboolean
on_wait_timer(
	gpointer user_data
){
	SessionDir *dir = user_data;
	ClawtDaemon *self = dir->daemon;

	g_clear_pointer(&dir->wait_timer, g_source_unref);
	dir->holds = FALSE;

	g_message("session dir: %s in room %s did not get its directory "
	          "within %u ms; the turn goes without one", dir->agent,
	          dir->room, wait_ms(self));

	if (self->router != NULL)
		clawt_mailbox_router_drain(self->router, dir->agent);

	return G_SOURCE_REMOVE;
}

/*
 * Answers the router for a room whose directory has an operation under
 * way: wait for it (bounded by the timer, started on the first wait), or
 * go without when the operation does not hold deliveries.
 */
static gchar *
wait_for(
	ClawtDaemon *self,
	SessionDir  *dir,
	gboolean    *out_pending
){
	if (!dir->holds)
		return NULL;

	if (dir->wait_timer == NULL) {
		dir->wait_timer = g_timeout_source_new(wait_ms(self));
		g_source_set_callback(dir->wait_timer, on_wait_timer, dir, NULL);
		g_source_attach(dir->wait_timer, self->main_context);
	}

	*out_pending = TRUE;
	return NULL;
}

/*
 * The router's question before each turn (ClawtMailboxRouterSessionDirFunc):
 * answered from the table, and when the table does not know, the make is
 * started and the delivery waits for it -- for SESSION_DIR_WAIT_MS at
 * most.  A make that failed is tried again after a while, in the
 * background: the delivery that starts the retry, and every one while it
 * runs, goes without the directory.
 */
static gchar *
session_dir_for_turn(
	ClawtMailboxRouter *router,
	const gchar        *agent_id,
	const gchar        *room_id,
	gboolean           *out_pending,
	gpointer            user_data
){
	ClawtDaemon *self = user_data;
	ClawtAgentConfig *config;
	g_autofree gchar *path = NULL;
	g_autofree gchar *key = NULL;
	SessionDir *dir;

	(void)router;
	*out_pending = FALSE;

	if (self->session_dirs == NULL)
		return NULL;

	config = agent_config(self, agent_id);
	if (config == NULL)
		return NULL;

	/* Off for this agent, or a room id too long to name: no directory. */
	path = clawt_session_dir_path_for(config, room_id);
	if (path == NULL)
		return NULL;

	key = dir_table_key(agent_id, room_id);
	dir = g_hash_table_lookup(self->session_dirs, key);

	if (dir == NULL) {
		dir = session_dir_new(self, agent_id, room_id, path);
		g_hash_table_insert(self->session_dirs, g_steal_pointer(&key), dir);
		start_make(self, config, dir, TRUE);
		return wait_for(self, dir, out_pending);
	}

	switch (dir->state) {
	case DIR_READY:
		/* The configuration moved the root: made again where it is now. */
		if (g_strcmp0(dir->path, path) != 0) {
			g_free(dir->path);
			dir->path = g_steal_pointer(&path);
			start_make(self, config, dir, TRUE);
			return wait_for(self, dir, out_pending);
		}
		return g_strdup(dir->path);

	case DIR_FAILED:
		/* Tried again in the background; this turn goes without. */
		if (g_get_monotonic_time() / G_USEC_PER_SEC - dir->failed_at >=
		    (gint64)retry_seconds(self)) {
			g_free(dir->path);
			dir->path = g_steal_pointer(&path);
			start_make(self, config, dir, FALSE);
		}
		return NULL;

	case DIR_MAKING:
		return wait_for(self, dir, out_pending);

	case DIR_RELEASING:
		dir->make_after = TRUE;
		return wait_for(self, dir, out_pending);
	}

	return NULL;
}

/* Back on the main context: the table moves on, and the agent is fed. */
static void
on_dir_job_done(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	ClawtDaemon *self = CLAWT_DAEMON(source);
	DirJob *job = g_task_get_task_data(G_TASK(result));
	g_autofree gchar *key = NULL;
	ClawtAgentConfig *config;
	SessionDir *dir;
	guint i;

	(void)user_data;

	if (self->session_dirs_busy > 0)
		self->session_dirs_busy--;

	/* Torn down while the worker ran: nothing to move on. */
	if (self->session_dirs == NULL)
		return;

	config = agent_config(self, job->agent);

	if (job->kind == JOB_LIST) {
		for (i = 0; job->keys != NULL && i < job->keys->len; i++) {
			g_autofree gchar *room = clawt_session_dir_room_for_key(
				g_ptr_array_index(job->keys, i));

			if (room == NULL)
				continue;

			if (job->all_over)
				clawt_daemon_session_dir_release(self, job->agent, room);
			else
				sweep_room(self, job->agent, room);
		}
		return;
	}

	key = dir_table_key(job->agent, job->room);
	dir = g_hash_table_lookup(self->session_dirs, key);
	if (dir == NULL)
		return;

	if (job->kind == JOB_MAKE) {
		if (job->ok) {
			if (dir->failures > 0)
				g_message("session dir: %s in room %s has its directory "
				          "after %u failed attempts", job->agent,
				          job->room, dir->failures);
			dir->state = DIR_READY;
			dir->failures = 0;
		} else {
			dir->state = DIR_FAILED;
			dir->failed_at = g_get_monotonic_time() / G_USEC_PER_SEC;

			/*
			 * Said once, not on every retry: the turns go on without
			 * the directory, and a full disk would otherwise say so
			 * every minute.  A g_message, not a g_warning -- nothing
			 * is lost, and the tests make warnings fatal.
			 */
			if (dir->failures == 0)
				g_message("session dir: %s in room %s goes without a "
				          "directory of its own: %s", job->agent,
				          job->room,
				          job->why != NULL ? job->why : "no reason given");
			else
				g_debug("session dir: %s in room %s: still no directory: "
				        "%s", job->agent, job->room,
				        job->why != NULL ? job->why : "no reason given");
			dir->failures++;
		}

		if (dir->release_after && config != NULL) {
			gboolean held = dir->holds;

			/* The wait, if any, carries on through the release. */
			start_release(self, config, dir);
			dir->holds = held;
			return;
		}

		/* Nothing is waited for any more. */
		wait_timer_clear(dir);
		dir->holds = FALSE;

		/* The turn the router held for this, and anything behind it. */
		if (self->router != NULL)
			clawt_mailbox_router_drain(self->router, job->agent);
		return;
	}

	/* JOB_RELEASE */
	if (job->kept)
		g_message("session dir: kept %s (%s's room %s, which has ended): "
		          "%s", job->path, job->agent, job->room,
		          job->why != NULL ? job->why : "no reason given");
	else
		g_debug("session dir: %s moved to the trash", job->path);

	if (dir->make_after && config != NULL) {
		g_autofree gchar *path = clawt_session_dir_path_for(config,
		                                                    job->room);

		if (path != NULL) {
			g_free(dir->path);
			dir->path = g_steal_pointer(&path);
			/*
			 * The delivery that asked waits for the make as it waited
			 * for the release -- unless its wait already ran out; the
			 * timer, if still running, bounds both together.
			 */
			start_make(self, config, dir, dir->holds);
			return;
		}
	}

	/* The table entry, and its timer, go. */
	g_hash_table_remove(self->session_dirs, key);

	/* A delivery that waited on this release goes without one. */
	if (self->router != NULL)
		clawt_mailbox_router_drain(self->router, job->agent);
}

/* ── A task's room ───────────────────────────────────────────────── */

/*
 * Whether @task has ended for good.  Failed and stalled are finished and
 * can still be retried, and the retry goes on with what the first run
 * left in the directory (VENTURE #1079).  Theirs goes once somebody
 * cancels a stalled one or closes it as done, or a retry ends -- and for
 * one nobody decides on, with its row, after
 * orchestration.task_retention_days.
 */
static gboolean
task_is_over(
	ClawtTask *task
){
	return clawt_task_is_finished(task) &&
	       !clawt_task_state_is_retryable(clawt_task_get_state(task));
}

/*
 * Whether the assignee still has a turn in @room_id.  A task usually ends
 * from inside its own turn, whose programs go on using the directory
 * until it settles; a cancelled task's are ended with it.
 */
static gboolean
turn_is_in_the_way(
	ClawtDaemon *self,
	ClawtTask   *task,
	const gchar *room_id
){
	ClawtAgent *agent;

	if (clawt_task_get_state(task) == CLAWT_TASK_CANCELLED ||
	    self->agents == NULL)
		return FALSE;

	agent = clawt_agent_manager_get(self->agents,
	                                clawt_task_get_assignee(task));

	return agent != NULL &&
	       (clawt_agent_is_typing_in(agent, room_id) ||
	        clawt_agent_awaits_turn_in(agent, room_id));
}

/* The sweep found a directory of a task that is not in memory. */
typedef struct {
	ClawtDaemon *daemon;   /* a reference */
	gchar       *agent;
	gchar       *room;
} TaskAsked;

static void
on_task_asked(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	TaskAsked *asked = user_data;
	ClawtDaemon *self = asked->daemon;
	g_autoptr(GError) error = NULL;
	g_autoptr(ClawtTask) task = clawt_task_store_get_finish(
		CLAWT_TASK_STORE(source), result, &error);

	if (self->session_dirs_busy > 0)
		self->session_dirs_busy--;

	/* A store that did not answer has not said the task is gone. */
	if (error != NULL)
		g_message("session dir: kept %s's directory of room %s, because "
		          "its task could not be read: %s", asked->agent,
		          asked->room, error->message);
	else if (self->session_dirs != NULL &&
	         (task == NULL || task_is_over(task)) &&
	         clawt_daemon_session_dir_room_is_over(self, asked->agent,
	                                               asked->room))
		clawt_daemon_session_dir_release(self, asked->agent, asked->room);

	g_free(asked->agent);
	g_free(asked->room);
	g_object_unref(asked->daemon);
	g_free(asked);
}

/*
 * One directory a sweep found.  A task that is not in memory finished
 * long enough ago to be left to the store, and a failed one there can
 * still be retried, so the store is asked before its directory goes.
 */
static void
sweep_room(
	ClawtDaemon *self,
	const gchar *agent_id,
	const gchar *room_id
){
	TaskAsked *asked;

	if (!clawt_daemon_session_dir_room_is_over(self, agent_id, room_id))
		return;

	if (!g_str_has_prefix(room_id, "task:") || self->task_store == NULL ||
	    clawt_task_manager_get(self->tasks,
	                           room_id + strlen("task:")) != NULL) {
		clawt_daemon_session_dir_release(self, agent_id, room_id);
		return;
	}

	asked = g_new0(TaskAsked, 1);
	asked->daemon = g_object_ref(self);
	asked->agent = g_strdup(agent_id);
	asked->room = g_strdup(room_id);
	self->session_dirs_busy++;
	clawt_task_store_get_async(self->task_store, room_id + strlen("task:"),
	                           NULL, on_task_asked, asked);
}

/* ── Asked by the rest of the daemon ─────────────────────────────── */

gboolean
clawt_daemon_session_dir_room_is_over(
	ClawtDaemon *self,
	const gchar *agent_id,
	const gchar *room_id
){
	g_autofree gchar *session_agent = NULL;
	g_autofree gchar *sid = NULL;

	g_return_val_if_fail(CLAWT_IS_DAEMON(self), FALSE);

	if (room_id == NULL)
		return FALSE;

	/*
	 * A task's room is over once the task has ended for good
	 * (task_is_over()) and no turn of it is left.  Every open task is in
	 * memory, so one this manager does not have finished long enough ago
	 * to be forgotten; whether that one can still be retried is the
	 * store's to say, and sweep_room() asks it.  Over is not enough to
	 * remove anything: the release still keeps a directory with work in
	 * it.
	 */
	if (g_str_has_prefix(room_id, "task:")) {
		ClawtTask *task;

		if (self->tasks == NULL)
			return FALSE;

		task = clawt_task_manager_get(self->tasks,
		                              room_id + strlen("task:"));

		return task == NULL ||
		       (task_is_over(task) &&
		        !turn_is_in_the_way(self, task, room_id));
	}

	/*
	 * A session room is over once the room is gone: deleted, or never
	 * restored because its row is.  Restored ones are in the room
	 * manager before this is ever asked (clawt_daemon_sessions_restore()).
	 */
	if (clawt_session_parse(room_id, &session_agent, &sid)) {
		if (self->rooms == NULL ||
		    g_strcmp0(session_agent, agent_id) != 0)
			return FALSE;

		return clawt_room_manager_get(self->rooms, room_id) == NULL;
	}

	/* Any other room: nothing says its conversation ended. */
	return FALSE;
}

void
clawt_daemon_session_dir_release(
	ClawtDaemon *self,
	const gchar *agent_id,
	const gchar *room_id
){
	g_autofree gchar *key = NULL;
	g_autofree gchar *path = NULL;
	ClawtAgentConfig *config;
	SessionDir *dir;

	g_return_if_fail(CLAWT_IS_DAEMON(self));

	if (self->session_dirs == NULL || agent_id == NULL || room_id == NULL)
		return;

	key = dir_table_key(agent_id, room_id);
	dir = g_hash_table_lookup(self->session_dirs, key);
	config = agent_config(self, agent_id);

	if (config == NULL ||
	    (path = clawt_session_dir_path_for(config, room_id)) == NULL) {
		/* Nothing on the disk this daemon could name: forget it. */
		if (dir != NULL && dir->state != DIR_MAKING &&
		    dir->state != DIR_RELEASING)
			g_hash_table_remove(self->session_dirs, key);
		return;
	}

	if (dir == NULL) {
		dir = session_dir_new(self, agent_id, room_id, path);
		g_hash_table_insert(self->session_dirs, g_steal_pointer(&key), dir);
		start_release(self, config, dir);
		return;
	}

	switch (dir->state) {
	case DIR_MAKING:
		dir->release_after = TRUE;
		break;

	case DIR_RELEASING:
		/* The release under way covers it; a later delivery makes it. */
		dir->make_after = FALSE;
		break;

	case DIR_READY:
	case DIR_FAILED:
		start_release(self, config, dir);
		break;
	}
}

void
clawt_daemon_session_dir_release_room(
	ClawtDaemon *self,
	const gchar *room_id
){
	g_autoptr(GPtrArray) agents = NULL;
	GHashTableIter iter;
	gpointer value;
	guint i;

	g_return_if_fail(CLAWT_IS_DAEMON(self));

	if (self->session_dirs == NULL || room_id == NULL)
		return;

	/* Collected first: a release changes the table. */
	agents = g_ptr_array_new_with_free_func(g_free);
	g_hash_table_iter_init(&iter, self->session_dirs);
	while (g_hash_table_iter_next(&iter, NULL, &value)) {
		SessionDir *dir = value;

		if (g_strcmp0(dir->room, room_id) == 0)
			g_ptr_array_add(agents, g_strdup(dir->agent));
	}

	for (i = 0; i < agents->len; i++)
		clawt_daemon_session_dir_release(self,
			g_ptr_array_index(agents, i), room_id);
}

/*
 * Lists @config's root on a worker, then releases what the list finds:
 * every directory with @all_over, otherwise those whose rooms are over.
 */
static void
sweep_agent(
	ClawtDaemon      *self,
	ClawtAgentConfig *config,
	gboolean          all_over
){
	DirJob *job;
	g_autofree gchar *root = clawt_session_dir_root_for(config);

	if (root == NULL)
		return;

	job = g_new0(DirJob, 1);
	job->kind = JOB_LIST;
	job->agent = g_strdup(clawt_agent_config_get_id(config));
	job->root = g_steal_pointer(&root);
	job->all_over = all_over;
	dir_job_start(self, job);
}

void
clawt_daemon_session_dirs_release_agent(
	ClawtDaemon *self,
	const gchar *agent_id
){
	ClawtAgentConfig *config;

	g_return_if_fail(CLAWT_IS_DAEMON(self));

	if (self->session_dirs == NULL)
		return;

	config = agent_config(self, agent_id);
	if (config != NULL)
		sweep_agent(self, config, TRUE);
}

void
clawt_daemon_session_dirs_sweep(
	ClawtDaemon *self
){
	GPtrArray *agents;
	guint i;

	g_return_if_fail(CLAWT_IS_DAEMON(self));

	if (self->session_dirs == NULL || self->config == NULL)
		return;

	agents = clawt_config_get_agents(self->config);
	for (i = 0; agents != NULL && i < agents->len; i++)
		sweep_agent(self, g_ptr_array_index(agents, i), FALSE);
}

guint
clawt_daemon_session_dirs_busy(
	ClawtDaemon *self
){
	g_return_val_if_fail(CLAWT_IS_DAEMON(self), 0);

	return self->session_dirs_busy;
}

/*
 * The test seam for the two clocks: how long a delivery waits for its
 * directory, and how soon a failed make is tried again.  0 keeps the
 * default (SESSION_DIR_WAIT_MS, SESSION_DIR_RETRY_SECONDS).
 */
void
clawt_daemon_session_dirs_set_timing(
	ClawtDaemon *self,
	guint        new_wait_ms,
	guint        new_retry_seconds
){
	g_return_if_fail(CLAWT_IS_DAEMON(self));

	self->session_dirs_wait_ms = new_wait_ms;
	self->session_dirs_retry_seconds = new_retry_seconds;
}

/* The directories of @task_id's room, its task having ended for good. */
static void
release_task_room(
	ClawtDaemon *self,
	ClawtTask   *task
){
	g_autofree gchar *room = clawt_room_manager_task_room_id(
		clawt_task_get_id(task));

	/* The assignee's, even if it never had a turn this run... */
	clawt_daemon_session_dir_release(self, clawt_task_get_assignee(task),
	                                 room);
	/* ...and anybody else's directory for the same room. */
	clawt_daemon_session_dir_release_room(self, room);
}

void
clawt_daemon_session_dirs_settle(
	ClawtDaemon *self
){
	GHashTableIter iter;
	gpointer key;

	g_return_if_fail(CLAWT_IS_DAEMON(self));

	if (self->session_dirs_waiting == NULL || self->tasks == NULL)
		return;

	g_hash_table_iter_init(&iter, self->session_dirs_waiting);
	while (g_hash_table_iter_next(&iter, &key, NULL)) {
		g_autofree gchar *room = clawt_room_manager_task_room_id(key);
		ClawtTask *task = clawt_task_manager_get(self->tasks, key);

		/* Left to the store meanwhile: the next sweep asks about it. */
		if (task != NULL && task_is_over(task)) {
			if (turn_is_in_the_way(self, task, room))
				continue;
			release_task_room(self, task);
		}
		g_hash_table_iter_remove(&iter);
	}
}

/* A task that ended for good: its room's session is over. */
static void
on_task_changed_for_dirs(
	ClawtTaskManager *tasks,
	const gchar      *task_id,
	gint              state,
	gpointer          user_data
){
	ClawtDaemon *self = user_data;
	ClawtTask *task;

	(void)state;

	task = clawt_task_manager_get(tasks, task_id);
	if (task == NULL || !task_is_over(task))
		return;

	/* Now, or when the turn that finished it is over. */
	g_hash_table_add(self->session_dirs_waiting, g_strdup(task_id));
	clawt_daemon_session_dirs_settle(self);
}

void
clawt_daemon_session_dirs_setup(
	ClawtDaemon *self
){
	g_return_if_fail(CLAWT_IS_DAEMON(self));

	if (self->session_dirs != NULL)
		return;

	self->session_dirs = g_hash_table_new_full(g_str_hash, g_str_equal,
	                                           g_free, session_dir_free);
	self->session_dirs_waiting = g_hash_table_new_full(g_str_hash,
	                                                   g_str_equal, g_free,
	                                                   NULL);

	if (self->router != NULL)
		clawt_mailbox_router_set_session_dir_func(self->router,
		                                          session_dir_for_turn,
		                                          self);

	if (self->tasks != NULL)
		self->session_dirs_task_handler = g_signal_connect(self->tasks,
			"task-changed", G_CALLBACK(on_task_changed_for_dirs), self);

	/*
	 * No sweep here: clawt_daemon_start() runs it after the restart's
	 * task decisions (clawt_daemon_tasks_reconcile()) have settled, so an
	 * open task's room, a re-queued one, one that can be retried, or a
	 * session that was restored is never swept.  The decision is then
	 * taken on this context when the worker's listing returns, from the
	 * managers as they are at that moment.
	 */
}

void
clawt_daemon_session_dirs_teardown(
	ClawtDaemon *self
){
	g_return_if_fail(CLAWT_IS_DAEMON(self));

	if (self->router != NULL)
		clawt_mailbox_router_set_session_dir_func(self->router, NULL, NULL);

	if (self->tasks != NULL && self->session_dirs_task_handler != 0)
		g_signal_handler_disconnect(self->tasks,
		                            self->session_dirs_task_handler);
	self->session_dirs_task_handler = 0;

	/* A job still on a worker finds no table and does nothing more. */
	g_clear_pointer(&self->session_dirs, g_hash_table_unref);
	g_clear_pointer(&self->session_dirs_waiting, g_hash_table_unref);
}
