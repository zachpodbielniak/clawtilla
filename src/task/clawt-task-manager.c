/*
 * clawt-task-manager.c - Every delegated task
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 */

#include "clawtilla.h"
#include "task/clawt-task-manager.h"
#include "task/clawt-task-manager-private.h"

#include <string.h>

enum {
    SIGNAL_TASK_CHANGED,
    SIGNAL_BLOCKERS_CHANGED,
    SIGNAL_REVIEW_REQUESTED,
    SIGNAL_TASK_WAITING,
    SIGNAL_TASK_RESUMED,
    SIGNAL_TASK_AMENDED,
    N_SIGNALS
};

static guint signals[N_SIGNALS];

struct _ClawtTaskManager {
    GObject parent_instance;

    GHashTable *tasks;    /* task_id -> ClawtTask (owned) */
    GPtrArray  *order;    /* task ids, oldest first, unowned */
    guint       max_depth;

    /*
     * orchestration.task_amend_minutes: how long a result inferred from
     * a turn ending may still be replaced by its assignee's report.  See
     * clawt_task_manager_amend_result().
     */
    guint       amend_minutes;

    /*
     * The progress guard's record per open task: see
     * clawt_task_manager_note_continuation().  Kept here rather than on
     * the task because nothing outside the guard reads it, and dropped
     * as soon as the task ends.
     */
    GHashTable *guards;   /* task_id -> ProgressGuard (owned) */

    /*
     * Where every change is written, and where anything no longer in
     * memory is read back from.  NULL in a manager built without one --
     * the unit tests, and a daemon whose store would not open -- which
     * then behaves exactly as it always did, in memory only.
     */
    ClawtTaskStore *store;

    /*
     * Tasks read back from the store on demand: finished long enough ago
     * to have left the live set, and asked about again (a result, a
     * status).  Kept apart from `tasks` so they never appear in a live
     * listing, and owned here so a borrowed pointer handed out by
     * clawt_task_manager_get() stays valid until the next forget.
     */
    GHashTable *cold;     /* task_id -> ClawtTask (owned) */

    /*
     * Notes read back by clawt_task_manager_fetch_async() (VENTURE #242),
     * kept current by every note added after, so clawt_task_manager_notes()
     * answers from memory.  Dropped with the cold set.
     */
    GHashTable *notes;    /* task_id -> JsonNode array (owned) */

    /*
     * Threads being read off the loop right now (borrowed NotesFetch).  A
     * note written meanwhile may or may not be in what comes back, so the
     * read it overtook is marked and made again (VENTURE #1028).
     */
    GPtrArray *notes_reads;

    /*
     * Read ahead by the daemon for the one request it is answering
     * (VENTURE #242), borrowed for that dispatch only: journals by task
     * id, and history pages by clawt_task_query_key().
     */
    GHashTable *ahead_journals;   /* task_id -> JsonNode, borrowed */
    GHashTable *ahead_pages;      /* query key -> ClawtTaskPage, borrowed */

    /*
     * Each task's children, by parent id.  The cancel cascade and the
     * unfinished-children count walked every task for every node, which
     * was fine for a list a restart emptied and is not for one that
     * persists.
     */
    GHashTable *children; /* parent_id -> GPtrArray of child ids (owned) */

    ClawtTaskPendingWaitsFunc pending_waits;
    gpointer                  pending_waits_data;
    GDestroyNotify            pending_waits_destroy;

    /*
     * Who judges a result inferred from a turn's end (VENTURE #491): the
     * delegator, which only the daemon can name -- a routine's run and
     * another fleet's work have none here.  NULL, as in a manager built
     * without a daemon, completes on the inference as before.
     */
    ClawtTaskInferredReviewerFunc inferred_reviewer;
    gpointer                      inferred_reviewer_data;
    GDestroyNotify                inferred_reviewer_destroy;

    /* Whether a task is a scheduled or triggered run; NULL: none is. */
    ClawtTaskRunFunc run;
    gpointer         run_data;
    GDestroyNotify   run_destroy;

    /*
     * Whether the turn that just ended was a one-way notice about this
     * task and nothing else for it.  NULL, as in a manager built without
     * a daemon, is not one-way: the unit tests settle on the closing text.
     */
    ClawtTaskOneWayTurnFunc one_way_turn;
    gpointer                one_way_turn_data;
    GDestroyNotify          one_way_turn_destroy;
};

/*
 * How many continuations in a row may pass with no successful tool
 * call, and how many identical failures in a row, before the work is
 * ended as stalled.  The runtime contract's numbers, and fixed: they
 * describe a turn that is not moving, which is not something a fleet
 * tunes.
 */
#define CLAWT_TASK_IDLE_CONTINUATIONS (2)

/*
 * The amendment window when nothing configured one: the schema's
 * default for orchestration.task_amend_minutes, so a manager built
 * without a config (the unit tests) behaves as a daemon does.
 */
#define CLAWT_TASK_AMEND_MINUTES_DEFAULT (60)
#define CLAWT_TASK_SAME_ERRORS        (3)

typedef struct {
    guint  idle;      /* consecutive continuations with no work */
    guint  repeats;   /* consecutive continuations ending in @error */
    gchar *error;
} ProgressGuard;

static void
progress_guard_free(gpointer data)
{
    ProgressGuard *guard = data;

    g_free(guard->error);
    g_free(guard);
}

G_DEFINE_FINAL_TYPE(ClawtTaskManager, clawt_task_manager, G_TYPE_OBJECT)

ClawtTaskManager *
clawt_task_manager_new(void)
{
    return g_object_new(CLAWT_TYPE_TASK_MANAGER, NULL);
}

void
clawt_task_manager_set_max_depth(ClawtTaskManager *self, guint max_depth)
{
    g_return_if_fail(CLAWT_IS_TASK_MANAGER(self));

    self->max_depth = max_depth;
}

void
clawt_task_manager_set_amend_minutes(ClawtTaskManager *self, guint minutes)
{
    g_return_if_fail(CLAWT_IS_TASK_MANAGER(self));

    self->amend_minutes = minutes;
}

void
clawt_task_manager_set_pending_waits_func(ClawtTaskManager          *self,
                                          ClawtTaskPendingWaitsFunc  func,
                                          gpointer                   user_data,
                                          GDestroyNotify             destroy)
{
    g_return_if_fail(CLAWT_IS_TASK_MANAGER(self));

    if (self->pending_waits_destroy != NULL)
        self->pending_waits_destroy(self->pending_waits_data);

    self->pending_waits = func;
    self->pending_waits_data = user_data;
    self->pending_waits_destroy = destroy;
}

void
clawt_task_manager_set_inferred_reviewer_func(
    ClawtTaskManager              *self,
    ClawtTaskInferredReviewerFunc  func,
    gpointer                       user_data,
    GDestroyNotify                 destroy)
{
    g_return_if_fail(CLAWT_IS_TASK_MANAGER(self));

    if (self->inferred_reviewer_destroy != NULL)
        self->inferred_reviewer_destroy(self->inferred_reviewer_data);

    self->inferred_reviewer = func;
    self->inferred_reviewer_data = user_data;
    self->inferred_reviewer_destroy = destroy;
}

void
clawt_task_manager_set_run_func(ClawtTaskManager *self,
                                ClawtTaskRunFunc  func,
                                gpointer          user_data,
                                GDestroyNotify    destroy)
{
    g_return_if_fail(CLAWT_IS_TASK_MANAGER(self));

    if (self->run_destroy != NULL)
        self->run_destroy(self->run_data);

    self->run = func;
    self->run_data = user_data;
    self->run_destroy = destroy;
}

void
clawt_task_manager_set_one_way_turn_func(ClawtTaskManager        *self,
                                         ClawtTaskOneWayTurnFunc  func,
                                         gpointer                 user_data,
                                         GDestroyNotify           destroy)
{
    g_return_if_fail(CLAWT_IS_TASK_MANAGER(self));

    if (self->one_way_turn_destroy != NULL)
        self->one_way_turn_destroy(self->one_way_turn_data);

    self->one_way_turn = func;
    self->one_way_turn_data = user_data;
    self->one_way_turn_destroy = destroy;
}

guint
clawt_task_manager_get_amend_minutes(ClawtTaskManager *self)
{
    g_return_val_if_fail(CLAWT_IS_TASK_MANAGER(self), 0);

    return self->amend_minutes;
}

static gboolean indexed_under(ClawtTaskManager *self, ClawtTask *task,
                              const gchar *parent_id);
static void index_child(ClawtTaskManager *self, ClawtTask *task);

/* How far up a task's parents are followed, so a damaged chain ends. */
#define CLAWT_TASK_ANCESTORS_MAX (64)

/* Moves @task_id from the cold set to the live one, if it is in it. */
static void
thaw(ClawtTaskManager *self, const gchar *task_id)
{
    gpointer key = NULL;
    gpointer owned = NULL;
    guint at = self->order->len;

    if (!g_hash_table_steal_extended(self->cold, task_id, &key, &owned))
        return;

    /* Oldest first, as the live set is listed. */
    while (at > 0) {
        ClawtTask *before = g_hash_table_lookup(
            self->tasks, g_ptr_array_index(self->order, at - 1));

        if (before == NULL || clawt_task_get_created_at(before) <=
                                  clawt_task_get_created_at(owned))
            break;
        at--;
    }

    g_hash_table_insert(self->tasks, key, owned);
    g_ptr_array_insert(self->order, (gint)at,
                       (gpointer)clawt_task_get_id(owned));

    if (!indexed_under(self, owned, clawt_task_get_parent_id(owned)))
        index_child(self, owned);
}

/*
 * An open task belongs in the live set, whatever set it was read into.
 *
 * A task that ended long ago is answered from the cold set, which is
 * never listed and is emptied by every clawt_task_manager_forget_finished().
 * A retry reopened it there: the live list never showed it, and the next
 * tick dropped it with its turn running, so the turn's answer had no
 * task to land on (VENTURE #929).  Asked where every change is written
 * rather than in the retry, so no other way to reopen a task can leave
 * one behind.  Its parents come with it, for the reason a finished task
 * with an open child is never forgotten.
 */
static void
keep_live(ClawtTaskManager *self, ClawtTask *task)
{
    guint steps;

    if (clawt_task_is_finished(task))
        return;

    for (steps = 0; task != NULL && steps < CLAWT_TASK_ANCESTORS_MAX;
         steps++) {
        const gchar *task_id = clawt_task_get_id(task);
        const gchar *parent_id = clawt_task_get_parent_id(task);

        thaw(self, task_id);

        task = parent_id != NULL
            ? g_hash_table_lookup(self->cold, parent_id) : NULL;
    }
}

/*
 * Writes @task through to the store.  A failure is said and survived:
 * the task is still right in memory, and refusing the transition because
 * the disk would not take it would turn a full disk into stuck work.
 */
static void
persist(ClawtTaskManager *self, ClawtTask *task, const gchar *what)
{
    g_autoptr(GError) error = NULL;

    if (self->store == NULL)
        return;

    keep_live(self, task);

    if (!clawt_task_store_save(self->store, task, what, &error))
        g_warning("task %s: could not save it: %s", clawt_task_get_id(task),
                  error->message);
}

/*
 * Saved before the signal, so a handler that reads the task back from
 * the store -- a client asking for its history -- sees the change it is
 * being told about.
 */
static void
emit_changed(ClawtTaskManager *self, ClawtTask *task, const gchar *what)
{
    persist(self, task, what);

    g_signal_emit(self, signals[SIGNAL_TASK_CHANGED], 0,
                  clawt_task_get_id(task), clawt_task_get_state(task));
}

/*
 * Blocked because its assignee said who it waits on, rather than for the
 * tasks it was delegated after.  Still the assignee's work: it may report
 * progress on it, and finish it, and either ends the wait.
 */
static gboolean
is_waiting(ClawtTask *task)
{
    return clawt_task_get_state(task) == CLAWT_TASK_BLOCKED &&
           clawt_task_get_waiting_on(task) != NULL;
}

/* The wait is over: back with its assignee, the party forgotten. */
static void
end_wait(ClawtTask *task)
{
    clawt_task_set_waiting_on(task, NULL);
    clawt_task_set_question(task, NULL);
    clawt_task_set_asked_by(task, NULL);
    clawt_task_set_state(task, CLAWT_TASK_RUNNING);
}

/* Records @task as one of its parent's children. */
static void
index_child(ClawtTaskManager *self, ClawtTask *task)
{
    const gchar *parent_id = clawt_task_get_parent_id(task);
    GPtrArray *kids;

    if (parent_id == NULL)
        return;

    kids = g_hash_table_lookup(self->children, parent_id);

    if (kids == NULL) {
        kids = g_ptr_array_new_with_free_func(g_free);
        g_hash_table_insert(self->children, g_strdup(parent_id), kids);
    }

    g_ptr_array_add(kids, g_strdup(clawt_task_get_id(task)));
}

/* Takes ownership of @task and adds it to the live set, in order. */
static void
adopt(ClawtTaskManager *self, ClawtTask *task)
{
    g_hash_table_insert(self->tasks, g_strdup(clawt_task_get_id(task)), task);
    g_ptr_array_add(self->order, (gpointer)clawt_task_get_id(task));
    index_child(self, task);
}

/* One read of a task's thread, off the loop.  @job is a FetchJob. */
typedef struct {
    gpointer  job;
    gchar    *task_id;
    guint     reads;    /* made so far, this one included */
    gboolean  stale;    /* a note was written since it began */
} NotesFetch;

/* The reads of @task_id's thread now running, or of any when NULL. */
static void
mark_notes_reads_stale(ClawtTaskManager *self, const gchar *task_id)
{
    guint i;

    for (i = 0; i < self->notes_reads->len; i++) {
        NotesFetch *nf = g_ptr_array_index(self->notes_reads, i);

        if (task_id == NULL || g_strcmp0(nf->task_id, task_id) == 0)
            nf->stale = TRUE;
    }
}

/*
 * The one place a note is written.  A thread read back earlier is
 * answered from memory, so what is written after has to join it there
 * too.  Comments did and nothing else, so a task shown once showed no
 * later progress, result or verdict (VENTURE #1028).
 */
static gint64
write_note(ClawtTaskManager *self, const gchar *task_id, const gchar *author,
           const gchar *kind, const gchar *body, GError **error)
{
    gint64 note_id = clawt_task_store_add_note(self->store, task_id, author,
                                               kind, body, error);
    JsonNode *cached;
    JsonObject *entry;

    if (note_id <= 0)
        return note_id;

    mark_notes_reads_stale(self, task_id);

    cached = g_hash_table_lookup(self->notes, task_id);
    if (cached == NULL)
        return note_id;

    entry = json_object_new();
    json_object_set_int_member(entry, "id", note_id);
    json_object_set_int_member(entry, "at", g_get_real_time() / G_USEC_PER_SEC);
    if (author != NULL)
        json_object_set_string_member(entry, "author", author);
    json_object_set_string_member(entry, "kind", kind);
    json_object_set_string_member(entry, "body", body);
    json_array_add_object_element(json_node_get_array(cached), entry);

    return note_id;
}

/*
 * A note in the task's thread, when there is a store to keep it in.
 * Quietly nothing without one: the progress note and the result are
 * still on the task itself, as they always were.
 */
static void
note(ClawtTaskManager *self, ClawtTask *task, const gchar *author,
     const gchar *kind, const gchar *body)
{
    g_autoptr(GError) error = NULL;

    if (self->store == NULL || body == NULL || *body == '\0')
        return;

    if (write_note(self, clawt_task_get_id(task), author, kind, body,
                   &error) == 0)
        g_warning("task %s: could not keep a note: %s",
                  clawt_task_get_id(task), error->message);
}

void
clawt_task_manager_set_store(ClawtTaskManager *self, ClawtTaskStore *store)
{
    g_return_if_fail(CLAWT_IS_TASK_MANAGER(self));
    g_return_if_fail(store == NULL || CLAWT_IS_TASK_STORE(store));

    g_set_object(&self->store, store);
}

ClawtTaskStore *
clawt_task_manager_get_store(ClawtTaskManager *self)
{
    g_return_val_if_fail(CLAWT_IS_TASK_MANAGER(self), NULL);

    return self->store;
}

guint
clawt_task_manager_load(ClawtTaskManager  *self,
                        gint64             finished_since,
                        GError           **error)
{
    g_autoptr(GPtrArray) tasks = NULL;

    g_return_val_if_fail(CLAWT_IS_TASK_MANAGER(self), 0);

    if (self->store == NULL)
        return 0;

    tasks = clawt_task_store_load_live(self->store, finished_since, error);

    if (tasks == NULL)
        return 0;

    return clawt_task_manager_restore(self, tasks);
}

guint
clawt_task_manager_restore(ClawtTaskManager *self, GPtrArray *tasks)
{
    guint loaded = 0;
    guint i;

    g_return_val_if_fail(CLAWT_IS_TASK_MANAGER(self), 0);

    if (tasks == NULL)
        return 0;

    /*
     * Silently: no ::task-changed, because nothing changed.  A restored
     * task that emitted would send its settle notice again, raise its
     * incident again and wake its delegator for news it already had.
     */
    for (i = 0; i < tasks->len; i++) {
        ClawtTask *task = g_ptr_array_index(tasks, i);

        if (g_hash_table_contains(self->tasks, clawt_task_get_id(task)))
            continue;

        adopt(self, clawt_task_copy(task));
        loaded++;
    }

    return loaded;
}

/*
 * Whether @task is filed under @parent_id in the children index.
 */
