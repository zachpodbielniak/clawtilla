/*
 * daemon-computer.c - The client surface: computer.*
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 */

#include "clawtilla.h"

#include <glib/gstdio.h>
#include <string.h>

#include "core/clawt-daemon.h"
#include "core/clawt-daemon-private.h"

const gchar *
clawt_daemon_container_recreate_note(ClawtAgent *agent)
{
    ClawtComputer *computer;

    computer = (agent != NULL) ? clawt_agent_get_computer(agent) : NULL;

    if (computer == NULL || !CLAWT_IS_CONTAINER_COMPUTER(computer))
        return NULL;

    return clawt_container_computer_get_last_recreate(
        CLAWT_CONTAINER_COMPUTER(computer));
}

GStrv
clawt_daemon_container_recreate_notes(ClawtDaemon *self)
{
    g_autoptr(GPtrArray) notes = NULL;
    g_autoptr(GHashTable) seen = NULL;
    GPtrArray *agents;
    guint i;

    g_return_val_if_fail(CLAWT_IS_DAEMON(self), NULL);

    agents = (self->agents != NULL) ? clawt_agent_manager_list(self->agents)
                                    : NULL;
    notes = g_ptr_array_new_with_free_func(g_free);

    /*
     * A shared machine is on every one of its agents, and was recreated
     * once: said once, under the first agent on it.
     */
    seen = g_hash_table_new(g_direct_hash, g_direct_equal);

    for (i = 0; agents != NULL && i < agents->len; i++) {
        ClawtAgent *agent = g_ptr_array_index(agents, i);
        ClawtComputer *computer = clawt_agent_get_computer(agent);
        const gchar *note = clawt_daemon_container_recreate_note(agent);

        if (note == NULL || !g_hash_table_add(seen, computer))
            continue;

        g_ptr_array_add(notes, g_strdup_printf(
            "agent %s: %s. Anything installed inside it was lost",
            clawt_agent_get_id(agent), note));
    }

    if (notes->len == 0)
        return NULL;

    g_ptr_array_add(notes, NULL);

    return (GStrv)g_ptr_array_free(g_steal_pointer(&notes), FALSE);
}

/*
 * The answer to computer.desktop: how to reach the agent's VM desktop,
 * and which of its tools the agent may use.
 *
 * Its own function so it can be given twice over -- straight away, and
 * from on_desktop_first_use() once a VM that starts on first use is up.
 */
static JsonNode *
computer_desktop_reply(ClawtDaemon *self, JsonNode *request,
                       const gchar *agent_id)
{
    g_autoptr(JsonBuilder) builder = json_builder_new();
    ClawtAgent *agent = (agent_id != NULL)
                        ? clawt_agent_manager_get(self->agents, agent_id)
                        : NULL;
    ClawtComputer *computer = (agent != NULL)
                              ? clawt_agent_get_computer(agent) : NULL;
    ClawtAgentConfig *agent_config = (agent != NULL)
                                     ? clawt_agent_get_config(agent)
                                     : NULL;
    g_autoptr(ClawtDesktop) built = NULL;
    ClawtDesktop *desktop = NULL;
    g_auto(GStrv) argv = NULL;
    g_auto(GStrv) tools = NULL;
    gsize i;

    if (agent == NULL)
        return clawt_ipc_error_new(request, CLAWT_ERROR_NOT_FOUND,
                                   "there is no such agent");

    /*
     * A display computer on gowl (0.51.0): the relay talks to the private
     * compositor's MCP socket through gowl's own stdio bridge, and the
     * tools are filtered by the display's grants -- looking always,
     * acting with allow_input, recording never.
     *
     * spawn and signal_client never either, whatever
     * computer.display.allow_spawn says.  The compositor is not in the
     * agent's box, so a program it starts is not either; the grant is on
     * by default and is about clawtilla_display_launch, which starts the
     * app under the agent's own confinement.
     */
    if (computer != NULL && CLAWT_IS_DISPLAY_COMPUTER(computer)) {
        ClawtDisplayServer *server = clawt_display_computer_get_server(
            CLAWT_DISPLAY_COMPUTER(computer));
        g_autoptr(GError) start_error = NULL;
        g_autoptr(ClawtDesktop) gowl = NULL;
        g_autofree gchar *bridge = NULL;
        const gchar *socket_path;

        if (!clawt_display_server_is_running(server) &&
            !clawt_computer_ensure_started(computer, &start_error))
            return clawt_ipc_error_new(request, CLAWT_ERROR_AGENT_STATE,
                                       start_error->message);
        if (clawt_display_server_get_backend(server) !=
                CLAWT_DISPLAY_BACKEND_GOWL)
            return clawt_ipc_error_new(
                request, CLAWT_ERROR_NOT_SUPPORTED,
                "that agent's display is an X server, not gowl, so there are "
                "no compositor tools to relay; the clawtilla_display_* tools "
                "cover it");

        socket_path = clawt_display_server_get_mcp_socket(server);
        bridge = g_find_program_in_path("gowl-mcp");
        if (bridge == NULL)
            return clawt_ipc_error_new(
                request, CLAWT_ERROR_NOT_FOUND,
                "gowl-mcp is not installed, so gowl's own tools cannot be "
                "relayed; the clawtilla_display_* tools still work");

        gowl = clawt_desktop_new(CLAWT_DESKTOP_BACKEND_GOWL, socket_path);
        clawt_desktop_set_allow_input(
            gowl, clawt_agent_config_get_boolean(
                      agent_config, "computer.display.allow_input"));
        clawt_desktop_set_allow_spawn(gowl, FALSE);
        clawt_desktop_set_allow_recording(gowl, FALSE);
        tools = clawt_desktop_get_tool_names(gowl);

        json_builder_begin_object(builder);
        json_builder_set_member_name(builder, "backend");
        json_builder_add_string_value(builder, "gowl");
        json_builder_set_member_name(builder, "argv");
        json_builder_begin_array(builder);
        json_builder_add_string_value(builder, bridge);
        json_builder_add_string_value(builder, "--socket");
        json_builder_add_string_value(builder, socket_path);
        json_builder_end_array(builder);
        json_builder_set_member_name(builder, "tools");
        json_builder_begin_array(builder);
        for (i = 0; tools != NULL && tools[i] != NULL; i++)
            json_builder_add_string_value(builder, tools[i]);
        json_builder_end_array(builder);
        json_builder_end_object(builder);

        return clawt_ipc_response_new(request,
                                      json_builder_get_root(builder));
    }

    /*
     * The attached desktop when there is one, and otherwise one built
     * from the config.
     *
     * An agent only gets a ClawtDesktop when it is started, so a
     * stopped agent with the grant plainly set was told it "has no
     * desktop; set computer.desktop.enabled" -- naming the key that
     * was already true. The policy is a pure function of the config,
     * so it can be answered without the agent running.
     */
    desktop = clawt_agent_get_desktop(agent);

    if (desktop == NULL) {
        built = clawt_computer_factory_create_desktop(agent_config);
        desktop = built;
    }

    if (desktop == NULL)
        return clawt_ipc_error_new(request, CLAWT_ERROR_NOT_FOUND,
                                   "that agent has no desktop; set "
                                   "computer.desktop.enabled");

    if (clawt_agent_config_get_enum(agent_config, "computer.type") !=
        CLAWT_COMPUTER_VM)
        return clawt_ipc_error_new(request, CLAWT_ERROR_NOT_SUPPORTED,
                                   "that agent's desktop is not in a "
                                   "VM, so there is nothing to relay "
                                   "to");

    /*
     * Configured for a VM but without one built means the agent is
     * not running, which is a different thing from being misconfigured
     * and deserves saying so.
     */
    if (computer == NULL ||
        clawt_computer_get_computer_type(computer) != CLAWT_COMPUTER_VM)
        return clawt_ipc_error_new(request, CLAWT_ERROR_AGENT_STATE,
                                   "that agent is not running, so its "
                                   "VM has no address yet. Start the "
                                   "agent first.");

    /*
     * Built here rather than written into the agent's .mcp.json,
     * because the port that reaches the guest is chosen when the VM
     * is provisioned -- which is after the workspace files are
     * written, and again after anybody edits the config. A command
     * line captured at render time would name a port nothing is
     * listening on.
     */
    argv = clawt_vm_computer_build_desktop_argv(CLAWT_VM_COMPUTER(computer));

    if (argv == NULL)
        return clawt_ipc_error_new(
            request, CLAWT_ERROR_COMPUTER_EXEC,
            "nothing reaches that agent's VM yet: it may not be "
            "running, or no port is forwarded to it. Start the agent "
            "and try again.");

    tools = clawt_desktop_get_tool_names(desktop);

    json_builder_begin_object(builder);
    json_builder_set_member_name(builder, "backend");
    json_builder_add_string_value(
        builder, clawt_enum_to_nick(CLAWT_TYPE_DESKTOP_BACKEND,
                                    clawt_desktop_resolve_backend(desktop,
                                                                  NULL)));

    json_builder_set_member_name(builder, "argv");
    json_builder_begin_array(builder);
    for (i = 0; argv[i] != NULL; i++)
        json_builder_add_string_value(builder, argv[i]);
    json_builder_end_array(builder);

    /*
     * The permitted tools travel with the command, so the relay does
     * not need its own copy of the policy -- and so an agent whose
     * allow_input was turned off stops being able to click the moment
     * the daemon is reloaded, rather than whenever its MCP client is
     * next restarted.
     */
    json_builder_set_member_name(builder, "tools");
    json_builder_begin_array(builder);
    for (i = 0; tools != NULL && tools[i] != NULL; i++)
        json_builder_add_string_value(builder, tools[i]);
    json_builder_end_array(builder);
    json_builder_end_object(builder);

    return clawt_ipc_response_new(request, json_builder_get_root(builder));
}

