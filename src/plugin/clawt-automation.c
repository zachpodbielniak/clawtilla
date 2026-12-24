/*
 * clawt-automation.c - Running the pods that watch a fleet
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 */

#include "clawtilla.h"
#include "computer/clawt-pod-bridge-private.h"
#include "plugin/clawt-automation.h"
#include "plugin/clawt-pod-module-private.h"

#include <glib/gstdio.h>
#include <podomation.h>

#include <errno.h>
#include <fcntl.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

/*
 * The pods run on a thread of their own.
 *
 * podomation's modules do outside work -- a push over HTTP, a mail, a
 * shell script -- and some of it is synchronous whatever the engine's
 * handler timeout says: a bash or bacon body runs on the engine's own
 * thread.  On the daemon's loop a pod waiting on a server that does not
 * answer was every client waiting on it.
 *
 * So an engine and everything a module touches live on one thread, the
 * daemon's loop on another, and two things cross.  An event is copied
 * and queued there (on_bus_event()); an action clawtilla itself carries
 * out is queued here, and the pod waits for the answer (carry_out()).
 *
 * Neither side is ever joined without a limit.  A handler that does not
 * come back is left behind with the engine it belongs to, which is why
 * what the two share is counted and belongs to neither.
 */

/* How many events may wait for a pod that is not getting round to them. */
#define MAX_WAITING_EVENTS (1000)

/* How long a daemon that is starting waits for the pods to be read. */
#define LOAD_WAIT_SECONDS (5)

/* And one that is stopping, for a handler that is running. */
#define STOP_WAIT_SECONDS (3)

/* An `include` inside an `include`, and so on; podomation's own limit. */
#define MAX_INCLUDE_DEPTH (16)

/* One pod file, read. */
typedef struct {
    gchar *name;
    gchar *text;
} PodFile;

/* What the daemon's side and the pods' share. */
typedef struct {
    gatomicrefcount refs;

    /* Set before the thread starts, and never after. */
    GMainContext       *daemon_context;
    GMainContext       *context;        /* the pods' */
    ClawtPodActionFunc  action;
    gpointer            user_data;      /* only while !closed */
    GPtrArray          *files;          /* PodFile; the thread's from then */
    gchar              *directory;
    GStrv               module_dirs;

    GMutex   lock;
    GCond    cond;

    /* Under @lock. */
    GQueue   events;       /* ClawtEvent*, oldest first */
    GSource *delivery;     /* owned while events wait */
    gboolean overflowed;   /* since the queue was last empty */
    gboolean closed;       /* the daemon's side has gone */
    gboolean loaded;       /* the results below are there */
    gboolean finished;     /* the thread touches nothing more */
    GPtrArray *problems;   /* gchar* */
    GPtrArray *pods;       /* gchar*: their names */
    GError   *error;       /* the engine did not start */

    /* The thread's own. */
    PodEngine     *engine;
    ClawtEventBus *bus;
    gboolean       quit;
} Shared;

struct _ClawtAutomation {
    GObject parent_instance;

    ClawtEventBus      *bus;        /* owned */
    GMainContext       *context;    /* owned */
    ClawtPodActionFunc  action;
    gpointer            user_data;
    gchar              *module_dir;

    Shared     *shared;     /* NULL until a load found something to run */
    GThread    *thread;
    gulong      bus_handler;

    GPtrArray  *problems;   /* gchar* */
    gboolean    running;
};

G_DEFINE_FINAL_TYPE(ClawtAutomation, clawt_automation, G_TYPE_OBJECT)

static void
pod_file_free(gpointer data)
{
    PodFile *file = data;

    g_free(file->name);
    g_free(file->text);
    g_free(file);
}

static Shared *
shared_ref(Shared *shared)
{
    g_atomic_ref_count_inc(&shared->refs);

    return shared;
}

static void
shared_unref(gpointer data)
{
    Shared *shared = data;

    if (!g_atomic_ref_count_dec(&shared->refs))
        return;

    g_queue_clear_full(&shared->events, (GDestroyNotify)clawt_event_free);
    g_clear_pointer(&shared->delivery, g_source_unref);
    g_clear_pointer(&shared->daemon_context, g_main_context_unref);
    g_clear_pointer(&shared->context, g_main_context_unref);
    g_clear_pointer(&shared->files, g_ptr_array_unref);
    g_clear_pointer(&shared->problems, g_ptr_array_unref);
    g_clear_pointer(&shared->pods, g_ptr_array_unref);
    g_clear_pointer(&shared->module_dirs, g_strfreev);
    g_clear_error(&shared->error);
    g_free(shared->directory);
    g_mutex_clear(&shared->lock);
    g_cond_clear(&shared->cond);
    g_free(shared);
}

/* ── An action, from a pod to the daemon ─────────────────────────── */

typedef struct {
    gatomicrefcount refs;
    Shared     *shared;     /* owned */
    gchar      *action;
    GHashTable *params;     /* owned; read by the daemon's side only */

    /* Under the shared lock. */
    gboolean    done;
    gboolean    ok;
    GHashTable *result;
    GError     *error;
} Call;