static gboolean
indexed_under(ClawtTaskManager *self, ClawtTask *task, const gchar *parent_id)
{
    GPtrArray *kids;
    guint i;

    if (parent_id == NULL)
        return TRUE;

    kids = g_hash_table_lookup(self->children, parent_id);

    for (i = 0; kids != NULL && i < kids->len; i++)
        if (g_strcmp0(g_ptr_array_index(kids, i),
                      clawt_task_get_id(task)) == 0)
            return TRUE;

    return FALSE;
}

/*
 * Files @task under its current parent and nowhere else.  Only a parent
 * set after creation needs this, which is rare, so a walk over every
 * list is the right cost.
 */
static void
reindex_child(ClawtTaskManager *self, ClawtTask *task)
{
    GHashTableIter iter;
    gpointer value;

    if (indexed_under(self, task, clawt_task_get_parent_id(task)))
        return;

    g_hash_table_iter_init(&iter, self->children);

    while (g_hash_table_iter_next(&iter, NULL, &value)) {
        GPtrArray *kids = value;
        guint i;

        for (i = 0; i < kids->len; i++) {
            if (g_strcmp0(g_ptr_array_index(kids, i),
                          clawt_task_get_id(task)) == 0) {
                g_ptr_array_remove_index(kids, i);
                break;
            }
        }
    }

    index_child(self, task);
}

void
clawt_task_manager_save(ClawtTaskManager *self,
                        ClawtTask        *task,
                        const gchar      *what)
{
    g_return_if_fail(CLAWT_IS_TASK_MANAGER(self));
    g_return_if_fail(task != NULL);

    /* A parent set after creation moves it in the children index. */
    if (g_hash_table_lookup(self->tasks, clawt_task_get_id(task)) == task)
        reindex_child(self, task);

    persist(self, task, what);
}

guint
clawt_task_manager_rename_agent(ClawtTaskManager *self, const gchar *from,
                                const gchar *to)
{
    return clawt_task_manager_rename_agent_moved(self, from, to, NULL, NULL);
}

guint
clawt_task_manager_rename_agent_moved(ClawtTaskManager *self,
                                      const gchar *from, const gchar *to,
                                      const gchar *old_workspace,
                                      const gchar *new_workspace)
{
    guint changed = 0;
    guint i;

    g_return_val_if_fail(CLAWT_IS_TASK_MANAGER(self), 0);
    g_return_val_if_fail(from != NULL, 0);
    g_return_val_if_fail(to != NULL, 0);
    g_return_val_if_fail((old_workspace == NULL) == (new_workspace == NULL),
                         0);

    for (i = 0; i < self->order->len; i++) {
        ClawtTask *task = g_hash_table_lookup(self->tasks,
                                              g_ptr_array_index(self->order,
                                                                i));
        g_autofree gchar *before = NULL;
        g_autofree gchar *after = NULL;
        gboolean named;

        if (task == NULL)
            continue;

        /*
         * The contract is read off the task, and is the end of the
         * delivery held for it: the daemon knows an assignment by that
         * text, so when one changes the other does.
         */
        before = clawt_task_assignment_guidance_for(task);
        named = clawt_task_rename_agent(task, from, to);

        if (old_workspace != NULL)
            named |= clawt_task_move_workspace(task, old_workspace,
                                               new_workspace);

        after = clawt_task_assignment_guidance_for(task);

        if (self->store != NULL && g_strcmp0(before, after) != 0)
            clawt_task_store_edit_held_body(self->store,
                                            clawt_task_get_id(task), before,
                                            after);

        if (!named)
            continue;

        clawt_task_manager_save(self, task, NULL);
        changed++;
    }

    /*
     * The rest is on disk only, or a copy of what is: read again when
     * asked for, behind the rename.
     */
    g_hash_table_remove_all(self->cold);
    g_hash_table_remove_all(self->notes);
    mark_notes_reads_stale(self, NULL);

    if (self->store != NULL)
        clawt_task_store_rename_agent(self->store, from, to, old_workspace,
                                      new_workspace);

    return changed;
}

/*
 * Whether an unfinished task waits for @task_id.  Asked of the store's
 * links, which are in memory, and of the tasks here: an unfinished task
 * always is.
 */
static gboolean
is_awaited(ClawtTaskManager *self, const gchar *task_id)
{
    g_autoptr(GPtrArray) dependents =
        clawt_task_store_blocked_by(self->store, task_id);
    guint i;

    for (i = 0; i < dependents->len; i++) {
        ClawtTask *task = g_hash_table_lookup(self->tasks,
                                              g_ptr_array_index(dependents,
                                                                i));

        if (task != NULL && !clawt_task_is_finished(task))
            return TRUE;
    }

    return FALSE;
}

/*
 * Whether @task is a finished attempt of a best-of group that has not
 * been decided.  The group counts and ranks its attempts from memory, so
 * one forgotten because the others took over a day was no attempt at all:
 * the group failed with a good result on the disk (#1034).
 */
static gboolean
is_undecided_attempt(ClawtTaskManager *self, ClawtTask *task)
{
    ClawtTask *group;

    if (!clawt_task_is_best_of_candidate(task))
        return FALSE;

    group = g_hash_table_lookup(self->tasks, clawt_task_get_parent_id(task));

    return group != NULL && !clawt_task_is_finished(group);
}

/*
 * Whether @task stalled and somebody still has to say what becomes of it:
 * run it again, say it was done, or call it off.  Forgotten after a day it
 * was in no listing and on no board, and nobody had decided anything
 * (VENTURE #1027).  A routine's or a trigger's run is nobody's to decide:
 * its next run is its retry, and one an hour would pile up here.
 */
static gboolean
awaits_a_decision(ClawtTaskManager *self, ClawtTask *task)
{
    return clawt_task_get_state(task) == CLAWT_TASK_STALLED &&
           (self->run == NULL || !self->run(task, self->run_data));
}

guint
clawt_task_manager_forget_finished(ClawtTaskManager *self,
                                   gint64            finished_before)
{
    return clawt_task_manager_forget_finished_full(self, finished_before, 0);
}

guint
clawt_task_manager_forget_finished_full(ClawtTaskManager *self,
                                        gint64            finished_before,
                                        gint64            stalled_before)
{
    g_autoptr(GPtrArray) gone = NULL;
    guint i;

    g_return_val_if_fail(CLAWT_IS_TASK_MANAGER(self), 0);

    /*
     * Only with a store to read them back from.  Without one, forgetting
     * a task would lose it, which is the opposite of what this is for.
     */
    if (self->store == NULL)
        return 0;

    gone = g_ptr_array_new_with_free_func(g_free);

    for (i = 0; i < self->order->len; i++) {
        ClawtTask *task = g_hash_table_lookup(self->tasks,
                                              g_ptr_array_index(self->order, i));

        if (task == NULL || !clawt_task_is_finished(task))
            continue;

        if (clawt_task_get_finished_at(task) >= finished_before)
            continue;

        /*
         * A finished task with a child still running stays: the child's
         * settle notice and the ancestor walks read it.
         */
        if (clawt_task_manager_count_unfinished_children(
                self, clawt_task_get_id(task)) > 0)
            continue;

        /*
         * Nor one an open task waits for.  A blocker that failed holds
         * its dependent until it is retried or unlinked, and
         * clawt_task_manager_waiting_on() can only ask one that is here:
         * forgotten, it held nothing, and the dependent ran on work that
         * never succeeded (VENTURE #998).
         */
        if (is_awaited(self, clawt_task_get_id(task)))
            continue;

        if (is_undecided_attempt(self, task))
            continue;

        if (clawt_task_get_finished_at(task) >= stalled_before &&
            awaits_a_decision(self, task))
            continue;

        g_ptr_array_add(gone, g_strdup(clawt_task_get_id(task)));
    }

    for (i = 0; i < gone->len; i++) {
        const gchar *task_id = g_ptr_array_index(gone, i);
        ClawtTask *task = g_hash_table_lookup(self->tasks, task_id);
        const gchar *parent_id = clawt_task_get_parent_id(task);
        GPtrArray *kids = parent_id != NULL
            ? g_hash_table_lookup(self->children, parent_id) : NULL;
        guint k;

        /* The order array borrows the id the hash owns: drop it first. */
        g_ptr_array_remove(self->order, (gpointer)clawt_task_get_id(task));

        for (k = 0; kids != NULL && k < kids->len; k++) {
            if (g_strcmp0(g_ptr_array_index(kids, k), task_id) == 0) {
                g_ptr_array_remove_index(kids, k);
                break;
            }
        }

        if (kids != NULL && kids->len == 0)
            g_hash_table_remove(self->children, parent_id);

        g_hash_table_remove(self->guards, task_id);
        g_hash_table_remove(self->tasks, task_id);
    }

    /* Whatever was read back on demand goes too; it is all on disk. */
    g_hash_table_remove_all(self->cold);
    g_hash_table_remove_all(self->notes);
    mark_notes_reads_stale(self, NULL);

    return gone->len;
}

gchar *
clawt_task_query_key(const ClawtTaskQuery *query)
{
    if (query == NULL)
        return g_strdup("|-1|0|0||");

    return g_strdup_printf("%s|%d|%" G_GINT64_FORMAT "|%u|%s|%s",
                           query->assignee != NULL ? query->assignee : "",
                           query->state, query->before, query->limit,
                           query->before_id != NULL ? query->before_id : "",
                           query->origin != NULL ? query->origin : "");
}

void
clawt_task_manager_set_read_ahead(ClawtTaskManager *self,
                                  GHashTable       *journals,
                                  GHashTable       *pages)
{
    g_return_if_fail(CLAWT_IS_TASK_MANAGER(self));

    self->ahead_journals = journals;
    self->ahead_pages = pages;
}

/* Whether @task is one @query asks for: db_list()'s WHERE, in memory. */
static gboolean
query_matches(const ClawtTaskQuery *query, ClawtTask *task)
{
    gint64 created = clawt_task_get_created_at(task);

    if (query->assignee != NULL &&
        g_strcmp0(clawt_task_get_assignee(task), query->assignee) != 0)
        return FALSE;
    if (query->origin != NULL &&
        g_strcmp0(clawt_task_get_origin(task), query->origin) != 0)
        return FALSE;
    if (query->state >= 0 &&
        (gint)clawt_task_get_state(task) != query->state)
        return FALSE;
    if (query->before <= 0)
        return TRUE;
    if (created != query->before)
        return created < query->before;

    return query->before_id != NULL &&
           strcmp(clawt_task_get_id(task), query->before_id) < 0;
}

/* And its ORDER BY. */
static gint
compare_newest_first(gconstpointer a, gconstpointer b)
{
    ClawtTask *left = *(ClawtTask * const *)a;
    ClawtTask *right = *(ClawtTask * const *)b;
    gint64 l = clawt_task_get_created_at(left);
    gint64 r = clawt_task_get_created_at(right);

    if (l != r)
        return l < r ? 1 : -1;

    return strcmp(clawt_task_get_id(right), clawt_task_get_id(left));
}

/*
 * A page of what is in memory.  The order they were made in is kept while
 * the page is all of them; one that can have a next needs the order the
 * cursor is defined over.
 */
static ClawtTaskPage *
page_from_memory(ClawtTaskManager *self, const ClawtTaskQuery *query,
                 gboolean include_finished)
{
    ClawtTaskPage *page = clawt_task_page_new();
    guint i;

    for (i = self->order->len; i > 0; i--) {
        ClawtTask *task = g_hash_table_lookup(self->tasks,
                                              g_ptr_array_index(self->order,
                                                                i - 1));

        if (task == NULL || !query_matches(query, task) ||
            (!include_finished && clawt_task_is_finished(task)))
            continue;

        g_ptr_array_add(page->tasks, g_boxed_copy(CLAWT_TYPE_TASK, task));
    }

    if (query->limit > 0 || query->before > 0)
        g_ptr_array_sort(page->tasks, compare_newest_first);

    if (query->limit > 0 && page->tasks->len > query->limit) {
        ClawtTask *last = g_ptr_array_index(page->tasks, query->limit - 1);

        page->next = clawt_task_cursor_new(clawt_task_get_created_at(last),
                                           clawt_task_get_id(last));
        g_ptr_array_set_size(page->tasks, (gint)query->limit);
    }

    return page;
}

static const ClawtTaskQuery any_task = { NULL, -1, 0, 0, NULL, NULL };

ClawtTaskPage *
clawt_task_manager_list_live_page(ClawtTaskManager     *self,
                                  const ClawtTaskQuery *query,
                                  gboolean              include_finished)
{
    g_return_val_if_fail(CLAWT_IS_TASK_MANAGER(self), NULL);

    return page_from_memory(self, query != NULL ? query : &any_task,
                            include_finished);
}

ClawtTaskPage *
clawt_task_manager_list_history_page(ClawtTaskManager      *self,
                                     const ClawtTaskQuery  *query,
                                     GError               **error)
{
    g_autoptr(ClawtTaskPage) page = NULL;
    ClawtTaskQuery bounded;

    g_return_val_if_fail(CLAWT_IS_TASK_MANAGER(self), NULL);

    /* A page the daemon read ahead for this request (VENTURE #242). */
    if (self->ahead_pages != NULL) {
        g_autofree gchar *key = clawt_task_query_key(query);
        const ClawtTaskPage *ahead = g_hash_table_lookup(self->ahead_pages,
                                                         key);

        if (ahead != NULL)
            return clawt_task_page_copy(ahead);
    }

    if (self->store != NULL)
        return clawt_task_store_list_page(self->store, query, error);

    /*
     * No store: the same answer from memory, which is everything there
     * is, so the caller does not need two code paths.
     */
    bounded = query != NULL ? *query : any_task;
    if (bounded.limit == 0)
        bounded.limit = CLAWT_TASK_STORE_PAGE;

    page = page_from_memory(self, &bounded, TRUE);

    return clawt_task_page_copy(page);
}

GPtrArray *
clawt_task_manager_list_history(ClawtTaskManager     *self,
                                const ClawtTaskQuery *query,
                                GError              **error)
{
    g_autoptr(ClawtTaskPage) page = clawt_task_manager_list_history_page(
        self, query, error);

    return page != NULL ? g_ptr_array_ref(page->tasks) : NULL;
}

JsonNode *
clawt_task_manager_journal(ClawtTaskManager  *self,
                           const gchar       *task_id,
                           GError           **error)
{
    g_return_val_if_fail(CLAWT_IS_TASK_MANAGER(self), NULL);
    g_return_val_if_fail(task_id != NULL, NULL);

    if (self->store == NULL) {
        g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_NOT_FOUND,
                    "there is no task store, so task %s has no history "
                    "beyond its current state", task_id);
        return NULL;
    }

    /* Read ahead for this request (VENTURE #242). */
    if (self->ahead_journals != NULL &&
        g_hash_table_contains(self->ahead_journals, task_id)) {
        g_autofree gchar *text = json_to_string(
            g_hash_table_lookup(self->ahead_journals, task_id), FALSE);

        return json_from_string(text, NULL);
    }

    return clawt_task_store_journal(self->store, task_id, error);
}

ClawtTask *
clawt_task_manager_create(ClawtTaskManager  *self,
                          const gchar       *origin_agent,
                          const gchar       *assignee,
                          const gchar       *prompt,
                          const gchar       *parent_id,
                          GError           **error)
{
    ClawtTask *task;
    ClawtTask *parent = NULL;
    gint depth = 0;

    g_return_val_if_fail(CLAWT_IS_TASK_MANAGER(self), NULL);
    g_return_val_if_fail(prompt != NULL, NULL);

    if (parent_id != NULL) {
        parent = clawt_task_manager_get(self, parent_id);

        if (parent != NULL)
            depth = clawt_task_get_depth(parent) + 1;
    }

    /*
     * Depth is bounded here as well as on messages, because delegation can
     * nest without any message hop: a task spawning a task spawning a task
     * is three levels deep and each message in it is one hop.
     */
    if (self->max_depth > 0 && depth >= (gint)self->max_depth) {
        g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_LOOP_LIMIT,
                    "delegation is already %d levels deep and the limit is "
                    "%u. Do this yourself rather than delegating again.",
                    depth, self->max_depth);
        return NULL;
    }

    task = clawt_task_new(origin_agent, assignee, prompt);
    clawt_task_set_depth(task, depth);
    clawt_task_set_parent_id(task, parent_id);

    if (parent != NULL)
        clawt_task_set_tags(task, clawt_task_get_tags(parent));

    /*
     * No assignee is the operator's backlog: a task somebody wrote down
     * and nobody has yet.  It waits there until clawt_task_manager_assign()
     * gives it one, and nothing that watches pending work -- a turn
     * timeout, a crash, a restart -- treats it as with anybody.
     */
    if (assignee == NULL)
        clawt_task_set_state(task, CLAWT_TASK_UNASSIGNED);

    adopt(self, task);

    {
        g_autofree gchar *what = assignee != NULL
            ? g_strdup_printf("created by %s for %s",
                              origin_agent != NULL ? origin_agent : "nobody",
                              assignee)
            : g_strdup_printf("put on the backlog by %s",
                              origin_agent != NULL ? origin_agent : "nobody");

        emit_changed(self, task, what);
    }

    return task;
}

ClawtTask *
clawt_task_manager_get(ClawtTaskManager *self, const gchar *task_id)
{
    ClawtTask *task;

    g_return_val_if_fail(CLAWT_IS_TASK_MANAGER(self), NULL);

    if (task_id == NULL)
        return NULL;

    task = g_hash_table_lookup(self->tasks, task_id);

    if (task != NULL)
        return task;

    /*
     * Memory only (VENTURE #242).  A task that left the live set is still
     * answerable -- its result, its reason, who cancelled it -- once
     * clawt_task_manager_fetch_async() has read it back into the cold set,
     * which is never listed.  Reading it here would put a database read
     * on whatever main loop asked, so the door that names an old task
     * (an IPC request, a tool call) fetches first and asks after.
     */
    return g_hash_table_lookup(self->cold, task_id);
}