/*
 * A desktop request that had to start the VM first.
 *
 * The computer is held for the length of the start, as the lifecycle
 * verbs hold it, so an agent removed in the meantime does not leave the
 * worker with a computer nobody owns.
 */
typedef struct {
    ClawtDaemon       *daemon;
    ClawtIpcPending   *pending;
    ClawtComputer     *computer;
    gchar             *agent_id;
} DesktopJob;

static void
desktop_job_free(DesktopJob *job)
{
    g_clear_object(&job->daemon);
    g_clear_object(&job->computer);
    g_free(job->agent_id);
    g_free(job);
}

static void
on_desktop_first_use(GObject *source, GAsyncResult *result,
                     gpointer user_data)
{
    DesktopJob *job = user_data;
    JsonNode *request = clawt_ipc_pending_get_request(job->pending);
    g_autoptr(GError) error = NULL;
    JsonNode *reply;

    if (!clawt_computer_lifecycle_finish(CLAWT_COMPUTER(source), result,
                                         &error)) {
        g_autofree gchar *detail = g_strdup_printf(
            "%s's VM starts on first use, and it did not start for its "
            "desktop: %s", job->agent_id, error->message);

        reply = clawt_ipc_error_new(request, error->code, detail);
    } else {
        reply = computer_desktop_reply(job->daemon, request, job->agent_id);
    }

    /* The machine moved, whichever way it went: every client redraws it. */
    clawt_event_bus_emit(job->daemon->bus, "agent.changed", job->agent_id);
    clawt_ipc_pending_respond(job->pending, reply);
    job->pending = NULL;
    desktop_job_free(job);
}

/* ── computer.copy ──────────────────────────────────────────────── */

/*
 * One copy, done on a worker and answered later.  It ran on the main
 * context: an ssh computer's sftp held every client for its whole
 * transfer, and a host copy read the whole file into memory first
 * (VENTURE #876).
 */
typedef struct {
    ClawtIpcPending *pending;
    ClawtComputer   *computer;   /* NULL for an exchange copy */
    gboolean         put;        /* to the agent, else from it */
    gchar           *host_path;  /* this machine's side */
    gchar           *agent_path; /* the agent's side, or the resolved
                                  * exchange path on this machine */
    ClawtExchange   *exchange;   /* set for an exchange copy */
    gchar           *agent_id;
    gboolean         into_dir;   /* the agent's side ended in '/' */
} CopyJob;

static void
copy_job_free(gpointer data)
{
    CopyJob *job = data;

    g_clear_object(&job->computer);
    g_clear_object(&job->exchange);
    g_free(job->host_path);
    g_free(job->agent_path);
    g_free(job->agent_id);
    g_free(job);
}

static void
copy_thread(GTask        *task,
            gpointer      source,
            gpointer      data,
            GCancellable *cancellable)
{
    CopyJob *job = data;
    GError *error = NULL;
    gboolean ok;

    (void)source;
    (void)cancellable;

    /*
     * An agent that has never started has no drop-box yet; made here, on
     * the worker, since preparing also applies the exchange's size cap.
     */
    if (job->exchange != NULL &&
        !clawt_exchange_prepare(job->exchange, job->agent_id, &error)) {
        g_task_return_error(task, error);
        return;
    }

    /* "dir/" names a directory, never a file to create by that name. */
    if (job->into_dir &&
        !g_file_test(job->put ? job->agent_path : job->host_path,
                     G_FILE_TEST_IS_DIR)) {
        g_task_return_new_error(task, CLAWT_ERROR, CLAWT_ERROR_NOT_FOUND,
                                "%s is not a directory",
                                job->put ? job->agent_path : job->host_path);
        return;
    }

    if (job->computer == NULL)
        ok = job->put ? clawt_copy_file(job->host_path, job->agent_path,
                                        &error)
                      : clawt_copy_file(job->agent_path, job->host_path,
                                        &error);
    else if (job->put)
        ok = clawt_computer_put_file(job->computer, job->host_path,
                                     job->agent_path, &error);
    else
        ok = clawt_computer_get_file(job->computer, job->agent_path,
                                     job->host_path, &error);

    if (!ok)
        g_task_return_error(task, error);
    else
        g_task_return_boolean(task, TRUE);
}