static void
call_unref(gpointer data)
{
    Call *call = data;

    if (!g_atomic_ref_count_dec(&call->refs))
        return;

    g_clear_pointer(&call->params, g_hash_table_unref);
    g_clear_pointer(&call->result, g_hash_table_unref);
    g_clear_error(&call->error);
    g_free(call->action);
    shared_unref(call->shared);
    g_free(call);
}

/* On the daemon's loop, where the agents and tasks it changes are used. */
static gboolean
run_call(gpointer data)
{
    Call *call = data;
    Shared *shared = call->shared;
    GHashTable *result = NULL;
    GError *error = NULL;
    gboolean closed;
    gboolean ok;

    g_mutex_lock(&shared->lock);
    closed = shared->closed;
    g_mutex_unlock(&shared->lock);

    /* Closed from this thread, so @user_data is there until we return. */
    if (closed)
        return G_SOURCE_REMOVE;

    ok = shared->action(call->action, call->params, &result,
                        shared->user_data, &error);

    g_mutex_lock(&shared->lock);
    call->ok = ok;
    call->result = result;
    call->error = error;
    call->done = TRUE;
    g_cond_broadcast(&shared->cond);
    g_mutex_unlock(&shared->lock);

    return G_SOURCE_REMOVE;
}

/* The module's action, on the pods' thread: asked of the daemon's. */
static gboolean
carry_out(const gchar *action, GHashTable *params, GHashTable **out_result,
          gpointer user_data, GError **error)
{
    Shared *shared = user_data;
    GSource *source;
    Call *call;
    gboolean ok = FALSE;

    call = g_new0(Call, 1);
    g_atomic_ref_count_init(&call->refs);
    g_atomic_ref_count_inc(&call->refs);
    call->shared = shared_ref(shared);
    call->action = g_strdup(action);
    call->params = g_hash_table_ref(params);

    source = g_idle_source_new();
    g_source_set_priority(source, G_PRIORITY_DEFAULT);
    g_source_set_callback(source, run_call, call, call_unref);

    g_mutex_lock(&shared->lock);

    if (!shared->closed)
        g_source_attach(source, shared->daemon_context);

    while (!call->done && !shared->closed)
        g_cond_wait(&shared->cond, &shared->lock);

    if (call->done) {
        ok = call->ok;
        *out_result = g_steal_pointer(&call->result);
        if (call->error != NULL)
            g_propagate_error(error, g_steal_pointer(&call->error));
    } else {
        g_set_error_literal(error, CLAWT_ERROR, CLAWT_ERROR_CANCELLED,
                            "the daemon is stopping");
    }

    g_mutex_unlock(&shared->lock);

    /* Given up on: nothing need ever run it. */
    if (!ok)
        g_source_destroy(source);

    g_source_unref(source);
    call_unref(call);

    return ok;
}

/* ── An event, from the daemon to the pods ───────────────────────── */

/*
 * The next event, on the pods' loop.  One a dispatch, and never one
 * inside another: podomation waits for a handler under a nested loop,
 * and a source does not run within itself, so the rest stay queued,
 * where they are counted.
 */
static gboolean
deliver_next(gpointer data)
{
    Shared *shared = data;
    ClawtEvent *event;
    gboolean more;
    gboolean last;

    g_mutex_lock(&shared->lock);
    event = g_queue_pop_head(&shared->events);
    g_mutex_unlock(&shared->lock);

    if (event != NULL) {
        if (shared->bus != NULL)
            clawt_event_bus_publish(shared->bus, event);
        clawt_event_free(event);
    }

    g_mutex_lock(&shared->lock);
    more = !g_queue_is_empty(&shared->events);
    last = shared->closed;

    if (!more) {
        shared->overflowed = FALSE;
        g_clear_pointer(&shared->delivery, g_source_unref);
    }

    g_mutex_unlock(&shared->lock);

    if (more)
        return G_SOURCE_CONTINUE;

    shared->quit = last;

    return G_SOURCE_REMOVE;
}

/* Queues @event, which is taken.  Under the lock. */
static void
post_event(Shared *shared, ClawtEvent *event)
{
    if (shared->finished) {
        clawt_event_free(event);
        return;
    }

    g_queue_push_tail(&shared->events, event);

    if (shared->delivery != NULL)
        return;

    shared->delivery = g_idle_source_new();
    g_source_set_priority(shared->delivery, G_PRIORITY_DEFAULT);
    g_source_set_callback(shared->delivery, deliver_next, shared_ref(shared),
                          shared_unref);
    g_source_attach(shared->delivery, shared->context);
}

