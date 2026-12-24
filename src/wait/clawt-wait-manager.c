/*
 * clawt-wait-manager.c - The waits the fleet has set, and when to look
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 */

#include "clawtilla.h"
#include "wait/clawt-wait-manager.h"

#include <errno.h>
#include <glib/gstdio.h>
#include <string.h>

#define WAIT_FILE_SUFFIX ".json"

struct _ClawtWaitManager {
	GObject             parent_instance;

	gchar              *dir;

	/* id -> ClawtWait, pending ones only. */
	GHashTable         *waits;

	ClawtWaitProbeFunc  probe;
	gpointer            probe_data;
	GDestroyNotify      probe_notify;

	ClawtWaitEndFunc    end;
	gpointer            end_data;
	GDestroyNotify      end_notify;

	GSource            *tick;

	/*
	 * The record writes after a wait exists, on one thread of their own
	 * (VENTURE #212): each is an fsync'd write and a rename, and they
	 * were made on the daemon's main loop.  One thread, so a wait's
	 * writes and its removal happen in the order they were asked for;
	 * @queued maps a wait id to the generation of its latest write, so
	 * a write superseded before it ran is skipped (coalesced).
	 */
	GThreadPool        *writer;
	GMutex              writer_lock;
	GHashTable         *queued;
	guint64             generation;
	guint               write_delay_ms;
};

/* One write (or removal) of a wait's record, for the writer thread. */
typedef struct {
	ClawtWaitManager *self;
	gchar            *id;
	gchar            *path;
	gchar            *text;       /* NULL: remove the file */
	guint64           generation;
} RecordJob;

G_DEFINE_FINAL_TYPE(ClawtWaitManager, clawt_wait_manager, G_TYPE_OBJECT)

enum {
	SIGNAL_CHANGED,
	N_SIGNALS
};

static guint signals[N_SIGNALS];

/* ── Disk ────────────────────────────────────────────────────────── */

static gchar *
path_for(
	ClawtWaitManager *self,
	const gchar      *id
){
	g_autofree gchar *name = g_strconcat(id, WAIT_FILE_SUFFIX, NULL);

	return g_build_filename(self->dir, name, NULL);
}

/*
 * One file per wait, written whole and renamed into place, 0600.
 *
 * A file each rather than one file for all of them, so that writing one
 * wait's last look cannot lose another's -- and so that a corrupt file
 * costs one wait rather than the fleet's.  Every write happens here, on
 * the writer thread: one record written, or removed, in order.
 */
static void
write_record(
	gpointer data,
	gpointer user_data
){
	RecordJob *job = data;
	ClawtWaitManager *self = job->self;
	gboolean latest;
	guint delay;

	(void)user_data;

	g_mutex_lock(&self->writer_lock);
	latest = GPOINTER_TO_SIZE(g_hash_table_lookup(self->queued, job->id)) ==
	         (gsize)job->generation;
	if (latest)
		g_hash_table_remove(self->queued, job->id);
	delay = self->write_delay_ms;
	g_mutex_unlock(&self->writer_lock);

	/* A later write of the same wait is queued: this one is stale. */
	if (!latest)
		goto out;

	if (delay > 0)
		g_usleep((gulong)delay * 1000);

	if (job->text != NULL) {
		g_autoptr(GError) error = NULL;

		if (!g_file_set_contents_full(job->path, job->text, -1,
		                              G_FILE_SET_CONTENTS_CONSISTENT, 0600,
		                              &error))
			g_warning("wait %s: could not write its record, so a restart "
			          "would forget its last look: %s", job->id,
			          error->message);
	} else if (g_unlink(job->path) != 0 && errno != ENOENT) {
		g_warning("wait %s: could not remove %s: %s", job->id, job->path,
		          g_strerror(errno));
	}

out:
	g_free(job->id);
	g_free(job->path);
	g_free(job->text);
	g_free(job);
}