static void
on_copied(GObject      *source,
          GAsyncResult *result,
          gpointer      user_data)
{
    ClawtIpcPending *pending = user_data;
    JsonNode *request = clawt_ipc_pending_get_request(pending);
    g_autoptr(GError) error = NULL;
    JsonNode *reply;

    (void)source;

    if (!g_task_propagate_boolean(G_TASK(result), &error))
        reply = clawt_ipc_error_new(request, error->code, error->message);
    else
        reply = clawt_ipc_response_new(request, NULL);

    clawt_ipc_pending_respond(pending, reply);
}

/*
 * Exactly one side may name an agent.  Copying between two agents
 * would need a temporary file on the host and a policy about who owns
 * it; the exchange directory already solves that case, and saying so is
 * better than half-implementing it.
 *
 * A path in the exchange is copied on this machine, through the
 * exchange's own rule -- which says an agent may write to shared/ and
 * its own directory and nowhere else -- whatever the agent's computer
 * is.  That is the documented use (`cp notes.org
 * researcher:/mnt/clawtilla/exchange/researcher/`), and it failed on
 * every container, VM and distrobox agent, none of which can receive a
 * file: the exchange is a mount of a host directory, so no computer is
 * needed to reach it.
 */
static JsonNode *
computer_copy_begin(ClawtDaemon *self,
                    JsonNode    *request,
                    JsonObject  *payload)
{
    const gchar *src = clawt_ipc_payload_string(payload, "src");
    const gchar *dst = clawt_ipc_payload_string(payload, "dst");
    g_auto(GStrv) src_parts = NULL;
    g_auto(GStrv) dst_parts = NULL;
    g_autoptr(GError) error = NULL;
    g_autoptr(GTask) task = NULL;
    CopyJob *job;
    GStrv agent_side;
    gboolean put;

    if (src == NULL || dst == NULL)
        return clawt_ipc_error_new(request, CLAWT_ERROR_INVALID_ARGUMENT,
                                   "src and dst are both required");

    src_parts = g_strsplit(src, ":", 2);
    dst_parts = g_strsplit(dst, ":", 2);

    if (g_strv_length(src_parts) == 2 && g_strv_length(dst_parts) == 2)
        return clawt_ipc_error_new(
            request, CLAWT_ERROR_NOT_SUPPORTED,
            "copying straight between two agents is not supported; "
            "copy through the exchange directory instead");

    if (g_strv_length(src_parts) != 2 && g_strv_length(dst_parts) != 2)
        return clawt_ipc_error_new(request, CLAWT_ERROR_INVALID_ARGUMENT,
                                   "one side must be <agent>:<path>");

    put = (g_strv_length(dst_parts) == 2);
    agent_side = put ? dst_parts : src_parts;

    job = g_new0(CopyJob, 1);
    job->put = put;
    job->host_path = g_strdup(put ? src : dst);

    if (self->exchange != NULL &&
        g_str_has_prefix(agent_side[1], CLAWT_EXCHANGE_MOUNT_POINT)) {
        job->agent_path = clawt_exchange_resolve(self->exchange, agent_side[0],
                                                 agent_side[1], put, &error);

        if (job->agent_path == NULL) {
            copy_job_free(job);
            return clawt_ipc_error_new(request, error->code, error->message);
        }

        job->exchange = g_object_ref(self->exchange);
        job->agent_id = g_strdup(agent_side[0]);
        job->into_dir = put && g_str_has_suffix(agent_side[1], "/");
    } else {
        ClawtAgent *agent = clawt_agent_manager_get(self->agents,
                                                    agent_side[0]);
        ClawtComputer *computer = (agent != NULL)
            ? clawt_agent_get_computer(agent) : NULL;

        if (computer == NULL) {
            copy_job_free(job);
            return clawt_ipc_error_new(request, CLAWT_ERROR_NOT_FOUND,
                                       "that agent has no computer");
        }

        job->computer = g_object_ref(computer);
        job->agent_path = g_strdup(agent_side[1]);
    }

    job->pending = clawt_ipc_server_defer(self->ipc_server, request);

    if (job->pending == NULL) {
        copy_job_free(job);
        return clawt_ipc_error_new(request, CLAWT_ERROR_FAILED,
                                   "this request cannot be answered later");
    }

    /* Pushed, so the answer is dispatched on the daemon's own loop. */
    g_main_context_push_thread_default(self->main_context);
    task = g_task_new(NULL, NULL, on_copied, job->pending);
    g_main_context_pop_thread_default(self->main_context);
    g_task_set_task_data(task, job, copy_job_free);
    g_task_run_in_thread(task, copy_thread);

    return NULL;
}

gboolean
clawt_daemon_computer_share_exchange(ClawtDaemon      *self,
                                     ClawtAgentConfig *config,
                                     ClawtComputer    *computer)
{
    g_autoptr(GPtrArray) mounts = NULL;
    guint i;

    g_return_val_if_fail(CLAWT_IS_DAEMON(self), FALSE);

    /*
     * An ssh computer cannot hold one. The exchange is a directory under
     * the daemon's state directory and there is no mount to make it
     * appear on another machine, so adding it would tell an agent about
     * /mnt/clawtilla/exchange over there and leave it looking for files
     * its peers had "handed" it.
     */
    if (self->exchange == NULL ||
        !clawt_computer_type_shares_host_paths(
            clawt_computer_get_computer_type(computer)) ||
        !clawt_agent_config_get_boolean(config, "computer.exchange"))
        return FALSE;

    mounts = clawt_exchange_get_mounts(self->exchange,
                                       clawt_agent_config_get_id(config));

    for (i = 0; i < mounts->len; i++)
        clawt_computer_add_mount(computer, g_ptr_array_index(mounts, i));

    return TRUE;
}

/*
 * The computer an agent holding none would be started with, for the
 * verbs that act on the machine without starting the agent.
 *
 * Every way of building one has to give the machine the same name and the
 * same mounts.  A kept container is compared with the object asked to
 * start it, so one built without the exchange read as "the exchange was
 * removed" and replaced the container with everything installed in it
 * (VENTURE #998); and one named after the agent, when the agent is on a
 * shared machine, was a second machine nobody used (VENTURE #1001).
 */
static ClawtComputer *
computer_build(ClawtDaemon       *self,
               const gchar       *agent_id,
               ClawtAgentConfig  *config,
               GError           **error)
{
    g_autoptr(GPtrArray) defaults = NULL;
    ClawtComputer *computer;

    if (clawt_daemon_shared_computer_id(self, agent_id) != NULL) {
        ClawtAgent *agent = clawt_agent_manager_get(self->agents, agent_id);

        if (agent == NULL) {
            g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_AGENT_STATE,
                        "'%s' is in the configuration but not loaded yet; "
                        "run config reload first", agent_id);
            return NULL;
        }

        return clawt_daemon_shared_computer_get(self, agent, error);
    }

    defaults = clawt_config_get_default_mounts(self->config);
    computer = clawt_computer_factory_create(config, defaults,
                                             self->pod_bridge, error);

    if (computer != NULL)
        clawt_daemon_computer_share_exchange(self, config, computer);

    return computer;
}

/* ── computer.rebuild ───────────────────────────────────────────── */

/*
 * One rebuild.  It is begun and ended on the daemon's context and done
 * wherever rebuild_run() is called: a teardown waits for a guest to shut
 * down and a provision pulls an image, and on the main context either is
 * a daemon that routes nothing meanwhile (VENTURE #1001).
 */