static void
on_bus_event(ClawtEventBus *bus, ClawtEvent *event, gpointer user_data)
{
    Shared *shared = user_data;
    gboolean first_lost = FALSE;

    (void)bus;

    if (!clawt_pod_module_hears(event))
        return;

    g_mutex_lock(&shared->lock);

    if (g_queue_get_length(&shared->events) < MAX_WAITING_EVENTS) {
        post_event(shared, clawt_event_copy(event));
    } else {
        first_lost = !shared->overflowed;
        shared->overflowed = TRUE;
    }

    g_mutex_unlock(&shared->lock);

    if (first_lost)
        g_warning("automation: %d events are waiting for the pods, which "
                  "are busy with an earlier one; what happens now is not "
                  "shown to them until they catch up", MAX_WAITING_EVENTS);
}

/* ── The modules a file names ────────────────────────────────────── */

/* What one file, and what it includes, asks for. */
typedef struct {
    GPtrArray  *modules;    /* gchar*: must be a module */
    GPtrArray  *handlers;   /* gchar*: a pod or a module */
    GHashTable *own_pods;   /* names it declares */
    gboolean    sources;    /* it names a script's functions as handlers */
} Wanted;

static void
wanted_clear(Wanted *wanted)
{
    g_clear_pointer(&wanted->modules, g_ptr_array_unref);
    g_clear_pointer(&wanted->handlers, g_ptr_array_unref);
    g_clear_pointer(&wanted->own_pods, g_hash_table_unref);
}

static void
want(GPtrArray *names, const gchar *name)
{
    if (name != NULL && *name != '\0')
        g_ptr_array_add(names, g_strdup(name));
}

static void want_statements(Wanted *wanted, GPtrArray *statements,
                            guint depth);
static void want_text(Wanted *wanted, const gchar *text, guint depth);

static void
want_binding(Wanted *wanted, PodDslBinding *binding, guint depth)
{
    guint i;

    if (binding == NULL)
        return;

    want(wanted->handlers, binding->module_name);

    /* The body is run by a module, and nothing in the file names it. */
    if (binding->handler_bash_code != NULL)
        want(wanted->modules, "bash");
    if (binding->handler_bacon_code != NULL)
        want(wanted->modules, "bacon");
    if (binding->handler_crispy_code != NULL)
        want(wanted->modules, "crispy");

    for (i = 0; binding->pipe_stages != NULL &&
                i < binding->pipe_stages->len; i++) {
        PodDslHandlerRef *stage = g_ptr_array_index(binding->pipe_stages, i);

        want(wanted->handlers, stage->module_name);
    }

    if (binding->handler_parallel != NULL)
        want_statements(wanted, binding->handler_parallel->body_stmts, depth);
    if (binding->handler_sync != NULL)
        want_statements(wanted, binding->handler_sync->body_stmts, depth);
}

/*
 * No `default:`, so a kind of statement podomation adds is a warning
 * here rather than a module nobody loads.
 */
static void
want_statement(Wanted *wanted, PodDslStatement *statement, guint depth)
{
    guint i;

    switch (statement->kind) {
    case POD_DSL_STMT_BINDING:
        want_binding(wanted, statement->binding, depth);
        break;

    case POD_DSL_STMT_CONDITIONAL: {
        PodDslConditional *branch = statement->conditional;

        want_statements(wanted, branch->then_stmts, depth);
        for (i = 0; branch->elif_branches != NULL &&
                    i < branch->elif_branches->len; i++) {
            PodDslElifBranch *elif =
                g_ptr_array_index(branch->elif_branches, i);

            want_statements(wanted, elif->stmts, depth);
        }
        want_statements(wanted, branch->else_stmts, depth);
        break;
    }

    case POD_DSL_STMT_RETRY:
        want_statements(wanted, statement->retry_block->body_stmts, depth);
        want_binding(wanted, statement->retry_block->on_failure, depth);
        break;

    case POD_DSL_STMT_PARALLEL:
        want_statements(wanted, statement->parallel_block->body_stmts, depth);
        break;

    case POD_DSL_STMT_SYNC:
        want_statements(wanted, statement->sync_block->body_stmts, depth);
        break;

    case POD_DSL_STMT_SEQUENTIAL:
        want_statements(wanted, statement->sequential_block->body_stmts,
                        depth);
        break;

    case POD_DSL_STMT_FOREACH:
        want_statements(wanted, statement->foreach_block->body_stmts, depth);
        break;

    case POD_DSL_STMT_SWITCH: {
        GPtrArray *cases = statement->switch_block->cases;

        for (i = 0; cases != NULL && i < cases->len; i++) {
            PodDslSwitchCase *one = g_ptr_array_index(cases, i);

            want_statements(wanted, one->body_stmts, depth);
        }
        break;
    }

    case POD_DSL_STMT_TRY:
        want_statements(wanted, statement->try_block->body_stmts, depth);
        want_statements(wanted, statement->try_block->error_stmts, depth);
        break;

    case POD_DSL_STMT_FUNC_DECL:
        want_statements(wanted, statement->func_decl->body_stmts, depth);
        break;

    case POD_DSL_STMT_CONFIG:
        want(wanted->modules, statement->config_stmt->module_name);
        break;

    case POD_DSL_STMT_INCLUDE: {
        /* Read the way podomation will; what it cannot, it says so of. */
        g_autofree gchar *text = NULL;

        if (depth < MAX_INCLUDE_DEPTH &&
            g_file_get_contents(statement->include_stmt->path, &text, NULL,
                                NULL))
            want_text(wanted, text, depth + 1);
        break;
    }

    case POD_DSL_STMT_CRISPY_SOURCE:
        wanted->sources = TRUE;
        want(wanted->modules, "crispy");
        break;
    case POD_DSL_STMT_CRISPY_INCLUDE:
        want(wanted->modules, "crispy");
        break;
    case POD_DSL_STMT_BASH_SOURCE:
        wanted->sources = TRUE;
        want(wanted->modules, "bash");
        break;
    case POD_DSL_STMT_BASH_INCLUDE:
        want(wanted->modules, "bash");
        break;
    case POD_DSL_STMT_BACON_SOURCE:
        wanted->sources = TRUE;
        want(wanted->modules, "bacon");
        break;
    case POD_DSL_STMT_BACON_INCLUDE:
        want(wanted->modules, "bacon");
        break;

    case POD_DSL_STMT_VAR_DECL:
    case POD_DSL_STMT_WAIT:
    case POD_DSL_STMT_BREAK:
    case POD_DSL_STMT_CONTINUE:
    case POD_DSL_STMT_FUNC_CALL:
    case POD_DSL_STMT_RETURN:
        break;
    }
}

