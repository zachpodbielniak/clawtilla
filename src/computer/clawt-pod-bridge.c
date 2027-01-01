/*
 * clawt-pod-bridge.c - Talking to podomation's modules
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 */

#include "clawtilla.h"
#include "clawt-store-writer.h"
#include "computer/clawt-pod-bridge-private.h"
#include "computer/clawt-pod-bridge.h"

#include <podomation.h>
#include <gmodule.h>

struct _ClawtPodBridge {
    GObject parent_instance;

    GStrv         search_path;

    /*
     * "name" or "name@uri" -> PodModule* (owned).  Under @silence_lock:
     * every computer's lifecycle and exec runs on a worker of its own and
     * comes through here.  An instance is never replaced, and a caller
     * holds a reference while it uses one (dup_module()).
     */
    GHashTable   *modules;

    /* Where ::module-event is emitted: the context the bridge was made on. */
    GMainContext *context;

    /*
     * The container module's request timeout: how long a podman socket
     * may stay silent before a read fails (podomation 1.1.4, VENTURE
     * #764).  @request_timeout is the bound when no exec is running;
     * @execs holds, per instance key, the deadline of each exec running
     * there (a GArray of guint, 0 for none), which raises it while they
     * run.  Both under @silence_lock, which also serialises configuring
     * the module.
     */
    GMutex        silence_lock;
    guint         request_timeout;
    GHashTable   *execs;

    /*
     * Held from looking for a module to having it in @modules, so two
     * calls that both find it missing do not both load it.  Computers
     * call in from their own workers, and the loser's instance -- an
     * event source already started -- was replaced in the table with its
     * connection open and a reader still using it.  @modules itself is
     * read and changed under @silence_lock, which is never held across a
     * load: a module that is slow to reach its backend holds up only
     * other loads, not calls to what is loaded.  Recursive, so a
     * ::module-event handler that loads another module on this thread
     * can take it again.  The event is not emitted while the lock is
     * held: its hand-back is a source (clawt_store_writer_return), so
     * the signal runs after start() returns and the module is already
     * in the table (VENTURE #1153).
     */
    GRecMutex     load_lock;
};

G_DEFINE_FINAL_TYPE(ClawtPodBridge, clawt_pod_bridge, G_TYPE_OBJECT)

enum {
    SIGNAL_MODULE_EVENT,
    N_SIGNALS
};

static guint signals[N_SIGNALS];

/*
 * What an event source's handler needs to reach the bridge: a weak
 * reference, because a module's stream thread can outlive the bridge
 * (another reference to the module, a thread mid-emission at finalize),
 * and an event arriving then has nowhere to go and is dropped.
 */
typedef struct {
    GWeakRef      bridge;
    GMainContext *context;
    gchar        *module;
    gchar        *connection;
} EventRelay;

/* One event on its way from a module's thread to the bridge's context. */
typedef struct {
    ClawtPodBridge *bridge;
    gchar          *module;
    gchar          *connection;
    gchar          *event;
    GVariant       *data;
} EventDelivery;

static void
event_relay_free(gpointer data, GClosure *closure)
{
    EventRelay *relay = data;

    (void)closure;

    g_weak_ref_clear(&relay->bridge);
    g_main_context_unref(relay->context);
    g_free(relay->module);
    g_free(relay->connection);
    g_free(relay);
}

static void
event_delivery_free(gpointer data)
{
    EventDelivery *delivery = data;

    g_object_unref(delivery->bridge);
    g_free(delivery->module);
    g_free(delivery->connection);
    g_free(delivery->event);
    g_variant_unref(delivery->data);
    g_free(delivery);
}

/* On the bridge's context: the signal, at last. */
static gboolean
deliver_event(gpointer data)
{
    EventDelivery *delivery = data;

    g_signal_emit(delivery->bridge, signals[SIGNAL_MODULE_EVENT], 0,
                  delivery->module, delivery->connection, delivery->event,
                  delivery->data);

    return G_SOURCE_REMOVE;
}

/*
 * A module's PodEventSource::event-fired, on whatever thread its stream
 * runs -- the container module emits from its own -- so handed to the
 * bridge's context rather than emitted here, where a handler touching
 * the daemon would race its main loop.  Always a source: invoke runs
 * the signal on this thread when start() owns the context, before the
 * module is in the table (VENTURE #1153).
 */
static void
on_event_fired(PodEventSource *source,
               const gchar    *event_name,
               GVariant       *event_data,
               gpointer        user_data)
{
    EventRelay *relay = user_data;
    EventDelivery *delivery;
    ClawtPodBridge *bridge;

    (void)source;

    bridge = g_weak_ref_get(&relay->bridge);

    if (bridge == NULL || event_name == NULL)
        return;

    delivery = g_new0(EventDelivery, 1);
    delivery->bridge = bridge;
    delivery->module = g_strdup(relay->module);
    delivery->connection = g_strdup(relay->connection);
    delivery->event = g_strdup(event_name);
    delivery->data = (event_data != NULL)
        ? g_variant_ref_sink(event_data)
        : g_variant_ref_sink(g_variant_new("a{sv}", NULL));

    clawt_store_writer_return(relay->context, deliver_event, delivery,
                              event_delivery_free);
}