typedef struct {
    ClawtDaemon            *daemon;
    gchar                  *agent_id;
    gchar                  *owner;     /* the machine, in daemon->machines_busy */
    ClawtComputer          *built;
    gchar                  *note;      /* why nothing was torn down */
    ClawtDaemonRebuiltFunc  func;
    gpointer                func_data;
} RebuildWork;

static void
rebuild_work_free(gpointer data)
{
    RebuildWork *work = data;

    g_clear_object(&work->built);
    g_free(work->agent_id);
    g_free(work->owner);
    g_free(work->note);
    g_clear_object(&work->daemon);
    g_free(work);
}

G_DEFINE_AUTOPTR_CLEANUP_FUNC(RebuildWork, rebuild_work_free)

/* ── A machine one thing at a time is done to (VENTURE #1014) ────── */

typedef struct {
    ClawtMachineWork   work;
    void             (*run)(gpointer data);
    gpointer           data;
} MachineTurn;

/* A machine somebody has, in daemon->machines_busy. */
typedef struct {
    ClawtMachineWork  work;
    GQueue            waiting;   /* MachineTurn, in the order they came */
} MachineBusy;

static void
machine_busy_free(gpointer data)
{
    MachineBusy *busy = data;

    /* Each turn still here holds the daemon, so there is none by finalize. */
    g_queue_clear_full(&busy->waiting, g_free);
    g_free(busy);
}

gchar *
clawt_daemon_machine_owner(ClawtDaemon *self, const gchar *agent_id)
{
    const gchar *use = clawt_daemon_shared_computer_id(self, agent_id);

    return use != NULL ? clawt_computer_shared_owner(use)
                       : g_strdup(agent_id);
}

static MachineBusy *
machine_busy(ClawtDaemon *self, const gchar *agent_id)
{
    g_autofree gchar *owner = NULL;

    if (self->machines_busy == NULL || agent_id == NULL)
        return NULL;

    owner = clawt_daemon_machine_owner(self, agent_id);
    return g_hash_table_lookup(self->machines_busy, owner);
}

static const gchar *
machine_work_text(ClawtMachineWork work)
{
    switch (work) {
    case CLAWT_MACHINE_REBUILD:
        return "rebuilt";
    case CLAWT_MACHINE_START:
        return "started";
    case CLAWT_MACHINE_RESTART:
        return "restarted";
    case CLAWT_MACHINE_STOP:
        return "stopped";
    case CLAWT_MACHINE_TEARDOWN:
        return "removed";
    }

    return "changed";
}

static gboolean
machine_refuse(const gchar *agent_id, ClawtMachineWork work, GError **error)
{
    g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_AGENT_STATE,
                "%s's computer is being %s; try again once that has "
                "finished", agent_id, machine_work_text(work));
    return FALSE;
}

gboolean
clawt_daemon_machine_check_free(ClawtDaemon *self, const gchar *agent_id,
                                GError **error)
{
    MachineBusy *busy;

    g_return_val_if_fail(CLAWT_IS_DAEMON(self), FALSE);

    busy = machine_busy(self, agent_id);
    return busy == NULL || machine_refuse(agent_id, busy->work, error);
}

gboolean
clawt_daemon_machine_check_startable(ClawtDaemon *self,
                                     const gchar *agent_id, GError **error)
{
    MachineBusy *busy;

    g_return_val_if_fail(CLAWT_IS_DAEMON(self), FALSE);

    /* Not with a stop next in line: it would take the agent's machine. */
    busy = machine_busy(self, agent_id);
    return busy == NULL ||
           (busy->work == CLAWT_MACHINE_START &&
            g_queue_is_empty(&busy->waiting)) ||
           machine_refuse(agent_id, busy->work, error);
}

gboolean
clawt_daemon_computer_check_not_rebuilding(ClawtDaemon  *self,
                                           const gchar  *agent_id,
                                           GError      **error)
{
    MachineBusy *busy;

    g_return_val_if_fail(CLAWT_IS_DAEMON(self), FALSE);

    busy = machine_busy(self, agent_id);
    return busy == NULL || busy->work != CLAWT_MACHINE_REBUILD ||
           machine_refuse(agent_id, busy->work, error);
}

void
clawt_daemon_machine_take(ClawtDaemon *self, const gchar *owner,
                          ClawtMachineWork work)
{
    MachineBusy *busy;

    g_return_if_fail(CLAWT_IS_DAEMON(self));
    g_return_if_fail(owner != NULL);

    if (self->machines_busy == NULL)
        self->machines_busy = g_hash_table_new_full(
            g_str_hash, g_str_equal, g_free, machine_busy_free);
    g_return_if_fail(!g_hash_table_contains(self->machines_busy, owner));

    busy = g_new0(MachineBusy, 1);
    busy->work = work;
    g_queue_init(&busy->waiting);
    g_hash_table_insert(self->machines_busy, g_strdup(owner), busy);
}

void
clawt_daemon_machine_queue(ClawtDaemon *self, const gchar *owner,
                           ClawtMachineWork work,
                           void (*run)(gpointer data), gpointer data)
{
    MachineBusy *busy;

    g_return_if_fail(CLAWT_IS_DAEMON(self));
    g_return_if_fail(owner != NULL && run != NULL);

    busy = self->machines_busy != NULL
        ? g_hash_table_lookup(self->machines_busy, owner) : NULL;

    if (busy != NULL) {
        MachineTurn *turn = g_new0(MachineTurn, 1);

        turn->work = work;
        turn->run = run;
        turn->data = data;
        g_queue_push_tail(&busy->waiting, turn);
        return;
    }

    clawt_daemon_machine_take(self, owner, work);
    run(data);
}

void
clawt_daemon_machine_release(ClawtDaemon *self, const gchar *owner)
{
    MachineBusy *busy;
    g_autofree MachineTurn *turn = NULL;

    g_return_if_fail(CLAWT_IS_DAEMON(self));

    busy = self->machines_busy != NULL
        ? g_hash_table_lookup(self->machines_busy, owner) : NULL;
    if (busy == NULL)
        return;

    turn = g_queue_pop_head(&busy->waiting);
    if (turn == NULL) {
        g_hash_table_remove(self->machines_busy, owner);
        return;
    }

    busy->work = turn->work;
    turn->run(turn->data);
}

/*
 * Everything a rebuild decides, on the daemon's context: the refusals,
 * the computer to build, and every agent on the machine letting go of the
 * one it held.  From here until rebuild_end() the machine is in
 * daemon->machines_busy, and nothing else may start, stop or rebuild it.
 *
 * The operator's `computer.rebuild` and an approved
 * clawtilla_request_rebuild (daemon-rebuild.c) both come through here, so
 * the refusals below -- a running agent, a shared machine somebody else
 * is using -- hold for both and cannot drift apart.
 */