gboolean
clawt_task_manager_has_in_memory(ClawtTaskManager *self, const gchar *task_id)
{
    g_return_val_if_fail(CLAWT_IS_TASK_MANAGER(self), FALSE);

    return task_id != NULL &&
           (g_hash_table_contains(self->tasks, task_id) ||
            g_hash_table_contains(self->cold, task_id));
}

/* ── Reading old tasks back (VENTURE #242) ───────────────────────── */

typedef struct {
    ClawtTaskManager *self;    /* owned */
    GTask            *task;    /* owned: the caller's answer */
    guint             waiting; /* store reads still out */
    guint             reads;   /* tasks asked for, to bound a parent walk */
} FetchJob;

/*
 * How far up a fetched task's parents are read too: an ancestor walk
 * (a chain of hops, a provenance report) then finds them in memory.
 */
#define CLAWT_TASK_FETCH_MAX (64)

static void on_fetch_task(GObject *source, GAsyncResult *result,
                          gpointer data);

static void
fetch_job_step(FetchJob *job)
{
    if (--job->waiting > 0)
        return;

    g_task_return_boolean(job->task, TRUE);
    g_object_unref(job->task);
    g_object_unref(job->self);
    g_free(job);
}

/* Kept in the cold set, unless it came back to life meanwhile. */
static void
adopt_cold(ClawtTaskManager *self, ClawtTask *task)
{
    const gchar *task_id = clawt_task_get_id(task);

    if (g_hash_table_contains(self->tasks, task_id) ||
        g_hash_table_contains(self->cold, task_id)) {
        clawt_task_free(task);
        return;
    }

    g_hash_table_insert(self->cold, g_strdup(task_id), task);
}

static void
on_fetch_task(GObject *source, GAsyncResult *result, gpointer data)
{
    FetchJob *job = data;
    ClawtTask *task = clawt_task_store_get_finish(CLAWT_TASK_STORE(source),
                                                  result, NULL);

    if (task != NULL) {
        const gchar *parent_id = clawt_task_get_parent_id(task);

        /* Its parent too, while there is one not in memory. */
        if (parent_id != NULL && job->reads < CLAWT_TASK_FETCH_MAX &&
            !clawt_task_manager_has_in_memory(job->self, parent_id)) {
            job->waiting++;
            job->reads++;
            clawt_task_store_get_async(CLAWT_TASK_STORE(source), parent_id,
                                       NULL, on_fetch_task, job);
        }

        adopt_cold(job->self, task);
    }

    fetch_job_step(job);
}

/*
 * How often one thread is read again because notes kept arriving under
 * the read.  Past it nothing is cached, and the asker reads for itself.
 */
#define CLAWT_TASK_NOTES_READS_MAX (4)

static void
on_fetch_task_notes(GObject *source, GAsyncResult *result, gpointer data)
{
    NotesFetch *nf = data;
    FetchJob *job = nf->job;
    ClawtTaskManager *self = job->self;
    g_autoptr(JsonNode) notes = clawt_task_store_notes_finish(
        CLAWT_TASK_STORE(source), result, NULL);

    if (nf->stale && nf->reads < CLAWT_TASK_NOTES_READS_MAX) {
        nf->stale = FALSE;
        nf->reads++;
        clawt_task_store_notes_async(CLAWT_TASK_STORE(source), nf->task_id,
                                     NULL, on_fetch_task_notes, nf);
        return;
    }

    if (notes != NULL && !nf->stale &&
        !g_hash_table_contains(self->notes, nf->task_id))
        g_hash_table_insert(self->notes, g_strdup(nf->task_id),
                            g_steal_pointer(&notes));

    g_ptr_array_remove_fast(self->notes_reads, nf);
    fetch_job_step(job);
    g_free(nf->task_id);
    g_free(nf);
}

void
clawt_task_manager_fetch_async(ClawtTaskManager    *self,
                               const gchar * const *task_ids,
                               gboolean             with_notes,
                               GCancellable        *cancellable,
                               GAsyncReadyCallback  callback,
                               gpointer             user_data)
{
    FetchJob *job;
    guint i;

    g_return_if_fail(CLAWT_IS_TASK_MANAGER(self));

    job = g_new0(FetchJob, 1);
    job->self = g_object_ref(self);
    job->task = g_task_new(self, cancellable, callback, user_data);
    g_task_set_source_tag(job->task, clawt_task_manager_fetch_async);

    /* One extra, released below, so no read can finish the job early. */
    job->waiting = 1;

    for (i = 0; self->store != NULL && task_ids != NULL && task_ids[i]; i++) {
        const gchar *task_id = task_ids[i];

        if (!g_hash_table_contains(self->tasks, task_id) &&
            !g_hash_table_contains(self->cold, task_id)) {
            job->waiting++;
            job->reads++;
            clawt_task_store_get_async(self->store, task_id, NULL,
                                       on_fetch_task, job);
        }

        if (with_notes && !g_hash_table_contains(self->notes, task_id)) {
            NotesFetch *nf = g_new0(NotesFetch, 1);

            nf->job = job;
            nf->task_id = g_strdup(task_id);
            nf->reads = 1;
            g_ptr_array_add(self->notes_reads, nf);
            job->waiting++;
            clawt_task_store_notes_async(self->store, task_id, NULL,
                                         on_fetch_task_notes, nf);
        }
    }

    fetch_job_step(job);
}

gboolean
clawt_task_manager_fetch_finish(ClawtTaskManager  *self,
                                GAsyncResult      *result,
                                GError           **error)
{
    g_return_val_if_fail(g_task_is_valid(result, self), FALSE);

    return g_task_propagate_boolean(G_TASK(result), error);
}

void
clawt_task_manager_fetch(ClawtTaskManager    *self,
                         const gchar * const *task_ids,
                         gboolean             with_notes)
{
    guint i;

    g_return_if_fail(CLAWT_IS_TASK_MANAGER(self));

    for (i = 0; self->store != NULL && task_ids != NULL && task_ids[i]; i++) {
        const gchar *task_id = task_ids[i];

        guint depth = 0;
        const gchar *next = task_id;

        /* The task, then its parents while they are not in memory. */
        while (next != NULL && depth++ < CLAWT_TASK_FETCH_MAX &&
               !g_hash_table_contains(self->tasks, next) &&
               !g_hash_table_contains(self->cold, next)) {
            ClawtTask *task = clawt_task_store_get(self->store, next);

            if (task == NULL)
                break;

            adopt_cold(self, task);
            task = g_hash_table_lookup(self->cold, next);
            next = (task != NULL) ? clawt_task_get_parent_id(task) : NULL;
        }

        if (with_notes && !g_hash_table_contains(self->notes, task_id)) {
            JsonNode *notes = clawt_task_store_notes(self->store, task_id,
                                                     NULL);

            if (notes != NULL)
                g_hash_table_insert(self->notes, g_strdup(task_id), notes);
        }
    }
}

gboolean
clawt_task_manager_needs_fetch(ClawtTaskManager    *self,
                               const gchar * const *task_ids,
                               gboolean             with_notes)
{
    guint i;

    g_return_val_if_fail(CLAWT_IS_TASK_MANAGER(self), FALSE);

    if (self->store == NULL)
        return FALSE;

    for (i = 0; task_ids != NULL && task_ids[i]; i++) {
        if (!clawt_task_manager_has_in_memory(self, task_ids[i]))
            return TRUE;
        if (with_notes && !g_hash_table_contains(self->notes, task_ids[i]))
            return TRUE;
    }

    return FALSE;
}

/*
 * One loop behind both public listings.  They differ only in which
 * field an agent id is compared against, and two copies of "newest
 * first, skip the finished ones" would differ exactly once.
 */
static GPtrArray *
list_filtered(ClawtTaskManager *self,
              const gchar      *assignee,
              const gchar      *involving,
              gboolean          include_finished)
{
    GPtrArray *out;
    guint i;

    out = g_ptr_array_new();

    /* Newest first: the thing somebody just asked about is at the top. */
    for (i = self->order->len; i > 0; i--) {
        const gchar *task_id = g_ptr_array_index(self->order, i - 1);
        ClawtTask *task = g_hash_table_lookup(self->tasks, task_id);

        if (task == NULL)
            continue;

        if (assignee != NULL &&
            g_strcmp0(clawt_task_get_assignee(task), assignee) != 0)
            continue;

        if (involving != NULL &&
            g_strcmp0(clawt_task_get_assignee(task), involving) != 0 &&
            g_strcmp0(clawt_task_get_origin(task), involving) != 0)
            continue;

        if (!include_finished && clawt_task_is_finished(task))
            continue;

        g_ptr_array_add(out, task);
    }

    return out;
}

GPtrArray *
clawt_task_manager_list(ClawtTaskManager *self,
                        const gchar      *assignee,
                        gboolean          include_finished)
{
    g_return_val_if_fail(CLAWT_IS_TASK_MANAGER(self), NULL);

    return list_filtered(self, assignee, NULL, include_finished);
}

GPtrArray *
clawt_task_manager_list_involving(ClawtTaskManager *self,
                                  const gchar      *agent_id,
                                  gboolean          include_finished)
{
    g_return_val_if_fail(CLAWT_IS_TASK_MANAGER(self), NULL);
    g_return_val_if_fail(agent_id != NULL, NULL);

    return list_filtered(self, NULL, agent_id, include_finished);
}

ClawtTask *
clawt_task_manager_get_checkout_task(ClawtTaskManager *self,
                                     const gchar      *origin,
                                     const gchar      *assignee)
{
    ClawtTask *found = NULL;
    guint i;

    g_return_val_if_fail(CLAWT_IS_TASK_MANAGER(self), NULL);

    if (origin == NULL || assignee == NULL ||
        g_strcmp0(origin, assignee) == 0)
        return NULL;

    /* Newest first, so a tie on the start time goes to the newer task. */
    for (i = self->order->len; i > 0; i--) {
        ClawtTask *task = g_hash_table_lookup(
            self->tasks, g_ptr_array_index(self->order, i - 1));

        if (task == NULL ||
            (clawt_task_get_state(task) != CLAWT_TASK_RUNNING &&
             !is_waiting(task)) ||
            clawt_task_get_checkout_path(task) == NULL ||
            clawt_task_get_thread_room(task) == NULL ||
            g_strcmp0(clawt_task_get_assignee(task), assignee) != 0 ||
            g_strcmp0(clawt_task_get_origin(task), origin) != 0)
            continue;

        if (found == NULL || clawt_task_get_started_at(task) >
                                 clawt_task_get_started_at(found))
            found = task;
    }

    return found;
}

gboolean
clawt_task_manager_start(ClawtTaskManager *self, const gchar *task_id)
{
    ClawtTask *task = clawt_task_manager_get(self, task_id);

    if (task == NULL || clawt_task_get_state(task) != CLAWT_TASK_PENDING)
        return FALSE;

    clawt_task_set_state(task, CLAWT_TASK_RUNNING);
    emit_changed(self, task, NULL);

    return TRUE;
}

gboolean
clawt_task_manager_best_of_set(ClawtTaskManager *self,
                               const gchar      *task_id,
                               ClawtTaskState    state,
                               const gchar      *result,
                               const gchar      *reason)
{
    ClawtTask *task;
    g_autofree gchar *what = NULL;

    g_return_val_if_fail(CLAWT_IS_TASK_MANAGER(self), FALSE);

    task = clawt_task_manager_get(self, task_id);

    if (task == NULL)
        return FALSE;

    /*
     * Not clawt_task_manager_complete(): that refuses a task that is
     * not with its assignee, and a reviewer on the group would bounce
     * the settle into an ordinary review.  A best-of group is finished
     * by the ranking, not by the delegator it is assigned to.
     */
    if (result != NULL)
        clawt_task_set_result(task, result);

    if (reason != NULL)
        clawt_task_set_reason(task, reason);

    clawt_task_set_state(task, state);
    what = g_strdup_printf("best-of -> %s",
                           clawt_enum_to_nick(CLAWT_TYPE_TASK_STATE, state));
    emit_changed(self, task, what);

    return TRUE;
}

gboolean
clawt_task_manager_start_in_turn(ClawtTaskManager *self,
                                 const gchar      *task_id,
                                 const gchar      *turn_id)
{
    ClawtTask *task;
    g_autofree gchar *what = NULL;

    g_return_val_if_fail(CLAWT_IS_TASK_MANAGER(self), FALSE);

    if (turn_id == NULL)
        return clawt_task_manager_start(self, task_id);

    task = clawt_task_manager_get(self, task_id);

    if (task == NULL || !clawt_task_state_is_active(clawt_task_get_state(task)))
        return FALSE;

    if (clawt_task_get_state(task) == CLAWT_TASK_PENDING) {
        what = g_strdup_printf("running in turn %s", turn_id);
        clawt_task_set_state(task, CLAWT_TASK_RUNNING);
        emit_changed(self, task, what);
        return TRUE;
    }

    /*
     * Already running: a journal row and no signal.  Nothing about the
     * task a client draws has changed, and a ::task-changed per turn
     * would redraw every task list for each.  The journal row alone, not
     * a save: a save queues a VENTURE mirror sync, and one per turn is
     * noise on the ticket (#149 review).
     */
    what = g_strdup_printf("turn %s", turn_id);
    if (self->store != NULL) {
        g_autoptr(GError) error = NULL;

        if (!clawt_task_store_add_journal(self->store, task_id,
                                          clawt_task_get_state(task), what,
                                          &error))
            g_warning("task %s: could not journal its turn: %s", task_id,
                      error->message);
    }

    return FALSE;
}

gboolean
clawt_task_manager_complete(ClawtTaskManager *self,
                            const gchar      *task_id,
                            const gchar      *result)
{
    return clawt_task_manager_complete_in_phase(self, task_id, result,
                                                CLAWT_TASK_PHASE_NONE);
}

/*
 * The assignee's result arriving, whether it said so (@inferred FALSE:
 * clawtilla_task_complete, another fleet's report) or its turn simply
 * ended (@inferred TRUE, from clawt_task_manager_complete_on_turn_end(),
 * which has set the marks and any reviewer already).
 */
static gboolean
settle_result(ClawtTaskManager *self,
              ClawtTask        *task,
              const gchar      *result,
              ClawtTaskPhase    phase,
              gboolean          inferred);

gboolean
clawt_task_manager_complete_in_phase(ClawtTaskManager *self,
                                     const gchar      *task_id,
                                     const gchar      *result,
                                     ClawtTaskPhase    phase)
{
    ClawtTask *task = clawt_task_manager_get(self, task_id);

    if (task == NULL)
        return FALSE;

    return settle_result(self, task, result, phase, FALSE);
}

static gboolean
settle_result(ClawtTaskManager *self,
              ClawtTask        *task,
              const gchar      *result,
              ClawtTaskPhase    phase,
              gboolean          inferred)
{
    const gchar *task_id = clawt_task_get_id(task);

    /*
     * A best-of group is finished by ranking, or by every candidate
     * failing.  complete() is the assignee's verb, and the assignee of
     * a group is the delegator: accepting it here let them file a
     * result, review it, and close the group over attempts still
     * running.  The tool and a turn ending both come through here.
     */
    if (clawt_task_is_best_of_group(task))
        return FALSE;

    /* Its assignee finishing work it was waiting on: the wait is over. */
    if (is_waiting(task))
        end_wait(task);

    /*
     * A task that already ended stays ended.  A late result arriving after
     * a cancellation must not quietly un-cancel it -- somebody stopped that
     * work on purpose.  And one that is not with its assignee -- on the
     * backlog, held for its blockers, or being reviewed -- is not the
     * assignee's to finish: a turn ending there must not overwrite a
     * result somebody is checking.
     */
    if (!clawt_task_state_is_active(clawt_task_get_state(task)))
        return FALSE;

    /*
     * A phase given with the result (clawtilla_task_complete's `phase`)
     * is recorded before the state moves, so the one save and the one
     * ::task-changed below carry both, and the timeline has it.
     */
    if (phase != CLAWT_TASK_PHASE_NONE)
        clawt_task_set_phase(task, phase, 0);

    /*
     * The assignee's own word, on a task an earlier inference brought a
     * reviewer to (VENTURE #491) -- sent back, and now reported.  That
     * reviewer judged the inference and nothing else, so it goes, and
     * this completes as any report does.  (The send-back already took
     * the inference's mark: see clawt_task_manager_review().)
     */
    if (!inferred && clawt_task_get_review_inferred(task)) {
        clawt_task_set_reviewer(task, NULL);
        clawt_task_set_review_inferred(task, FALSE);
    }

    clawt_task_set_result(task, result);
    note(self, task, clawt_task_get_assignee(task), CLAWT_TASK_NOTE_RESULT,
         result);

    /*
     * Reviewed work is not done when its assignee says so: it goes to
     * its reviewer with the result, and only an accept completes it.
     */
    if (clawt_task_get_reviewer(task) != NULL) {
        g_autofree gchar *what = NULL;

        /*
         * review() refuses a reviewer who is the assignee, and the
         * operator is never told.  Ownership can move onto the
         * reviewer after the task was made (resolve_reviewer already
         * rejects that pair at delegate time).  The operator reviews
         * it, and the signal below is what posts their card.
         */
        if (g_strcmp0(clawt_task_get_reviewer(task),
                      clawt_task_get_assignee(task)) == 0)
            clawt_task_set_reviewer(task, "user");

        what = g_strdup_printf(
            inferred ? "%s's turn ended without a report; its last words "
                       "are with %s for review"
                     : "finished by %s; with %s for review",
            clawt_task_get_assignee(task) != NULL
                ? clawt_task_get_assignee(task) : "its assignee",
            g_strcmp0(clawt_task_get_reviewer(task), "user") == 0
                ? "the operator" : clawt_task_get_reviewer(task));

        clawt_task_set_state(task, CLAWT_TASK_REVIEW);
        emit_changed(self, task, what);
        g_signal_emit(self, signals[SIGNAL_REVIEW_REQUESTED], 0, task_id);
        return TRUE;
    }

    clawt_task_set_state(task, CLAWT_TASK_COMPLETED);
    emit_changed(self, task, NULL);

    return TRUE;
}