/* Queues @text (or, %NULL, the removal) of wait @id's record. */
static void
queue_record(
	ClawtWaitManager *self,
	const gchar      *id,
	gchar            *text
){
	RecordJob *job = g_new0(RecordJob, 1);

	job->self = self;
	job->id = g_strdup(id);
	job->path = path_for(self, id);
	job->text = text;

	g_mutex_lock(&self->writer_lock);
	job->generation = ++self->generation;
	g_hash_table_replace(self->queued, g_strdup(id),
	                     GSIZE_TO_POINTER((gsize)job->generation));
	g_mutex_unlock(&self->writer_lock);

	g_thread_pool_push(self->writer, job, NULL);
}

/* A failed write after the wait exists is a warning, not a lost wait. */
static void
save_or_warn(
	ClawtWaitManager *self,
	ClawtWait        *wait
){
	g_autoptr(JsonNode) node = clawt_wait_to_json(wait);

	queue_record(self, wait->id, json_to_string(node, TRUE));
}

static void
forget_file(
	ClawtWaitManager *self,
	const gchar      *id
){
	queue_record(self, id, NULL);
}

void
clawt_wait_manager_flush(
	ClawtWaitManager *self
){
	g_return_if_fail(CLAWT_IS_WAIT_MANAGER(self));

	/* Free and wait, then a fresh pool: the queue is empty after. */
	g_thread_pool_free(self->writer, FALSE, TRUE);
	self->writer = g_thread_pool_new(write_record, NULL, 1, TRUE, NULL);
}

void
clawt_wait_manager_set_write_delay(
	ClawtWaitManager *self,
	guint             milliseconds
){
	g_return_if_fail(CLAWT_IS_WAIT_MANAGER(self));

	g_mutex_lock(&self->writer_lock);
	self->write_delay_ms = milliseconds;
	g_mutex_unlock(&self->writer_lock);
}

static void
load(
	ClawtWaitManager *self
){
	g_autoptr(GDir) dir = NULL;
	g_autoptr(GError) error = NULL;
	const gchar *name;

	dir = g_dir_open(self->dir, 0, &error);

	if (dir == NULL) {
		g_warning("waits: could not read %s: %s", self->dir, error->message);
		return;
	}

	while ((name = g_dir_read_name(dir)) != NULL) {
		g_autofree gchar *path = NULL;
		g_autoptr(JsonParser) parser = NULL;
		g_autoptr(GError) read_error = NULL;
		g_autoptr(ClawtWait) wait = NULL;

		if (!g_str_has_suffix(name, WAIT_FILE_SUFFIX))
			continue;

		path = g_build_filename(self->dir, name, NULL);
		parser = json_parser_new();

		if (!json_parser_load_from_file(parser, path, &read_error)) {
			g_warning("waits: skipping %s, which is not JSON: %s", path,
			          read_error->message);
			continue;
		}

		wait = clawt_wait_from_json(json_parser_get_root(parser),
		                            &read_error);

		if (wait == NULL) {
			g_warning("waits: skipping %s: %s", path, read_error->message);
			continue;
		}

		/*
		 * Only pending waits are ever written, because an ended one is
		 * removed as it ends.  A file in another state is one whose
		 * removal failed after its notice went out, and reading it back
		 * as pending would deliver the notice twice.
		 */
		if (wait->state != CLAWT_WAIT_PENDING) {
			forget_file(self, wait->id);
			continue;
		}

		wait->in_flight = FALSE;

		/*
		 * The key is copied before the record is stolen: the order a
		 * call's arguments are evaluated in is unspecified, and a steal
		 * that ran first left the copy reading through NULL.
		 */
		{
			gchar *key = g_strdup(wait->id);

			g_hash_table_replace(self->waits, key, g_steal_pointer(&wait));
		}
	}
}

/* ── Ending ──────────────────────────────────────────────────────── */