static RebuildWork *
rebuild_begin(ClawtDaemon  *self,
              const gchar  *agent_id,
              GError      **error)
{
    ClawtAgent *agent = (agent_id != NULL)
                        ? clawt_agent_manager_get(self->agents, agent_id)
                        : NULL;
    ClawtAgentConfig *agent_config = (agent_id != NULL)
        ? clawt_config_get_agent(self->config, agent_id) : NULL;
    g_autoptr(RebuildWork) work = NULL;
    const gchar *use;

    if (agent_config == NULL) {
        g_set_error_literal(error, CLAWT_ERROR, CLAWT_ERROR_NOT_FOUND,
                            "no such agent");
        return NULL;
    }

    /*
     * Refused while it runs, rather than done carefully.  Rebuilding
     * is destroying the machine the agent is working on; there is no
     * version of that which is safe to do underneath it.
     */
    if (agent != NULL &&
        clawt_agent_get_state(agent) != CLAWT_AGENT_STATE_STOPPED) {
        g_set_error_literal(error, CLAWT_ERROR, CLAWT_ERROR_AGENT_STATE,
                            "stop the agent first: rebuilding "
                            "destroys the computer it is using");
        return NULL;
    }

    /* Stopped by its state, with its machine still going up or down. */
    if (agent != NULL && clawt_daemon_agent_unsettled(self, agent_id, error))
        return NULL;

    if ((ClawtComputerType)clawt_agent_config_get_enum(
            agent_config, "computer.type") == CLAWT_COMPUTER_NONE) {
        g_set_error_literal(error, CLAWT_ERROR, CLAWT_ERROR_NOT_SUPPORTED,
                            "this agent has no computer to rebuild");
        return NULL;
    }

    /* A shared machine is rebuilt only when every agent on it is stopped. */
    {
        g_autofree gchar *busy = clawt_daemon_shared_busy_refusal(
            self, agent_id, "rebuild the machine");

        if (busy != NULL) {
            g_set_error_literal(error, CLAWT_ERROR,
                                CLAWT_ERROR_AGENT_STATE, busy);
            return NULL;
        }
    }

    if (!clawt_daemon_machine_check_free(self, agent_id, error))
        return NULL;

    /*
     * Built from the config rather than taken from the agent, so
     * the teardown and provisioning run against what the config
     * says now rather than what an earlier start remembered.  A shared
     * machine is rebuilt as itself, and the pool forgets it on both sides:
     * the old object so a new one is built, and the new one so the next
     * start asks the machine what it is instead of believing this object.
     */
    work = g_new0(RebuildWork, 1);
    use = clawt_daemon_shared_computer_id(self, agent_id);
    clawt_daemon_shared_computer_forget(self, use);
    work->built = computer_build(self, agent_id, agent_config, error);
    clawt_daemon_shared_computer_forget(self, use);

    if (work->built == NULL)
        return NULL;

    /*
     * The agent's own record of the machine goes with the machine.
     *
     * This handler was written on the belief that a stopped agent
     * holds no computer object, and that was false: stopping keeps
     * the object so `computer status` can still answer, and the
     * next start reuses whatever the agent holds.  So the rebuild
     * recorded a fresh SSH port through its own object and the
     * reused one dialled the old port for as long as the daemon
     * lived -- with the ssh-port file, the passt command line and
     * the domain XML all agreeing on the new one.  Whatever the
     * teardown and the provisioning go on to decide, the next start
     * builds one from the config the way a first start does.  Every
     * agent on a shared machine lets go of it.
     */
    if (use != NULL) {
        g_autoptr(GPtrArray) ids = clawt_daemon_shared_users(self, use, FALSE,
                                                             NULL);
        guint u;

        for (u = 0; u < ids->len; u++) {
            ClawtAgent *user = clawt_agent_manager_get(self->agents,
                                                       g_ptr_array_index(ids, u));

            if (user != NULL)
                clawt_agent_set_computer(user, NULL);
        }
    }

    if (agent != NULL)
        clawt_agent_set_computer(agent, NULL);

    work->daemon = g_object_ref(self);
    work->agent_id = g_strdup(agent_id);
    work->owner = clawt_daemon_machine_owner(self, agent_id);
    clawt_daemon_machine_take(self, work->owner, CLAWT_MACHINE_REBUILD);

    return g_steal_pointer(&work);
}

/* Waits, on whichever thread it is called from; reads nothing of the daemon's. */
static gboolean
rebuild_run(RebuildWork *work, GError **error)
{
    g_autoptr(GError) teardown_error = NULL;

    /*
     * A teardown that fails is reported and not fatal.  The common
     * reason to reach for this is that the guest is already gone --
     * deleted by hand in virt-manager -- and refusing to rebuild
     * because there was nothing to tear down would be absurd.
     */
    if (!clawt_computer_teardown(work->built, &teardown_error)) {
        work->note = g_strdup(teardown_error->message);
        g_message("agent %s: nothing to tear down before rebuilding "
                  "(%s)", work->agent_id, work->note);
    }

    return clawt_computer_provision(work->built, error);
}

static void
rebuild_end(RebuildWork *work, gboolean ok)
{
    ClawtDaemon *self = work->daemon;

    clawt_daemon_machine_release(self, work->owner);

    if (ok)
        clawt_event_bus_emit(self->bus, "agent.changed", work->agent_id);
}

/*
 * Destroys an agent's machine and provisions a fresh one from the config,
 * waiting for it: for a caller that has no answer to defer.  Anything on a
 * daemon that is serving uses clawt_daemon_computer_rebuild_async().
 */
gboolean
clawt_daemon_computer_rebuild(ClawtDaemon  *self,
                              const gchar  *agent_id,
                              gchar       **out_note,
                              GError      **error)
{
    g_autoptr(RebuildWork) work = NULL;
    gboolean ok;

    g_return_val_if_fail(CLAWT_IS_DAEMON(self), FALSE);

    work = rebuild_begin(self, agent_id, error);
    if (work == NULL)
        return FALSE;

    ok = rebuild_run(work, error);
    rebuild_end(work, ok);

    if (ok && out_note != NULL)
        *out_note = g_steal_pointer(&work->note);

    return ok;
}

static void
rebuild_worker(GTask *task, gpointer source, gpointer data,
               GCancellable *cancellable)
{
    GError *error = NULL;

    (void)source;
    (void)cancellable;

    if (rebuild_run(data, &error))
        g_task_return_boolean(task, TRUE);
    else
        g_task_return_error(task, error);
}

void
clawt_daemon_start_the_waiting(ClawtDaemon *self)
{
    g_autofree gpointer *ids = NULL;
    guint n = 0;
    guint i;

    if (!self->running || self->starts_waiting == NULL)
        return;

    /* A copy of the names: each start takes its own out of the set. */
    ids = g_hash_table_get_keys_as_array(self->starts_waiting, &n);
    for (i = 0; i < n; i++)
        ids[i] = g_strdup(ids[i]);

    for (i = 0; i < n; i++) {
        g_autofree gchar *id = ids[i];
        ClawtAgent *agent = clawt_agent_manager_get(self->agents, id);

        /* Not one somebody has started since: a restart does, itself. */
        if (agent != NULL && !clawt_daemon_start_pending(self, id) &&
            clawt_agent_get_state(agent) != CLAWT_AGENT_STATE_STARTING &&
            clawt_agent_get_state(agent) != CLAWT_AGENT_STATE_RUNNING)
            clawt_daemon_start_agent_background(self, id);
        else
            g_hash_table_remove(self->starts_waiting, id);
    }
}