/*
 * Where the binary that is running lives.
 *
 * Used so an uninstalled clawtilla finds the modules the build just
 * produced.  Returns NULL when /proc is not available, which only costs
 * that one entry in the search path.
 */
static gchar *
executable_dir(void)
{
    g_autofree gchar *exe = g_file_read_link("/proc/self/exe", NULL);

    if (exe == NULL)
        return NULL;

    return g_path_get_dirname(exe);
}

/*
 * Builds the list of directories a module is looked for in, best first.
 *
 * There was one directory before, fixed at compile time to the install
 * prefix, and a comment claiming it was the build tree.  It was not, so
 * `container` and `vm_virtmanager` were missing for anyone running
 * straight out of a checkout -- which is everyone, until the first
 * `make install`.
 */
static GStrv
default_search_path(void)
{
    g_autoptr(GPtrArray) dirs = g_ptr_array_new_with_free_func(g_free);
    const gchar *env_path = g_getenv("CLAWT_POD_MODULE_DIR");
    g_autofree gchar *exe_dir = NULL;

    /* An override has to be able to win, so it goes first. */
    if (env_path != NULL) {
        g_auto(GStrv) parts = g_strsplit(env_path, ":", -1);
        gsize i;

        for (i = 0; parts[i] != NULL; i++) {
            if (*parts[i] != '\0')
                g_ptr_array_add(dirs, clawt_expand_path(parts[i]));
        }
    }

    exe_dir = executable_dir();

    if (exe_dir != NULL) {
        g_ptr_array_add(dirs, g_build_filename(exe_dir, "pod-modules", NULL));

        /*
         * Where libreclaw itself drops them.  Worth trying because a
         * checkout that has built libreclaw but not staged the modules
         * still has a complete set sitting right there.
         */
        g_ptr_array_add(dirs, g_build_filename(exe_dir, "modules", NULL));
    }

    g_ptr_array_add(dirs, g_strdup(CLAWT_POD_MODULE_DIR));
    g_ptr_array_add(dirs, NULL);

    return (GStrv)g_ptr_array_free(g_steal_pointer(&dirs), FALSE);
}

GStrv
clawt_pod_module_search_path(const gchar *module_dir)
{
    GStrv only;

    if (module_dir == NULL)
        return default_search_path();

    /*
     * Named explicitly, so it is the only place looked at.  A caller
     * that says where the modules are is answered literally rather
     * than quietly succeeding from somewhere else -- that is what
     * makes the setting testable and its failure legible.
     */
    only = g_new0(gchar *, 2);
    only[0] = clawt_expand_path(module_dir);

    return only;
}

ClawtPodBridge *
clawt_pod_bridge_new(const gchar *module_dir)
{
    ClawtPodBridge *self = g_object_new(CLAWT_TYPE_POD_BRIDGE, NULL);

    /* ::module-event is emitted where the bridge was made: the daemon's loop. */
    self->context = g_main_context_ref_thread_default();

    self->search_path = clawt_pod_module_search_path(module_dir);

    return self;
}

const gchar * const *
clawt_pod_bridge_get_search_path(ClawtPodBridge *self)
{
    g_return_val_if_fail(CLAWT_IS_POD_BRIDGE(self), NULL);

    return (const gchar * const *)self->search_path;
}

/* Returns the first directory that holds the module, or NULL. */
static gchar *
find_module(ClawtPodBridge *self, const gchar *module_name)
{
    gsize i;

    for (i = 0; self->search_path[i] != NULL; i++) {
        g_autofree gchar *path = g_strdup_printf(
            "%s/libpod-module-%s.so", self->search_path[i], module_name);

        if (g_file_test(path, G_FILE_TEST_EXISTS))
            return g_steal_pointer(&path);
    }

    return NULL;
}

/*
 * The cache key.
 *
 * A module instance carries its connection, so two agents pointed at
 * different podman sockets need two instances -- sharing one meant the
 * second agent silently talked to the first one's daemon.
 */
static gchar *
instance_key(const gchar *module_name, const gchar *connection_uri)
{
    if (connection_uri == NULL || *connection_uri == '\0')
        return g_strdup(module_name);

    return g_strdup_printf("%s@%s", module_name, connection_uri);
}

/* ── The container module's silence bound ──────────────────────────── */

/*
 * podomation 1.1.4 (VENTURE #764) fails an exec whose command writes
 * nothing for the module's request_timeout_seconds -- 60 by default --
 * with "may still be running".  Before, the timeout was taken for the end
 * of the output and reported as success, so the old behaviour was wrong;
 * but the new one fails every command that is quiet for a minute: a
 * build, a `sleep`, a test suite that prints at the end, each well inside
 * the deadline its caller gave.  podomation offers no per-exec timeout,
 * only the module-wide one, which it reads when it opens each request's
 * connection.  So for as long as an exec runs, the module's bound is
 * raised to cover that exec's own deadline (the longest of those running
 * on the instance, or none when one has no deadline) and put back after.
 * The caller's deadline still ends the wait; this only keeps the module
 * from ending it earlier.
 */