/*
 * How many tasks this one handed on that have not ended.
 *
 * Direct children only, and that is enough by induction: a child cannot
 * finish while a child of its own is running, so an unfinished
 * grandchild keeps its parent unfinished and this sees the parent.  The
 * one gap is a branch that was cancelled or failed out from under a
 * still-running grandchild, and cancellation already cascades.
 */
GPtrArray *
clawt_task_manager_list_children(ClawtTaskManager *self,
                                 const gchar      *task_id)
{
    GPtrArray *out;
    GPtrArray *kids;
    guint i;

    g_return_val_if_fail(CLAWT_IS_TASK_MANAGER(self), NULL);

    out = g_ptr_array_new();

    if (task_id == NULL)
        return out;

    kids = g_hash_table_lookup(self->children, task_id);

    /*
     * From the live set only: a child that finished long enough ago to
     * have left memory is history, and reading every one back from the
     * store would make a board of a busy agent cost a query per child.
     */
    for (i = 0; kids != NULL && i < kids->len; i++) {
        ClawtTask *child = g_hash_table_lookup(self->tasks,
                                               g_ptr_array_index(kids, i));

        if (child != NULL)
            g_ptr_array_add(out, child);
    }

    return out;
}

guint
clawt_task_manager_count_unfinished_children(ClawtTaskManager *self,
                                             const gchar      *task_id)
{
    guint unfinished = 0;
    guint i;

    g_return_val_if_fail(CLAWT_IS_TASK_MANAGER(self), 0);

    if (task_id == NULL)
        return 0;

    {
        GPtrArray *kids = g_hash_table_lookup(self->children, task_id);

        for (i = 0; kids != NULL && i < kids->len; i++) {
            ClawtTask *child = g_hash_table_lookup(
                self->tasks, g_ptr_array_index(kids, i));

            if (child != NULL && !clawt_task_is_finished(child))
                unfinished++;
        }
    }

    return unfinished;
}

/*
 * Whether anything above @task was delegated by @agent_id.
 *
 * Bounded rather than trusted to terminate.  A parent always exists
 * before its child, so the chain cannot loop -- but a walk that hangs
 * the daemon is a worse answer than one that gives up, and this runs on
 * the main context while a client blocks.
 */
static gboolean
has_ancestor_from(ClawtTaskManager *self,
                  ClawtTask        *task,
                  const gchar      *agent_id)
{
    const gchar *walk = clawt_task_get_parent_id(task);
    guint steps;

    for (steps = 0; walk != NULL && steps < 1024; steps++) {
        ClawtTask *parent = clawt_task_manager_get(self, walk);

        if (parent == NULL)
            return FALSE;

        if (g_strcmp0(clawt_task_get_origin(parent), agent_id) == 0)
            return TRUE;

        walk = clawt_task_get_parent_id(parent);
    }

    if (walk != NULL)
        g_warning("task %s: parent chain is longer than 1024 tasks; giving "
                  "up walking it", clawt_task_get_id(task));

    return FALSE;
}

/*
 * The fan-out below the tasks this agent handed out.
 *
 * clawt_task_manager_list_involving() answers "what am I a party to",
 * which for a chief-of-staff stops one level down: it sees the task it
 * gave a lead and nothing the lead gave anybody.  So a fan-out was
 * invisible from the only place anybody was watching -- the parent read
 * `completed`, the children could not be listed at all, and nothing
 * distinguished finished from never-started.
 *
 * Kept separate from _list_involving() rather than folded into it,
 * because they are different claims: one is work this agent is doing or
 * waiting on, the other is work its work turned into.  A caller that
 * merged them would report somebody else's task as its own.
 */
GPtrArray *
clawt_task_manager_list_descendants(ClawtTaskManager *self,
                                    const gchar      *agent_id,
                                    gboolean          include_finished)
{
    GPtrArray *out;
    guint i;

    g_return_val_if_fail(CLAWT_IS_TASK_MANAGER(self), NULL);
    g_return_val_if_fail(agent_id != NULL, NULL);

    out = g_ptr_array_new();

    for (i = self->order->len; i > 0; i--) {
        const gchar *task_id = g_ptr_array_index(self->order, i - 1);
        ClawtTask *task = g_hash_table_lookup(self->tasks, task_id);

        if (task == NULL)
            continue;

        if (!include_finished && clawt_task_is_finished(task))
            continue;

        /*
         * What the agent is itself a party to belongs to the other
         * listing.  Returning it here as well would have a chief seeing
         * its own delegation twice under two headings that mean
         * different things.
         */
        if (g_strcmp0(clawt_task_get_origin(task), agent_id) == 0 ||
            g_strcmp0(clawt_task_get_assignee(task), agent_id) == 0)
            continue;

        if (has_ancestor_from(self, task, agent_id))
            g_ptr_array_add(out, task);
    }

    return out;
}

/*
 * The assignee saying its turn is over and the work is not.
 *
 * Also marks the task running, because it is proof somebody picked it
 * up: clawtilla_delegate does not, so an agent-delegated task otherwise
 * reads `pending` for its whole life and a delegator that takes that
 * literally delegates it again.
 */
gboolean
clawt_task_manager_note_progress(ClawtTaskManager *self,
                                 const gchar      *task_id,
                                 const gchar      *progress)
{
    return clawt_task_manager_note_progress_in_phase(self, task_id, progress,
                                                     CLAWT_TASK_PHASE_NONE);
}

gboolean
clawt_task_manager_note_progress_in_phase(ClawtTaskManager *self,
                                          const gchar      *task_id,
                                          const gchar      *progress,
                                          ClawtTaskPhase    phase)
{
    ClawtTask *task = clawt_task_manager_get(self, task_id);
    gint64 now;

    /* Progress is the assignee's to report, on work it has. */
    if (task == NULL)
        return FALSE;

    /*
     * A best-of group has no progress of its own.  A note here used to
     * hold the group's turn open and read as the fan-out still going.
     */
    if (clawt_task_is_best_of_group(task))
        return FALSE;

    /* Reporting on work it was waiting for is the wait being over. */
    if (is_waiting(task))
        end_wait(task);

    if (!clawt_task_state_is_active(clawt_task_get_state(task)))
        return FALSE;

    clawt_task_set_progress_note(task, progress);
    clawt_task_set_stuck_since(task, 0);
    clawt_task_hold_completion(task);
    note(self, task, clawt_task_get_assignee(task), CLAWT_TASK_NOTE_PROGRESS,
         progress);

    if (clawt_task_get_state(task) == CLAWT_TASK_PENDING)
        clawt_task_set_state(task, CLAWT_TASK_RUNNING);

    /*
     * When it was said, for the board's quiet rule; and the phase, set
     * after the state has moved, since a move back to pending is what
     * clears one.  One save and one ::task-changed carry all of it.
     */
    now = g_get_real_time() / G_USEC_PER_SEC;
    clawt_task_set_progress_at(task, now);
    clawt_task_set_reported_at(task, now);

    if (phase != CLAWT_TASK_PHASE_NONE &&
        clawt_task_set_phase(task, phase, 0)) {
        g_autofree gchar *what = g_strdup_printf(
            "progress noted; phase %s", clawt_task_phase_to_nick(phase));

        emit_changed(self, task, what);
        return TRUE;
    }

    emit_changed(self, task, "progress noted");

    return TRUE;
}

gboolean
clawt_task_manager_set_phase(ClawtTaskManager  *self,
                             const gchar       *task_id,
                             ClawtTaskPhase     phase,
                             GError           **error)
{
    ClawtTask *task;
    g_autofree gchar *what = NULL;

    g_return_val_if_fail(CLAWT_IS_TASK_MANAGER(self), FALSE);

    task = task_id != NULL ? clawt_task_manager_get(self, task_id) : NULL;

    if (task == NULL) {
        g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_NOT_FOUND,
                    "there is no task %s", task_id != NULL ? task_id : "");
        return FALSE;
    }

    /*
     * A finished task's column is its ending, which no report changes;
     * one on the backlog has nobody to report on it.
     */
    if (clawt_task_is_finished(task) ||
        clawt_task_get_state(task) == CLAWT_TASK_UNASSIGNED) {
        g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_INVALID_ARGUMENT,
                    "task %s is %s; a phase is for work in hand",
                    task_id, clawt_enum_to_nick(CLAWT_TYPE_TASK_STATE,
                                                clawt_task_get_state(task)));
        return FALSE;
    }

    if (phase == CLAWT_TASK_PHASE_NONE ||
        !clawt_task_set_phase(task, phase, 0))
        return TRUE;

    clawt_task_set_reported_at(task, clawt_task_get_phase_at(task));

    what = g_strdup_printf("phase %s", clawt_task_phase_to_nick(phase));
    emit_changed(self, task, what);

    return TRUE;
}

gboolean
clawt_task_manager_note_activity(ClawtTaskManager *self,
                                 const gchar      *task_id,
                                 const gchar      *who,
                                 gint64            when)
{
    ClawtTask *task;

    g_return_val_if_fail(CLAWT_IS_TASK_MANAGER(self), FALSE);

    if (task_id == NULL || who == NULL)
        return FALSE;

    task = g_hash_table_lookup(self->tasks, task_id);

    /*
     * The assignee's steps only, for the reason only its turn ending is
     * evidence about the task: a delegator's acknowledgement in the
     * task's room is not the work moving.  Memory only, and no signal --
     * a step is far too frequent to be news, and the board reads it when
     * it is asked.
     */
    if (task == NULL || g_strcmp0(clawt_task_get_assignee(task), who) != 0)
        return FALSE;

    clawt_task_note_activity(task, when / G_USEC_PER_SEC);
    return TRUE;
}

/*
 * The assignee's turn doing work, which says a progress note it wrote
 * earlier in the turn was not its last word.  See
 * clawt_task_release_completion_hold() for why only work after the note
 * counts; here is whose: the assignee's, for the same reason only its
 * turn ending is evidence about the task.
 */
gboolean
clawt_task_manager_note_turn_work(ClawtTaskManager *self,
                                  const gchar      *task_id,
                                  const gchar      *who,
                                  gint64            when)
{
    ClawtTask *task;
    gboolean resumed;
    gboolean released;

    g_return_val_if_fail(CLAWT_IS_TASK_MANAGER(self), FALSE);

    if (task_id == NULL || who == NULL)
        return FALSE;

    task = g_hash_table_lookup(self->tasks, task_id);

    if (task == NULL ||
        !clawt_task_state_is_active(clawt_task_get_state(task)) ||
        g_strcmp0(clawt_task_get_assignee(task), who) != 0)
        return FALSE;

    /*
     * Both, then one snapshot.  Persisting between them saved a task
     * whose kept-open mark was already cleared and whose completion
     * hold was still set, so a restart still treated it as carried.
     */
    resumed = clawt_task_resume_kept_open(task, when);
    released = clawt_task_release_completion_hold(task, when);

    if (resumed || released)
        persist(self, task, NULL);

    return released;
}

/*
 * Whether the end of a turn of @who's leaves @task as it is: it was not
 * the assignee's turn, a group is finished by ranking, or the assignee is
 * not done -- it said so, or work or waits of its own are still open.
 * The one list of vetoes, asked by both ways a turn's end can settle a
 * task (clawt_task_manager_complete_on_turn_end(), _fail_on_turn_end()).
 * @note is what the turn left behind, kept as the progress note where
 * nothing better was recorded.
 *
 * Returns: %TRUE when the task stays open; @held_reason says why
 */
static gboolean
turn_end_is_held(ClawtTaskManager  *self,
                 ClawtTask         *task,
                 const gchar       *who,
                 const gchar       *note,
                 gchar            **held_reason)
{
    const gchar *task_id = clawt_task_get_id(task);
    guint unfinished;
    guint waits;

    /*
     * Only the assignee's turn says anything about the work.  Everyone
     * in a task's thread ends turns there -- a delegator acknowledging a
     * progress note ends one -- and completing on whichever turn ended
     * next recorded "Thanks, carry on" as the result of work that was
     * still running.  Before the hold check, because the hold check
     * *consumes* the hold: a delegator's turn ending in the thread must
     * not spend what the assignee armed against its own next one.
     */
    if (g_strcmp0(clawt_task_get_assignee(task), who) != 0) {
        if (held_reason != NULL)
            *held_reason = g_strdup_printf(
                "the turn was %s's, and only its assignee %s can end it",
                who, clawt_task_get_assignee(task));

        return TRUE;
    }

    /*
     * Before the child veto, which would otherwise store the turn's
     * text as the group's progress note and return.  Ranking is what
     * finishes a group; the delegator's turn ending is not.
     */
    if (clawt_task_is_best_of_group(task)) {
        if (held_reason != NULL)
            *held_reason = g_strdup(
                "a best-of group is finished by ranking, not by its "
                "assignee's turn ending");

        return TRUE;
    }

    if (clawt_task_take_completion_hold(task)) {
        clawt_task_keep_open(task);

        if (held_reason != NULL)
            *held_reason = g_strdup("its assignee reported progress rather "
                                    "than a result");

        /*
         * The note is deliberately *not* overwritten here.  The assignee
         * has just chosen words for this exact purpose through
         * clawtilla_task_progress; @note is whatever an AI CLI wrote
         * to end its turn, which is often "I will check back shortly".
         * Replacing the first with the second is a strictly worse answer
         * for the delegator reading it.
         */
        emit_changed(self, task, NULL);

        return TRUE;
    }

    /*
     * After the hold, which this check must not swallow: a one-way turn
     * that also called clawtilla_task_progress armed a hold for the next
     * real completion, and that hold is consumed above.  Before the
     * child and wait vetoes, which would store @note as the progress
     * note.  A one-way notice leaves the note as it was, and it is not
     * a change anybody is waiting to hear.
     *
     * Only when every delivery in the turn that names this task was
     * one-way.  Other work for the task in the same turn decides, and
     * the callback is what can see that.  No callback is not one-way.
     */
    if (self->one_way_turn != NULL &&
        self->one_way_turn(task, self->one_way_turn_data)) {
        if (held_reason != NULL)
            *held_reason = g_strdup(
                "the turn was started by a one-way notice and carried "
                "no other work for this task");

        return TRUE;
    }

    unfinished = clawt_task_manager_count_unfinished_children(self, task_id);

    if (unfinished > 0) {
        if (held_reason != NULL)
            *held_reason = g_strdup_printf(
                "%u task%s it handed on %s still running", unfinished,
                unfinished == 1 ? "" : "s", unfinished == 1 ? "is" : "are");

        /*
         * And here it is recorded, because nothing else did: a task held
         * open by its own fan-out has no deliberate note, so the end of
         * the turn is the freshest thing anybody knows about it.
         */
        clawt_task_set_progress_note(task, note);
        emit_changed(self, task, NULL);

        return TRUE;
    }

    waits = (self->pending_waits != NULL)
            ? self->pending_waits(task_id, self->pending_waits_data) : 0;

    if (waits > 0) {
        if (held_reason != NULL)
            *held_reason = g_strdup_printf(
                "%u wait%s its assignee set for it %s still pending", waits,
                waits == 1 ? "" : "s", waits == 1 ? "is" : "are");

        clawt_task_set_progress_note(task, note);
        emit_changed(self, task, NULL);

        return TRUE;
    }

    return FALSE;
}

/*
 * Completing a task because its assignee's turn ended.
 *
 * An inference, not a report: an AI CLI cannot end a turn without
 * writing something, so the last thing it wrote is all there is to go
 * on.  It is right for the ordinary case -- work, answer, done -- and
 * wrong for every assignee that batches, which is the behaviour the rest
 * of the guidance asks for.  So the ways it can be wrong are checked
 * here, once, rather than at whichever call site last noticed:
 *
 *   - the assignee said so, through clawtilla_task_progress;
 *   - the turn was a one-way notice about this task, and nothing else
 *     in it was work for the task;
 *   - the task has work outstanding that it handed on itself;
 *   - the assignee set a wait for it that is still pending.
 *
 * The second could not fire at all until clawtilla_delegate started
 * recording a parent: every agent-delegated task was a root, so a fan-out
 * had no children to find and the parent closed over the top of them.
 *
 * A task that does end this way is marked as having been inferred, so
 * clawtilla_task_result can say which of "they said it was done" and
 * "they stopped talking" it is looking at.
 */