static void
want_statements(Wanted *wanted, GPtrArray *statements, guint depth)
{
    guint i;

    for (i = 0; statements != NULL && i < statements->len; i++)
        want_statement(wanted, g_ptr_array_index(statements, i), depth);
}

/* A text that does not parse wants nothing: the engine says why not. */
static void
want_text(Wanted *wanted, const gchar *text, guint depth)
{
    g_autoptr(PodDslParser) parser = pod_dsl_parser_new();
    PodDslProgram *program = pod_dsl_parser_parse(parser, text, NULL);
    GHashTableIter iter;
    gpointer value;
    guint i;

    if (program == NULL)
        return;

    for (i = 0; i < program->pod_decls->len; i++) {
        PodDslPodDecl *pod = g_ptr_array_index(program->pod_decls, i);

        want(wanted->modules, pod->module_name);
        g_hash_table_add(wanted->own_pods, g_strdup(pod->pod_name));
    }

    for (i = 0; i < program->bindings->len; i++)
        want_binding(wanted, g_ptr_array_index(program->bindings, i), depth);

    want_statements(wanted, program->statements, depth);

    for (i = 0; i < program->config_stmts->len; i++) {
        PodDslConfigStmt *config =
            g_ptr_array_index(program->config_stmts, i);

        want(wanted->modules, config->module_name);
    }

    if (program->func_decls != NULL) {
        g_hash_table_iter_init(&iter, program->func_decls);
        while (g_hash_table_iter_next(&iter, NULL, &value))
            want_statements(wanted, ((PodDslFuncDecl *)value)->body_stmts,
                            depth);
    }

    pod_dsl_program_free(program);
}

/*
 * The file @name is in.  A name in a pod file is one word, with "_"
 * where a few of the files have "-".
 */
static gchar *
find_module(Shared *shared, const gchar *name)
{
    g_autofree gchar *dashed = g_strdelimit(g_strdup(name), "_", '-');
    guint i;

    for (i = 0; shared->module_dirs[i] != NULL; i++) {
        const gchar *spellings[2];
        guint s;

        spellings[0] = name;
        spellings[1] = dashed;

        for (s = 0; s < G_N_ELEMENTS(spellings); s++) {
            g_autofree gchar *path = g_strdup_printf(
                "%s/libpod-module-%s.so", shared->module_dirs[i],
                spellings[s]);

            if (g_file_test(path, G_FILE_TEST_IS_REGULAR))
                return g_steal_pointer(&path);
        }
    }

    return NULL;
}

/* Has @engine know @name, loading its module when it is not there yet. */
static gboolean
load_module(Shared *shared, const gchar *name, GError **error)
{
    PodModuleManager *manager = pod_engine_get_module_manager(shared->engine);
    g_autofree gchar *path = NULL;
    PodModule *module;

    if (pod_module_manager_get_module(manager, name) != NULL)
        return TRUE;

    path = find_module(shared, name);

    if (path == NULL) {
        g_autofree gchar *tried = g_strjoinv(", ", shared->module_dirs);

        g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_NOT_FOUND,
                    "it uses '%s', which is no pod and no module here: "
                    "there is no libpod-module-%s.so in %s. Run `make "
                    "pod-modules`, or point daemon.pod_module_dir at the "
                    "directory the modules are in", name, name, tried);
        return FALSE;
    }

    module = pod_module_manager_load_module(manager, path, error);

    if (module == NULL)
        return FALSE;

    if (g_strcmp0(pod_module_get_name(module), name) != 0) {
        g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_NOT_FOUND,
                    "it uses '%s', and the module in %s calls itself '%s'",
                    name, path, pod_module_get_name(module));
        return FALSE;
    }

    /* As podomation's own program does before it reads a pod. */
    pod_module_configure(module, pod_engine_get_config(shared->engine));

    return TRUE;
}