/* Seconds past an exec's own deadline, so that deadline speaks first. */
#define EXEC_SILENCE_SLACK_SECONDS (5)

/* Whether @module_name has a request timeout to set: only `container`. */
static gboolean
has_request_timeout(const gchar *module_name)
{
    return g_strcmp0(module_name, "container") == 0;
}

/*
 * Sets @module's request timeout through its configure vfunc, the only
 * door podomation offers.  configure() also applies the socket, the
 * named connection and the reconnect settings it is given, so those are
 * given as the module already has them (and the socket and connection as
 * NULL, which it skips): a fresh PodConfig names /run/podman/podman.sock
 * and would move the instance off the connection it was loaded for.
 */
static void
apply_request_timeout(PodModule *module, guint seconds)
{
    g_autoptr(PodConfig) config = pod_config_new();
    PodContainerConfig *container = &config->modules.container;
    guint delay = 0;
    guint reconnects = 0;

    g_object_get(module, "reconnect-delay-ms", &delay,
                 "max-reconnects", &reconnects, NULL);

    g_clear_pointer(&container->socket_path, g_free);
    g_clear_pointer(&container->default_connection, g_free);
    container->reconnect_delay_ms = (gint)MIN(delay, (guint)G_MAXINT);
    container->max_reconnects = (gint)MIN(reconnects, (guint)G_MAXINT);
    container->request_timeout_seconds = (gint)MIN(seconds, (guint)G_MAXINT);

    pod_module_configure(module, config);
}

/*
 * The bound @key's instance should have now, and sets it.  Called with
 * @silence_lock held.  0 is "wait for ever", to podomation as here.
 */
static void
silence_refresh_locked(ClawtPodBridge *self, const gchar *key)
{
    PodModule *module = g_hash_table_lookup(self->modules, key);
    GArray *running = g_hash_table_lookup(self->execs, key);
    guint seconds = self->request_timeout;
    guint i;

    if (module == NULL)
        return;

    for (i = 0; running != NULL && i < running->len; i++) {
        guint deadline = g_array_index(running, guint, i);

        if (deadline == 0 || seconds == 0) {
            seconds = 0;
            break;
        }

        if (deadline > G_MAXUINT - EXEC_SILENCE_SLACK_SECONDS)
            deadline = G_MAXUINT - EXEC_SILENCE_SLACK_SECONDS;

        seconds = MAX(seconds, deadline + EXEC_SILENCE_SLACK_SECONDS);
    }

    apply_request_timeout(module, seconds);
}

/* An exec with @deadline (0: none) begins on @module_name/@connection_uri. */
static void
silence_exec_begin(ClawtPodBridge *self,
                   const gchar    *module_name,
                   const gchar    *connection_uri,
                   guint           deadline)
{
    g_autofree gchar *key = NULL;
    GArray *running;

    if (!has_request_timeout(module_name))
        return;

    key = instance_key(module_name, connection_uri);

    g_mutex_lock(&self->silence_lock);

    running = g_hash_table_lookup(self->execs, key);
    if (running == NULL) {
        running = g_array_new(FALSE, FALSE, sizeof(guint));
        g_hash_table_insert(self->execs, g_strdup(key), running);
    }
    g_array_append_val(running, deadline);

    silence_refresh_locked(self, key);

    g_mutex_unlock(&self->silence_lock);
}

/*
 * ...and has ended.  Lowering the bound cannot cut short another exec
 * still running: podomation reads it when a request's connection opens,
 * and every exec still running opened its own before this.
 */
static void
silence_exec_end(ClawtPodBridge *self,
                 const gchar    *module_name,
                 const gchar    *connection_uri,
                 guint           deadline)
{
    g_autofree gchar *key = NULL;
    GArray *running;
    guint i;

    if (!has_request_timeout(module_name))
        return;

    key = instance_key(module_name, connection_uri);

    g_mutex_lock(&self->silence_lock);

    running = g_hash_table_lookup(self->execs, key);
    for (i = 0; running != NULL && i < running->len; i++) {
        if (g_array_index(running, guint, i) == deadline) {
            g_array_remove_index_fast(running, i);
            break;
        }
    }

    silence_refresh_locked(self, key);

    g_mutex_unlock(&self->silence_lock);
}

/* The loaded instance with a reference for the caller, or %NULL. */
static PodModule *
dup_module(ClawtPodBridge *self, const gchar *key)
{
    PodModule *module;

    g_mutex_lock(&self->silence_lock);
    module = g_hash_table_lookup(self->modules, key);
    if (module != NULL)
        g_object_ref(module);
    g_mutex_unlock(&self->silence_lock);

    return module;
}