gboolean
clawt_task_manager_complete_on_turn_end(ClawtTaskManager  *self,
                                        const gchar       *task_id,
                                        const gchar       *who,
                                        const gchar       *result,
                                        gchar            **held_reason)
{
    ClawtTask *task;
    gboolean brought_in = FALSE;

    g_return_val_if_fail(CLAWT_IS_TASK_MANAGER(self), FALSE);
    g_return_val_if_fail(who != NULL, FALSE);

    if (held_reason != NULL)
        *held_reason = NULL;

    task = clawt_task_manager_get(self, task_id);

    if (task == NULL || !clawt_task_state_is_active(clawt_task_get_state(task)))
        return FALSE;

    if (turn_end_is_held(self, task, who, result, held_reason))
        return FALSE;

    /*
     * An inference is not a settle (VENTURE #491).  Completing on it told
     * the delegator the work was done, and the VENTURE intake closed a
     * ticket over a progress note that said most of the work was still
     * to come.  So the result goes to review, with whoever delegated the
     * task as its reviewer -- the agent, or the operator through the
     * decisions inbox -- by the review path every reviewed task already
     * takes: one review-requested, an accept that completes, a send-back
     * that returns it.  A reviewer the task already has wins.  Nobody to
     * judge it (a routine's run, another fleet's work, a candidate the
     * ranking reads) completes it on the inference, as before, and
     * clawt_task_manager_amend_result() still lets its assignee correct
     * that.
     */
    if (clawt_task_get_reviewer(task) == NULL &&
        !clawt_task_is_best_of_candidate(task) &&
        self->inferred_reviewer != NULL) {
        g_autofree gchar *reviewer =
            self->inferred_reviewer(task, self->inferred_reviewer_data);

        if (reviewer != NULL && *reviewer != '\0') {
            clawt_task_set_reviewer(task, reviewer);
            clawt_task_set_review_inferred(task, TRUE);
            brought_in = TRUE;
        }
    }

    /*
     * Marked before the settle, not after: it emits ::task-changed, and a
     * client (or the review notice) that reads the task from that signal
     * would otherwise see the flag still clear on the one notification
     * that tells it what happened.
     */
    clawt_task_set_result_inferred(task, TRUE);

    if (!settle_result(self, task, result, CLAWT_TASK_PHASE_NONE, TRUE)) {
        clawt_task_set_result_inferred(task, FALSE);
        if (brought_in) {
            clawt_task_set_reviewer(task, NULL);
            clawt_task_set_review_inferred(task, FALSE);
        }
        return FALSE;
    }

    return TRUE;
}

gboolean
clawt_task_manager_fail_on_turn_end(ClawtTaskManager  *self,
                                    const gchar       *task_id,
                                    const gchar       *who,
                                    const gchar       *reason,
                                    gchar            **held_reason)
{
    ClawtTask *task;

    g_return_val_if_fail(CLAWT_IS_TASK_MANAGER(self), FALSE);
    g_return_val_if_fail(who != NULL, FALSE);

    if (held_reason != NULL)
        *held_reason = NULL;

    task = clawt_task_manager_get(self, task_id);

    if (task == NULL || !clawt_task_state_is_active(clawt_task_get_state(task)))
        return FALSE;

    if (turn_end_is_held(self, task, who, reason, held_reason))
        return FALSE;

    return clawt_task_manager_fail(self, task_id, reason);
}

/*
 * The open task whose own room is @room_id, when @agent_id is its
 * assignee.  See the header.
 *
 * Read from the room's name and checked against the task: `task:<id>`
 * names the task, and the task's recorded thread room has to be that
 * very room, so a room that merely looks like one is not believed.
 */
ClawtTask *
clawt_task_manager_get_open_in_room(ClawtTaskManager *self,
                                    const gchar      *room_id,
                                    const gchar      *agent_id)
{
    ClawtTask *task;

    g_return_val_if_fail(CLAWT_IS_TASK_MANAGER(self), NULL);

    if (room_id == NULL || agent_id == NULL ||
        !g_str_has_prefix(room_id, "task:"))
        return NULL;

    task = clawt_task_manager_get(self, room_id + strlen("task:"));

    if (task == NULL ||
        g_strcmp0(clawt_task_get_thread_room(task), room_id) != 0 ||
        g_strcmp0(clawt_task_get_assignee(task), agent_id) != 0 ||
        !clawt_task_state_is_active(clawt_task_get_state(task)))
        return NULL;

    return task;
}

/*
 * The assignee's report, arriving after a turn ending closed its task on
 * an inference.  See the header for when it is accepted; the checks run
 * in the order a reader would ask them, so the refusal names the first
 * thing that is wrong rather than the last.
 */
gboolean
clawt_task_manager_amend_result(ClawtTaskManager  *self,
                                const gchar       *task_id,
                                const gchar       *who,
                                const gchar       *result,
                                ClawtTaskPhase     phase,
                                GError           **error)
{
    ClawtTask *task;
    gint64 now;
    gint64 closed;
    g_autofree gchar *what = NULL;

    g_return_val_if_fail(CLAWT_IS_TASK_MANAGER(self), FALSE);

    task = task_id != NULL ? clawt_task_manager_get(self, task_id) : NULL;

    if (task == NULL) {
        g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_NOT_FOUND,
                    "there is no task %s", task_id != NULL ? task_id : "");
        return FALSE;
    }

    if (who == NULL || result == NULL ||
        g_strcmp0(clawt_task_get_assignee(task), who) != 0) {
        g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_PERMISSION_DENIED,
                    "task %s is %s's, and only its assignee may report on "
                    "it", task_id,
                    clawt_task_get_assignee(task) != NULL
                        ? clawt_task_get_assignee(task) : "nobody");
        return FALSE;
    }

    /* Ranked work: a result is what the ranking read, not a record. */
    if (clawt_task_is_best_of_group(task) ||
        clawt_task_is_best_of_candidate(task)) {
        g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_INVALID_ARGUMENT,
                    "task %s is part of a best-of fan-out, whose results "
                    "are ranked and are not amended", task_id);
        return FALSE;
    }

    if (clawt_task_get_state(task) != CLAWT_TASK_COMPLETED) {
        g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_INVALID_ARGUMENT,
                    "task %s is %s, so there is no closed result to amend",
                    task_id, clawt_enum_to_nick(CLAWT_TYPE_TASK_STATE,
                                                clawt_task_get_state(task)));
        return FALSE;
    }

    /*
     * Its assignee's own word, or a reviewer's accept: either is a
     * decision somebody made, and neither is what this is for.
     */
    if (!clawt_task_get_result_inferred(task)) {
        g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_INVALID_ARGUMENT,
                    "task %s was completed by an explicit report, which is "
                    "not replaced", task_id);
        return FALSE;
    }

    if (clawt_task_get_reviewer(task) != NULL) {
        g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_INVALID_ARGUMENT,
                    "task %s was accepted by its reviewer %s, and an accept "
                    "is not revised", task_id, clawt_task_get_reviewer(task));
        return FALSE;
    }

    /*
     * The window.  Wall-clock seconds, as finished_at is kept; a clock
     * that went backwards reads as "just closed", which is the harmless
     * way round.
     */
    now = g_get_real_time() / G_USEC_PER_SEC;
    closed = clawt_task_get_finished_at(task);

    if (self->amend_minutes == 0 ||
        (closed > 0 && now - closed > (gint64)self->amend_minutes * 60)) {
        g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_INVALID_ARGUMENT,
                    "task %s was closed by its turn ending %" G_GINT64_FORMAT
                    " minute(s) ago, and a result may be amended for %u "
                    "minute(s) after that (orchestration.task_amend_minutes)",
                    task_id, closed > 0 ? (now - closed) / 60 : 0,
                    self->amend_minutes);
        return FALSE;
    }

    /*
     * Replaced in place.  The flag goes with it: what the record now
     * holds is the assignee's report, so a second amendment is refused
     * by the explicit-report rule above and the settle notice's
     * "inferred" caveat no longer applies to it.
     */
    if (phase != CLAWT_TASK_PHASE_NONE)
        clawt_task_set_phase(task, phase, 0);

    clawt_task_set_result(task, result);
    clawt_task_set_result_inferred(task, FALSE);
    note(self, task, who, CLAWT_TASK_NOTE_RESULT, result);

    what = g_strdup_printf("result amended by %s", who);
    persist(self, task, what);

    g_signal_emit(self, signals[SIGNAL_TASK_AMENDED], 0, task_id, who);

    return TRUE;
}

/*
 * The assignee's report while its inferred result waits for review
 * (VENTURE #491).  See the header.
 */
gboolean
clawt_task_manager_report_in_review(ClawtTaskManager  *self,
                                    const gchar       *task_id,
                                    const gchar       *who,
                                    const gchar       *result,
                                    ClawtTaskPhase     phase,
                                    GError           **error)
{
    ClawtTask *task;
    g_autofree gchar *what = NULL;

    g_return_val_if_fail(CLAWT_IS_TASK_MANAGER(self), FALSE);

    task = task_id != NULL ? clawt_task_manager_get(self, task_id) : NULL;

    if (task == NULL) {
        g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_NOT_FOUND,
                    "there is no task %s", task_id != NULL ? task_id : "");
        return FALSE;
    }

    if (who == NULL || result == NULL ||
        g_strcmp0(clawt_task_get_assignee(task), who) != 0) {
        g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_PERMISSION_DENIED,
                    "task %s is %s's, and only its assignee may report on "
                    "it", task_id,
                    clawt_task_get_assignee(task) != NULL
                        ? clawt_task_get_assignee(task) : "nobody");
        return FALSE;
    }

    /*
     * Only a result that is the turn's last words.  A report already
     * under review is the reviewer's to judge, and the assignee does not
     * get to replace it while they are reading.
     */
    if (clawt_task_get_state(task) != CLAWT_TASK_REVIEW ||
        !clawt_task_get_result_inferred(task)) {
        g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_INVALID_ARGUMENT,
                    "task %s is not waiting for review of an inferred "
                    "result", task_id);
        return FALSE;
    }

    if (phase != CLAWT_TASK_PHASE_NONE)
        clawt_task_set_phase(task, phase, 0);

    clawt_task_set_result(task, result);
    clawt_task_set_result_inferred(task, FALSE);
    note(self, task, who, CLAWT_TASK_NOTE_RESULT, result);

    /*
     * The review was there only because nobody had said the work was
     * done, and now its assignee has: an ordinary completion, so the
     * delegator gets the usual settle notice, with no reviewer on it to
     * suppress it.
     */
    if (clawt_task_get_review_inferred(task)) {
        clawt_task_set_reviewer(task, NULL);
        clawt_task_set_review_inferred(task, FALSE);
        clawt_task_set_state(task, CLAWT_TASK_COMPLETED);
        what = g_strdup_printf("reported done by %s; its inferred result "
                               "no longer needs review", who);
        emit_changed(self, task, what);
        return TRUE;
    }

    /*
     * A reviewer somebody chose: an ordinary completion of a reviewed
     * task goes to them, so they are asked again, about the report.
     */
    what = g_strdup_printf("reported by %s; with %s for review", who,
                           g_strcmp0(clawt_task_get_reviewer(task), "user") == 0
                               ? "the operator"
                               : clawt_task_get_reviewer(task));
    emit_changed(self, task, what);
    g_signal_emit(self, signals[SIGNAL_REVIEW_REQUESTED], 0, task_id);

    return TRUE;
}

/*
 * A turn boundary inside one run of the assignee's CLI.  See the header.
 */
gboolean
clawt_task_manager_note_turn_continued(ClawtTaskManager *self,
                                       const gchar      *task_id,
                                       const gchar      *who,
                                       const gchar      *reason)
{
    ClawtTask *task;
    gboolean spent;
    g_autofree gchar *body = NULL;

    g_return_val_if_fail(CLAWT_IS_TASK_MANAGER(self), FALSE);

    task = clawt_task_manager_get(self, task_id);

    if (task == NULL || who == NULL ||
        !clawt_task_state_is_active(clawt_task_get_state(task)) ||
        g_strcmp0(clawt_task_get_assignee(task), who) != 0)
        return FALSE;

    spent = clawt_task_take_completion_hold(task);

    body = g_strdup_printf(
        "%s's turn ended and its CLI started another by itself (%s)%s",
        who, reason != NULL && reason[0] != '\0' ? reason : "no reason given",
        spent ? "; the progress hold from the earlier turn was spent, so "
                "this turn's reply can complete the task" : "");
    note(self, task, NULL, CLAWT_TASK_NOTE_COMMENT, body);

    if (spent)
        emit_changed(self, task, NULL);

    return spent;
}

/*
 * The runtime stopped waiting for background work.  See the header.
 */
gboolean
clawt_task_manager_abandon_background(ClawtTaskManager *self,
                                      const gchar      *task_id,
                                      const gchar      *who,
                                      const gchar      *what)
{
    ClawtTask *task;
    g_autofree gchar *reason = NULL;

    g_return_val_if_fail(CLAWT_IS_TASK_MANAGER(self), FALSE);

    task = clawt_task_manager_get(self, task_id);

    if (task == NULL || who == NULL ||
        !clawt_task_state_is_active(clawt_task_get_state(task)) ||
        g_strcmp0(clawt_task_get_assignee(task), who) != 0)
        return FALSE;

    reason = g_strdup_printf(
        "%s ended its turn with background work still running, and its "
        "runtime stopped waiting for it: %s", who,
        what != NULL && what[0] != '\0' ? what : "(not named)");

    /* No hold survives a failure: nothing is left to hold it for. */
    (void)clawt_task_take_completion_hold(task);
    note(self, task, NULL, CLAWT_TASK_NOTE_COMMENT, reason);

    return clawt_task_manager_fail(self, task_id, reason);
}

gboolean
clawt_task_manager_fail(ClawtTaskManager *self,
                        const gchar      *task_id,
                        const gchar      *reason)
{
    ClawtTask *task = clawt_task_manager_get(self, task_id);

    if (task == NULL || clawt_task_is_finished(task))
        return FALSE;

    /*
     * fail_none_completed() moves a group with best_of_set().  fail()
     * is the delegator's, and a group that took it would leave its
     * candidates running.
     */
    if (clawt_task_is_best_of_group(task))
        return FALSE;

    clawt_task_set_reason(task, reason);
    clawt_task_set_state(task, CLAWT_TASK_FAILED);
    emit_changed(self, task, reason);

    return TRUE;
}

/* The task @task_id names, when it can be sent round again; else why not. */
static ClawtTask *
retryable_task(ClawtTaskManager  *self,
               const gchar       *task_id,
               GError           **error)
{
    ClawtTask *task = clawt_task_manager_get(self, task_id);
    ClawtTaskState state;

    if (task == NULL) {
        g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_NOT_FOUND,
                    "there is no task %s; it may have been removed after "
                    "tasks.retention_days, or the id is mistyped",
                    task_id != NULL ? task_id : "(none)");
        return NULL;
    }

    state = clawt_task_get_state(task);

    /*
     * Every state named, no default: -Wswitch is what makes the next
     * state somebody adds a decision rather than a silent "retryable".
     */
    switch (state) {
    case CLAWT_TASK_FAILED:
    case CLAWT_TASK_STALLED:
        break;

    case CLAWT_TASK_PENDING:
    case CLAWT_TASK_RUNNING:
    case CLAWT_TASK_UNASSIGNED:
    case CLAWT_TASK_BLOCKED:
    case CLAWT_TASK_REVIEW:
    case CLAWT_TASK_RANKING:
    case CLAWT_TASK_AWAITING_PICK:
        g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_INVALID_ARGUMENT,
                    "task %s is %s, not failed or stalled: it has not "
                    "ended -- %s has it, or it is waiting on somebody -- so "
                    "there is nothing to retry yet", task_id,
                    clawt_enum_to_nick(CLAWT_TYPE_TASK_STATE, state),
                    clawt_task_get_assignee(task) != NULL
                        ? clawt_task_get_assignee(task) : "its assignee");
        return NULL;

    case CLAWT_TASK_COMPLETED:
    case CLAWT_TASK_CHOSEN:
    case CLAWT_TASK_NOT_CHOSEN:
        g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_INVALID_ARGUMENT,
                    "task %s already completed; retrying it would redo "
                    "finished work. Delegate anything further as new work.",
                    task_id);
        return NULL;

    case CLAWT_TASK_CANCELLED:
        g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_INVALID_ARGUMENT,
                    "task %s was cancelled%s%s, which stopped it on "
                    "purpose; delegate it again as new work if it is "
                    "wanted after all", task_id,
                    clawt_task_get_cancelled_by(task) != NULL ? " by " : "",
                    clawt_task_get_cancelled_by(task) != NULL
                        ? clawt_task_get_cancelled_by(task) : "");
        return NULL;
    }

    /*
     * A best-of attempt whose group has left running is not work that
     * can be sent round again: the ranking, the card or the settle
     * already accounts for the state it finished in.  Reopening it
     * would orphan a turn nobody is still waiting on.
     */
    if (clawt_task_is_best_of_candidate(task)) {
        ClawtTask *group = clawt_task_manager_get(
            self, clawt_task_get_parent_id(task));

        if (group == NULL ||
            clawt_task_get_state(group) != CLAWT_TASK_RUNNING) {
            g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_INVALID_ARGUMENT,
                        "task %s is a candidate of a best-of that is no "
                        "longer running; retrying it would orphan the work",
                        task_id);
            return NULL;
        }
    }

    /*
     * And the group itself is nobody's work.  Reopened, its delegator was
     * handed the prompt as an ordinary assignment, which it could not
     * complete, and no attempt was started again (#1034).
     */
    if (clawt_task_is_best_of_group(task)) {
        g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_INVALID_ARGUMENT,
                    "task %s is a best-of group, which has ended with its "
                    "attempts: none of them would start again. Delegate the "
                    "work again (clawtilla_delegate with candidates or n) if it is "
                    "still wanted", task_id);
        return NULL;
    }

    return task;
}

gboolean
clawt_task_manager_can_retry(ClawtTaskManager  *self,
                             const gchar       *task_id,
                             GError           **error)
{
    g_return_val_if_fail(CLAWT_IS_TASK_MANAGER(self), FALSE);

    return retryable_task(self, task_id, error) != NULL;
}