static void
emit_changed(
	ClawtWaitManager *self,
	ClawtWait        *wait
){
	g_signal_emit(self, signals[SIGNAL_CHANGED], 0, wait->agent_id, wait->id);
}

/*
 * Takes a wait out of the table and off the disk, after telling the
 * agent.
 *
 * Told first and removed second.  A daemon that dies between the two
 * finds the record still pending and looks again -- which, for a
 * condition that held, delivers the notice a second time.  The other
 * order loses it, and a notice the agent gets twice is one it can see
 * is a repeat, while one it never gets is a wait it believes is still
 * running.
 */
static void
end_wait(
	ClawtWaitManager *self,
	ClawtWait        *wait,
	ClawtWaitState    state,
	gboolean          tell,
	gint64            now
){
	g_autoptr(ClawtWait) held = clawt_wait_ref(wait);

	if (held->state != CLAWT_WAIT_PENDING)
		return;

	held->state = state;
	held->ended_at = now;

	if (tell && self->end != NULL)
		self->end(self, held, self->end_data);

	g_hash_table_remove(self->waits, held->id);
	forget_file(self, held->id);
	emit_changed(self, held);
}

/* ── The manager ─────────────────────────────────────────────────── */

ClawtWaitManager *
clawt_wait_manager_new(
	const gchar  *dir,
	GError      **error
){
	g_autoptr(ClawtWaitManager) self = NULL;

	g_return_val_if_fail(dir != NULL, NULL);

	if (g_mkdir_with_parents(dir, 0700) != 0) {
		gint saved = errno;

		g_set_error(error, G_FILE_ERROR, g_file_error_from_errno(saved),
		            "could not create %s: %s", dir, g_strerror(saved));
		return NULL;
	}

	self = g_object_new(CLAWT_TYPE_WAIT_MANAGER, NULL);
	self->dir = g_strdup(dir);
	load(self);

	return g_steal_pointer(&self);
}

void
clawt_wait_manager_set_probe_func(
	ClawtWaitManager   *self,
	ClawtWaitProbeFunc  func,
	gpointer            user_data,
	GDestroyNotify      notify
){
	g_return_if_fail(CLAWT_IS_WAIT_MANAGER(self));

	if (self->probe_notify != NULL)
		self->probe_notify(self->probe_data);

	self->probe = func;
	self->probe_data = user_data;
	self->probe_notify = notify;
}

void
clawt_wait_manager_set_end_func(
	ClawtWaitManager *self,
	ClawtWaitEndFunc  func,
	gpointer          user_data,
	GDestroyNotify    notify
){
	g_return_if_fail(CLAWT_IS_WAIT_MANAGER(self));

	if (self->end_notify != NULL)
		self->end_notify(self->end_data);

	self->end = func;
	self->end_data = user_data;
	self->end_notify = notify;
}

/* `w-` and twelve hex digits: short enough to read out of a list. */
static gchar *
new_id(
	ClawtWaitManager *self
){
	for (;;) {
		g_autofree gchar *uuid = g_uuid_string_random();
		g_autoptr(GString) id = g_string_new("w-");
		const gchar *p;

		for (p = uuid; *p != '\0' && id->len < 14; p++) {
			if (*p != '-')
				g_string_append_c(id, *p);
		}

		if (!g_hash_table_contains(self->waits, id->str))
			return g_string_free(g_steal_pointer(&id), FALSE);
	}
}