static void
on_rebuild_ran(GObject *source, GAsyncResult *result, gpointer user_data)
{
    RebuildWork *work = g_task_get_task_data(G_TASK(result));
    g_autoptr(ClawtDaemon) self = NULL;
    g_autoptr(GError) error = NULL;
    gboolean ok;

    (void)source;
    (void)user_data;

    ok = g_task_propagate_boolean(G_TASK(result), &error);
    rebuild_end(work, ok);

    /*
     * Taken out of the work, whose last reference may be the worker's:
     * the daemon is let go of here, on its own context.
     */
    self = g_steal_pointer(&work->daemon);
    work->func(self, work->agent_id, work->note, error, work->func_data);
    clawt_daemon_start_the_waiting(self);
}

gboolean
clawt_daemon_computer_rebuild_async(ClawtDaemon             *self,
                                    const gchar             *agent_id,
                                    ClawtDaemonRebuiltFunc   func,
                                    gpointer                 func_data,
                                    GError                 **error)
{
    g_autoptr(GTask) task = NULL;
    RebuildWork *work;

    g_return_val_if_fail(CLAWT_IS_DAEMON(self), FALSE);
    g_return_val_if_fail(func != NULL, FALSE);

    work = rebuild_begin(self, agent_id, error);
    if (work == NULL)
        return FALSE;

    work->func = func;
    work->func_data = func_data;

    /* Pushed, so the end of it is dispatched on the daemon's own loop. */
    g_main_context_push_thread_default(self->main_context);
    task = g_task_new(NULL, NULL, on_rebuild_ran, NULL);
    g_main_context_pop_thread_default(self->main_context);
    g_task_set_task_data(task, work, rebuild_work_free);
    g_task_run_in_thread(task, rebuild_worker);

    return TRUE;
}

/* What a rebuild that worked answers. */
static JsonNode *
rebuild_reply(JsonNode *request, const gchar *agent_id, const gchar *note)
{
    g_autoptr(JsonBuilder) builder = json_builder_new();

    json_builder_begin_object(builder);
    json_builder_set_member_name(builder, "rebuilt");
    json_builder_add_boolean_value(builder, TRUE);
    clawt_daemon_add_string_member(builder, "agent", agent_id);

    if (note != NULL)
        clawt_daemon_add_string_member(builder, "note", note);

    json_builder_end_object(builder);

    return clawt_ipc_response_new(request, json_builder_get_root(builder));
}

static void
on_ipc_rebuilt(ClawtDaemon  *self,
               const gchar  *agent_id,
               const gchar  *note,
               const GError *error,
               gpointer      user_data)
{
    ClawtIpcPending *pending = user_data;
    JsonNode *request = clawt_ipc_pending_get_request(pending);

    (void)self;

    clawt_ipc_pending_respond(pending,
        error != NULL
            ? clawt_ipc_error_new(request, error->code, error->message)
            : rebuild_reply(request, agent_id, note));
}