gboolean
clawt_task_manager_retry(ClawtTaskManager  *self,
                         const gchar       *task_id,
                         const gchar       *who,
                         GError           **error)
{
    ClawtTask *task;

    g_return_val_if_fail(CLAWT_IS_TASK_MANAGER(self), FALSE);

    task = retryable_task(self, task_id, error);
    if (task == NULL)
        return FALSE;

    clawt_task_reopen(task, who);

    {
        g_autofree gchar *what = g_strdup_printf("retried by %s",
                                                 who != NULL ? who : "nobody");

        emit_changed(self, task, what);
    }

    return TRUE;
}

gboolean
clawt_task_manager_requeue_cut(ClawtTaskManager  *self,
                               const gchar       *task_id,
                               const gchar       *cause,
                               GError           **error)
{
    ClawtTask *task;

    g_return_val_if_fail(CLAWT_IS_TASK_MANAGER(self), FALSE);
    g_return_val_if_fail(cause != NULL, FALSE);

    task = clawt_task_manager_get(self, task_id);

    if (task == NULL) {
        g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_NOT_FOUND,
                    "there is no task %s",
                    task_id != NULL ? task_id : "(none)");
        return FALSE;
    }

    /*
     * Only work still with its assignee: anything else either never had
     * a turn to cut or has ended, and ended work is clawt_task_manager_
     * retry()'s, which somebody asks for.
     */
    if (!clawt_task_state_is_active(clawt_task_get_state(task))) {
        g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_INVALID_ARGUMENT,
                    "task %s is %s, not pending or running, so no turn of "
                    "it was cut", task_id,
                    clawt_enum_to_nick(CLAWT_TYPE_TASK_STATE,
                                       clawt_task_get_state(task)));
        return FALSE;
    }

    /* A group has no turn of its own: its attempts have them. */
    if (clawt_task_is_best_of_group(task)) {
        g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_INVALID_ARGUMENT,
                    "task %s is a best-of group, so no turn of it was cut",
                    task_id);
        return FALSE;
    }

    clawt_task_reopen(task, "clawtilla");

    {
        g_autofree gchar *what = g_strdup_printf(
            "re-queued by clawtilla: %s", cause);

        emit_changed(self, task, what);
    }

    return TRUE;
}

/*
 * A task the loop guard ended.
 *
 * Its own verb rather than clawt_task_manager_fail(), because "the two
 * agents went in circles and clawtilla stopped them" and "the work broke"
 * need different answers from whoever reads the receipt: the first is
 * work somebody can pick up and finish, the second needs diagnosing.
 * Recording a stall as a failure sends the reader hunting a bug that is
 * not there.
 */
gboolean
clawt_task_manager_stall(ClawtTaskManager *self,
                         const gchar      *task_id,
                         const gchar      *reason)
{
    return clawt_task_manager_stall_by(self, task_id, CLAWT_SYSTEM_SENDER,
                                       NULL, reason);
}

gboolean
clawt_task_manager_stall_by(ClawtTaskManager *self,
                            const gchar      *task_id,
                            const gchar      *stopped_by,
                            const gchar      *room,
                            const gchar      *reason)
{
    ClawtTask *task = clawt_task_manager_get(self, task_id);

    if (task == NULL || clawt_task_is_finished(task))
        return FALSE;

    /* Before the state, as cancel() has it: the one emission reads them. */
    clawt_task_set_reason(task, reason);
    clawt_task_set_stopped_by(task, stopped_by);
    clawt_task_set_stalled_room(task, room);
    clawt_task_set_state(task, CLAWT_TASK_STALLED);
    emit_changed(self, task, reason);

    return TRUE;
}

void
clawt_task_manager_note_unasked(ClawtTaskManager *self,
                                const gchar      *task_id,
                                const gchar      *party,
                                const gchar      *question)
{
    ClawtTask *task;
    g_autofree gchar *unasked = NULL;

    g_return_if_fail(CLAWT_IS_TASK_MANAGER(self));
    g_return_if_fail(party != NULL);

    task = clawt_task_manager_get(self, task_id);
    if (task == NULL || clawt_task_is_finished(task))
        return;

    unasked = g_strdup_printf("%s: %s", party,
                              question != NULL ? question : "");
    clawt_task_set_unasked(task, unasked);
    clawt_task_manager_save(self, task, NULL);
}

guint
clawt_task_manager_cancel(ClawtTaskManager *self,
                          const gchar      *task_id,
                          const gchar      *reason,
                          const gchar      *who)
{
    ClawtTask *task;
    guint cancelled = 0;
    guint i;

    g_return_val_if_fail(CLAWT_IS_TASK_MANAGER(self), 0);

    task = clawt_task_manager_get(self, task_id);
    if (task == NULL)
        return 0;

    if (clawt_task_state_is_cancellable(clawt_task_get_state(task))) {
        clawt_task_set_reason(task, reason);

        /*
         * Before the state, so the ::task-changed handler that turns a
         * terminal transition into a settle notice can already see who
         * did it -- a delegator is not told about its own cancel, and
         * the state emission is the one moment that decision is made.
         */
        clawt_task_set_cancelled_by(task, who);
        clawt_task_set_state(task, CLAWT_TASK_CANCELLED);

        {
            g_autofree gchar *what = g_strdup_printf(
                "cancelled by %s%s%s", who != NULL ? who : "nobody",
                reason != NULL ? ": " : "", reason != NULL ? reason : "");

            emit_changed(self, task, what);
        }

        cancelled++;
    }

    /*
     * And everything it spawned.  Cancelling only the parent leaves its
     * children running and reporting into a task nobody is waiting for --
     * which is the runaway cancellation exists to stop.
     */
    {
        GPtrArray *indexed = g_hash_table_lookup(self->children, task_id);
        g_autoptr(GPtrArray) kids = g_ptr_array_new_with_free_func(g_free);

        /*
         * Copied first: cancelling a child emits, and a handler that
         * creates a task would grow the array being walked.
         */
        for (i = 0; indexed != NULL && i < indexed->len; i++)
            g_ptr_array_add(kids, g_strdup(g_ptr_array_index(indexed, i)));

        /*
         * The original canceller, all the way down.  A cascade-cancelled
         * child's delegator is usually somewhere inside the chain being
         * cancelled -- and it is exactly the party that must stop
         * waiting, so the notice logic needs to see that somebody
         * *else* ended this one.
         */
        for (i = 0; i < kids->len; i++)
            cancelled += clawt_task_manager_cancel(
                self, g_ptr_array_index(kids, i), reason, who);
    }

    return cancelled;
}

gchar *
clawt_task_manager_cancel_refusal(ClawtTaskManager *self,
                                  const gchar      *task_id)
{
    ClawtTask *task;
    const gchar *by;

    g_return_val_if_fail(CLAWT_IS_TASK_MANAGER(self), NULL);

    task = clawt_task_manager_get(self, task_id);

    if (task == NULL)
        return g_strdup_printf("There is no task %s, so nothing was "
                               "cancelled.",
                               task_id != NULL ? task_id : "without an id");

    by = clawt_task_get_cancelled_by(task);

    if (clawt_task_get_state(task) == CLAWT_TASK_CANCELLED && by != NULL)
        return g_strdup_printf("Task %s is already cancelled, by %s. "
                               "Nothing was cancelled.", task_id, by);

    return g_strdup_printf(
        "Task %s is already %s, and nothing it handed on is open. Nothing "
        "was cancelled.", task_id,
        clawt_enum_to_nick(CLAWT_TYPE_TASK_STATE,
                           clawt_task_get_state(task)));
}

gboolean
clawt_task_manager_assign(ClawtTaskManager  *self,
                          const gchar       *task_id,
                          const gchar       *assignee,
                          const gchar       *who,
                          GError           **error)
{
    ClawtTask *task;
    g_autofree gchar *what = NULL;

    g_return_val_if_fail(CLAWT_IS_TASK_MANAGER(self), FALSE);
    g_return_val_if_fail(assignee != NULL, FALSE);

    task = clawt_task_manager_get(self, task_id);

    if (task == NULL) {
        g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_NOT_FOUND,
                    "there is no task %s", task_id != NULL ? task_id : "");
        return FALSE;
    }

    /*
     * Only from the backlog.  A task somebody already has is moved with
     * a handoff, which tells the one losing it; assigning over the top
     * would leave an agent working on something that is no longer its.
     */
    if (clawt_task_get_state(task) != CLAWT_TASK_UNASSIGNED) {
        g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_INVALID_ARGUMENT,
                    "task %s is %s, not on the backlog: only an unassigned "
                    "task is assigned this way", task_id,
                    clawt_enum_to_nick(CLAWT_TYPE_TASK_STATE,
                                       clawt_task_get_state(task)));
        return FALSE;
    }

    clawt_task_transfer_owner(task, assignee);
    clawt_task_set_state(task, CLAWT_TASK_PENDING);

    what = g_strdup_printf("assigned to %s by %s", assignee,
                           who != NULL ? who : "nobody");
    emit_changed(self, task, what);

    return TRUE;
}

gint64
clawt_task_manager_add_note(ClawtTaskManager  *self,
                            const gchar       *task_id,
                            const gchar       *author,
                            const gchar       *kind,
                            const gchar       *body,
                            GError           **error)
{
    ClawtTask *task;

    g_return_val_if_fail(CLAWT_IS_TASK_MANAGER(self), 0);
    g_return_val_if_fail(kind != NULL, 0);

    task = clawt_task_manager_get(self, task_id);

    if (task == NULL) {
        g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_NOT_FOUND,
                    "there is no task %s", task_id != NULL ? task_id : "");
        return 0;
    }

    if (body == NULL || *body == '\0') {
        g_set_error_literal(error, CLAWT_ERROR, CLAWT_ERROR_INVALID_ARGUMENT,
                            "a note needs some text");
        return 0;
    }

    if (self->store == NULL) {
        g_set_error_literal(error, CLAWT_ERROR, CLAWT_ERROR_NOT_SUPPORTED,
                            "notes are kept in the task store, and this "
                            "daemon has none");
        return 0;
    }

    return write_note(self, task_id, author, kind, body, error);
}

JsonNode *
clawt_task_manager_notes(ClawtTaskManager  *self,
                         const gchar       *task_id,
                         GError           **error)
{
    g_return_val_if_fail(CLAWT_IS_TASK_MANAGER(self), NULL);
    g_return_val_if_fail(task_id != NULL, NULL);

    if (self->store == NULL) {
        g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_NOT_FOUND,
                    "there is no task store, so task %s has no notes",
                    task_id);
        return NULL;
    }

    /*
     * From memory when fetched (VENTURE #242); otherwise a blocking read,
     * which only an in-process caller with no loop to come back on makes.
     */
    if (g_hash_table_contains(self->notes, task_id)) {
        g_autofree gchar *text = json_to_string(
            g_hash_table_lookup(self->notes, task_id), FALSE);

        /* A copy of its own: the cached list keeps growing. */
        return json_from_string(text, NULL);
    }

    return clawt_task_store_notes(self->store, task_id, error);
}

/* ── History, journal and notes, asynchronously (VENTURE #242) ──── */

static void
on_store_list(GObject *source, GAsyncResult *result, gpointer data)
{
    GTask *task = data;
    GError *error = NULL;
    GPtrArray *tasks = clawt_task_store_list_finish(CLAWT_TASK_STORE(source),
                                                    result, &error);

    if (tasks != NULL)
        g_task_return_pointer(task, tasks, (GDestroyNotify)g_ptr_array_unref);
    else
        g_task_return_error(task, error);

    g_object_unref(task);
}

void
clawt_task_manager_list_history_async(ClawtTaskManager     *self,
                                      const ClawtTaskQuery *query,
                                      GCancellable         *cancellable,
                                      GAsyncReadyCallback   callback,
                                      gpointer              user_data)
{
    GTask *task;

    g_return_if_fail(CLAWT_IS_TASK_MANAGER(self));

    task = g_task_new(self, cancellable, callback, user_data);
    g_task_set_source_tag(task, clawt_task_manager_list_history_async);

    if (self->store == NULL) {
        GPtrArray *tasks = clawt_task_manager_list_history(self, query, NULL);

        g_task_return_pointer(task, tasks, (GDestroyNotify)g_ptr_array_unref);
        g_object_unref(task);
        return;
    }

    clawt_task_store_list_async(self->store, query, cancellable,
                                on_store_list, task);
}

GPtrArray *
clawt_task_manager_list_history_finish(ClawtTaskManager  *self,
                                       GAsyncResult      *result,
                                       GError           **error)
{
    g_return_val_if_fail(g_task_is_valid(result, self), NULL);

    return g_task_propagate_pointer(G_TASK(result), error);
}

static void
on_store_node(GObject *source, GAsyncResult *result, gpointer data)
{
    GTask *task = data;
    GError *error = NULL;
    JsonNode *node;

    if (g_task_get_source_tag(task) == clawt_task_manager_journal_async)
        node = clawt_task_store_journal_finish(CLAWT_TASK_STORE(source),
                                               result, &error);
    else
        node = clawt_task_store_notes_finish(CLAWT_TASK_STORE(source),
                                             result, &error);

    if (node != NULL)
        g_task_return_pointer(task, node, (GDestroyNotify)json_node_unref);
    else
        g_task_return_error(task, error);

    g_object_unref(task);
}

static void
node_async(ClawtTaskManager *self, gpointer tag, const gchar *task_id,
           GCancellable *cancellable, GAsyncReadyCallback callback,
           gpointer user_data)
{
    GTask *task = g_task_new(self, cancellable, callback, user_data);

    g_task_set_source_tag(task, tag);

    if (self->store == NULL) {
        g_task_return_new_error(task, CLAWT_ERROR, CLAWT_ERROR_NOT_FOUND,
                                "there is no task store, so task %s has no "
                                "history beyond its current state", task_id);
        g_object_unref(task);
        return;
    }

    /* Notes already read back answer at once. */
    if (tag == clawt_task_manager_notes_async &&
        g_hash_table_contains(self->notes, task_id)) {
        g_task_return_pointer(task,
            clawt_task_manager_notes(self, task_id, NULL),
            (GDestroyNotify)json_node_unref);
        g_object_unref(task);
        return;
    }

    if (tag == clawt_task_manager_journal_async)
        clawt_task_store_journal_async(self->store, task_id, cancellable,
                                       on_store_node, task);
    else
        clawt_task_store_notes_async(self->store, task_id, cancellable,
                                     on_store_node, task);
}

void
clawt_task_manager_journal_async(ClawtTaskManager    *self,
                                 const gchar         *task_id,
                                 GCancellable        *cancellable,
                                 GAsyncReadyCallback  callback,
                                 gpointer             user_data)
{
    g_return_if_fail(CLAWT_IS_TASK_MANAGER(self));
    g_return_if_fail(task_id != NULL);

    node_async(self, clawt_task_manager_journal_async, task_id, cancellable,
               callback, user_data);
}

void
clawt_task_manager_notes_async(ClawtTaskManager    *self,
                               const gchar         *task_id,
                               GCancellable        *cancellable,
                               GAsyncReadyCallback  callback,
                               gpointer             user_data)
{
    g_return_if_fail(CLAWT_IS_TASK_MANAGER(self));
    g_return_if_fail(task_id != NULL);

    node_async(self, clawt_task_manager_notes_async, task_id, cancellable,
               callback, user_data);
}

JsonNode *
clawt_task_manager_journal_finish(ClawtTaskManager  *self,
                                  GAsyncResult      *result,
                                  GError           **error)
{
    g_return_val_if_fail(g_task_is_valid(result, self), NULL);

    return g_task_propagate_pointer(G_TASK(result), error);
}

JsonNode *
clawt_task_manager_notes_finish(ClawtTaskManager  *self,
                                GAsyncResult      *result,
                                GError           **error)
{
    g_return_val_if_fail(g_task_is_valid(result, self), NULL);

    return g_task_propagate_pointer(G_TASK(result), error);
}

/* ── Review ──────────────────────────────────────────────────────── */

gboolean
clawt_task_manager_close_stalled(ClawtTaskManager  *self,
                                 const gchar       *task_id,
                                 const gchar       *who,
                                 const gchar       *result,
                                 GError           **error)
{
    ClawtTask *task;
    g_autofree gchar *what = NULL;
    gboolean said = (result != NULL && *result != '\0');

    g_return_val_if_fail(CLAWT_IS_TASK_MANAGER(self), FALSE);
    g_return_val_if_fail(who != NULL, FALSE);

    task = clawt_task_manager_get(self, task_id);

    if (task == NULL) {
        g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_NOT_FOUND,
                    "there is no task %s", task_id != NULL ? task_id : "");
        return FALSE;
    }

    if (clawt_task_get_state(task) != CLAWT_TASK_STALLED) {
        g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_INVALID_ARGUMENT,
                    "task %s is %s, not stalled", task_id,
                    clawt_enum_to_nick(CLAWT_TYPE_TASK_STATE,
                                       clawt_task_get_state(task)));
        return FALSE;
    }

    /* Ranking finishes those, and it reads results rather than a record. */
    if (clawt_task_is_best_of_group(task) ||
        clawt_task_is_best_of_candidate(task)) {
        g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_INVALID_ARGUMENT,
                    "task %s is part of a best-of fan-out, which is finished "
                    "by ranking", task_id);
        return FALSE;
    }

    /*
     * Not the assignee, even when it is the operator's own reviewer: a
     * limit stopped this agent, and its own word does not lift one.
     */
    if (g_strcmp0(who, clawt_task_get_assignee(task)) == 0 ||
        (g_strcmp0(who, clawt_task_get_origin(task)) != 0 &&
         g_strcmp0(who, clawt_task_get_reviewer(task)) != 0 &&
         g_strcmp0(who, "user") != 0)) {
        g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_PERMISSION_DENIED,
                    "task %s stalled, and whoever delegated it, its "
                    "reviewer or the operator says what becomes of it, not "
                    "%s", task_id, who);
        return FALSE;
    }

    /*
     * What it came to is the point of closing it as done: whoever waits
     * for it reads the result, and the stalled turn's is no answer unless
     * there is one.
     */
    if (!said && (clawt_task_get_result(task) == NULL ||
                  *clawt_task_get_result(task) == '\0')) {
        g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_INVALID_ARGUMENT,
                    "task %s stalled without a result, so closing it as done "
                    "needs one: say what was done, and where", task_id);
        return FALSE;
    }

    if (said) {
        clawt_task_set_result(task, result);
        note(self, task, who, CLAWT_TASK_NOTE_RESULT, result);
    }

    /* Somebody has read it now; it is no longer a turn's last words. */
    clawt_task_set_result_inferred(task, FALSE);

    /*
     * Theirs to have judged, which is also what keeps the settle notice
     * from telling a delegator what it has just said itself.
     */
    clawt_task_set_reviewer(task, who);
    clawt_task_set_state(task, CLAWT_TASK_COMPLETED);

    what = g_strdup_printf("closed as done by %s, after it stalled", who);
    emit_changed(self, task, what);

    return TRUE;
}