/*
 * Loads what @file uses, and nothing else: a module is a shared object
 * that opens devices and connections, and most fleets use one or none.
 *
 * podomation refuses a name it does not know in some places and only
 * warns, at the moment it should have acted, in others -- a body in bash
 * or bacon, a call inside a block.  Such a file was counted as loaded
 * and did nothing.  Every name is answered for here instead.
 */
static gboolean
load_modules_for(Shared *shared, PodFile *file, GError **error)
{
    PodModuleManager *manager = pod_engine_get_module_manager(shared->engine);
    Wanted wanted = { NULL, NULL, NULL, FALSE };
    gboolean ok = TRUE;
    guint i;

    wanted.modules = g_ptr_array_new_with_free_func(g_free);
    wanted.handlers = g_ptr_array_new_with_free_func(g_free);
    wanted.own_pods = g_hash_table_new_full(g_str_hash, g_str_equal, g_free,
                                            NULL);
    want_text(&wanted, file->text, 0);

    for (i = 0; ok && i < wanted.modules->len; i++)
        ok = load_module(shared, g_ptr_array_index(wanted.modules, i), error);

    for (i = 0; ok && i < wanted.handlers->len; i++) {
        const gchar *name = g_ptr_array_index(wanted.handlers, i);
        g_autoptr(GError) local = NULL;

        if (g_hash_table_contains(wanted.own_pods, name) ||
            pod_engine_get_pod(shared->engine, name) != NULL ||
            pod_module_manager_get_module(manager, name) != NULL)
            continue;

        if (load_module(shared, name, &local))
            continue;

        /* It may be a script's, by the name `source ... as` gave it. */
        if (wanted.sources)
            continue;

        g_propagate_error(error, g_steal_pointer(&local));
        ok = FALSE;
    }

    wanted_clear(&wanted);

    return ok;
}

/* ── The pods' thread ────────────────────────────────────────────── */

/* An engine that has read no pod file, in place of any there was. */
static void
fresh_engine(Shared *shared)
{
    ClawtPodModule *module;

    g_clear_object(&shared->engine);
    shared->engine = pod_engine_new();

    /*
     * Said, though it is this thread's default as well: an engine on a
     * context nobody iterates loads its pods, lists them, and never
     * fires.
     */
    pod_engine_set_main_context(shared->engine, shared->context);

    /*
     * Registered, not loaded.  podomation lets an embedding application
     * hand it an already-instantiated module, which is exactly what this
     * is: there is no .so to find, and the module needs a live event bus
     * and a callback into a running daemon that a .so could never have.
     *
     * The manager takes the reference on success, so this must not be a
     * g_autoptr -- both would own the one reference.
     */
    module = clawt_pod_module_new(shared->bus, carry_out, shared);
    clawt_pod_module_set_immediate(module);

    if (!pod_module_manager_register(
            pod_engine_get_module_manager(shared->engine),
            POD_MODULE(module))) {
        g_warning("automation: the clawtilla module could not be "
                  "registered; no pod will be able to see the fleet");
        g_object_unref(module);
    }
}

/*
 * Reads every file into the engine, dropping each one that is refused.
 *
 * podomation adds a file's pods and bindings as it meets them, and one
 * it refuses at the third line keeps the first two: a file reported as
 * disabled went on running in part.  Nothing takes them out again, so an
 * engine that has refused a file is replaced, and the rest are read into
 * the new one -- where a file that relied on the refused one is refused
 * in its turn.
 */
static void
read_pods(Shared *shared, GPtrArray *problems)
{
    guint i = 0;

    fresh_engine(shared);

    while (i < shared->files->len) {
        PodFile *file = g_ptr_array_index(shared->files, i);
        g_autoptr(GError) error = NULL;

        if (load_modules_for(shared, file, &error) &&
            pod_engine_parse_dsl(shared->engine, file->text, &error)) {
            i++;
            continue;
        }

        /*
         * One bad file disables that file and nothing else.  A fleet
         * whose automation silently all went away is worse than one that
         * lost a line of it loudly, and the message names the file so
         * somebody can find it.
         */
        g_ptr_array_add(problems,
                        g_strdup_printf("%s: %s", file->name,
                                        error->message));
        g_warning("automation: %s/%s could not be read: %s",
                  shared->directory, file->name, error->message);
        g_ptr_array_remove_index(shared->files, i);
        fresh_engine(shared);
        i = 0;
    }
}