JsonNode *
clawt_daemon_handle_computer(
    ClawtDaemon  *self,
    const gchar  *kind,
    JsonNode     *request,
    JsonObject   *payload,
    gboolean     *handled
)
{
    g_autoptr(JsonBuilder) builder = NULL;
    g_autoptr(GError) error = NULL;

    builder = json_builder_new();
    *handled = TRUE;

    /* ── computers ── */
    if (g_strcmp0(kind, "computer.exec") == 0) {
        const gchar *agent_id = clawt_ipc_payload_string(payload, "agent");
        const gchar *command = clawt_ipc_payload_string(payload, "command");
        ClawtAgent *agent = (agent_id != NULL)
                            ? clawt_agent_manager_get(self->agents, agent_id)
                            : NULL;
        ClawtComputer *computer = (agent != NULL)
                                  ? clawt_agent_get_computer(agent) : NULL;
        g_auto(GStrv) argv = NULL;
        gint64 timeout = clawt_ipc_payload_int(payload, "timeout", 120);
        ExecJob *job;

        /*
         * Checked before it becomes a guint, where -1 is 136 years and
         * 2^32 + 1 is one second.  The ceiling is what a GLib timeout of
         * whole seconds can hold.
         */
        if (timeout < 0 || timeout > (gint64)(G_MAXUINT / 1000)) {
            g_autofree gchar *detail = g_strdup_printf(
                "timeout is %" G_GINT64_FORMAT "; it must be a number of "
                "seconds from 1 to %u, or 0 for no deadline", timeout,
                G_MAXUINT / 1000);

            return clawt_ipc_error_new(request, CLAWT_ERROR_INVALID_ARGUMENT,
                                       detail);
        }

        /*
         * The computer is built when the agent starts, so a stopped
         * agent has none -- and "that agent has no computer" then reads
         * as a configuration mistake rather than a stopped agent, which
         * is a different thing to go and check.
         */
        if (computer == NULL) {
            const gchar *configured =
                (agent != NULL)
                ? clawt_agent_config_get_string(clawt_agent_get_config(agent),
                                                "computer.type")
                : NULL;
            g_autofree gchar *detail = NULL;

            if (configured != NULL && g_strcmp0(configured, "none") != 0)
                detail = g_strdup_printf(
                    "%s has a %s computer configured, but it is only built "
                    "when the agent starts. Start it first.",
                    agent_id, configured);
            else
                detail = g_strdup_printf("%s has no computer", agent_id);

            return clawt_ipc_error_new(request, CLAWT_ERROR_NOT_FOUND,
                                       detail);
        }

        /*
         * An argv is taken as it stands.  A caller that already has the
         * arguments separated -- the CLI has them from the shell that
         * split them -- must not have them joined and re-split here:
         * `echo 'x\\ny'` came back as `xny`, because the backslash the
         * user quoted was consumed a second time, and `sh -c 'a; b'`
         * turned into four arguments and ran nothing.
         *
         * The string form stays for callers that genuinely have a
         * command line, which is what a model writes.
         */
        argv = clawt_ipc_payload_strv(payload, "argv");

        if (argv != NULL && argv[0] == NULL)
            g_clear_pointer(&argv, g_strfreev);

        /*
         * Only the string form is checked.  A caller that already has
         * the arguments separated means every one of them literally --
         * `find . -exec rm {} ;` is a legitimate argv -- and refusing it
         * would break the CLI for saying exactly what it meant.  The
         * string form is the one a model writes, and the one that has no
         * shell behind it.
         */
        if (argv == NULL && command != NULL) {
            g_autofree gchar *refusal =
                clawt_command_shell_syntax_refusal(command);

            if (refusal != NULL)
                return clawt_ipc_error_new(
                    request, CLAWT_ERROR_INVALID_ARGUMENT, refusal);
        }

        if (argv == NULL &&
            (command == NULL || !g_shell_parse_argv(command, NULL, &argv,
                                                    &error)))
            return clawt_ipc_error_new(
                request, CLAWT_ERROR_INVALID_ARGUMENT,
                error != NULL ? error->message : "no command given");

        job = g_new0(ExecJob, 1);
        job->by = g_strdup(clawt_daemon_request_actor());
        job->daemon = g_object_ref(self);
        job->pending = clawt_ipc_server_defer(self->ipc_server, request);

        if (job->pending == NULL) {
            clawt_daemon_exec_job_free(job);
            return clawt_ipc_error_new(request, CLAWT_ERROR_FAILED,
                                       "this request cannot be answered "
                                       "later");
        }

        /*
         * A reference of its own, for the same reason the tool path takes
         * one: the agent can be stopped while the command is still
         * running, and the worker must not be left holding a computer the
         * manager has dropped.
         */
        job->computer = g_object_ref(computer);
        job->agent_id = g_strdup(agent_id);

        /*
         * The command is copied because the audit line is written when it
         * *ends*, and by then the request frame it was read from is gone.
         * An argv caller has no command string, so the trail records what
         * it would have been rather than nothing -- a record that says a
         * command ran and not which one answers the wrong question.
         */
        job->command = (command != NULL)
                       ? g_strdup(command)
                       : g_strjoinv(" ", argv);

        clawt_computer_exec_async(
            computer, (const gchar * const *)argv,
            clawt_ipc_payload_string(payload, "cwd"),
            (guint)timeout,
            self->main_context, NULL, clawt_daemon_on_ipc_exec_finished, job);

        /*
         * NULL, not a frame.  The answer goes out from
         * clawt_daemon_on_ipc_exec_finished() when the command ends;
         * waiting here would hold the daemon's main context for the
         * whole timeout, which is the two minutes in which nothing else
         * is routed.
         */
        return NULL;
    }

    if (g_strcmp0(kind, "computer.start") == 0 ||
        g_strcmp0(kind, "computer.stop") == 0 ||
        g_strcmp0(kind, "computer.restart") == 0) {
        const gchar *agent_id = clawt_ipc_payload_string(payload, "agent");
        ClawtAgent *agent = (agent_id != NULL)
                            ? clawt_agent_manager_get(self->agents, agent_id)
                            : NULL;
        ClawtAgentConfig *agent_config = (agent_id != NULL)
            ? clawt_config_get_agent(self->config, agent_id) : NULL;
        g_autoptr(ClawtComputer) built = NULL;
        ClawtComputer *computer;
        ClawtComputerLifecycle op;
        ClawtComputerType type;
        LifecycleJob *job;

        if (agent_config == NULL)
            return clawt_ipc_error_new(request, CLAWT_ERROR_NOT_FOUND,
                                       "no such agent");

        if (!clawt_daemon_machine_check_free(self, agent_id, &error))
            return clawt_ipc_error_new(request, error->code, error->message);

        op = (g_strcmp0(kind, "computer.start") == 0)
             ? CLAWT_COMPUTER_LIFECYCLE_START
             : (g_strcmp0(kind, "computer.stop") == 0)
               ? CLAWT_COMPUTER_LIFECYCLE_STOP
               : CLAWT_COMPUTER_LIFECYCLE_RESTART;

        type = (ClawtComputerType)clawt_agent_config_get_enum(
            agent_config, "computer.type");

        /*
         * Refused here rather than by the backend, and on the *type*
         * rather than on whether the vfunc happens to exist.  A host
         * agent's machine is the one clawtilla is running on: there is a
         * host_stop(), it is a no-op, and answering "stopped" about the
         * operator's own workstation is exactly the quiet lie this path
         * exists to avoid. Both clients ask the same predicate before
         * offering the verb, so a type added later reaches all three
         * without any of them being edited.
         */
        if (!clawt_computer_type_has_machine(type))
            return clawt_ipc_error_new(
                request, CLAWT_ERROR_NOT_SUPPORTED,
                (type == CLAWT_COMPUTER_HOST)
                ? "a host agent has no machine of its own to start or "
                  "stop: it runs on this one"
                : "this agent has no computer");

        /* Stopping a shared machine would stop it under the others. */
        if (op != CLAWT_COMPUTER_LIFECYCLE_START) {
            g_autofree gchar *busy = clawt_daemon_shared_busy_refusal(
                self, agent_id, op == CLAWT_COMPUTER_LIFECYCLE_STOP ? "stop the machine" : "restart the machine");

            if (busy != NULL)
                return clawt_ipc_error_new(request, CLAWT_ERROR_AGENT_STATE, busy);
        }

        /*
         * A fence, because for a container this is not reversible.
         * `computer.container.keep` is false by default and the backend
         * removes the container when it stops one -- so the contents are
         * gone, not merely offline, and "stop" is not a word anybody
         * reads that way. Refused rather than done carefully, and the
         * refusal names both the flag to pass and the setting that would
         * make it unnecessary.
         */
        if (op != CLAWT_COMPUTER_LIFECYCLE_START &&
            clawt_daemon_computer_stop_removes(agent_config) &&
            !clawt_ipc_payload_boolean(payload, "remove", FALSE)) {
            g_autofree gchar *detail = g_strdup_printf(
                "stopping this %s removes it and everything in it, because "
                "computer.%s.keep is false. Pass remove to go ahead, or set "
                "that key to keep what the agent installed.",
                clawt_enum_to_nick(CLAWT_TYPE_COMPUTER_TYPE, type),
                clawt_enum_to_nick(CLAWT_TYPE_COMPUTER_TYPE, type));

            return clawt_ipc_error_new(request, CLAWT_ERROR_INVALID_ARGUMENT,
                                       detail);
        }

        /*
         * The agent's own computer when it has one, so its state and the
         * machine's stay the same object.  A stopped agent has none --
         * the computer is built at start -- and a machine outliving its
         * agent is the ordinary case here rather than an edge one: a
         * libvirt domain survives the daemon, and a container with
         * keep: true survives everything. So one is built, as the
         * agent's own start would build it (computer_build()).
         */
        computer = (agent != NULL) ? clawt_agent_get_computer(agent) : NULL;

        if (computer == NULL) {
            built = computer_build(self, agent_id, agent_config, &error);

            if (built == NULL)
                return clawt_ipc_error_new(request, error->code,
                                           error->message);

            computer = built;
        }

        job = g_new0(LifecycleJob, 1);
        job->daemon = g_object_ref(self);
        job->pending = clawt_ipc_server_defer(self->ipc_server, request);

        if (job->pending == NULL) {
            clawt_daemon_lifecycle_job_free(job);
            return clawt_ipc_error_new(request, CLAWT_ERROR_FAILED,
                                       "this request cannot be answered "
                                       "later");
        }

        job->computer = g_object_ref(computer);
        job->agent_id = g_strdup(agent_id);
        job->op = op;

        /*
         * The machine is this verb's until it is done: a rebuild begun
         * meanwhile destroyed it under the start (VENTURE #1014).
         */
        job->owner = clawt_daemon_machine_owner(self, agent_id);
        clawt_daemon_machine_take(self, job->owner,
                                  op == CLAWT_COMPUTER_LIFECYCLE_START
                                      ? CLAWT_MACHINE_START
                                  : op == CLAWT_COMPUTER_LIFECYCLE_STOP
                                      ? CLAWT_MACHINE_STOP
                                      : CLAWT_MACHINE_RESTART);
        job->removes = clawt_daemon_computer_stop_removes(agent_config);

        clawt_computer_lifecycle_async(
            computer, op, self->main_context, NULL,
            clawt_daemon_on_ipc_lifecycle_finished, job);

        /*
         * NULL, not a frame.  Starting a container is a blocking request
         * to podman and stopping a VM waits up to thirty seconds for the
         * guest to flush; either held here is thirty seconds in which
         * nothing else is routed.
         */
        return NULL;
    }

    if (g_strcmp0(kind, "computer.rebuild") == 0) {
        const gchar *agent_id = clawt_ipc_payload_string(payload, "agent");
        g_autofree gchar *removed = NULL;
        ClawtIpcPending *pending;

        /* A caller with no connection to answer later on waits for it. */
        if (!clawt_ipc_server_can_defer(self->ipc_server)) {
            if (!clawt_daemon_computer_rebuild(self, agent_id, &removed,
                                               &error))
                return clawt_ipc_error_new(request, error->code,
                                           error->message);

            return rebuild_reply(request, agent_id, removed);
        }

        pending = clawt_ipc_server_defer(self->ipc_server, request);

        /* The answer goes out from on_ipc_rebuilt(), or here if refused. */
        if (!clawt_daemon_computer_rebuild_async(self, agent_id,
                                                 on_ipc_rebuilt, pending,
                                                 &error))
            clawt_ipc_pending_respond(
                pending, clawt_ipc_error_new(request, error->code,
                                             error->message));

        return NULL;
    }

    /*
     * The machines agents can share, and who is on each. Read from the
     * config, not the pool: a machine nobody has started yet is still one
     * an agent can be pointed at, and a picker offering only the running
     * ones would hide the rest.
     */
    if (g_strcmp0(kind, "computer.shared") == 0) {
        g_autoptr(GPtrArray) ids = clawt_config_get_computer_ids(self->config);
        guint i;

        json_builder_begin_object(builder);
        json_builder_set_member_name(builder, "computers");
        json_builder_begin_array(builder);
        for (i = 0; i < ids->len; i++) {
            const gchar *id = g_ptr_array_index(ids, i);
            g_autoptr(GPtrArray) users = clawt_daemon_shared_users(self, id, FALSE, NULL);
            g_autoptr(GPtrArray) running = clawt_daemon_shared_users(self, id, TRUE, NULL);
            ClawtComputer *built = self->shared_computers != NULL
                ? g_hash_table_lookup(self->shared_computers, id) : NULL;
            const gchar *type = clawt_config_get_computer_string(self->config, id, "type");
            guint u;

            json_builder_begin_object(builder);
            clawt_daemon_add_string_member(builder, "id", id);
            clawt_daemon_add_string_member(builder, "type", type != NULL ? type : "none");
            if (clawt_config_get_computer_string(self->config, id, "description") != NULL)
                clawt_daemon_add_string_member(builder, "description",
                    clawt_config_get_computer_string(self->config, id, "description"));
            json_builder_set_member_name(builder, "shareable");
            json_builder_add_boolean_value(builder, g_strcmp0(type, "host") != 0);
            clawt_daemon_add_string_member(builder, "state",
                built != NULL
                    ? clawt_enum_to_nick(CLAWT_TYPE_COMPUTER_STATE,
                                         clawt_computer_get_state(built))
                    : "unbuilt");
            json_builder_set_member_name(builder, "users");
            json_builder_begin_array(builder);
            for (u = 0; u < users->len; u++)
                json_builder_add_string_value(builder, g_ptr_array_index(users, u));
            json_builder_end_array(builder);
            json_builder_set_member_name(builder, "running");
            json_builder_begin_array(builder);
            for (u = 0; u < running->len; u++)
                json_builder_add_string_value(builder, g_ptr_array_index(running, u));
            json_builder_end_array(builder);
            json_builder_end_object(builder);
        }
        json_builder_end_array(builder);
        json_builder_end_object(builder);

        return clawt_ipc_response_new(request, json_builder_get_root(builder));
    }

    if (g_strcmp0(kind, "computer.status") == 0) {
        const gchar *agent_id = clawt_ipc_payload_string(payload, "agent");
        ClawtAgent *agent = (agent_id != NULL)
                            ? clawt_agent_manager_get(self->agents, agent_id)
                            : NULL;
        ClawtComputer *computer = (agent != NULL)
                                  ? clawt_agent_get_computer(agent) : NULL;
        g_autofree gchar *described = NULL;

        if (computer == NULL)
            return clawt_ipc_error_new(request, CLAWT_ERROR_NOT_FOUND,
                                       "that agent has no computer");

        described = clawt_agent_describe_computer(agent);

        json_builder_begin_object(builder);
        json_builder_set_member_name(builder, "state");
        json_builder_add_string_value(
            builder, clawt_enum_to_nick(CLAWT_TYPE_COMPUTER_STATE,
                                        clawt_computer_get_state(computer)));
        json_builder_set_member_name(builder, "description");
        json_builder_add_string_value(builder, described);
        /* What /tmp and the writable layer hold (VENTURE #430). */
        clawt_daemon_add_computer_disk(self, builder, agent_id);
        json_builder_end_object(builder);

        return clawt_ipc_response_new(request, json_builder_get_root(builder));
    }

    if (g_strcmp0(kind, "computer.desktop") == 0) {
        const gchar *agent_id = clawt_ipc_payload_string(payload, "agent");
        ClawtAgent *agent = (agent_id != NULL)
                            ? clawt_agent_manager_get(self->agents, agent_id)
                            : NULL;
        ClawtComputer *computer = (agent != NULL)
                                  ? clawt_agent_get_computer(agent) : NULL;

        /*
         * A VM waiting for its first use is started by this request: the
         * relay asking for the desktop is the agent reaching for it. The
         * answer is deferred while it boots, because a boot is minutes
         * and an IPC handler must not wait on it.
         */
        if (computer != NULL &&
            clawt_computer_get_computer_type(computer) == CLAWT_COMPUTER_VM &&
            clawt_computer_get_start_on_first_use(computer) &&
            clawt_computer_get_state(computer) !=
                CLAWT_COMPUTER_STATE_RUNNING &&
            clawt_agent_get_desktop(agent) != NULL) {
            DesktopJob *job = g_new0(DesktopJob, 1);

            job->pending = clawt_ipc_server_defer(self->ipc_server, request);

            if (job->pending == NULL) {
                desktop_job_free(job);
                return clawt_ipc_error_new(request, CLAWT_ERROR_FAILED,
                                           "this request cannot be answered "
                                           "later");
            }

            job->daemon = g_object_ref(self);
            job->computer = g_object_ref(computer);
            job->agent_id = g_strdup(agent_id);

            clawt_computer_lifecycle_async(
                computer, CLAWT_COMPUTER_LIFECYCLE_FIRST_USE,
                self->main_context, NULL, on_desktop_first_use, job);

            return NULL;
        }

        return computer_desktop_reply(self, request, agent_id);
    }

    if (g_strcmp0(kind, "computer.copy") == 0)
        return computer_copy_begin(self, request, payload);

    *handled = FALSE;
    return NULL;
}