ClawtTaskReviewOutcome
clawt_task_manager_review(ClawtTaskManager  *self,
                          const gchar       *task_id,
                          const gchar       *who,
                          gboolean           accept,
                          const gchar       *notes,
                          guint              max_rounds,
                          GError           **error)
{
    ClawtTask *task;
    g_autofree gchar *what = NULL;
    guint round;

    g_return_val_if_fail(CLAWT_IS_TASK_MANAGER(self),
                         CLAWT_TASK_REVIEW_REFUSED);
    g_return_val_if_fail(who != NULL, CLAWT_TASK_REVIEW_REFUSED);

    task = clawt_task_manager_get(self, task_id);

    if (task == NULL) {
        g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_NOT_FOUND,
                    "there is no task %s", task_id != NULL ? task_id : "");
        return CLAWT_TASK_REVIEW_REFUSED;
    }

    /* Stopped by a limit, and the work was done all the same (#1026). */
    if (clawt_task_get_state(task) == CLAWT_TASK_STALLED) {
        if (accept)
            return clawt_task_manager_close_stalled(self, task_id, who, notes,
                                                    error)
                ? CLAWT_TASK_REVIEW_ACCEPTED : CLAWT_TASK_REVIEW_REFUSED;

        g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_INVALID_ARGUMENT,
                    "task %s stalled, so there is no result to send back: "
                    "retry it to have it worked on again, or accept it with "
                    "notes saying what was done", task_id);
        return CLAWT_TASK_REVIEW_REFUSED;
    }

    if (clawt_task_get_state(task) != CLAWT_TASK_REVIEW) {
        g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_INVALID_ARGUMENT,
                    "task %s is %s, not in review: there is no result "
                    "waiting for a verdict", task_id,
                    clawt_enum_to_nick(CLAWT_TYPE_TASK_STATE,
                                       clawt_task_get_state(task)));
        return CLAWT_TASK_REVIEW_REFUSED;
    }

    /*
     * The assignee does not review their own result.  That includes the
     * operator, when the task is theirs: the shortcut below is for
     * somebody else's work, and it used to win.
     */
    if (g_strcmp0(who, clawt_task_get_assignee(task)) == 0) {
        g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_PERMISSION_DENIED,
                    "task %s is %s's work, and the assignee does not "
                    "review it", task_id, who);
        return CLAWT_TASK_REVIEW_REFUSED;
    }

    /*
     * The reviewer's verdict, or the operator's, who may step in on
     * work that is not theirs.
     */
    if (g_strcmp0(who, clawt_task_get_reviewer(task)) != 0 &&
        g_strcmp0(who, "user") != 0) {
        g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_PERMISSION_DENIED,
                    "task %s is %s's to review, not %s's", task_id,
                    clawt_task_get_reviewer(task), who);
        return CLAWT_TASK_REVIEW_REFUSED;
    }

    if (accept) {
        what = g_strdup_printf("accepted by %s", who);
        note(self, task, who, CLAWT_TASK_NOTE_REVIEW,
             (notes != NULL && *notes != '\0') ? notes : "accepted");
        /*
         * Whose verdict it was, as closing a stalled one says.  Accepted
         * by the operator in a delegator's place, it used to stay that
         * delegator's own, who was then told nothing.
         */
        clawt_task_set_reviewer(task, who);
        clawt_task_set_state(task, CLAWT_TASK_COMPLETED);
        emit_changed(self, task, what);
        return CLAWT_TASK_REVIEW_ACCEPTED;
    }

    if (notes == NULL || *notes == '\0') {
        g_set_error_literal(error, CLAWT_ERROR, CLAWT_ERROR_INVALID_ARGUMENT,
                            "asking for changes needs notes saying what to "
                            "change");
        return CLAWT_TASK_REVIEW_REFUSED;
    }

    round = clawt_task_get_review_round(task) + 1;
    clawt_task_set_review_round(task, round);
    note(self, task, who, CLAWT_TASK_NOTE_REVIEW, notes);

    /*
     * Bounded like every other back-and-forth: past the limit a person
     * decides, rather than an agent and its reviewer going round again.
     */
    if (max_rounds > 0 && round >= max_rounds &&
        g_strcmp0(clawt_task_get_reviewer(task), "user") != 0) {
        clawt_task_set_reviewer(task, "user");
        what = g_strdup_printf("changes asked for %u times; now with the "
                               "operator to decide", round);
        emit_changed(self, task, what);
        g_signal_emit(self, signals[SIGNAL_REVIEW_REQUESTED], 0, task_id);
        return CLAWT_TASK_REVIEW_ESCALATED;
    }

    what = g_strdup_printf("changes requested by %s (round %u)", who, round);
    /*
     * The result under review was judged and sent back, so whatever comes
     * next is a new result: an inferred mark left on the task would call
     * the assignee's next report "not written as a report" (VENTURE #491).
     */
    clawt_task_set_result_inferred(task, FALSE);
    clawt_task_set_state(task, CLAWT_TASK_PENDING);
    emit_changed(self, task, what);

    return CLAWT_TASK_REVIEW_CHANGES;
}

/* ── Blockers ────────────────────────────────────────────────────── */

static gboolean
need_store(ClawtTaskManager *self, GError **error)
{
    if (self->store != NULL)
        return TRUE;

    g_set_error_literal(error, CLAWT_ERROR, CLAWT_ERROR_NOT_SUPPORTED,
                        "blockers are kept in the task store, and this "
                        "daemon has none");
    return FALSE;
}

/*
 * Whether @target is among @from's blockers, directly or further back.
 * Bounded like every other walk here: a store edited by hand could hold
 * a loop the link check never saw, and a hang is worse than a refusal.
 */
static gboolean
reaches(ClawtTaskManager *self, const gchar *from, const gchar *target)
{
    g_autoptr(GPtrArray) queue = g_ptr_array_new_with_free_func(g_free);
    g_autoptr(GHashTable) seen = g_hash_table_new_full(g_str_hash,
                                                       g_str_equal, g_free,
                                                       NULL);
    guint i;

    g_ptr_array_add(queue, g_strdup(from));

    for (i = 0; i < queue->len && i < 4096; i++) {
        const gchar *at = g_ptr_array_index(queue, i);
        g_autoptr(GPtrArray) blockers = NULL;
        guint b;

        if (g_strcmp0(at, target) == 0)
            return TRUE;

        if (!g_hash_table_add(seen, g_strdup(at)))
            continue;

        blockers = clawt_task_store_blockers_of(self->store, at);

        for (b = 0; b < blockers->len; b++)
            g_ptr_array_add(queue, g_strdup(g_ptr_array_index(blockers, b)));
    }

    return FALSE;
}

gboolean
clawt_task_manager_link(ClawtTaskManager  *self,
                        const gchar       *task_id,
                        const gchar       *blocker_id,
                        GError           **error)
{
    ClawtTask *task;
    ClawtTask *blocker;

    g_return_val_if_fail(CLAWT_IS_TASK_MANAGER(self), FALSE);

    if (!need_store(self, error))
        return FALSE;

    task = clawt_task_manager_get(self, task_id);
    blocker = clawt_task_manager_get(self, blocker_id);

    if (task == NULL || blocker == NULL) {
        g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_NOT_FOUND,
                    "there is no task %s",
                    task == NULL ? (task_id != NULL ? task_id : "")
                                 : blocker_id);
        return FALSE;
    }

    if (g_strcmp0(task_id, blocker_id) == 0) {
        g_set_error_literal(error, CLAWT_ERROR, CLAWT_ERROR_INVALID_ARGUMENT,
                            "a task cannot wait for itself");
        return FALSE;
    }

    if (clawt_task_is_finished(task)) {
        g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_INVALID_ARGUMENT,
                    "task %s has already ended; there is nothing left for "
                    "it to wait for", task_id);
        return FALSE;
    }

    /*
     * A cycle would hold both tasks for ever, and nothing would say so:
     * each is waiting, and waiting is a state nobody checks on.
     */
    if (reaches(self, blocker_id, task_id)) {
        g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_INVALID_ARGUMENT,
                    "task %s already waits, directly or further back, for "
                    "task %s; making it wait the other way round would "
                    "hold both for ever", blocker_id, task_id);
        return FALSE;
    }

    if (!clawt_task_store_add_link(self->store, blocker_id, task_id, error))
        return FALSE;

    /*
     * A blocker that finished long ago was read back for this call alone.
     * The next forgetting empties the cold set, and a failed one would
     * then hold nothing (VENTURE #998).
     */
    thaw(self, blocker_id);

    {
        g_autofree gchar *what = g_strdup_printf("waits for %s", blocker_id);

        persist(self, task, what);
    }

    g_signal_emit(self, signals[SIGNAL_BLOCKERS_CHANGED], 0, task_id);
    return TRUE;
}

gboolean
clawt_task_manager_unlink(ClawtTaskManager  *self,
                          const gchar       *task_id,
                          const gchar       *blocker_id,
                          GError           **error)
{
    ClawtTask *task;

    g_return_val_if_fail(CLAWT_IS_TASK_MANAGER(self), FALSE);

    if (!need_store(self, error))
        return FALSE;

    task = clawt_task_manager_get(self, task_id);

    if (task == NULL) {
        g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_NOT_FOUND,
                    "there is no task %s", task_id != NULL ? task_id : "");
        return FALSE;
    }

    if (!clawt_task_store_remove_link(self->store, blocker_id, task_id,
                                      error))
        return FALSE;

    {
        g_autofree gchar *what = g_strdup_printf("no longer waits for %s",
                                                 blocker_id);

        persist(self, task, what);
    }

    g_signal_emit(self, signals[SIGNAL_BLOCKERS_CHANGED], 0, task_id);
    return TRUE;
}

GPtrArray *
clawt_task_manager_blockers(ClawtTaskManager *self, const gchar *task_id)
{
    g_return_val_if_fail(CLAWT_IS_TASK_MANAGER(self), NULL);

    if (self->store == NULL || task_id == NULL)
        return g_ptr_array_new_with_free_func(g_free);

    return clawt_task_store_blockers_of(self->store, task_id);
}

GPtrArray *
clawt_task_manager_dependents(ClawtTaskManager *self, const gchar *task_id)
{
    g_return_val_if_fail(CLAWT_IS_TASK_MANAGER(self), NULL);

    if (self->store == NULL || task_id == NULL)
        return g_ptr_array_new_with_free_func(g_free);

    return clawt_task_store_blocked_by(self->store, task_id);
}

GPtrArray *
clawt_task_manager_waiting_on(ClawtTaskManager *self, const gchar *task_id)
{
    g_autoptr(GPtrArray) blockers = NULL;
    GPtrArray *open = g_ptr_array_new_with_free_func(g_free);
    guint i;

    g_return_val_if_fail(CLAWT_IS_TASK_MANAGER(self), open);

    blockers = clawt_task_manager_blockers(self, task_id);

    /*
     * A successful finish releases: completed, or chosen.  A blocker
     * that failed, was cancelled, or was not chosen still holds the
     * task: its work was meant to come first, and it did not happen.
     * One that is gone altogether -- pruned long after it finished --
     * holds nothing.  Missing here means pruned and never merely old: a
     * blocker of an open task is loaded at start and not forgotten,
     * however long ago it finished.
     */
    for (i = 0; i < blockers->len; i++) {
        const gchar *id = g_ptr_array_index(blockers, i);
        ClawtTask *blocker = clawt_task_manager_get(self, id);

        if (blocker != NULL &&
            !clawt_task_state_is_success(clawt_task_get_state(blocker)))
            g_ptr_array_add(open, g_strdup(id));
    }

    return open;
}

gboolean
clawt_task_manager_block(ClawtTaskManager *self, const gchar *task_id)
{
    ClawtTask *task;
    ClawtTaskState state;

    g_return_val_if_fail(CLAWT_IS_TASK_MANAGER(self), FALSE);

    task = clawt_task_manager_get(self, task_id);

    if (task == NULL)
        return FALSE;

    state = clawt_task_get_state(task);

    if (state != CLAWT_TASK_PENDING && state != CLAWT_TASK_UNASSIGNED)
        return FALSE;

    clawt_task_set_state(task, CLAWT_TASK_BLOCKED);
    emit_changed(self, task, "held until the tasks it waits for complete");

    return TRUE;
}

gboolean
clawt_task_manager_unblock(ClawtTaskManager *self, const gchar *task_id)
{
    ClawtTask *task;

    g_return_val_if_fail(CLAWT_IS_TASK_MANAGER(self), FALSE);

    task = clawt_task_manager_get(self, task_id);

    if (task == NULL || clawt_task_get_state(task) != CLAWT_TASK_BLOCKED)
        return FALSE;

    /*
     * Held by a party its assignee named, not by tasks: the tasks it was
     * after completing does not answer the question.  See
     * clawt_task_manager_resume().
     */
    if (clawt_task_get_waiting_on(task) != NULL)
        return FALSE;

    /* Back to the backlog if nobody had it yet, to its assignee if so. */
    clawt_task_set_state(task, clawt_task_get_assignee(task) != NULL
                                   ? CLAWT_TASK_PENDING
                                   : CLAWT_TASK_UNASSIGNED);
    emit_changed(self, task, "released: nothing holds it now");

    return TRUE;
}

gboolean
clawt_task_manager_wait_on(ClawtTaskManager *self,
                           const gchar      *task_id,
                           const gchar      *waiting_on,
                           const gchar      *question,
                           const gchar      *note_text,
                           gint              depth,
                           GError          **error)
{
    ClawtTask *task;
    gboolean moved;
    gboolean was_waiting;
    g_autofree gchar *what = NULL;
    g_autofree gchar *was_on = NULL;
    g_autofree gchar *was_asked = NULL;
    g_autofree gchar *was_by = NULL;
    g_autofree gchar *unsent = NULL;

    g_return_val_if_fail(CLAWT_IS_TASK_MANAGER(self), FALSE);
    g_return_val_if_fail(waiting_on != NULL && *waiting_on != '\0', FALSE);
    g_return_val_if_fail(error == NULL || *error == NULL, FALSE);

    task = clawt_task_manager_get(self, task_id);
    if (task == NULL) {
        g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_NOT_FOUND,
                    "there is no task %s", task_id);
        return FALSE;
    }

    was_waiting = is_waiting(task);

    /* A task already waiting may say it waits on somebody else now. */
    if (!was_waiting &&
        !clawt_task_state_is_active(clawt_task_get_state(task))) {
        g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_INVALID_ARGUMENT,
                    "task %s is not open with its assignee", task_id);
        return FALSE;
    }

    moved = !was_waiting ||
            g_strcmp0(clawt_task_get_waiting_on(task), waiting_on) != 0 ||
            g_strcmp0(clawt_task_get_question(task), question) != 0;

    was_on = g_strdup(clawt_task_get_waiting_on(task));
    was_asked = g_strdup(clawt_task_get_question(task));
    was_by = g_strdup(clawt_task_get_asked_by(task));

    /*
     * Who and what first, so whoever handles ::task-waiting reads them
     * from the task; the state only once the asking has gone out.  A
     * question that could not be sent must not leave the task blocked
     * on somebody who was never asked: nothing would ever end that
     * wait, and the assignee would be told it had been sent.
     */
    clawt_task_set_waiting_on(task, waiting_on);
    clawt_task_set_question(task, question);

    /* A new question is its assignee's, whoever asked the last one. */
    if (moved)
        clawt_task_set_asked_by(task, NULL);

    if (moved)
        g_signal_emit(self, signals[SIGNAL_TASK_WAITING], 0, task_id, depth,
                      &unsent);

    if (unsent != NULL) {
        g_autofree gchar *body = g_strdup_printf(
            "could not ask %s, so not waiting on them: %s", waiting_on,
            unsent);

        /* Back to what it was: still running, or the wait it had. */
        clawt_task_set_waiting_on(task, was_waiting ? was_on : NULL);
        clawt_task_set_question(task, was_waiting ? was_asked : NULL);
        clawt_task_set_asked_by(task, was_waiting ? was_by : NULL);
        clawt_task_manager_note_unasked(self, task_id, waiting_on, question);
        note(self, task, clawt_task_get_assignee(task),
             CLAWT_TASK_NOTE_PROGRESS, body);
        emit_changed(self, task, body);

        g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_FAILED,
                    "%s could not be asked: %s", waiting_on, unsent);
        return FALSE;
    }

    /* A colleague has been asked after all, so nothing is left unheard. */
    if (g_strcmp0(waiting_on, "operator") != 0 &&
        !g_str_has_prefix(waiting_on, "external:"))
        clawt_task_set_unasked(task, NULL);

    if (note_text != NULL)
        clawt_task_set_progress_note(task, note_text);
    clawt_task_set_reported_at(task, g_get_real_time() / G_USEC_PER_SEC);
    clawt_task_set_state(task, CLAWT_TASK_BLOCKED);

    /*
     * The reason is a note as well as the journal line, so it reaches a
     * mirrored ticket as a comment: a ticket that only says "blocked"
     * makes whoever reads it ask the question again.
     */
    what = (question != NULL && *question != '\0')
        ? g_strdup_printf("waiting on %s: %s", waiting_on, question)
        : g_strdup_printf("waiting on %s", waiting_on);
    if (moved) {
        g_autofree gchar *body = note_text != NULL
            ? g_strdup_printf("%s\n\n%s", what, note_text)
            : g_strdup(what);

        note(self, task, clawt_task_get_assignee(task),
             CLAWT_TASK_NOTE_PROGRESS, body);
    }
    emit_changed(self, task, what);

    return TRUE;
}