gboolean
clawt_wait_manager_add(
	ClawtWaitManager  *self,
	ClawtWait         *wait,
	gint64             hours,
	guint              limit,
	gint64             now,
	GError           **error
){
	guint already;

	g_return_val_if_fail(CLAWT_IS_WAIT_MANAGER(self), FALSE);
	g_return_val_if_fail(wait != NULL, FALSE);
	g_return_val_if_fail(wait->agent_id != NULL, FALSE);
	g_return_val_if_fail(wait->room_id != NULL, FALSE);

	already = clawt_wait_manager_count(self, wait->agent_id);

	if (limit > 0 && already >= limit) {
		g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_FAILED,
		            "%s already has %u pending wait%s, the most it may have "
		            "(orchestration.max_waits_per_agent)", wait->agent_id,
		            already, already == 1 ? "" : "s");
		return FALSE;
	}

	g_clear_pointer(&wait->id, g_free);
	wait->id = new_id(self);
	wait->state = CLAWT_WAIT_PENDING;
	wait->created_at = now;
	wait->expires_at = now +
		clawt_wait_clamp_hours(hours, NULL) * 3600 * G_USEC_PER_SEC;
	wait->last_check_at = 0;
	wait->next_check_at = now +
		(gint64)clawt_wait_interval_seconds(wait->kind, 0) * G_USEC_PER_SEC;
	wait->ended_at = 0;
	wait->checks = 0;
	wait->failures = 0;
	wait->in_flight = FALSE;

	/*
	 * Queued like every later write, never written here: this runs from
	 * the wait_until tool on the daemon's main context, and a consistent
	 * write is an fsync -- on a busy disk longer than the unit's 60 s
	 * watchdog, which killed the daemon and every turn in it (VENTURE
	 * #434).  The directory was made when the manager was, so what is
	 * left to fail is the disk, and a wait that cannot be recorded still
	 * works until a restart, as a failed later write already does.
	 */
	g_hash_table_replace(self->waits, g_strdup(wait->id),
	                     clawt_wait_ref(wait));
	save_or_warn(self, wait);
	emit_changed(self, wait);

	return TRUE;
}

ClawtWait *
clawt_wait_manager_get(
	ClawtWaitManager *self,
	const gchar      *id
){
	g_return_val_if_fail(CLAWT_IS_WAIT_MANAGER(self), NULL);

	if (id == NULL)
		return NULL;

	return g_hash_table_lookup(self->waits, id);
}

static gint
by_created(
	gconstpointer a,
	gconstpointer b
){
	const ClawtWait *left = *(ClawtWait *const *)a;
	const ClawtWait *right = *(ClawtWait *const *)b;

	if (left->created_at != right->created_at)
		return (left->created_at < right->created_at) ? -1 : 1;

	return g_strcmp0(left->id, right->id);
}

GPtrArray *
clawt_wait_manager_list(
	ClawtWaitManager *self,
	const gchar      *agent_id
){
	GPtrArray *out;
	GHashTableIter iter;
	gpointer value;

	g_return_val_if_fail(CLAWT_IS_WAIT_MANAGER(self), NULL);

	out = g_ptr_array_new_with_free_func((GDestroyNotify)clawt_wait_unref);
	g_hash_table_iter_init(&iter, self->waits);

	while (g_hash_table_iter_next(&iter, NULL, &value)) {
		ClawtWait *wait = value;

		if (agent_id == NULL || g_strcmp0(wait->agent_id, agent_id) == 0)
			g_ptr_array_add(out, clawt_wait_ref(wait));
	}

	g_ptr_array_sort(out, by_created);

	return out;
}

guint
clawt_wait_manager_count(
	ClawtWaitManager *self,
	const gchar      *agent_id
){
	GHashTableIter iter;
	gpointer value;
	guint count = 0;

	g_return_val_if_fail(CLAWT_IS_WAIT_MANAGER(self), 0);

	g_hash_table_iter_init(&iter, self->waits);

	while (g_hash_table_iter_next(&iter, NULL, &value)) {
		ClawtWait *wait = value;

		if (agent_id == NULL || g_strcmp0(wait->agent_id, agent_id) == 0)
			count++;
	}

	return count;
}