/* Reads and starts the pods, and leaves word of how it went. */
static gboolean
start_pods(Shared *shared)
{
    g_autoptr(GPtrArray) problems = g_ptr_array_new_with_free_func(g_free);
    g_autoptr(GError) error = NULL;
    GPtrArray *pods;
    gboolean ok;
    guint i;

    read_pods(shared, problems);

    /*
     * Embedded, because the daemon owns the process.  pod_engine_start()
     * installs signal handlers, which in a process that already has them
     * is two programs fighting over SIGTERM.
     */
    ok = pod_engine_start_embedded(shared->engine, &error);

    if (ok)
        g_message("automation: %u pod file%s loaded from %s",
                  shared->files->len, shared->files->len == 1 ? "" : "s",
                  shared->directory);
    else
        g_warning("automation: the pods did not start: %s", error->message);

    pods = pod_engine_get_pods(shared->engine);

    g_mutex_lock(&shared->lock);

    for (i = 0; i < problems->len; i++)
        g_ptr_array_add(shared->problems,
                        g_strdup(g_ptr_array_index(problems, i)));
    for (i = 0; pods != NULL && i < pods->len; i++)
        g_ptr_array_add(shared->pods, g_strdup(pod_pod_get_name(
                                          g_ptr_array_index(pods, i))));

    shared->error = g_steal_pointer(&error);
    shared->loaded = TRUE;
    g_cond_broadcast(&shared->cond);
    g_mutex_unlock(&shared->lock);

    return ok && shared->files->len > 0;
}

static gpointer
pods_thread(gpointer data)
{
    Shared *shared = data;
    guint spun;

    g_main_context_push_thread_default(shared->context);
    shared->bus = clawt_event_bus_new(1);

    if (start_pods(shared)) {
        while (!shared->quit)
            g_main_context_iteration(shared->context, TRUE);
    }

    pod_engine_stop(shared->engine);
    g_clear_object(&shared->engine);
    g_clear_object(&shared->bus);

    /* What a module queued on its way out, but never for ever. */
    for (spun = 0; spun < 1000 &&
                   g_main_context_iteration(shared->context, FALSE); spun++)
        ;

    g_main_context_pop_thread_default(shared->context);

    g_mutex_lock(&shared->lock);
    shared->finished = TRUE;
    g_queue_clear_full(&shared->events, (GDestroyNotify)clawt_event_free);
    if (shared->delivery != NULL) {
        g_source_destroy(shared->delivery);
        g_clear_pointer(&shared->delivery, g_source_unref);
    }
    g_cond_broadcast(&shared->cond);
    g_mutex_unlock(&shared->lock);

    shared_unref(shared);

    return NULL;
}

/*
 * Waits for @flag, one of @shared's, for at most @seconds.  Returns
 * whether it was set.
 */
static gboolean
wait_for(Shared *shared, gboolean *flag, gint seconds)
{
    gint64 until = g_get_monotonic_time() +
                   (gint64)seconds * G_USEC_PER_SEC;
    gboolean set;

    g_mutex_lock(&shared->lock);
    while (!*flag && g_cond_wait_until(&shared->cond, &shared->lock, until))
        ;
    set = *flag;
    g_mutex_unlock(&shared->lock);

    return set;
}

/* ── The object ──────────────────────────────────────────────────── */

static void
clawt_automation_finalize(GObject *object)
{
    ClawtAutomation *self = CLAWT_AUTOMATION(object);

    clawt_automation_stop(self);

    g_clear_pointer(&self->shared, shared_unref);
    g_clear_object(&self->bus);
    g_clear_pointer(&self->context, g_main_context_unref);
    g_clear_pointer(&self->problems, g_ptr_array_unref);
    g_free(self->module_dir);

    G_OBJECT_CLASS(clawt_automation_parent_class)->finalize(object);
}

static void
clawt_automation_class_init(ClawtAutomationClass *klass)
{
    G_OBJECT_CLASS(klass)->finalize = clawt_automation_finalize;
}

static void
clawt_automation_init(ClawtAutomation *self)
{
    self->problems = g_ptr_array_new_with_free_func(g_free);
}

ClawtAutomation *
clawt_automation_new(ClawtEventBus      *bus,
                     GMainContext       *context,
                     ClawtPodActionFunc  action,
                     gpointer            user_data)
{
    ClawtAutomation *self = g_object_new(CLAWT_TYPE_AUTOMATION, NULL);

    g_set_object(&self->bus, bus);
    self->context = (context != NULL) ? g_main_context_ref(context)
                                      : g_main_context_ref_thread_default();
    self->action = action;
    self->user_data = user_data;

    return self;
}

void
clawt_automation_set_module_dir(ClawtAutomation *self, const gchar *module_dir)
{
    g_return_if_fail(CLAWT_IS_AUTOMATION(self));

    g_free(self->module_dir);
    self->module_dir = g_strdup(module_dir);
}

/*
 * Whether what @info describes could have been written by somebody other
 * than the person the daemon runs as.  A pod file is a program: whoever
 * can write one runs what they like in the daemon.
 */
static gboolean
somebody_elses(const struct stat *info, const gchar *what, GError **error)
{
    if (info->st_uid != geteuid() && info->st_uid != 0) {
        g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_PERMISSION_DENIED,
                    "%s belongs to another user (uid %u), and a pod file is "
                    "code the daemon runs; it is not read until it is yours",
                    what, (guint)info->st_uid);
        return TRUE;
    }

    if ((info->st_mode & S_IWOTH) != 0) {
        g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_PERMISSION_DENIED,
                    "everybody on this machine may write to %s, and a pod "
                    "file is code the daemon runs; it is not read until "
                    "`chmod o-w` takes that away", what);
        return TRUE;
    }

    return FALSE;
}