gboolean
clawt_pod_bridge_load_module(ClawtPodBridge  *self,
                             const gchar     *module_name,
                             GError         **error)
{
    return clawt_pod_bridge_load_module_for(self, module_name, NULL, error);
}

gboolean
clawt_pod_bridge_load_module_for(ClawtPodBridge  *self,
                                 const gchar     *module_name,
                                 const gchar     *connection_uri,
                                 GError         **error)
{
    g_autofree gchar *path = NULL;
    g_autofree gchar *key = NULL;
    g_autoptr(GRecMutexLocker) loading = NULL;
    GModule *module;
    GType (*register_func)(void);
    gpointer symbol = NULL;
    PodModule *instance;
    GType module_type;

    g_return_val_if_fail(CLAWT_IS_POD_BRIDGE(self), FALSE);
    g_return_val_if_fail(module_name != NULL, FALSE);

    key = instance_key(module_name, connection_uri);

    /*
     * Asked before the lock as well as under it, so that a module which is
     * loaded never waits for another that is slow to reach its backend.
     */
    if (clawt_pod_bridge_has_module_for(self, module_name, connection_uri))
        return TRUE;

    loading = g_rec_mutex_locker_new(&self->load_lock);

    if (clawt_pod_bridge_has_module_for(self, module_name, connection_uri))
        return TRUE;

    path = find_module(self, module_name);

    if (path == NULL) {
        /*
         * Names every directory tried.  The old message named one and
         * read as if that were the only place it could be, which sent
         * people off to create a system directory when staging the
         * build tree or setting CLAWT_POD_MODULE_DIR was the answer.
         */
        g_autofree gchar *tried = g_strjoinv(", ", self->search_path);

        g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_NOT_SUPPORTED,
                    "this computer backend needs podomation's '%s' module, "
                    "and there is no libpod-module-%s.so in any of: %s. "
                    "Build it with `make -C deps/libreclaw pod-modules`, or "
                    "point daemon.pod_module_dir at an existing set.",
                    module_name, module_name, tried);
        return FALSE;
    }

    module = g_module_open(path, G_MODULE_BIND_LAZY);
    if (module == NULL) {
        g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_NOT_SUPPORTED,
                    "could not load %s: %s", path, g_module_error());
        return FALSE;
    }

    if (!g_module_symbol(module, "pod_module_register", &symbol) ||
        symbol == NULL) {
        g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_NOT_SUPPORTED,
                    "%s does not export pod_module_register", path);
        g_module_close(module);
        return FALSE;
    }

    register_func = symbol;
    module_type = register_func();

    if (!g_type_is_a(module_type, POD_TYPE_MODULE)) {
        g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_NOT_SUPPORTED,
                    "%s did not register a podomation module", path);
        g_module_close(module);
        return FALSE;
    }

    /*
     * Resident, because the GTypes it registered outlive any point at which
     * we might unload it -- and unloading a module whose types are still
     * referenced crashes at the next type lookup.
     */
    g_module_make_resident(module);

    {
        /*
         * The class has to be referenced before its properties can be
         * looked up -- g_type_class_peek() returns NULL until somebody
         * does, and the first instance of this type is created below.
         *
         * Checked rather than passed blind: g_object_new() warns loudly
         * about a property a module does not have.
         *
         * The two modules clawtilla uses do not agree on the name.
         * `container` calls it connection-uri and `vm_virtmanager` calls
         * it uri, and looking for only the first meant every VM was
         * created against vm_virtmanager's default of qemu:///system --
         * which an unprivileged user cannot reach, whatever
         * computer.vm.uri said.
         */
        static const gchar *const uri_properties[] = {
            "connection-uri", "uri", NULL
        };
        GObjectClass *klass = g_type_class_ref(module_type);
        const gchar *uri_property = NULL;
        gsize i;

        if (connection_uri != NULL && *connection_uri != '\0') {
            for (i = 0; uri_properties[i] != NULL; i++) {
                if (g_object_class_find_property(klass,
                                                 uri_properties[i]) != NULL) {
                    uri_property = uri_properties[i];
                    break;
                }
            }
        }

        instance = uri_property != NULL
                   ? g_object_new(module_type,
                                  uri_property, connection_uri, NULL)
                   : g_object_new(module_type, NULL);

        g_type_class_unref(klass);
    }

    /*
     * A module that is an event source opens its connection when it is
     * started, not when it is constructed.  vm_virtmanager is one, so
     * without this it holds a URI and no connection, and every action on
     * it fails with "not connected to libvirt" -- including the
     * define_xml that creates the domain, which is why a VM agent could
     * not be provisioned at all.
     *
     * Failure to start is failure to load: a module that cannot reach its
     * backend answers every call with the same unhelpful refusal, and
     * saying so here names the URI that could not be reached.
     */
    if (POD_IS_EVENT_SOURCE(instance)) {
        g_autoptr(GError) start_error = NULL;
        EventRelay *relay = g_new0(EventRelay, 1);

        /*
         * Connected before the start, so nothing the stream says between
         * the two is lost; see ::module-event.
         */
        g_weak_ref_init(&relay->bridge, self);
        relay->context = g_main_context_ref(self->context);
        relay->module = g_strdup(module_name);
        relay->connection = g_strdup(connection_uri);
        g_signal_connect_data(instance, "event-fired",
                              G_CALLBACK(on_event_fired), relay,
                              event_relay_free, 0);

        if (!pod_event_source_start(POD_EVENT_SOURCE(instance),
                                    g_main_context_get_thread_default(),
                                    &start_error)) {
            g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_NOT_SUPPORTED,
                        "the podomation '%s' module could not reach %s: %s",
                        module_name,
                        connection_uri != NULL ? connection_uri
                                               : "its default backend",
                        start_error->message);
            g_object_unref(instance);
            return FALSE;
        }
    }

    /*
     * Inserted under the silence lock and given its bound at once, so an
     * exec that began before the module was loaded -- call_for() loads
     * lazily -- has it raised for its own request too.
     *
     * Only one load happens at a time (load_lock), so nothing has taken
     * the key meanwhile.  The silence lock is not held across the load:
     * that connects, and every call already running needs it.
     */
    g_mutex_lock(&self->silence_lock);
    g_hash_table_insert(self->modules, g_strdup(key), instance);
    if (has_request_timeout(module_name))
        silence_refresh_locked(self, key);
    g_mutex_unlock(&self->silence_lock);

    return TRUE;
}