guint
clawt_wait_manager_count_for_task(
	ClawtWaitManager *self,
	const gchar      *task_id
){
	GHashTableIter iter;
	gpointer value;
	guint count = 0;

	g_return_val_if_fail(CLAWT_IS_WAIT_MANAGER(self), 0);

	if (task_id == NULL)
		return 0;

	g_hash_table_iter_init(&iter, self->waits);

	while (g_hash_table_iter_next(&iter, NULL, &value)) {
		ClawtWait *wait = value;

		if (wait->state == CLAWT_WAIT_PENDING &&
		    g_strcmp0(wait->owner_task, task_id) == 0)
			count++;
	}

	return count;
}

gboolean
clawt_wait_manager_cancel(
	ClawtWaitManager  *self,
	const gchar       *id,
	const gchar       *agent_id,
	gint64             now,
	GError           **error
){
	ClawtWait *wait;

	g_return_val_if_fail(CLAWT_IS_WAIT_MANAGER(self), FALSE);

	wait = clawt_wait_manager_get(self, id);

	/*
	 * Another agent's wait reads as no wait at all.  Saying "that is
	 * not yours" would tell an agent that an id it guessed exists.
	 */
	if (wait == NULL ||
	    (agent_id != NULL && g_strcmp0(wait->agent_id, agent_id) != 0)) {
		g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_NOT_FOUND,
		            "there is no pending wait %s", id != NULL ? id : "");
		return FALSE;
	}

	end_wait(self, wait, CLAWT_WAIT_CANCELLED, agent_id == NULL, now);

	return TRUE;
}

guint
clawt_wait_manager_drop_agent(
	ClawtWaitManager *self,
	const gchar      *agent_id
){
	g_autoptr(GPtrArray) theirs = NULL;
	guint i;

	g_return_val_if_fail(CLAWT_IS_WAIT_MANAGER(self), 0);

	theirs = clawt_wait_manager_list(self, agent_id);

	for (i = 0; i < theirs->len; i++)
		end_wait(self, g_ptr_array_index(theirs, i), CLAWT_WAIT_FAILED,
		         FALSE, g_get_real_time());

	return theirs->len;
}

guint
clawt_wait_manager_rename_agent(
	ClawtWaitManager *self,
	const gchar      *from,
	const gchar      *to
){
	g_autoptr(GPtrArray) all = NULL;
	guint moved = 0;
	guint i;

	g_return_val_if_fail(CLAWT_IS_WAIT_MANAGER(self), 0);
	g_return_val_if_fail(from != NULL && to != NULL, 0);

	/*
	 * Everybody's, not only its own: a peer may be waiting in the room
	 * the two of them share, or for something this agent is to do.
	 */
	all = clawt_wait_manager_list(self, NULL);

	for (i = 0; i < all->len; i++) {
		ClawtWait *wait = g_ptr_array_index(all, i);
		gchar *condition;
		gboolean changed = FALSE;

		if (wait->state != CLAWT_WAIT_PENDING)
			continue;

		if (g_strcmp0(wait->agent_id, from) == 0) {
			g_free(wait->agent_id);
			wait->agent_id = g_strdup(to);
			moved++;
			changed = TRUE;
		}

		condition = clawt_condition_text_rename_agent(wait->condition, from,
		                                              to);

		if (condition != NULL) {
			g_free(wait->condition);
			wait->condition = condition;
			changed = TRUE;
		}

		/*
		 * A clawtilla room whose id carries the agent -- its direct
		 * room with the operator, a named session -- is renamed by the
		 * room manager in the same rename, so the notice follows it.
		 * A Matrix conversation (@channel set) is Matrix's id, and is
		 * left alone.
		 */
		if (wait->channel == NULL && wait->room_id != NULL) {
			gchar *room = clawt_room_id_rename_agent(wait->room_id, from,
			                                         to);

			if (room != NULL) {
				g_free(wait->room_id);
				wait->room_id = room;
				changed = TRUE;
			}
		}

		if (!changed)
			continue;

		save_or_warn(self, wait);
		emit_changed(self, wait);
	}

	return moved;
}