/* The text of the pod file at @path, judged on the file that is read. */
static gchar *
read_pod_file(const gchar *path, GError **error)
{
    g_autoptr(GIOChannel) channel = NULL;
    struct stat info;
    gchar *text = NULL;
    gint fd = open(path, O_RDONLY | O_CLOEXEC | O_NONBLOCK);

    if (fd < 0 || fstat(fd, &info) != 0) {
        gint saved = errno;

        if (fd >= 0)
            close(fd);
        g_set_error_literal(error, G_FILE_ERROR,
                            g_file_error_from_errno(saved),
                            g_strerror(saved));
        return NULL;
    }

    channel = g_io_channel_unix_new(fd);
    g_io_channel_set_close_on_unref(channel, TRUE);

    if (!S_ISREG(info.st_mode)) {
        g_set_error_literal(error, CLAWT_ERROR, CLAWT_ERROR_INVALID_ARGUMENT,
                            "it is not a file");
        return NULL;
    }

    if (somebody_elses(&info, "it", error))
        return NULL;

    if (g_io_channel_set_encoding(channel, NULL, error) !=
            G_IO_STATUS_NORMAL ||
        g_io_channel_read_to_end(channel, &text, NULL, error) !=
            G_IO_STATUS_NORMAL)
        return NULL;

    return text;
}

static gint
by_name(gconstpointer a, gconstpointer b)
{
    return strcmp(*(const gchar *const *)a, *(const gchar *const *)b);
}

/* The names of the pod files in @directory, sorted; NULL on an error. */
static GPtrArray *
pod_file_names(const gchar *directory, GError **error)
{
    g_autoptr(GPtrArray) names = g_ptr_array_new_with_free_func(g_free);
    g_autoptr(GDir) dir = g_dir_open(directory, 0, error);
    const gchar *name;

    if (dir == NULL)
        return NULL;

    while ((name = g_dir_read_name(dir)) != NULL) {
        if (g_str_has_suffix(name, ".pod"))
            g_ptr_array_add(names, g_strdup(name));
    }

    /* A file may use a pod of one before it, so before means something. */
    g_ptr_array_sort(names, by_name);

    return (GPtrArray *)g_steal_pointer(&names);
}

/* Takes over what the thread has to say of the load, once it is said. */
static void
take_report(ClawtAutomation *self)
{
    guint i;

    if (self->shared == NULL)
        return;

    g_mutex_lock(&self->shared->lock);

    for (i = 0; i < self->shared->problems->len; i++)
        g_ptr_array_add(self->problems,
                        g_strdup(g_ptr_array_index(self->shared->problems,
                                                   i)));
    g_ptr_array_set_size(self->shared->problems, 0);

    g_mutex_unlock(&self->shared->lock);
}

/* Starts the thread that reads @files, which are taken, and runs them. */
static void
start_thread(ClawtAutomation *self, GPtrArray *files, const gchar *directory)
{
    Shared *shared = g_new0(Shared, 1);

    g_atomic_ref_count_init(&shared->refs);
    g_mutex_init(&shared->lock);
    g_cond_init(&shared->cond);
    g_queue_init(&shared->events);
    shared->daemon_context = g_main_context_ref(self->context);
    shared->context = g_main_context_new();
    shared->action = self->action;
    shared->user_data = self->user_data;
    shared->files = files;
    shared->directory = g_strdup(directory);
    shared->module_dirs = clawt_pod_module_search_path(self->module_dir);
    shared->problems = g_ptr_array_new_with_free_func(g_free);
    shared->pods = g_ptr_array_new_with_free_func(g_free);

    self->shared = shared;

    /* From here on, so nothing is missed while the pods are being read. */
    if (self->bus != NULL)
        self->bus_handler = g_signal_connect(self->bus, "event",
                                             G_CALLBACK(on_bus_event),
                                             shared);

    self->thread = g_thread_new("clawt-pods", pods_thread,
                                shared_ref(shared));
}