gboolean
clawt_pod_bridge_has_module(ClawtPodBridge *self, const gchar *module_name)
{
    return clawt_pod_bridge_has_module_for(self, module_name, NULL);
}

gboolean
clawt_pod_bridge_has_module_for(ClawtPodBridge *self,
                                const gchar    *module_name,
                                const gchar    *connection_uri)
{
    g_autofree gchar *key = NULL;
    g_autoptr(PodModule) module = NULL;

    g_return_val_if_fail(CLAWT_IS_POD_BRIDGE(self), FALSE);

    key = instance_key(module_name, connection_uri);
    module = dup_module(self, key);

    return module != NULL;
}

/*
 * podomation speaks GVariant dictionaries.  Converting at this boundary
 * keeps every caller in ordinary C types rather than spreading GVariant
 * building across the computer backends.
 */
GVariant *
clawt_pod_bridge_params_to_variant(GHashTable *params)
{
    GVariantBuilder builder;
    GHashTableIter iter;
    gpointer key;
    gpointer value;

    g_variant_builder_init(&builder, G_VARIANT_TYPE("a{sv}"));

    if (params != NULL) {
        g_hash_table_iter_init(&iter, params);
        while (g_hash_table_iter_next(&iter, &key, &value)) {
            if (value == NULL)
                continue;

            g_variant_builder_add(&builder, "{sv}", (const gchar *)key,
                                  clawt_variant_new_string_lossy(value));
        }
    }

    return g_variant_builder_end(&builder);
}

static GHashTable *
variant_to_result(GVariant *variant)
{
    GHashTable *out = g_hash_table_new_full(g_str_hash, g_str_equal,
                                            g_free, g_free);
    GVariantIter iter;
    gchar *key;
    GVariant *value;

    if (variant == NULL ||
        !g_variant_is_of_type(variant, G_VARIANT_TYPE("a{sv}")))
        return out;

    g_variant_iter_init(&iter, variant);
    while (g_variant_iter_next(&iter, "{sv}", &key, &value)) {
        g_autofree gchar *text = NULL;

        if (g_variant_is_of_type(value, G_VARIANT_TYPE_STRING))
            text = g_variant_dup_string(value, NULL);
        else
            text = g_variant_print(value, FALSE);

        g_hash_table_insert(out, key, g_steal_pointer(&text));
        g_variant_unref(value);
    }

    return out;
}

/*
 * A module call with a deadline clawtilla owns.
 *
 * A pod handler runs to completion and offers none to pass down, so the
 * bound has to be held on this side.  That was previously written down
 * in two backends as a reason not to have one at all, which left
 * `timeout` accepted and ignored on both: an agent planned around a
 * deadline that would never arrive, and a command that hung hung for the
 * life of the daemon.  A parameter that is documented, defaulted and
 * then dropped is worse than one that is absent.
 *
 * It lives here rather than in either backend because both need it and
 * a wait built around a mutex is exactly the thing that must not be
 * written twice -- the second copy differs once, in the case nobody
 * looked at.
 *
 * Shape copied from the host backend, which has been bounding its wait
 * this way all along: the work goes to a thread and the wait runs on a
 * private context, so the timeout source is attached to the loop that is
 * actually running.  g_timeout_add_seconds() would attach to the default
 * context, which this loop is not, and the deadline would never fire --
 * the trap the host backend's own comment records.
 */