void
clawt_wait_manager_tick(
	ClawtWaitManager *self,
	gint64            now
){
	g_autoptr(GPtrArray) all = NULL;
	guint i;

	g_return_if_fail(CLAWT_IS_WAIT_MANAGER(self));

	/*
	 * A snapshot, because a probe may report from inside this loop and
	 * a report may end a wait -- which removes it from the table being
	 * walked.
	 */
	all = clawt_wait_manager_list(self, NULL);

	for (i = 0; i < all->len; i++) {
		ClawtWait *wait = g_ptr_array_index(all, i);

		if (wait->state != CLAWT_WAIT_PENDING)
			continue;

		/*
		 * Expiry first, and even with a look out: the probe's late
		 * answer is ignored because the wait is no longer pending, which
		 * is the right outcome for a condition that took longer than
		 * the agent said it was worth waiting for.
		 */
		if (now >= wait->expires_at) {
			end_wait(self, wait, CLAWT_WAIT_EXPIRED, TRUE, now);
			continue;
		}

		if (wait->in_flight || self->probe == NULL ||
		    !clawt_clock_is_due(now, wait->next_check_at,
		                        (gint64)clawt_wait_interval_seconds(
		                            wait->kind, wait->failures) *
		                        G_USEC_PER_SEC))
			continue;

		wait->in_flight = TRUE;
		self->probe(self, wait, self->probe_data);
	}
}

void
clawt_wait_manager_report(
	ClawtWaitManager *self,
	ClawtWait        *wait,
	ClawtWaitVerdict  verdict,
	const gchar      *seen,
	const gchar      *quoted,
	gint64            now
){
	guint gap;
	guint failures_before;
	gboolean news;
	gboolean keep;

	g_return_if_fail(CLAWT_IS_WAIT_MANAGER(self));
	g_return_if_fail(wait != NULL);

	wait->in_flight = FALSE;

	/*
	 * Ended while the look was out -- cancelled, expired, its agent
	 * removed.  The table is the authority on that, not the record's
	 * own state, because the probe may hold a record the table has
	 * already let go of.
	 */
	if (wait->state != CLAWT_WAIT_PENDING ||
	    g_hash_table_lookup(self->waits, wait->id) != wait)
		return;

	wait->checks++;
	wait->last_check_at = now;
	failures_before = wait->failures;

	/*
	 * Whether a person looking at the list would see anything new.  A
	 * look that saw what the last one saw is announced to nobody: a file
	 * wait is looked at every fifteen seconds, and an event each time
	 * would fill the event log with "still not there" and redraw every
	 * client's agent view four times a minute.
	 */
	news = (g_strcmp0(seen, wait->last_result) != 0);

	/*
	 * And whether a restart would need it.  The write is fsync'd and runs
	 * on the main loop, so a look that changed only the counters --
	 * checks, last_check_at, next_check_at -- is not written: they ride
	 * along with the next write.  A restart that comes first reads the
	 * older counters back and looks again at once, which a pending wait
	 * would have done soon anyway.
	 */
	keep = (seen != NULL && news);

	/*
	 * A condition's prior observations are what its next look compares
	 * with -- a file's `changed`, a `for: N` run -- and a restart that
	 * read back an older set would start the comparison over.
	 */
	if (wait->prior_changed) {
		keep = TRUE;
		wait->prior_changed = FALSE;
	}

	if (seen != NULL) {
		g_free(wait->last_result);
		wait->last_result = g_strdup(seen);
	}

	switch (verdict) {
	case CLAWT_WAIT_MET:
		g_free(wait->quoted);
		wait->quoted = g_strdup(quoted);
		end_wait(self, wait, CLAWT_WAIT_SATISFIED, TRUE, now);
		return;

	case CLAWT_WAIT_IMPOSSIBLE:
		end_wait(self, wait, CLAWT_WAIT_FAILED, TRUE, now);
		return;

	case CLAWT_WAIT_UNANSWERED:
		wait->failures++;
		break;

	case CLAWT_WAIT_NOT_YET:
		wait->failures = 0;
		break;
	}

	gap = clawt_wait_interval_seconds(wait->kind, wait->failures);
	wait->next_check_at = now + (gint64)gap * G_USEC_PER_SEC;

	if (keep || failures_before != wait->failures)
		save_or_warn(self, wait);

	if (news || (failures_before == 0) != (wait->failures == 0))
		emit_changed(self, wait);
}