gboolean
clawt_automation_load(ClawtAutomation *self, const gchar *directory,
                      GError **error)
{
    g_autoptr(GPtrArray) files = NULL;
    g_autoptr(GPtrArray) names = NULL;
    struct stat info;
    guint i;

    g_return_val_if_fail(CLAWT_IS_AUTOMATION(self), FALSE);

    /*
     * One load per object, said here rather than left to podomation.
     *
     * pod_engine_start_embedded() refuses an engine that is already
     * running, with "Engine is not in IDLE state (current: 1)" -- a
     * sentence naming nothing a reader of clawtilla's log has a word
     * for, arriving under the "automation:" prefix as though a pod file
     * were at fault.  The daemon never reaches it because
     * release_components() drops the whole #ClawtAutomation and the next
     * clawt_daemon_start() builds a new one.
     *
     * Refused *before* the problems array is cleared: a second call that
     * cannot succeed must not take the first call's report with it, and
     * clearing first is what it used to do.
     */
    if (self->running || self->shared != NULL) {
        g_set_error_literal(error, CLAWT_ERROR, CLAWT_ERROR_NOT_SUPPORTED,
                            "the automation engine is already running; a "
                            "ClawtAutomation loads once, and reloading "
                            "means building a new one");
        return FALSE;
    }

    g_ptr_array_set_size(self->problems, 0);

    if (directory == NULL)
        return TRUE;

    /*
     * A missing directory is not a failure.  Most fleets have no
     * automation, and creating the directory to hold nothing would be a
     * file appearing in somebody's home for a feature they never used.
     */
    if (!g_file_test(directory, G_FILE_TEST_IS_DIR))
        return TRUE;

    names = pod_file_names(directory, error);

    if (names == NULL)
        return FALSE;

    if (names->len == 0)
        return TRUE;

    if (stat(directory, &info) == 0 &&
        somebody_elses(&info, directory, error))
        return FALSE;

    files = g_ptr_array_new_with_free_func(pod_file_free);

    for (i = 0; i < names->len; i++) {
        const gchar *name = g_ptr_array_index(names, i);
        g_autofree gchar *path = g_build_filename(directory, name, NULL);
        g_autoptr(GError) file_error = NULL;
        gchar *text = read_pod_file(path, &file_error);
        PodFile *file;

        if (text == NULL) {
            g_ptr_array_add(self->problems,
                            g_strdup_printf("%s: %s", name,
                                            file_error->message));
            g_warning("automation: %s was not read: %s", path,
                      file_error->message);
            continue;
        }

        file = g_new0(PodFile, 1);
        file->name = g_strdup(name);
        file->text = text;
        g_ptr_array_add(files, file);
    }

    self->running = TRUE;

    if (files->len == 0)
        return TRUE;

    start_thread(self, (GPtrArray *)g_steal_pointer(&files), directory);

    /*
     * For the report, and not for longer than a start should take: a
     * module may open a connection as it comes up.  The pods run when
     * they are ready either way.
     */
    if (!wait_for(self->shared, &self->shared->loaded, LOAD_WAIT_SECONDS)) {
        g_warning("automation: the pods in %s are not up after %d seconds; "
                  "the daemon goes on without waiting for them", directory,
                  LOAD_WAIT_SECONDS);
        return TRUE;
    }

    take_report(self);

    if (self->shared->error != NULL) {
        g_propagate_error(error, g_error_copy(self->shared->error));
        return FALSE;
    }

    return TRUE;
}

void
clawt_automation_stop(ClawtAutomation *self)
{
    Shared *shared;

    g_return_if_fail(CLAWT_IS_AUTOMATION(self));

    self->running = FALSE;
    shared = self->shared;

    if (shared == NULL || self->thread == NULL)
        return;

    if (self->bus_handler != 0) {
        g_signal_handler_disconnect(self->bus, self->bus_handler);
        self->bus_handler = 0;
    }

    /*
     * Closed first, which answers a pod that is waiting for an action:
     * this thread is the one that would have carried it out.  What was
     * still queued is not shown to anybody now, but for the one event
     * that says why -- the daemon publishes it to its clients last of
     * all, when no pod is left to hear it.
     */
    g_mutex_lock(&shared->lock);
    shared->closed = TRUE;
    g_queue_clear_full(&shared->events, (GDestroyNotify)clawt_event_free);
    post_event(shared, clawt_event_new("daemon.stopped", NULL));
    g_cond_broadcast(&shared->cond);
    g_mutex_unlock(&shared->lock);

    if (wait_for(shared, &shared->finished, STOP_WAIT_SECONDS)) {
        g_thread_join(g_steal_pointer(&self->thread));
        return;
    }

    /* Its engine is its own, so it can finish, or not, by itself. */
    g_warning("automation: a pod's handler has not returned after %d "
              "seconds; it is left behind", STOP_WAIT_SECONDS);
    g_thread_unref(g_steal_pointer(&self->thread));
}

GStrv
clawt_automation_list_pods(ClawtAutomation *self)
{
    g_autoptr(GPtrArray) names = NULL;
    guint i;

    g_return_val_if_fail(CLAWT_IS_AUTOMATION(self), NULL);

    names = g_ptr_array_new();

    if (self->shared != NULL) {
        g_mutex_lock(&self->shared->lock);
        for (i = 0; i < self->shared->pods->len; i++)
            g_ptr_array_add(names, g_strdup(g_ptr_array_index(
                                       self->shared->pods, i)));
        g_mutex_unlock(&self->shared->lock);
    }

    g_ptr_array_add(names, NULL);

    return (GStrv)g_ptr_array_free(g_steal_pointer(&names), FALSE);
}

GPtrArray *
clawt_automation_get_problems(ClawtAutomation *self)
{
    g_return_val_if_fail(CLAWT_IS_AUTOMATION(self), NULL);

    /* A load that took longer than the start waited for has more to say. */
    take_report(self);

    return self->problems;
}