typedef struct {
    gint          refs;
    GMutex        lock;
    GMainLoop    *loop;      /* cleared once nobody is waiting */
    ClawtPodBridge *bridge;
    gchar        *connection;
    gchar        *module;
    gchar        *action;
    GHashTable   *params;
    gboolean      keep_answer; /* a failed command's exit_code is its answer */
    gboolean      exec;        /* raise the module's silence bound to timeout */
    guint         timeout;
    GHashTable   *result;
    GError       *error;
} ExecWait;

static GHashTable *call_for(ClawtPodBridge *self, const gchar *module_name,
                            const gchar *connection_uri, const gchar *action,
                            GHashTable *params, gboolean keep_answer,
                            GError **error);

static ExecWait *
exec_wait_ref(ExecWait *wait)
{
    g_atomic_int_inc(&wait->refs);
    return wait;
}

static void
exec_wait_unref(ExecWait *wait)
{
    if (!g_atomic_int_dec_and_test(&wait->refs))
        return;

    g_clear_pointer(&wait->result, g_hash_table_unref);
    g_clear_pointer(&wait->params, g_hash_table_unref);
    g_clear_error(&wait->error);
    g_clear_object(&wait->bridge);
    g_free(wait->action);
    g_free(wait->module);
    g_free(wait->connection);
    g_mutex_clear(&wait->lock);
    g_free(wait);
}

/*
 * The blocking call, on a thread of its own.
 *
 * It finishes whether or not anybody is still waiting -- podman has been
 * asked to run the command and there is no way to unask it -- so the
 * result is stored under the lock and the loop is quit only if it is
 * still there.  Quitting a loop the waiter has already left is what would
 * turn a timeout into a crash.
 */
static gpointer
exec_wait_thread(gpointer data)
{
    ExecWait *wait = data;
    GHashTable *result;
    g_autoptr(GError) error = NULL;

    if (wait->exec)
        silence_exec_begin(wait->bridge, wait->module, wait->connection,
                           wait->timeout);

    result = call_for(wait->bridge, wait->module, wait->connection,
                      wait->action, wait->params, wait->keep_answer, &error);

    /* When the module call returns, not when the caller stopped waiting. */
    if (wait->exec)
        silence_exec_end(wait->bridge, wait->module, wait->connection,
                         wait->timeout);

    g_mutex_lock(&wait->lock);

    wait->result = result;
    wait->error = g_steal_pointer(&error);

    if (wait->loop != NULL)
        g_main_loop_quit(wait->loop);

    g_mutex_unlock(&wait->lock);

    exec_wait_unref(wait);

    return NULL;
}

static gboolean
on_bounded_call_timeout(gpointer data)
{
    ExecWait *wait = data;

    g_mutex_lock(&wait->lock);

    if (wait->loop != NULL)
        g_main_loop_quit(wait->loop);

    g_mutex_unlock(&wait->lock);

    return G_SOURCE_REMOVE;
}

static GHashTable *
call_bounded(ClawtPodBridge  *self,
             const gchar     *module_name,
             const gchar     *connection_uri,
             const gchar     *action,
             GHashTable      *params,
             guint            timeout_seconds,
             gboolean         keep_answer,
             gboolean         exec,
             GError         **error)
{
    g_autoptr(GMainContext) context = NULL;
    g_autoptr(GMainLoop) loop = NULL;
    GSource *timeout_source = NULL;
    GThread *thread;
    ExecWait *wait;
    GHashTable *result = NULL;

    g_return_val_if_fail(CLAWT_IS_POD_BRIDGE(self), NULL);
    g_return_val_if_fail(params != NULL, NULL);

    /*
     * Zero means the caller wants no deadline, which is the same
     * agreement every other backend keeps.  Straight through, so a
     * deliberate unbounded command costs no thread.
     */
    if (timeout_seconds == 0) {
        if (!exec)
            return call_for(self, module_name, connection_uri, action,
                            params, keep_answer, error);

        silence_exec_begin(self, module_name, connection_uri, 0);
        result = call_for(self, module_name, connection_uri, action, params,
                          keep_answer, error);
        silence_exec_end(self, module_name, connection_uri, 0);

        return result;
    }

    wait = g_new0(ExecWait, 1);
    wait->refs = 1;
    g_mutex_init(&wait->lock);
    wait->bridge = g_object_ref(self);
    wait->module = g_strdup(module_name);
    wait->connection = g_strdup(connection_uri);
    wait->action = g_strdup(action);
    wait->params = g_hash_table_ref(params);
    wait->keep_answer = keep_answer;
    wait->exec = exec;
    wait->timeout = timeout_seconds;

    context = g_main_context_new();
    g_main_context_push_thread_default(context);
    loop = g_main_loop_new(context, FALSE);
    wait->loop = loop;

    timeout_source = g_timeout_source_new_seconds(timeout_seconds);
    g_source_set_callback(timeout_source, on_bounded_call_timeout, wait,
                          NULL);
    g_source_attach(timeout_source, context);

    thread = g_thread_new("pod-bounded-call", exec_wait_thread,
                          exec_wait_ref(wait));
    g_thread_unref(thread);

    g_main_loop_run(loop);

    g_source_destroy(timeout_source);
    g_source_unref(timeout_source);
    g_main_context_pop_thread_default(context);

    g_mutex_lock(&wait->lock);

    /*
     * Cleared before the lock is dropped, so a call that comes back after
     * the deadline finds nothing to quit and simply stores its result for
     * nobody.
     */
    wait->loop = NULL;

    if (wait->result != NULL) {
        result = g_steal_pointer(&wait->result);
    } else if (wait->error != NULL) {
        g_propagate_error(error, g_steal_pointer(&wait->error));
    } else {
        g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_TIMEOUT,
                    "the command did not finish within %u seconds; it may "
                    "still be running in the computer",
                    timeout_seconds);
    }

    g_mutex_unlock(&wait->lock);

    exec_wait_unref(wait);

    return result;
}