/*
 * ::task-waiting's return: the first handler that says the party could
 * not be asked wins, and the rest are not run -- one refusal is enough to
 * undo the wait.
 */
static gboolean
first_refusal(GSignalInvocationHint *hint, GValue *accumulated,
              const GValue *handler_return, gpointer data)
{
    const gchar *refusal = g_value_get_string(handler_return);

    (void)hint;
    (void)data;

    if (refusal == NULL)
        return TRUE;

    g_value_set_string(accumulated, refusal);
    return FALSE;
}

guint
clawt_task_manager_resume(ClawtTaskManager *self,
                          const gchar      *task_id,
                          const gchar      *waiting_on,
                          const gchar      *by)
{
    GPtrArray *ids = g_ptr_array_new_with_free_func(g_free);
    guint resumed = 0;
    guint i;

    g_return_val_if_fail(CLAWT_IS_TASK_MANAGER(self), 0);

    /* Collected first: resuming changes what a later match sees. */
    for (i = 0; i < self->order->len; i++) {
        ClawtTask *task = clawt_task_manager_get(
            self, g_ptr_array_index(self->order, i));

        if (task == NULL || !is_waiting(task))
            continue;
        if (task_id != NULL &&
            g_strcmp0(clawt_task_get_id(task), task_id) != 0)
            continue;
        if (waiting_on != NULL &&
            g_strcmp0(clawt_task_get_waiting_on(task), waiting_on) != 0)
            continue;

        g_ptr_array_add(ids, g_strdup(clawt_task_get_id(task)));
    }

    for (i = 0; i < ids->len; i++) {
        const gchar *id = g_ptr_array_index(ids, i);
        ClawtTask *task = clawt_task_manager_get(self, id);
        g_autofree gchar *what = g_strdup_printf(
            "resumed: %s no longer waits on %s%s%s",
            clawt_task_get_assignee(task) != NULL
                ? clawt_task_get_assignee(task) : "it",
            clawt_task_get_waiting_on(task),
            by != NULL ? ", says " : "", by != NULL ? by : "");
        g_autofree gchar *party = g_strdup(clawt_task_get_waiting_on(task));

        end_wait(task);
        emit_changed(self, task, what);
        g_signal_emit(self, signals[SIGNAL_TASK_RESUMED], 0, id, party,
                      by);
        resumed++;
    }

    g_ptr_array_unref(ids);

    return resumed;
}

gboolean
clawt_task_manager_hold_delivery(ClawtTaskManager  *self,
                                 const gchar       *task_id,
                                 JsonNode          *delivery,
                                 GError           **error)
{
    g_return_val_if_fail(CLAWT_IS_TASK_MANAGER(self), FALSE);

    if (!need_store(self, error))
        return FALSE;

    return clawt_task_store_hold_delivery(self->store, task_id, delivery,
                                          error);
}

JsonNode *
clawt_task_manager_take_delivery(ClawtTaskManager *self, const gchar *task_id)
{
    g_return_val_if_fail(CLAWT_IS_TASK_MANAGER(self), NULL);

    if (self->store == NULL)
        return NULL;

    return clawt_task_store_take_delivery(self->store, task_id);
}

gboolean
clawt_task_manager_requeue_stopped(ClawtTaskManager *self,
                                   const gchar      *task_id,
                                   const gchar      *what)
{
    ClawtTask *task;

    g_return_val_if_fail(CLAWT_IS_TASK_MANAGER(self), FALSE);

    task = clawt_task_manager_get(self, task_id);

    if (task == NULL || clawt_task_is_best_of_group(task) ||
        !clawt_task_state_is_active(clawt_task_get_state(task)))
        return FALSE;

    /* Back to waiting for its assignee's first turn on it. */
    if (clawt_task_get_state(task) == CLAWT_TASK_RUNNING)
        clawt_task_set_state(task, CLAWT_TASK_PENDING);

    emit_changed(self, task, what);

    return TRUE;
}

guint
clawt_task_manager_fail_agent_tasks(ClawtTaskManager *self,
                                    const gchar      *agent_id,
                                    const gchar      *reason)
{
    g_autoptr(GPtrArray) ids = g_ptr_array_new_with_free_func(g_free);
    guint failed = 0;
    guint i;

    g_return_val_if_fail(CLAWT_IS_TASK_MANAGER(self), 0);
    g_return_val_if_fail(agent_id != NULL, 0);
    g_return_val_if_fail(reason != NULL, 0);

    /*
     * Every state but review, not only the active ones: a task blocked on
     * an answer or on other tasks is still work this agent was to do, and
     * nobody else will (#1034).  Collected first, since a settled task
     * can release or make others.
     */
    for (i = 0; i < self->order->len; i++) {
        const gchar *task_id = g_ptr_array_index(self->order, i);
        ClawtTask *task = g_hash_table_lookup(self->tasks, task_id);

        if (task == NULL || clawt_task_is_finished(task) ||
            clawt_task_get_state(task) == CLAWT_TASK_REVIEW ||
            g_strcmp0(clawt_task_get_assignee(task), agent_id) != 0)
            continue;

        g_ptr_array_add(ids, g_strdup(task_id));
    }

    for (i = 0; i < ids->len; i++) {
        if (clawt_task_manager_fail(self, g_ptr_array_index(ids, i), reason))
            failed++;
    }

    return failed;
}

guint
clawt_task_manager_orphan_agent_tasks(ClawtTaskManager *self,
                                      const gchar      *agent_id)
{
    guint failed = 0;
    guint i;

    g_return_val_if_fail(CLAWT_IS_TASK_MANAGER(self), 0);
    g_return_val_if_fail(agent_id != NULL, 0);

    for (i = 0; i < self->order->len; i++) {
        const gchar *task_id = g_ptr_array_index(self->order, i);
        ClawtTask *task = g_hash_table_lookup(self->tasks, task_id);

        /* Only what it had: a blocked or in-review task is not lost with it. */
        if (task == NULL ||
            !clawt_task_state_is_active(clawt_task_get_state(task)))
            continue;

        if (g_strcmp0(clawt_task_get_assignee(task), agent_id) != 0)
            continue;

        /*
         * Failed with a reason rather than silently dropped.  Whoever
         * delegated it is waiting, and "the agent stopped" is the answer
         * they need.
         */
        if (clawt_task_manager_fail(self, task_id,
                                    "the agent handling this stopped before "
                                    "finishing"))
            failed++;
    }

    return failed;
}

gboolean
clawt_task_manager_note_continuation(
	ClawtTaskManager  *self,
	const gchar       *task_id,
	const gchar       *who,
	gboolean           known,
	guint              work_calls,
	const gchar       *error
){
	ClawtTask *task;
	ProgressGuard *guard;
	g_autofree gchar *reason = NULL;

	g_return_val_if_fail(CLAWT_IS_TASK_MANAGER(self), FALSE);

	if (task_id == NULL)
		return FALSE;

	task = g_hash_table_lookup(self->tasks, task_id);

	if (task == NULL ||
	    !clawt_task_state_is_active(clawt_task_get_state(task))) {
		g_hash_table_remove(self->guards, task_id);
		return FALSE;
	}

	/* The assignee's continuation, and nobody else's turn in the thread. */
	if (g_strcmp0(clawt_task_get_assignee(task), who) != 0)
		return FALSE;

	/*
	 * Waiting on its own children is not a continuation: a parent woken
	 * by each child's settle notice writes "still waiting on the rest"
	 * and ends, and counting that would stop a fan-out of three when two
	 * had reported.  It clears the guard, as any turn that waits does.
	 */
	if (clawt_task_manager_count_unfinished_children(self, task_id) > 0) {
		g_hash_table_remove(self->guards, task_id);
		return FALSE;
	}

	/*
	 * A turn nobody observed -- no streamed step and no clawtilla call
	 * -- is neither a strike nor a reset.  Reading it as zero would stop
	 * a task whose agent simply does not stream; reading it as progress
	 * would let one silent turn wipe out the record of two idle ones.
	 */
	if (!known)
		return FALSE;

	guard = g_hash_table_lookup(self->guards, task_id);

	if (guard == NULL) {
		guard = g_new0(ProgressGuard, 1);
		g_hash_table_insert(self->guards, g_strdup(task_id), guard);
	}

	guard->idle = (work_calls == 0) ? guard->idle + 1 : 0;

	if (error != NULL && *error != '\0') {
		if (g_strcmp0(guard->error, error) == 0) {
			guard->repeats++;
		} else {
			g_free(guard->error);
			guard->error = g_strdup(error);
			guard->repeats = 1;
		}
	} else {
		g_clear_pointer(&guard->error, g_free);
		guard->repeats = 0;
	}

	if (guard->repeats >= CLAWT_TASK_SAME_ERRORS)
		reason = g_strdup_printf(
			"Stopped after %u identical errors in a row: %s",
			guard->repeats, guard->error);
	else if (guard->idle >= CLAWT_TASK_IDLE_CONTINUATIONS)
		reason = g_strdup_printf(
			"Stopped after %u continuations in a row without a "
			"successful tool call: the work was being held open and "
			"nothing was moving it.", guard->idle);

	if (reason == NULL)
		return FALSE;

	g_hash_table_remove(self->guards, task_id);

	return clawt_task_manager_stall(self, task_id, reason);
}

static void
clawt_task_manager_finalize(GObject *object)
{
    ClawtTaskManager *self = CLAWT_TASK_MANAGER(object);

    g_clear_pointer(&self->order, g_ptr_array_unref);
    g_clear_pointer(&self->guards, g_hash_table_unref);
    g_clear_pointer(&self->children, g_hash_table_unref);
    g_clear_pointer(&self->cold, g_hash_table_unref);
    g_clear_pointer(&self->notes, g_hash_table_unref);
    g_clear_pointer(&self->notes_reads, g_ptr_array_unref);
    g_clear_pointer(&self->tasks, g_hash_table_unref);
    g_clear_object(&self->store);
    clawt_task_manager_set_pending_waits_func(self, NULL, NULL, NULL);
    clawt_task_manager_set_inferred_reviewer_func(self, NULL, NULL, NULL);
    clawt_task_manager_set_run_func(self, NULL, NULL, NULL);
    clawt_task_manager_set_one_way_turn_func(self, NULL, NULL, NULL);

    G_OBJECT_CLASS(clawt_task_manager_parent_class)->finalize(object);
}

static void
clawt_task_manager_class_init(ClawtTaskManagerClass *klass)
{
    G_OBJECT_CLASS(klass)->finalize = clawt_task_manager_finalize;

    /**
     * ClawtTaskManager::task-changed:
     * @self: the manager
     * @task_id: which task
     * @state: its new state
     */
    signals[SIGNAL_TASK_CHANGED] =
        g_signal_new("task-changed", CLAWT_TYPE_TASK_MANAGER,
                     G_SIGNAL_RUN_LAST, 0, NULL, NULL, NULL,
                     G_TYPE_NONE, 2, G_TYPE_STRING, G_TYPE_INT);

    /**
     * ClawtTaskManager::blockers-changed:
     * @self: the manager
     * @task_id: the task whose blockers were added to or taken away
     *
     * A link was added or removed (clawt_task_manager_link(),
     * clawt_task_manager_unlink()).  Its own signal, because a blocker
     * removed can make a held task ready without any task changing state.
     */
    signals[SIGNAL_BLOCKERS_CHANGED] =
        g_signal_new("blockers-changed", CLAWT_TYPE_TASK_MANAGER,
                     G_SIGNAL_RUN_LAST, 0, NULL, NULL, NULL,
                     G_TYPE_NONE, 1, G_TYPE_STRING);

    /**
     * ClawtTaskManager::review-requested:
     * @self: the manager
     * @task_id: the task whose result is now with its reviewer
     *
     * A result went to a reviewer: its assignee finished it, or changes
     * were asked for so often that the operator now decides.  Its own
     * signal, so the reviewer is asked once per result rather than on
     * every change made while the task sits in review.  Since 0.38.0.
     */
    signals[SIGNAL_REVIEW_REQUESTED] =
        g_signal_new("review-requested", CLAWT_TYPE_TASK_MANAGER,
                     G_SIGNAL_RUN_LAST, 0, NULL, NULL, NULL,
                     G_TYPE_NONE, 1, G_TYPE_STRING);

    /**
     * ClawtTaskManager::task-waiting:
     * @self: the manager
     * @task_id: the task whose assignee now waits on somebody
     * @depth: hop depth of the question, already one past the caller's
     *   turn, or 0 when the wait asks nobody in this fleet
     *
     * clawt_task_manager_wait_on() is about to put the task in
     * `blocked`, or change who it waits on or what it asked; the task
     * already names the party and the question.  Once per change, so
     * whoever is waited on is asked once, not on every repeat of the same
     * report.  @depth is the depth the question is sent at, so the hop
     * limit sees a reworded question instead of a fresh chain.
     *
     * A handler that asks the party and cannot returns why.  The wait is
     * then undone -- the task is not left blocked on somebody who was
     * never asked -- and clawt_task_manager_wait_on() fails with it.
     *
     * Returns: (transfer full) (nullable): why the party could not be
     *   asked, or %NULL when it was, or needed no asking
     */
    signals[SIGNAL_TASK_WAITING] =
        g_signal_new("task-waiting", CLAWT_TYPE_TASK_MANAGER,
                     G_SIGNAL_RUN_LAST, 0, first_refusal, NULL, NULL,
                     G_TYPE_STRING, 2, G_TYPE_STRING, G_TYPE_INT);

    /**
     * ClawtTaskManager::task-resumed:
     * @self: the manager
     * @task_id: the task
     * @waiting_on: who it had waited on
     * @by: (nullable): who said the wait was over
     *
     * clawt_task_manager_resume() gave the task back to its assignee.
     * Not emitted when the assignee itself ended the wait by reporting
     * or finishing: it knows.
     */
    signals[SIGNAL_TASK_RESUMED] =
        g_signal_new("task-resumed", CLAWT_TYPE_TASK_MANAGER,
                     G_SIGNAL_RUN_LAST, 0, NULL, NULL, NULL,
                     G_TYPE_NONE, 3, G_TYPE_STRING, G_TYPE_STRING,
                     G_TYPE_STRING);

    /**
     * ClawtTaskManager::task-amended:
     * @self: the manager
     * @task_id: the task whose result was replaced
     * @by: the assignee who replaced it
     *
     * clawt_task_manager_amend_result() replaced the result a turn
     * ending had inferred with the assignee's own report.  The task was
     * already `completed` and still is, so this is not a settle and
     * ::task-changed is deliberately not emitted: its handlers would
     * run the settle a second time.  Since 0.83.0 (VENTURE #194).
     */
    signals[SIGNAL_TASK_AMENDED] =
        g_signal_new("task-amended", CLAWT_TYPE_TASK_MANAGER,
                     G_SIGNAL_RUN_LAST, 0, NULL, NULL, NULL,
                     G_TYPE_NONE, 2, G_TYPE_STRING, G_TYPE_STRING);
}

static void
clawt_task_manager_init(ClawtTaskManager *self)
{
    self->tasks = g_hash_table_new_full(g_str_hash, g_str_equal, g_free,
                                        (GDestroyNotify)clawt_task_free);

    /* Ids are borrowed from the tasks, which own them and outlive this. */
    self->order = g_ptr_array_new();
    self->max_depth = 8;
    self->amend_minutes = CLAWT_TASK_AMEND_MINUTES_DEFAULT;
    self->guards = g_hash_table_new_full(g_str_hash, g_str_equal, g_free,
                                         progress_guard_free);
    self->cold = g_hash_table_new_full(g_str_hash, g_str_equal, g_free,
                                       (GDestroyNotify)clawt_task_free);
    self->notes_reads = g_ptr_array_new();
    self->notes = g_hash_table_new_full(g_str_hash, g_str_equal, g_free,
                                        (GDestroyNotify)json_node_unref);
    self->children = g_hash_table_new_full(g_str_hash, g_str_equal, g_free,
                                           (GDestroyNotify)g_ptr_array_unref);
}

gboolean
clawt_task_manager_record(ClawtTaskManager *self,
                          const gchar      *task_id,
                          const gchar      *what)
{
    ClawtTask *task;

    g_return_val_if_fail(CLAWT_IS_TASK_MANAGER(self), FALSE);
    g_return_val_if_fail(what != NULL, FALSE);

    task = clawt_task_manager_get(self, task_id);

    if (task == NULL)
        return FALSE;

    /* Saved and journalled; no state changed, so no signal. */
    persist(self, task, what);

    return TRUE;
}