static gboolean
on_tick(
	gpointer user_data
){
	ClawtWaitManager *self = user_data;

	clawt_wait_manager_tick(self, g_get_real_time());

	return G_SOURCE_CONTINUE;
}

void
clawt_wait_manager_start(
	ClawtWaitManager *self,
	GMainContext     *context
){
	g_return_if_fail(CLAWT_IS_WAIT_MANAGER(self));

	if (self->tick != NULL)
		return;

	/*
	 * Named here, where the source attaches.  clawt_timeout_add_seconds()
	 * takes the thread-default, and the caller of this is reached from
	 * daemon start -- which an embedding program may run from a context
	 * that is not the daemon's.
	 */
	if (context != NULL)
		g_main_context_push_thread_default(context);

	self->tick = clawt_timeout_add_seconds(CLAWT_WAIT_TICK_SECONDS, on_tick,
	                                       self);

	if (context != NULL)
		g_main_context_pop_thread_default(context);
}

void
clawt_wait_manager_stop(
	ClawtWaitManager *self
){
	g_return_if_fail(CLAWT_IS_WAIT_MANAGER(self));

	if (self->tick != NULL) {
		g_source_destroy(self->tick);
		g_clear_pointer(&self->tick, g_source_unref);
	}
}

static void
clawt_wait_manager_finalize(
	GObject *object
){
	ClawtWaitManager *self = CLAWT_WAIT_MANAGER(object);

	clawt_wait_manager_stop(self);
	/* Every queued write lands before the manager goes. */
	if (self->writer != NULL)
		g_thread_pool_free(self->writer, FALSE, TRUE);
	self->writer = NULL;
	g_clear_pointer(&self->queued, g_hash_table_unref);
	g_mutex_clear(&self->writer_lock);
	clawt_wait_manager_set_probe_func(self, NULL, NULL, NULL);
	clawt_wait_manager_set_end_func(self, NULL, NULL, NULL);
	g_clear_pointer(&self->waits, g_hash_table_unref);
	g_clear_pointer(&self->dir, g_free);

	G_OBJECT_CLASS(clawt_wait_manager_parent_class)->finalize(object);
}

static void
clawt_wait_manager_class_init(
	ClawtWaitManagerClass *klass
){
	GObjectClass *object_class = G_OBJECT_CLASS(klass);

	object_class->finalize = clawt_wait_manager_finalize;

	/**
	 * ClawtWaitManager::changed:
	 * @self: the manager
	 * @agent_id: whose wait
	 * @wait_id: which wait
	 *
	 * A wait was added, looked at, or ended.
	 */
	signals[SIGNAL_CHANGED] = g_signal_new(
		"changed", G_TYPE_FROM_CLASS(klass), G_SIGNAL_RUN_LAST, 0,
		NULL, NULL, NULL, G_TYPE_NONE, 2, G_TYPE_STRING, G_TYPE_STRING);
}

static void
clawt_wait_manager_init(
	ClawtWaitManager *self
){
	self->waits = g_hash_table_new_full(g_str_hash, g_str_equal, g_free,
	                                    (GDestroyNotify)clawt_wait_unref);
	g_mutex_init(&self->writer_lock);
	self->queued = g_hash_table_new_full(g_str_hash, g_str_equal, g_free,
	                                     NULL);
	self->writer = g_thread_pool_new(write_record, NULL, 1, TRUE, NULL);
}