GHashTable *
clawt_pod_bridge_call_bounded(ClawtPodBridge  *self,
                              const gchar     *module_name,
                              const gchar     *connection_uri,
                              const gchar     *action,
                              GHashTable      *params,
                              guint            timeout_seconds,
                              GError         **error)
{
    return call_bounded(self, module_name, connection_uri, action, params,
                        timeout_seconds, FALSE, FALSE, error);
}

GHashTable *
clawt_pod_bridge_call_exec(ClawtPodBridge  *self,
                           const gchar     *module_name,
                           const gchar     *connection_uri,
                           const gchar     *action,
                           GHashTable      *params,
                           guint            timeout_seconds,
                           GError         **error)
{
    return call_bounded(self, module_name, connection_uri, action, params,
                        timeout_seconds, FALSE, TRUE, error);
}

void
clawt_pod_bridge_set_request_timeout(ClawtPodBridge *self, guint seconds)
{
    GHashTableIter iter;
    gpointer key;

    g_return_if_fail(CLAWT_IS_POD_BRIDGE(self));

    g_mutex_lock(&self->silence_lock);

    self->request_timeout = seconds;

    /* Every container instance loaded, whatever its connection. */
    g_hash_table_iter_init(&iter, self->modules);
    while (g_hash_table_iter_next(&iter, &key, NULL)) {
        if (g_strcmp0(key, "container") == 0 ||
            g_str_has_prefix(key, "container@"))
            silence_refresh_locked(self, key);
    }

    g_mutex_unlock(&self->silence_lock);
}

guint
clawt_pod_bridge_get_request_timeout(ClawtPodBridge *self)
{
    guint seconds;

    g_return_val_if_fail(CLAWT_IS_POD_BRIDGE(self), 0);

    g_mutex_lock(&self->silence_lock);
    seconds = self->request_timeout;
    g_mutex_unlock(&self->silence_lock);

    return seconds;
}

GHashTable *
clawt_pod_bridge_call_command(ClawtPodBridge  *self,
                              const gchar     *module_name,
                              const gchar     *connection_uri,
                              const gchar     *action,
                              GHashTable      *params,
                              guint            timeout_seconds,
                              GError         **error)
{
    return call_bounded(self, module_name, connection_uri, action, params,
                        timeout_seconds, TRUE, FALSE, error);
}


GHashTable *
clawt_pod_bridge_call(ClawtPodBridge  *self,
                      const gchar     *module_name,
                      const gchar     *action,
                      GHashTable      *params,
                      GError         **error)
{
    return clawt_pod_bridge_call_for(self, module_name, NULL, action, params,
                                     error);
}

GHashTable *
clawt_pod_bridge_call_for(ClawtPodBridge  *self,
                          const gchar     *module_name,
                          const gchar     *connection_uri,
                          const gchar     *action,
                          GHashTable      *params,
                          GError         **error)
{
    return call_for(self, module_name, connection_uri, action, params, FALSE,
                    error);
}

static GHashTable *
call_for(ClawtPodBridge  *self,
         const gchar     *module_name,
         const gchar     *connection_uri,
         const gchar     *action,
         GHashTable      *params,
         gboolean         keep_answer,
         GError         **error)
{
    g_autoptr(PodModule) module = NULL;
    g_autofree gchar *key = NULL;
    g_autoptr(GVariant) variant_params = NULL;
    GVariant *result_variant = NULL;
    GHashTable *result;
    gboolean ok;

    g_return_val_if_fail(CLAWT_IS_POD_BRIDGE(self), NULL);
    g_return_val_if_fail(action != NULL, NULL);

    key = instance_key(module_name, connection_uri);
    module = dup_module(self, key);

    /*
     * Load it if nobody has.  This used to refuse, and the refusal was
     * reached by the most ordinary path there is.
     *
     * The container backend loaded its module in exactly one place --
     * container_provision() -- so start, stop, exec and teardown all
     * depended on a side effect of a function that may never have run
     * in this daemon's lifetime.  Removing a *stopped* agent therefore
     * answered "the podomation 'container' module is not loaded" and
     * left the container on the machine under a name nothing refers to
     * any more.  A daemon restart is enough to reach it, and a podman
     * container outlives the daemon by design, so this was the common
     * case rather than an edge one.
     *
     * Done here rather than at each call site because a new call site
     * cannot forget what it does not have to remember -- the same
     * reason the mount tag and the direct-room id each have one
     * spelling.  load_module_for() is idempotent and takes exactly the
     * arguments this function already holds, so the loaded case costs a
     * hash lookup.
     *
     * A failure to load is reported as itself: it already names every
     * directory searched and what to build, which is a great deal more
     * use than the sentence it replaces.
     */
    if (module == NULL) {
        if (!clawt_pod_bridge_load_module_for(self, module_name,
                                              connection_uri, error))
            return NULL;

        module = dup_module(self, key);
    }

    if (module == NULL) {
        g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_NOT_SUPPORTED,
                    "the podomation '%s' module is not loaded", module_name);
        return NULL;
    }

    if (!POD_IS_EVENT_HANDLER(module)) {
        g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_NOT_SUPPORTED,
                    "the '%s' module handles no actions", module_name);
        return NULL;
    }

    variant_params = g_variant_ref_sink(
        clawt_pod_bridge_params_to_variant(params));

    ok = pod_event_handler_handle_event(POD_EVENT_HANDLER(module), action,
                                        NULL, variant_params,
                                        &result_variant);

    result = variant_to_result(result_variant);

    if (result_variant != NULL)
        g_variant_unref(result_variant);

    /*
     * A module that ran a command says FALSE for any exit but 0 -- and
     * for a command its deadline killed -- and still reports it:
     * stdout, stderr and exit_code.  For a caller that asked for the
     * command's own answer that report *is* the answer, and an error in
     * its place turned `false` in a distrobox, or a deadline the module
     * kept, into "exec failed: no reason given".
     */
    if (!ok && keep_answer && g_hash_table_contains(result, "exit_code"))
        return result;

    if (!ok) {
        const gchar *detail = g_hash_table_lookup(result, "error");

        /*
         * podomation reports failure as a boolean plus an "error" key.
         * Turning that into a GError here means the backends above never
         * have to remember to look for it.
         */
        g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_COMPUTER_PROVISION,
                    "%s %s failed: %s", module_name, action,
                    detail != NULL ? detail : "no reason given");

        g_hash_table_unref(result);
        return NULL;
    }

    return result;
}

const gchar *
clawt_pod_bridge_get_module_dir(ClawtPodBridge *self)
{
    g_return_val_if_fail(CLAWT_IS_POD_BRIDGE(self), NULL);

    return (self->search_path != NULL) ? self->search_path[0] : NULL;
}

static void
clawt_pod_bridge_finalize(GObject *object)
{
    ClawtPodBridge *self = CLAWT_POD_BRIDGE(object);

    g_clear_pointer(&self->modules, g_hash_table_unref);
    g_clear_pointer(&self->execs, g_hash_table_unref);
    g_mutex_clear(&self->silence_lock);
    g_rec_mutex_clear(&self->load_lock);
    g_clear_pointer(&self->search_path, g_strfreev);
    g_clear_pointer(&self->context, g_main_context_unref);

    G_OBJECT_CLASS(clawt_pod_bridge_parent_class)->finalize(object);
}

static void
clawt_pod_bridge_class_init(ClawtPodBridgeClass *klass)
{
    G_OBJECT_CLASS(klass)->finalize = clawt_pod_bridge_finalize;

    /**
     * ClawtPodBridge::module-event:
     * @self: the bridge
     * @module: the module that fired it, e.g. "container"
     * @connection: (nullable): the connection that module instance was
     *   loaded for
     * @event: podomation's event name, e.g. "on_oom" or "on_die"
     * @data: the event's fields, an a{sv} (for a container event:
     *   container_id, container_name, image, action, status, message)
     *
     * An event from a loaded module that is an event source, emitted on
     * the main context the bridge was made on whatever thread the module
     * saw it on. How the daemon hears that podman OOM-killed an agent's
     * container.
     */
    signals[SIGNAL_MODULE_EVENT] =
        g_signal_new("module-event", G_TYPE_FROM_CLASS(klass),
                     G_SIGNAL_RUN_LAST, 0, NULL, NULL, NULL,
                     G_TYPE_NONE, 4, G_TYPE_STRING, G_TYPE_STRING,
                     G_TYPE_STRING, G_TYPE_VARIANT);
}

static void
clawt_pod_bridge_init(ClawtPodBridge *self)
{
    self->modules = g_hash_table_new_full(g_str_hash, g_str_equal,
                                          g_free, g_object_unref);
    self->execs = g_hash_table_new_full(g_str_hash, g_str_equal, g_free,
                                        (GDestroyNotify)g_array_unref);
    g_mutex_init(&self->silence_lock);
    g_rec_mutex_init(&self->load_lock);
    self->request_timeout = CLAWT_POD_REQUEST_TIMEOUT_DEFAULT;
}
