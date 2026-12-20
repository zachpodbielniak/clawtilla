/*
 * clawt-host-computer.c - The real machine clawtilla runs on
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 */

/* memfd_create(), for a command's standard input. */
#define _GNU_SOURCE

#include "clawtilla.h"
#include "computer/clawt-host-computer.h"
#include "computer/clawt-exec-output.h"
#include "computer/clawt-observable.h"
#include "computer/clawt-screen.h"
#include "mcp/clawt-mcp-socket.h"

#include <glib/gstdio.h>
#include <glib-unix.h>
#include <string.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <unistd.h>
#include <sys/pidfd.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/wait.h>

/*
 * How much output one command may return.
 *
 * Unbounded output is a real failure mode rather than a theoretical one: an
 * agent that runs `find /` produces a reply too large to send and too large
 * to reason about, and the turn is wasted either way.
 */

struct _ClawtHostComputer {
    ClawtComputer parent_instance;

    ClawtSandbox *sandbox;
    GHashTable   *environment;
    gint          nice_level;

    /*
     * The desktop this agent was granted, or NULL.
     *
     * Held here rather than looked up, because #ClawtObservable is asked
     * of the *computer* and the desktop is configured beside it -- and a
     * host computer that had to reach back for the agent's config to
     * find out whether it has a screen would be a second answer to a
     * question clawt_computer_factory_create_desktop() already gives.
     */
    ClawtDesktop *desktop;
};

static void host_observable_init(ClawtObservableInterface *iface);

G_DEFINE_FINAL_TYPE_WITH_CODE(
    ClawtHostComputer, clawt_host_computer, CLAWT_TYPE_COMPUTER,
    G_IMPLEMENT_INTERFACE(CLAWT_TYPE_OBSERVABLE, host_observable_init))

ClawtComputer *
clawt_host_computer_new(const gchar *agent_id, ClawtSandbox *sandbox)
{
    ClawtHostComputer *self;

    g_return_val_if_fail(CLAWT_IS_SANDBOX(sandbox), NULL);

    self = g_object_new(CLAWT_TYPE_HOST_COMPUTER, NULL);
    self->sandbox = g_object_ref(sandbox);

    clawt_computer_bind_agent(CLAWT_COMPUTER(self), agent_id);

    return CLAWT_COMPUTER(self);
}

ClawtSandbox *
clawt_host_computer_get_sandbox(ClawtHostComputer *self)
{
    g_return_val_if_fail(CLAWT_IS_HOST_COMPUTER(self), NULL);

    return self->sandbox;
}

void
clawt_host_computer_set_environment(ClawtHostComputer *self, GHashTable *env)
{
    g_return_if_fail(CLAWT_IS_HOST_COMPUTER(self));

    g_clear_pointer(&self->environment, g_hash_table_unref);

    if (env != NULL)
        self->environment = g_hash_table_ref(env);
}

void
clawt_host_computer_set_nice(ClawtHostComputer *self, gint nice_level)
{
    g_return_if_fail(CLAWT_IS_HOST_COMPUTER(self));

    self->nice_level = nice_level;
}

void
clawt_host_computer_set_desktop(ClawtHostComputer *self,
                                ClawtDesktop      *desktop)
{
    g_return_if_fail(CLAWT_IS_HOST_COMPUTER(self));

    g_clear_object(&self->desktop);

    if (desktop != NULL)
        self->desktop = g_object_ref(desktop);
}

/* ── Watching the machine clawtilla is running on ───────────── */

/*
 * Which of the two host backends is in force.
 *
 * Resolved rather than read: `auto` is the default and it probes, so a
 * host computer asked for a frame before anything else has resolved the
 * desktop would otherwise see AUTO and match neither branch -- which is
 * how clawt_desktop_describe() once told a guest agent it was driving
 * somebody's real screen.
 */
static ClawtDesktopBackend
host_backend(ClawtHostComputer *self)
{
    if (self->desktop == NULL)
        return CLAWT_DESKTOP_BACKEND_AUTO;

    return clawt_desktop_resolve_backend(self->desktop, NULL);
}

static gboolean
host_observe_start(ClawtObservable *observable, guint fps, GError **error)
{
    ClawtHostComputer *self = CLAWT_HOST_COMPUTER(observable);

    (void)fps;

    if (self->desktop == NULL) {
        g_set_error_literal(error, CLAWT_ERROR, CLAWT_ERROR_NOT_SUPPORTED,
                            "this agent has no desktop; set "
                            "computer.desktop.enabled to watch the screen "
                            "of the machine clawtilla is running on");
        return FALSE;
    }

    /*
     * Asked before the first grab rather than discovered at it.  A
     * compositor that is not there answers with a connection refused
     * from deep inside a socket call, and somebody watching a blank
     * panel would be reading that in a log rather than on the panel.
     */
    return clawt_desktop_is_available(self->desktop, error);
}

/*
 * The gowl half: an MCP tool call over the compositor's own socket.
 *
 * gowl answers a screenshot as base64 in the reply, so unlike the guest
 * there is no file and no hash from the compositor -- the hash is
 * computed here from the bytes.  That is a strictly worse deal (the
 * whole image crosses the socket even when nothing has changed) and it
 * is the deal gowl offers; the comparison still saves writing the file
 * and waking every client.
 */
static GBytes *
host_frame_gowl(ClawtHostComputer *self, GError **error)
{
    g_autoptr(JsonNode) result = NULL;
    GBytes *bytes;

    result = clawt_mcp_socket_call(
        clawt_desktop_get_socket_path(self->desktop),
        "screenshot_monitor", NULL, 15, error);

    if (result == NULL)
        return NULL;

    bytes = clawt_mcp_socket_result_image(result);

    if (bytes == NULL) {
        g_autofree gchar *text = clawt_mcp_socket_result_text(result);

        g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_FAILED,
                    "the compositor answered with no picture: %s",
                    (text != NULL && *text != '\0') ? text
                                                    : "nothing at all");
        return NULL;
    }

    return bytes;
}

/*
 * The GNOME half: the same ScreenshotFrame the guest uses, on this
 * machine's own session bus.
 *
 * No ssh and no session wrapper -- the daemon is already inside the
 * session whose screen this is, so DBUS_SESSION_BUS_ADDRESS is in its
 * own environment.  Wrapping it anyway would work and would mean two
 * spellings of the same call, one of which nothing exercises.
 */
static GBytes *
host_frame_gnome(ClawtHostComputer *self,
                 const gchar       *if_changed_from,
                 gint64            *stamp_out,
                 gchar            **hash_out,
                 GError           **error)
{
    g_auto(GStrv) argv = NULL;
    g_autoptr(GSubprocess) process = NULL;
    g_autofree gchar *out = NULL;
    g_autofree gchar *err = NULL;
    g_autofree gchar *contents = NULL;
    ClawtScreenFrameInfo info = { 0 };
    gsize length = 0;

    (void)self;

    argv = clawt_screen_gnome_frame_argv(CLAWT_SCREEN_FRAME_WIDTH, FALSE);
    process = g_subprocess_newv((const gchar * const *)argv,
                                G_SUBPROCESS_FLAGS_STDOUT_PIPE |
                                G_SUBPROCESS_FLAGS_STDERR_PIPE, error);

    if (process == NULL)
        return NULL;

    if (!g_subprocess_communicate_utf8(process, NULL, NULL, &out, &err,
                                       error))
        return NULL;

    if (g_subprocess_get_exit_status(process) != 0) {
        g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_FAILED,
                    "the desktop refused: %s",
                    (err != NULL && *g_strstrip(err) != '\0')
                    ? err : "no reason given");
        return NULL;
    }

    if (!clawt_screen_parse_gdbus_frame(out, &info, error))
        return NULL;

    if (stamp_out != NULL)
        *stamp_out = info.stamp;

    if (if_changed_from != NULL && info.hash != NULL &&
        g_strcmp0(if_changed_from, info.hash) == 0) {
        if (hash_out != NULL)
            *hash_out = g_strdup(info.hash);

        clawt_screen_frame_info_clear(&info);

        return NULL;
    }

    if (info.path == NULL ||
        !g_file_get_contents(info.path, &contents, &length, error)) {
        clawt_screen_frame_info_clear(&info);
        return NULL;
    }

    if (hash_out != NULL)
        *hash_out = g_strdup(info.hash);

    clawt_screen_frame_info_clear(&info);

    return g_bytes_new_take(g_steal_pointer(&contents), length);
}

static GBytes *
host_observe_frame(ClawtObservable  *observable,
                   const gchar      *if_changed_from,
                   gint64           *stamp_out,
                   gchar           **hash_out,
                   GError          **error)
{
    ClawtHostComputer *self = CLAWT_HOST_COMPUTER(observable);
    g_autoptr(GBytes) bytes = NULL;
    g_autofree gchar *hash = NULL;

    if (stamp_out != NULL)
        *stamp_out = 0;

    if (hash_out != NULL)
        *hash_out = NULL;

    if (self->desktop == NULL) {
        g_set_error_literal(error, CLAWT_ERROR, CLAWT_ERROR_NOT_SUPPORTED,
                            "this agent has no desktop to photograph");
        return NULL;
    }

    if (host_backend(self) == CLAWT_DESKTOP_BACKEND_GNOME)
        return host_frame_gnome(self, if_changed_from, stamp_out, hash_out,
                                error);

    bytes = host_frame_gowl(self, error);

    if (bytes == NULL)
        return NULL;

    hash = clawt_screen_hash_bytes(bytes);

    if (stamp_out != NULL)
        *stamp_out = g_get_real_time();

    if (hash_out != NULL)
        *hash_out = g_strdup(hash);

    if (if_changed_from != NULL && hash != NULL &&
        g_strcmp0(if_changed_from, hash) == 0)
        return NULL;

    return g_steal_pointer(&bytes);
}

static gboolean
host_observe_can_input(ClawtObservable *observable)
{
    ClawtHostComputer *self = CLAWT_HOST_COMPUTER(observable);

    return self->desktop != NULL;
}

static gboolean
host_observe_send_input(ClawtObservable  *observable,
                        ClawtInputEvent  *event,
                        GError          **error)
{
    ClawtHostComputer *self = CLAWT_HOST_COMPUTER(observable);

    if (self->desktop == NULL) {
        g_set_error_literal(error, CLAWT_ERROR, CLAWT_ERROR_NOT_SUPPORTED,
                            "this agent has no desktop to send anything to");
        return FALSE;
    }

    if (host_backend(self) == CLAWT_DESKTOP_BACKEND_GNOME) {
        g_auto(GStrv) argv = clawt_screen_gnome_input_argv(event);
        g_autoptr(GSubprocess) process = NULL;
        g_autofree gchar *err = NULL;

        if (argv == NULL) {
            g_set_error_literal(error, CLAWT_ERROR,
                                CLAWT_ERROR_INVALID_ARGUMENT,
                                "there is nothing to send: a key or a "
                                "string was asked for and none was given");
            return FALSE;
        }

        process = g_subprocess_newv((const gchar * const *)argv,
                                    G_SUBPROCESS_FLAGS_STDOUT_SILENCE |
                                    G_SUBPROCESS_FLAGS_STDERR_PIPE, error);

        if (process == NULL)
            return FALSE;

        if (!g_subprocess_communicate_utf8(process, NULL, NULL, NULL, &err,
                                           error))
            return FALSE;

        if (g_subprocess_get_exit_status(process) != 0) {
            g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_FAILED,
                        "the desktop refused: %s",
                        (err != NULL && *g_strstrip(err) != '\0')
                        ? err : "no reason given");
            return FALSE;
        }

        return TRUE;
    }

    {
        const gchar *socket_path =
            clawt_desktop_get_socket_path(self->desktop);
        g_autoptr(JsonNode) arguments = NULL;
        g_autoptr(JsonNode) result = NULL;
        const gchar *tool;

        /*
         * A click is two calls here and one on GNOME.  gowl's
         * send_mouse presses wherever the pointer already is, so a click
         * that skipped the move would land at the last place anything
         * touched -- which during a takeover is wherever the *agent*
         * left it.
         */
        if (event->kind == CLAWT_INPUT_CLICK) {
            g_autoptr(ClawtInputEvent) move =
                clawt_input_event_new(CLAWT_INPUT_MOVE);
            g_autoptr(JsonNode) move_arguments = NULL;
            g_autoptr(JsonNode) move_result = NULL;
            const gchar *move_tool;

            move->x = event->x;
            move->y = event->y;
            move_tool = clawt_screen_gowl_input_tool(move, &move_arguments);
            move_result = clawt_mcp_socket_call(socket_path, move_tool,
                                                move_arguments, 10, error);

            if (move_result == NULL)
                return FALSE;
        }

        tool = clawt_screen_gowl_input_tool(event, &arguments);

        if (tool == NULL) {
            g_set_error_literal(error, CLAWT_ERROR,
                                CLAWT_ERROR_INVALID_ARGUMENT,
                                "there is nothing to send: a key or a "
                                "string was asked for and none was given");
            return FALSE;
        }

        result = clawt_mcp_socket_call(socket_path, tool, arguments, 10,
                                       error);

        return result != NULL;
    }
}

/*
 * The size of the screen this agent can see, asked once and remembered.
 *
 * Not remembered for ever: a monitor change is real, and a cached size
 * that outlived one would put every click in the wrong place with
 * nothing to say why. It is re-asked whenever a watch starts, which is
 * the only moment a client has to notice.
 *
 * Both backends already offer this among the *observing* tools, so
 * asking costs no new grant.
 */
static gboolean
host_query_geometry(ClawtHostComputer *self, guint *width, guint *height)
{
    g_autofree gchar *json = NULL;
    g_autoptr(JsonParser) parser = NULL;
    JsonArray *monitors;
    JsonObject *first;

    if (self->desktop == NULL)
        return FALSE;

    if (host_backend(self) == CLAWT_DESKTOP_BACKEND_GNOME) {
        g_auto(GStrv) argv = clawt_screen_gnome_monitors_argv();
        g_autoptr(GSubprocess) process = NULL;
        g_autofree gchar *out = NULL;

        process = g_subprocess_newv((const gchar * const *)argv,
                                    G_SUBPROCESS_FLAGS_STDOUT_PIPE |
                                    G_SUBPROCESS_FLAGS_STDERR_SILENCE, NULL);

        if (process == NULL)
            return FALSE;

        if (!g_subprocess_communicate_utf8(process, NULL, NULL, &out, NULL,
                                           NULL) ||
            g_subprocess_get_exit_status(process) != 0)
            return FALSE;

        json = clawt_screen_parse_gdbus_string(out);
    } else {
        g_autoptr(JsonNode) result = NULL;

        result = clawt_mcp_socket_call(
            clawt_desktop_get_socket_path(self->desktop),
            "list_monitors", NULL, 10, NULL);

        if (result == NULL)
            return FALSE;

        json = clawt_mcp_socket_result_text(result);
    }

    if (json == NULL)
        return FALSE;

    parser = json_parser_new();

    if (!json_parser_load_from_data(parser, json, -1, NULL))
        return FALSE;

    if (json_node_get_node_type(json_parser_get_root(parser)) !=
        JSON_NODE_ARRAY)
        return FALSE;

    monitors = json_node_get_array(json_parser_get_root(parser));

    if (json_array_get_length(monitors) == 0)
        return FALSE;

    first = json_array_get_object_element(monitors, 0);

    if (first == NULL)
        return FALSE;

    if (width != NULL)
        *width = (guint)json_object_get_int_member_with_default(first,
                                                                "width", 0);

    if (height != NULL)
        *height = (guint)json_object_get_int_member_with_default(first,
                                                                 "height", 0);

    return TRUE;
}

static gboolean
host_observe_geometry(ClawtObservable *observable, guint *width,
                      guint *height)
{
    ClawtHostComputer *self = CLAWT_HOST_COMPUTER(observable);
    guint w = 0;
    guint h = 0;

    if (!host_query_geometry(self, &w, &h) || w == 0 || h == 0)
        return FALSE;

    if (width != NULL)
        *width = w;

    if (height != NULL)
        *height = h;

    return TRUE;
}

/*
 * The focused window's title, for a saved-steps checkpoint.  Through the
 * same observing tools as a frame: gowl's get_focused_client, or the
 * extension's window list on GNOME -- neither needs a grant the screen
 * view does not already have.
 */
static gchar *
host_observe_focused_title(ClawtObservable *observable, GError **error)
{
    ClawtHostComputer *self = CLAWT_HOST_COMPUTER(observable);
    g_autofree gchar *json = NULL;
    gchar *title = NULL;

    if (self->desktop == NULL) {
        g_set_error_literal(error, CLAWT_ERROR, CLAWT_ERROR_NOT_SUPPORTED,
                            "this agent has no desktop to ask about its "
                            "windows");
        return NULL;
    }

    if (host_backend(self) == CLAWT_DESKTOP_BACKEND_GNOME) {
        g_auto(GStrv) argv = clawt_screen_gnome_windows_argv();
        g_autoptr(GSubprocess) process = NULL;
        g_autofree gchar *out = NULL;
        g_autofree gchar *err = NULL;

        process = g_subprocess_newv((const gchar * const *)argv,
                                    G_SUBPROCESS_FLAGS_STDOUT_PIPE |
                                    G_SUBPROCESS_FLAGS_STDERR_PIPE, error);

        if (process == NULL)
            return NULL;

        if (!g_subprocess_communicate_utf8(process, NULL, NULL, &out, &err,
                                           error))
            return NULL;

        if (g_subprocess_get_exit_status(process) != 0) {
            g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_FAILED,
                        "the desktop would not list its windows: %s",
                        (err != NULL && *g_strstrip(err) != '\0')
                        ? err : "no reason given");
            return NULL;
        }

        json = clawt_screen_parse_gdbus_string(out);
    } else {
        g_autoptr(JsonNode) result = NULL;

        result = clawt_mcp_socket_call(
            clawt_desktop_get_socket_path(self->desktop),
            "get_focused_client", NULL, 10, error);

        if (result == NULL)
            return NULL;

        json = clawt_mcp_socket_result_text(result);
    }

    if (!clawt_screen_parse_focused_title(json, &title, error))
        return NULL;

    return title;
}

static void
host_observable_init(ClawtObservableInterface *iface)
{
    iface->observe_start = host_observe_start;
    iface->observe_frame = host_observe_frame;
    iface->observe_can_input = host_observe_can_input;
    iface->observe_send_input = host_observe_send_input;
    iface->observe_geometry = host_observe_geometry;
    iface->observe_focused_title = host_observe_focused_title;

    /*
     * observe_viewer_uri is left refusing.  There is no VNC server in
     * front of somebody's own session, and inventing one -- starting
     * wayvnc, say -- would be clawtilla putting a remote-desktop
     * listener on the operator's machine because they opened a tab.
     */
}

/*
 * The host is already there, so provisioning is only a check that the
 * confinement asked for can actually be applied.  Doing it here rather than
 * at the first command means a missing bwrap surfaces when the agent
 * starts, not three turns into a conversation.
 */
static gboolean
host_provision(ClawtComputer *computer, GError **error)
{
    ClawtHostComputer *self = CLAWT_HOST_COMPUTER(computer);
    GPtrArray *mounts;
    guint i;

    /*
     * A declared mount is a statement that the agent may reach that
     * directory.  On a container it becomes a real mount and the kernel
     * enforces it; on the host there is nothing to enforce it, so the
     * sources are added to what the sandbox allows.  Without this an
     * agent is handed an exchange directory it is then refused access
     * to, which reads as a bug in the confinement rather than as the
     * mount never having been applied.
     */
    mounts = clawt_computer_get_mounts(computer);

    for (i = 0; mounts != NULL && i < mounts->len; i++) {
        ClawtMount *mount = g_ptr_array_index(mounts, i);

        clawt_sandbox_add_mount_path(
            self->sandbox, clawt_mount_get_source(mount),
            clawt_mount_get_mode(mount) == CLAWT_MOUNT_MODE_RW);
    }

    if (!clawt_sandbox_is_available(self->sandbox, error)) {
        clawt_computer_set_state(computer, CLAWT_COMPUTER_STATE_ERROR,
                                 (error != NULL && *error != NULL)
                                 ? (*error)->message : NULL);
        return FALSE;
    }

    clawt_computer_set_state(computer, CLAWT_COMPUTER_STATE_RUNNING, NULL);

    return TRUE;
}

static gboolean
host_start(ClawtComputer *computer, GError **error)
{
    return host_provision(computer, error);
}

static gboolean
host_stop(ClawtComputer *computer, GError **error)
{
    (void)error;

    /*
     * Nothing to stop.  The host outlives the agent, which is exactly why
     * this backend needs confinement rather than isolation.
     */
    clawt_computer_set_state(computer, CLAWT_COMPUTER_STATE_STOPPED, NULL);

    return TRUE;
}

/*
 * How long SIGTERM is given before SIGKILL, when the leader does not
 * die on its own.  The same pause process_runtime uses between the two
 * signals.  Short on purpose: a one-second timeout is asserted to
 * return in under three, and a cancel is asserted to return at once.
 */
#define HOST_EXEC_KILL_GRACE_USEC ((gint64)200 * 1000)
#define HOST_EXEC_POLL_MS (50)

typedef struct ExecWait ExecWait;

typedef struct {
    ExecWait    *wait;
    gint         fd;
    gboolean     eof;
    gint         read_errno;

    /*
     * Bounded as it is read (VENTURE #786).  It was a GString cut to
     * CLAWT_COMPUTER_MAX_OUTPUT_BYTES after the command ended, so `yes`
     * grew the daemon until it ran out of memory.
     */
    ClawtExecOutput *text;
    GSource     *source;
    const gchar *which;
} ExecPipe;

struct ExecWait {
    GPid          pid;
    gint          pidfd;
    gboolean      grouped;
    gboolean      reaped;
    gboolean      exited;
    gint          wait_status;
    gboolean      timed_out;
    gboolean      cancelled;
    gboolean      kill_sent;
    gboolean      abandoned;
    gboolean      stop;
    gboolean      pushed;
    gint          cancel_flag;
    gint          wake_read;
    gint          wake_write;
    GMainLoop    *loop;
    GMainContext *context;
    GSource      *grace;
    GSource      *exit_source;
    GSource      *wake_source;
    GSource      *timeout_source;
    ExecPipe      out;
    ExecPipe      err;
};

static gboolean host_exec_on_grace(gpointer user_data);

/*
 * Same encoding waitpid(2) would have stored.  A killed child is the
 * signal number in the low bits, which is what WIFSIGNALED reads back.
 */
static gint
host_exec_status_from_siginfo(const siginfo_t *info)
{
    switch (info->si_code) {
    case CLD_EXITED:
        return W_EXITCODE(info->si_status, 0);
    case CLD_KILLED:
        return info->si_status;
    case CLD_DUMPED:
        return info->si_status | WCOREFLAG;
    default:
        return W_EXITCODE(1, 0);
    }
}

/* Documented on clawt_exec_result_new(): -1 when the child was signalled. */
static gint
host_exec_exit_code(gint wait_status)
{
    if (WIFEXITED(wait_status))
        return WEXITSTATUS(wait_status);

    return -1;
}

static void
host_exec_clear_text(ExecWait *wait)
{
    g_clear_pointer(&wait->out.text, clawt_exec_output_free);
    g_clear_pointer(&wait->err.text, clawt_exec_output_free);
}

/*
 * Detach the read source and close the fd.  Safe to call twice, and
 * safe from inside the source's own callback: the context holds a ref
 * until the callback returns.
 */
static void
host_exec_close_pipe(ExecPipe *pipe)
{
    if (pipe->source != NULL) {
        g_source_destroy(pipe->source);
        g_source_unref(pipe->source);
        pipe->source = NULL;
    }

    if (pipe->fd >= 0) {
        (void)close(pipe->fd);
        pipe->fd = -1;
    }

    pipe->eof = TRUE;
}

/*
 * The group id is ours only while two things are still true: we put
 * this leader in its own group, and we have not reaped it.  An unreaped
 * zombie holds the pid, and with it the pgid, so kill(-pid) cannot land
 * on a recycled number.  After the reap that number is free, and it is
 * never signalled again.  The leader itself is signalled separately
 * when it has left the group (setsid) and is not yet a zombie.
 */
static void
host_exec_signal_group(ExecWait *wait, gint sig)
{
    if (wait->pid <= 1 || wait->stop)
        return;

    if (wait->grouped && !wait->reaped)
        (void)kill(-(pid_t)wait->pid, sig);

    if (!wait->exited)
        (void)kill((pid_t)wait->pid, sig);
}

static void
host_exec_consider_done(ExecWait *wait)
{
    if (wait->stop || wait->loop == NULL)
        return;

    if (wait->timed_out || wait->cancelled) {
        /*
         * The kill has to have been sent.  Closing the pipes is not
         * enough: a child that ignores SIGTERM is still alive until
         * SIGKILL, and the caller is told the command was stopped.
         */
        if (wait->kill_sent && (wait->exited || wait->abandoned))
            g_main_loop_quit(wait->loop);

        return;
    }

    if (wait->exited && wait->out.eof && wait->err.eof)
        g_main_loop_quit(wait->loop);
}

static void
host_exec_arm_grace(ExecWait *wait)
{
    if (wait->grace != NULL || wait->context == NULL)
        return;

    wait->grace = g_timeout_source_new(0);
    g_source_set_ready_time(wait->grace,
                            g_get_monotonic_time() +
                            HOST_EXEC_KILL_GRACE_USEC);
    g_source_set_callback(wait->grace, host_exec_on_grace, wait, NULL);
    g_source_attach(wait->grace, wait->context);
}

/*
 * Record the leader's exit without reaping it.
 *
 * A normal exit leaves the group alone.  `sleep 60 >/dev/null &` is
 * then still running when the call returns, which is what a normal
 * exit means.  A background job that holds the pipes never gets here
 * as a success: the pipes stay open, the deadline fires, and that path
 * kills the group.
 *
 * Once a kill is in progress, the leader dying is the moment to
 * SIGKILL whatever it left behind and return, instead of sitting out
 * the rest of the grace.  The leader stays a zombie so the pgid is
 * still ours for that SIGKILL.
 */
static void
host_exec_note_exit(ExecWait *wait, gint status)
{
    if (wait->exited)
        return;

    wait->wait_status = status;
    wait->exited = TRUE;

    if (!wait->timed_out && !wait->cancelled) {
        host_exec_consider_done(wait);
        return;
    }

    if (!wait->kill_sent) {
        host_exec_signal_group(wait, SIGKILL);
        wait->kill_sent = TRUE;
        host_exec_close_pipe(&wait->out);
        host_exec_close_pipe(&wait->err);
    }

    host_exec_consider_done(wait);
}

static gboolean
host_exec_on_grace(gpointer user_data)
{
    ExecWait *wait = user_data;

    if (wait->stop)
        return G_SOURCE_REMOVE;

    if (!wait->kill_sent) {
        host_exec_signal_group(wait, SIGKILL);
        wait->kill_sent = TRUE;
    }

    host_exec_close_pipe(&wait->out);
    host_exec_close_pipe(&wait->err);

    /*
     * Still not exited: uninterruptible sleep, or the signal has not
     * been delivered yet.  Stop waiting.  The reap hands the pid to the
     * default context rather than block the caller.
     */
    if (!wait->exited)
        wait->abandoned = TRUE;

    host_exec_consider_done(wait);

    return G_SOURCE_REMOVE;
}

/*
 * Idempotent.  SIGTERM first.  If the leader is still alive it usually
 * dies on that, and note_exit finishes with SIGKILL without the grace.
 * The grace is the backstop for a leader that has already exited
 * (`sleep &`) or that ignores SIGTERM.
 */
static void
host_exec_begin_kill(ExecWait *wait, gboolean is_timeout)
{
    if (wait->timed_out || wait->cancelled || wait->stop)
        return;

    if (is_timeout)
        wait->timed_out = TRUE;
    else
        wait->cancelled = TRUE;

    host_exec_signal_group(wait, SIGTERM);
    host_exec_arm_grace(wait);
}

static gboolean
host_exec_on_pidfd(gint fd, GIOCondition condition, gpointer user_data)
{
    ExecWait *wait = user_data;
    siginfo_t info;

    (void)condition;

    if (wait->stop)
        return G_SOURCE_REMOVE;

    if (g_atomic_int_get(&wait->cancel_flag))
        host_exec_begin_kill(wait, FALSE);

    /*
     * WNOWAIT: take the status, leave the zombie.  Reaping here would
     * free the pgid while a background child might still need killing
     * at the deadline.  host_exec_reap() collects it last.
     */
    memset(&info, 0, sizeof(info));

    if (waitid(P_PIDFD, (id_t)fd, &info, WEXITED | WNOHANG | WNOWAIT) != 0) {
        if (errno == EINTR)
            return G_SOURCE_CONTINUE;

        /*
         * ECHILD: something else reaped it.  The pid is no longer ours,
         * so never signal it again.
         */
        wait->wait_status = W_EXITCODE(1, 0);
        wait->exited = TRUE;
        wait->reaped = TRUE;
        host_exec_consider_done(wait);
        return G_SOURCE_REMOVE;
    }

    if (info.si_pid == 0)
        return G_SOURCE_CONTINUE;

    host_exec_note_exit(wait, host_exec_status_from_siginfo(&info));

    return G_SOURCE_REMOVE;
}

/* Same watch, polled, when pidfd_open(2) is not there.  Does not reap. */
static gboolean
host_exec_on_poll(gpointer user_data)
{
    ExecWait *wait = user_data;
    siginfo_t info;
    int rc;

    if (wait->stop)
        return G_SOURCE_REMOVE;

    if (g_atomic_int_get(&wait->cancel_flag))
        host_exec_begin_kill(wait, FALSE);

    do {
        memset(&info, 0, sizeof(info));
        rc = waitid(P_PID, (id_t)wait->pid, &info,
                    WEXITED | WNOHANG | WNOWAIT);
    } while (rc != 0 && errno == EINTR);

    if (rc != 0) {
        wait->wait_status = W_EXITCODE(1, 0);
        wait->exited = TRUE;
        wait->reaped = TRUE;
        host_exec_consider_done(wait);
        return G_SOURCE_REMOVE;
    }

    if (info.si_pid == 0)
        return G_SOURCE_CONTINUE;

    host_exec_note_exit(wait, host_exec_status_from_siginfo(&info));

    return G_SOURCE_REMOVE;
}

static gboolean
host_exec_on_timeout(gpointer user_data)
{
    ExecWait *wait = user_data;

    if (!wait->stop)
        host_exec_begin_kill(wait, TRUE);

    return G_SOURCE_REMOVE;
}

/*
 * Runs on the thread that cancelled, which is not this wait's thread.
 * It must not touch a GSource and must not invoke the context: that
 * deadlocks against g_cancellable_disconnect.  A byte on the pipe is
 * the whole handoff.
 */
static void
host_exec_on_cancel(GCancellable *caller, gpointer user_data)
{
    ExecWait *wait = user_data;
    gssize wrote;

    (void)caller;

    g_atomic_int_set(&wait->cancel_flag, 1);

    if (wait->wake_write < 0)
        return;

    do {
        wrote = write(wait->wake_write, "x", 1);
    } while (wrote < 0 && errno == EINTR);
}

static gboolean
host_exec_on_wake(gint fd, GIOCondition condition, gpointer user_data)
{
    ExecWait *wait = user_data;
    gchar buffer[64];

    (void)fd;
    (void)condition;

    if (wait->stop)
        return G_SOURCE_REMOVE;

    while (read(wait->wake_read, buffer, sizeof(buffer)) > 0)
        ;

    if (g_atomic_int_get(&wait->cancel_flag))
        host_exec_begin_kill(wait, FALSE);

    return G_SOURCE_CONTINUE;
}

static gboolean
host_exec_on_pipe(gint fd, GIOCondition condition, gpointer user_data)
{
    ExecPipe *pipe = user_data;
    gchar buffer[4096];
    gssize n;

    (void)condition;

    if (pipe->wait->stop)
        return G_SOURCE_REMOVE;

    if (g_atomic_int_get(&pipe->wait->cancel_flag))
        host_exec_begin_kill(pipe->wait, FALSE);

    for (;;) {
        n = read(fd, buffer, sizeof(buffer));

        if (n > 0) {
            clawt_exec_output_append(pipe->text, buffer, (gsize)n);
            continue;
        }

        if (n < 0 && errno == EINTR)
            continue;

        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK))
            return G_SOURCE_CONTINUE;

        break;
    }

    if (n < 0)
        pipe->read_errno = errno;

    host_exec_close_pipe(pipe);
    host_exec_consider_done(pipe->wait);

    return G_SOURCE_REMOVE;
}

/*
 * Parent side of the group.  EACCES and ESRCH are expected: the child
 * already exec'd into another session, or it is already gone.  getpgid
 * is what decides.  A leader that called setsid is still its own pgid,
 * and it is still our unreaped child, so kill(-pid) reaches that new
 * group and nobody else's.
 */
static void
host_exec_claim_group(ExecWait *wait)
{
    pid_t pgid;

    if (wait->pid <= 1)
        return;

    /* EACCES, ESRCH and EPERM are all "not our group anymore". */
    (void)setpgid((pid_t)wait->pid, (pid_t)wait->pid);

    pgid = getpgid((pid_t)wait->pid);

    if (pgid == (pid_t)wait->pid)
        wait->grouped = TRUE;
}

static gboolean
host_exec_arm_pipe(ExecWait *wait, ExecPipe *pipe)
{
    if (pipe->fd < 0) {
        pipe->read_errno = EIO;
        pipe->eof = TRUE;
        return FALSE;
    }

    if (!g_unix_set_fd_nonblocking(pipe->fd, TRUE, NULL)) {
        pipe->read_errno = errno != 0 ? errno : EIO;
        host_exec_close_pipe(pipe);
        return FALSE;
    }

    pipe->source = g_unix_fd_source_new(pipe->fd,
                                        G_IO_IN | G_IO_HUP | G_IO_ERR);
    g_source_set_callback(pipe->source, G_SOURCE_FUNC(host_exec_on_pipe),
                          pipe, NULL);
    g_source_attach(pipe->source, wait->context);

    return TRUE;
}

/* Reap, on the default context, a leader the grace stopped waiting for. */
static void
host_exec_abandoned(GPid pid, gint wait_status, gpointer user_data)
{
    (void)wait_status;
    (void)user_data;

    g_spawn_close_pid(pid);
}

/*
 * Every kill is behind us.  The zombie has held the pid and the pgid
 * for those signals; collect it now.  A leader that has not exited
 * (uninterruptible sleep) is handed to the default context, which is
 * not this wait's private one -- the caller popped that first -- and
 * is never signalled again.
 */
static void
host_exec_reap(ExecWait *wait)
{
    siginfo_t info;
    int rc;

    if (wait->pid <= 0 || wait->reaped) {
        if (wait->pidfd >= 0) {
            (void)close(wait->pidfd);
            wait->pidfd = -1;
        }

        return;
    }

    do {
        memset(&info, 0, sizeof(info));

        if (wait->pidfd >= 0)
            rc = waitid(P_PIDFD, (id_t)wait->pidfd, &info,
                        WEXITED | WNOHANG);
        else
            rc = waitid(P_PID, (id_t)wait->pid, &info, WEXITED | WNOHANG);
    } while (rc != 0 && errno == EINTR);

    if (rc == 0 && info.si_pid != 0) {
        if (!wait->exited)
            wait->wait_status = host_exec_status_from_siginfo(&info);

        wait->exited = TRUE;
        wait->reaped = TRUE;
        g_spawn_close_pid(wait->pid);
    } else if (rc != 0 && errno == ECHILD) {
        wait->exited = TRUE;
        wait->reaped = TRUE;
    } else if (wait->exited) {
        do {
            memset(&info, 0, sizeof(info));

            if (wait->pidfd >= 0)
                rc = waitid(P_PIDFD, (id_t)wait->pidfd, &info, WEXITED);
            else
                rc = waitid(P_PID, (id_t)wait->pid, &info, WEXITED);
        } while (rc != 0 && errno == EINTR);

        wait->reaped = TRUE;

        if (rc == 0)
            g_spawn_close_pid(wait->pid);
    } else {
        g_child_watch_add(wait->pid, host_exec_abandoned, NULL);
        g_debug("host computer: pid %" G_PID_FORMAT " was not reaped "
                "after SIGKILL; the main loop will reap it when it exits",
                wait->pid);
        wait->abandoned = TRUE;
        wait->reaped = TRUE;
    }

    if (wait->pidfd >= 0) {
        (void)close(wait->pidfd);
        wait->pidfd = -1;
    }
}

static void
host_exec_finish_wait(ExecWait *wait, GCancellable *cancellable,
                      gulong cancelled_id)
{
    wait->stop = TRUE;

    if (cancelled_id != 0 && cancellable != NULL)
        g_cancellable_disconnect(cancellable, cancelled_id);

    if (wait->timeout_source != NULL) {
        g_source_destroy(wait->timeout_source);
        g_source_unref(wait->timeout_source);
        wait->timeout_source = NULL;
    }

    if (wait->grace != NULL) {
        g_source_destroy(wait->grace);
        g_source_unref(wait->grace);
        wait->grace = NULL;
    }

    if (wait->exit_source != NULL) {
        g_source_destroy(wait->exit_source);
        g_source_unref(wait->exit_source);
        wait->exit_source = NULL;
    }

    if (wait->wake_source != NULL) {
        g_source_destroy(wait->wake_source);
        g_source_unref(wait->wake_source);
        wait->wake_source = NULL;
    }

    host_exec_close_pipe(&wait->out);
    host_exec_close_pipe(&wait->err);

    if (wait->wake_read >= 0) {
        (void)close(wait->wake_read);
        wait->wake_read = -1;
    }

    if (wait->wake_write >= 0) {
        (void)close(wait->wake_write);
        wait->wake_write = -1;
    }

    /*
     * Pop before the reap.  g_child_watch_add attaches to the thread
     * default context, and the private one is about to be dropped.
     */
    if (wait->pushed && wait->context != NULL) {
        g_main_context_pop_thread_default(wait->context);
        wait->pushed = FALSE;
    }

    host_exec_reap(wait);

    if (wait->context != NULL) {
        while (g_main_context_iteration(wait->context, FALSE))
            ;
    }

    g_clear_pointer(&wait->loop, g_main_loop_unref);
}

/*
 * Parent side of the group, then wait on a private context.
 *
 * The leader is watched with waitid(WNOWAIT) through a pidfd, not a
 * GLib child watch and not GSubprocess.  Both of those reap on a
 * worker as soon as the leader exits, and the deadline may still have
 * to signal the group after that -- the sleep in `bash -c 'sleep 60 &'`
 * is the case.  Reaping first would free the pgid for the kernel to
 * reuse.
 */
static void
host_exec_watch(ExecWait *wait, guint timeout_seconds,
                GCancellable *cancellable)
{
    gulong cancelled_id = 0;
    gint wake_fds[2];
    gboolean pipes_ok;

    host_exec_claim_group(wait);

    wait->context = g_main_context_new();
    g_main_context_push_thread_default(wait->context);
    wait->pushed = TRUE;
    wait->loop = g_main_loop_new(wait->context, FALSE);

    if (wait->pidfd < 0)
        wait->pidfd = -1;

    if (wait->pid > 0) {
        wait->pidfd = pidfd_open((pid_t)wait->pid, 0);

        if (wait->pidfd >= 0) {
            wait->exit_source = g_unix_fd_source_new(wait->pidfd, G_IO_IN);
            g_source_set_callback(wait->exit_source,
                                  G_SOURCE_FUNC(host_exec_on_pidfd),
                                  wait, NULL);
        } else {
            wait->pidfd = -1;
            wait->exit_source = g_timeout_source_new(HOST_EXEC_POLL_MS);
            g_source_set_callback(wait->exit_source, host_exec_on_poll,
                                  wait, NULL);
        }

        g_source_attach(wait->exit_source, wait->context);
    }

    pipes_ok = host_exec_arm_pipe(wait, &wait->out) &&
               host_exec_arm_pipe(wait, &wait->err);

    wake_fds[0] = -1;
    wake_fds[1] = -1;

    if (g_unix_open_pipe(wake_fds, O_CLOEXEC | O_NONBLOCK, NULL)) {
        wait->wake_read = wake_fds[0];
        wait->wake_write = wake_fds[1];
        wait->wake_source = g_unix_fd_source_new(wait->wake_read, G_IO_IN);
        g_source_set_callback(wait->wake_source,
                              G_SOURCE_FUNC(host_exec_on_wake),
                              wait, NULL);
        g_source_attach(wait->wake_source, wait->context);
    }

    /*
     * Exact monotonic deadline.  g_timeout_source_new_seconds() can
     * coalesce, and a one-second timeout that fires a second late
     * blows the "came back in under three" assertion once the grace
     * is added.  Attached to the context we pushed, not the default:
     * g_timeout_add_seconds() would never run here.
     */
    if (timeout_seconds > 0) {
        wait->timeout_source = g_timeout_source_new(0);
        g_source_set_ready_time(wait->timeout_source,
                                g_get_monotonic_time() +
                                (gint64)timeout_seconds * G_USEC_PER_SEC);
        g_source_set_callback(wait->timeout_source, host_exec_on_timeout,
                              wait, NULL);
        g_source_attach(wait->timeout_source, wait->context);
    }

    if (cancellable != NULL)
        cancelled_id = g_cancellable_connect(
            cancellable, G_CALLBACK(host_exec_on_cancel), wait, NULL);

    if (!pipes_ok) {
        /*
         * Cannot read without blocking, so do not enter the loop at
         * all.  SIGKILL and let the reap hand off anything still alive.
         * A timeout of 0 would otherwise wait forever.
         */
        host_exec_signal_group(wait, SIGKILL);
        wait->kill_sent = TRUE;
        host_exec_close_pipe(&wait->out);
        host_exec_close_pipe(&wait->err);
        g_main_loop_quit(wait->loop);
    } else if (g_atomic_int_get(&wait->cancel_flag) ||
               (cancellable != NULL &&
                g_cancellable_is_cancelled(cancellable))) {
        host_exec_begin_kill(wait, FALSE);
    }

    if (!wait->stop)
        g_main_loop_run(wait->loop);

    host_exec_finish_wait(wait, cancellable, cancelled_id);
}

/*
 * Translates an in-computer path to where it really is on this machine.
 *
 * A host computer has no mount namespace, so a mount is not a mount: it is
 * a promise that a path inside the agent's world means a directory
 * outside it.  Nothing enforces that promise for us, so the translation
 * happens here -- otherwise an agent told its exchange is at
 * /mnt/clawtilla/exchange would be refused for using the path it was
 * given, which is a maddening thing to debug.
 *
 * The result still goes through the confinement check: this maps a path,
 * it does not bless one.
 */
static gchar *
translate_mount_path(ClawtComputer *computer, const gchar *path)
{
    GPtrArray *mounts;
    guint i;

    if (path == NULL)
        return NULL;

    mounts = clawt_computer_get_mounts(computer);

    for (i = 0; mounts != NULL && i < mounts->len; i++) {
        ClawtMount *mount = g_ptr_array_index(mounts, i);
        const gchar *target = clawt_mount_get_target(mount);
        gsize length;

        if (target == NULL || !g_str_has_prefix(path, target))
            continue;

        length = strlen(target);

        /*
         * A prefix match is not enough: "/mnt/clawtillax" starts with
         * "/mnt/clawtilla" and is somewhere else.
         */
        if (path[length] != '\0' && path[length] != G_DIR_SEPARATOR)
            continue;

        return g_build_filename(clawt_mount_get_source(mount),
                                path + length, NULL);
    }

    return clawt_expand_path(path);
}

/*
 * Whether a path falls inside a mount declared read-only.
 */
static gboolean
mount_is_read_only(ClawtComputer *computer, const gchar *path)
{
    GPtrArray *mounts = clawt_computer_get_mounts(computer);
    g_autofree gchar *resolved = clawt_canonicalize_missing(path);
    gboolean read_only = FALSE;
    gsize best = 0;
    gboolean found = FALSE;
    guint i;

    for (i = 0; mounts != NULL && i < mounts->len; i++) {
        ClawtMount *mount = g_ptr_array_index(mounts, i);
        g_autofree gchar *source =
            clawt_canonicalize_missing(clawt_mount_get_source(mount));
        gboolean ro = (clawt_mount_get_mode(mount) == CLAWT_MOUNT_MODE_RO);
        gsize length;

        if (source == NULL || !clawt_path_is_within(resolved, source))
            continue;

        /*
         * The most specific grant wins, so a read-write mount nested
         * inside a read-only one -- which is how the exchange gives an
         * agent its own directory -- still permits writing, and a
         * read-only one nested inside a read-write one forbids it.  It
         * used to be whichever matched *last*, which is the declaration
         * order: `[{~/proj/keys ro}, {~/proj rw}]` left the keys
         * writable to put_file (VENTURE #788).  On a tie, read-only.
         */
        length = strlen(source);

        if (!found || length > best || (length == best && ro)) {
            found = TRUE;
            best = length;
            read_only = ro;
        }
    }

    return read_only;
}

/*
 * Rewrites every argument that names a mount target.
 *
 * Whole arguments only: rewriting inside a longer string would mean
 * guessing at quoting and would change text the agent meant literally.
 */
static GStrv
translate_argv(ClawtComputer *computer, const gchar * const *argv)
{
    g_autoptr(GPtrArray) out = g_ptr_array_new();
    gsize i;

    for (i = 0; argv != NULL && argv[i] != NULL; i++) {
        if (g_path_is_absolute(argv[i]))
            g_ptr_array_add(out, translate_mount_path(computer, argv[i]));
        else
            g_ptr_array_add(out, g_strdup(argv[i]));
    }

    g_ptr_array_add(out, NULL);

    return (GStrv)g_ptr_array_free(g_steal_pointer(&out), FALSE);
}

/*
 * Runs in the child between fork and exec.
 *
 * Only async-signal-safe calls belong here.  setpgid and setpriority
 * both are.
 */
static void
host_child_setup(gpointer user_data)
{
    ClawtHostComputer *self = (ClawtHostComputer *)user_data;

    /*
     * Own process group before exec, so a timeout can signal this child
     * and the children it backgrounded together.  Failure is not fatal:
     * the parent tries again, and a group is signalled only when getpgid
     * says this leader still owns it.
     */
    (void)setpgid(0, 0);

    /*
     * The Landlock scope bwrap cannot apply: without it a box with
     * allow_network reaches every abstract unix socket on the machine.
     * A no-op outside bwrap.
     */
    clawt_sandbox_enter(self->sandbox);

    if (self->nice_level != 0 &&
        setpriority(PRIO_PROCESS, 0, self->nice_level) != 0) {
        /* Nothing safe to report from here; the parent cannot be told. */
    }
}

/*
 * A command's standard input, as a file descriptor holding @input from
 * offset 0: an anonymous memory file, so the text is never on a disk and
 * never in a pipe somebody has to keep feeding while the child's output
 * is read.  The child reads it like any file.
 *
 * Returns: the descriptor, or -1 with @error set
 */
static gint
host_input_fd(const gchar *input, GError **error)
{
    gsize length = strlen(input);
    gsize done = 0;
    gint fd;

    fd = memfd_create("clawtilla-stdin", MFD_CLOEXEC);
    if (fd < 0) {
        gint saved = errno;

        g_set_error(error, G_IO_ERROR, g_io_error_from_errno(saved),
                    "could not make the command's input: %s",
                    g_strerror(saved));
        return -1;
    }

    while (done < length) {
        gssize wrote = write(fd, input + done, length - done);

        if (wrote < 0 && errno == EINTR)
            continue;
        if (wrote <= 0) {
            gint saved = errno;

            g_set_error(error, G_IO_ERROR, g_io_error_from_errno(saved),
                        "could not write the command's input: %s",
                        g_strerror(saved));
            close(fd);
            return -1;
        }
        done += (gsize)wrote;
    }

    if (lseek(fd, 0, SEEK_SET) != 0) {
        gint saved = errno;

        g_set_error(error, G_IO_ERROR, g_io_error_from_errno(saved),
                    "could not rewind the command's input: %s",
                    g_strerror(saved));
        close(fd);
        return -1;
    }

    return fd;
}

static ClawtExecResult *
host_exec_full(ClawtComputer        *computer,
               const gchar * const  *argv,
               const gchar          *working_dir,
               const gchar          *input,
               guint                 timeout_seconds,
               GCancellable         *cancellable,
               GError              **error)
{
    ClawtHostComputer *self = CLAWT_HOST_COMPUTER(computer);
    gint input_fd = -1;
    gboolean spawned;
    g_auto(GStrv) wrapped = NULL;
    g_auto(GStrv) translated = NULL;
    g_auto(GStrv) environment = NULL;
    g_auto(GStrv) boxed = NULL;
    g_autofree gchar *cwd = NULL;
    g_autofree gchar *bounded_stdout = NULL;
    g_autofree gchar *bounded_stderr = NULL;
    ExecWait wait;
    GSpawnFlags flags;
    gint stdout_fd = -1;
    gint stderr_fd = -1;
    gboolean truncated = FALSE;
    gboolean stderr_truncated = FALSE;
    ClawtExecResult *result;

    /*
     * Mount targets are rewritten to where they really are before
     * anything is checked or run.  On a container the kernel does this;
     * on the host nothing does, so an agent using the path it was given
     * would be refused for naming its own exchange directory.
     */
    translated = translate_argv(computer, argv);

    /*
     * Checked before anything is spawned.  A command that would reach
     * outside the agent's boundary must never start, not be killed
     * afterwards.
     */
    if (!clawt_sandbox_check_argv(self->sandbox,
                                  (const gchar * const *)translated, error))
        return NULL;

    /*
     * And the binds checked for a second name before they are trusted:
     * a read-only file or a denied one with another hard link is
     * reachable around the mount, so the box would promise more than it
     * holds.  Refused rather than run, with the file named.
     */
    if (!clawt_sandbox_check_links(self->sandbox, error))
        return NULL;

    wrapped = clawt_sandbox_wrap_argv(self->sandbox,
                                      (const gchar * const *)translated);

    /*
     * The command gets the same allowlisted environment a supervised
     * agent process does.  It used to inherit the daemon's, which meant
     * every secret resolved for any agent -- and the operator's
     * SSH_AUTH_SOCK -- was readable by any host command an agent chose to
     * run.
     *
     * Under bwrap the sandbox owns TMPDIR, HOME and XDG_*: an agent's
     * env: replaces allowlisted names, and TMPDIR naming a directory the
     * box binds writable put the host's files back where the box's
     * private /tmp should have been.
     *
     * The block lives until spawn returns.  g_spawn reads it during the
     * call; it does not keep the pointer.
     */
    environment = clawt_build_child_environment(self->environment);
    boxed = clawt_sandbox_wrap_environment(
        self->sandbox, (const gchar * const *)environment);

    /*
     * The working directory is the root unless the call names another
     * (VENTURE #751).  With none named it used to be the daemon's own --
     * $HOME under systemd --user -- so `cat .netrc`, which has no slash
     * for the argument check to look at, read the operator's file under
     * `confine: workspace`.  docs/computers.org said it was pinned to the
     * root; now it is.  A relative directory is the root's too, as a
     * relative argument is (clawt_sandbox_path_is_allowed()).
     */
    {
        const gchar *root = clawt_sandbox_get_root(self->sandbox);

        if (working_dir == NULL)
            cwd = g_strdup(root);
        else if (root != NULL && working_dir[0] != '/' &&
                 working_dir[0] != '~')
            cwd = g_build_filename(root, working_dir, NULL);
        else
            cwd = clawt_expand_path(working_dir);
    }

    if (cwd != NULL && !clawt_sandbox_path_is_allowed(self->sandbox, cwd)) {
        g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_CONFINEMENT,
                    "'%s' is outside what this agent may reach",
                    cwd);
        return NULL;
    }

    /*
     * A root that is not there is refused, not swapped for the daemon's
     * own directory: that is the hole this closes.  Unconfined, there is
     * nothing to close -- the command may go anywhere -- so a workspace
     * not made yet leaves it where the daemon is, as before.
     */
    if (cwd != NULL && working_dir == NULL &&
        !g_file_test(cwd, G_FILE_TEST_IS_DIR) &&
        clawt_sandbox_get_mode(self->sandbox) == CLAWT_CONFINE_NONE)
        g_clear_pointer(&cwd, g_free);

    if (cwd != NULL && working_dir == NULL &&
        !g_file_test(cwd, G_FILE_TEST_IS_DIR)) {
        g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_COMPUTER_EXEC,
                    "this agent's working directory '%s' does not exist, so "
                    "the command was not run anywhere else instead", cwd);
        return NULL;
    }

    memset(&wait, 0, sizeof(wait));
    wait.pidfd = -1;
    wait.wake_read = -1;
    wait.wake_write = -1;
    wait.out.fd = -1;
    wait.err.fd = -1;
    wait.out.wait = &wait;
    wait.err.wait = &wait;
    wait.out.which = "stdout";
    wait.err.which = "stderr";
    wait.out.text = clawt_exec_output_new(CLAWT_COMPUTER_MAX_OUTPUT_BYTES);
    wait.err.text = clawt_exec_output_new(CLAWT_COMPUTER_MAX_OUTPUT_BYTES);

    /*
     * stdin from /dev/null, the same as GSubprocess with neither
     * STDIN_PIPE nor STDIN_INHERIT: a command that reads gets EOF
     * instead of the daemon's stdin.  PATH is the parent's, which is
     * what GSubprocess searched.  The pipes are close-on-exec in the
     * parent; the child inherits them as stdout and stderr, so a
     * grandchild can hold them -- which is why the group is killed
     * rather than the leader alone.
     *
     * Not GSubprocess.  It reaps on GLib's worker thread the moment the
     * leader exits, and the pgid would be free before a timeout could
     * signal the children the leader backgrounded.
     */
    flags = G_SPAWN_DO_NOT_REAP_CHILD | G_SPAWN_CLOEXEC_PIPES;

    if (wrapped[0] != NULL && strchr(wrapped[0], '/') == NULL)
        flags |= G_SPAWN_SEARCH_PATH;

    /*
     * Input, when there is any, is a file the child reads from the start
     * (host_input_fd()); without it stdin stays /dev/null as above.
     */
    if (input != NULL) {
        input_fd = host_input_fd(input, error);
        if (input_fd < 0) {
            host_exec_clear_text(&wait);
            return NULL;
        }
    }

    spawned = g_spawn_async_with_pipes_and_fds(
            cwd, (const gchar * const *)wrapped,
            (const gchar * const *)boxed, flags, host_child_setup, self,
            input_fd, -1, -1, NULL, NULL, 0,
            &wait.pid, NULL, &stdout_fd, &stderr_fd,
            error);

    /* The child has its own copy now, or there is no child. */
    if (input_fd >= 0)
        close(input_fd);

    if (!spawned) {
        g_prefix_error(error, "running %s: ", argv[0]);
        host_exec_clear_text(&wait);
        return NULL;
    }

    wait.out.fd = stdout_fd;
    wait.err.fd = stderr_fd;

    host_exec_watch(&wait, timeout_seconds, cancellable);

    /*
     * The deadline is reported before a cancel, because tripping the
     * cancellable to enforce it is how that wait ended: reading
     * G_IO_ERROR_CANCELLED first would tell the agent somebody
     * cancelled the command, rather than that it ran out of time.
     */
    if (wait.timed_out) {
        g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_TIMEOUT,
                    "'%s' did not finish within %u seconds and was stopped",
                    argv[0], timeout_seconds);
        host_exec_clear_text(&wait);
        g_main_context_unref(wait.context);
        return NULL;
    }

    if (wait.cancelled) {
        g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_CANCELLED,
                            "Operation was cancelled");
        host_exec_clear_text(&wait);
        g_main_context_unref(wait.context);
        return NULL;
    }

    if (wait.out.read_errno != 0 || wait.err.read_errno != 0) {
        gint errn;
        const gchar *which;

        if (wait.out.read_errno != 0) {
            errn = wait.out.read_errno;
            which = "stdout";
        } else {
            errn = wait.err.read_errno;
            which = "stderr";
        }

        g_set_error(error, G_IO_ERROR, G_IO_ERROR_FAILED,
                    "reading child %s: %s", which, g_strerror(errn));
        host_exec_clear_text(&wait);
        g_main_context_unref(wait.context);
        return NULL;
    }

    bounded_stdout = clawt_exec_output_finish(
        g_steal_pointer(&wait.out.text), "stdout", &truncated, error);

    if (bounded_stdout == NULL) {
        host_exec_clear_text(&wait);
        g_main_context_unref(wait.context);
        return NULL;
    }

    bounded_stderr = clawt_exec_output_finish(
        g_steal_pointer(&wait.err.text), "stderr", &stderr_truncated, error);

    if (bounded_stderr == NULL) {
        g_main_context_unref(wait.context);
        return NULL;
    }

    result = clawt_exec_result_new(host_exec_exit_code(wait.wait_status),
                                   bounded_stdout, bounded_stderr);
    clawt_exec_result_set_truncated(result, truncated || stderr_truncated);

    g_main_context_unref(wait.context);

    return result;
}


static ClawtExecResult *
host_exec(ClawtComputer        *computer,
          const gchar * const  *argv,
          const gchar          *working_dir,
          guint                 timeout_seconds,
          GCancellable         *cancellable,
          GError              **error)
{
    return host_exec_full(computer, argv, working_dir, NULL, timeout_seconds,
                          cancellable, error);
}

/* The same command with text on its stdin: checked and boxed identically. */
static ClawtExecResult *
host_exec_input(ClawtComputer        *computer,
                const gchar * const  *argv,
                const gchar          *working_dir,
                const gchar          *input,
                guint                 timeout_seconds,
                GCancellable         *cancellable,
                GError              **error)
{
    return host_exec_full(computer, argv, working_dir,
                          input != NULL ? input : "", timeout_seconds,
                          cancellable, error);
}

/*
 * Copying on the host is a copy, not a transfer -- but it still goes
 * through the confinement check, or an agent could write anywhere simply by
 * calling put_file instead of running cp.
 */
static gboolean
host_put_file(ClawtComputer  *computer,
              const gchar    *local_path,
              const gchar    *remote_path,
              GError        **error)
{
    ClawtHostComputer *self = CLAWT_HOST_COMPUTER(computer);
    g_autofree gchar *contents = NULL;
    g_autofree gchar *destination = translate_mount_path(computer,
                                                         remote_path);
    gsize length = 0;

    if (!clawt_sandbox_path_is_allowed(self->sandbox, destination)) {
        g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_CONFINEMENT,
                    "'%s' is outside what this agent may reach", destination);
        return FALSE;
    }

    /*
     * A read-only mount is honoured here.
     *
     * On a container or a VM the kernel enforces `mode: ro`; on a host
     * there is no mount to enforce, so the same configuration was
     * silently writable -- the host being the more permissive backend for
     * an identical config, which is exactly the inconsistency mounts are
     * supposed to avoid.  Argument inspection still cannot stop a program
     * that opens the file itself; this closes the path clawtilla owns.
     */
    if (mount_is_read_only(computer, destination)) {
        g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_CONFINEMENT,
                    "'%s' is inside a read-only mount", remote_path);
        return FALSE;
    }

    if (!g_file_get_contents(local_path, &contents, &length, error))
        return FALSE;

    return g_file_set_contents(destination, contents, (gssize)length, error);
}

static gboolean
host_get_file(ClawtComputer  *computer,
              const gchar    *remote_path,
              const gchar    *local_path,
              GError        **error)
{
    ClawtHostComputer *self = CLAWT_HOST_COMPUTER(computer);
    g_autofree gchar *contents = NULL;
    g_autofree gchar *source = translate_mount_path(computer, remote_path);
    gsize length = 0;

    if (!clawt_sandbox_path_is_allowed(self->sandbox, source)) {
        g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_CONFINEMENT,
                    "'%s' is outside what this agent may reach", source);
        return FALSE;
    }

    if (!g_file_get_contents(source, &contents, &length, error))
        return FALSE;

    return g_file_set_contents(local_path, contents, (gssize)length, error);
}

static gchar *
host_describe(ClawtComputer *computer)
{
    ClawtHostComputer *self = CLAWT_HOST_COMPUTER(computer);
    g_autofree gchar *confinement = clawt_sandbox_describe(self->sandbox);
    g_autoptr(GString) out = g_string_new(NULL);
    GPtrArray *mounts;
    guint i;

    g_string_append_printf(
        out,
        "You can run commands on the machine clawtilla itself is running "
        "on. %s", confinement);

    /*
     * The mounts are listed by name, because an agent told only what it
     * may not reach spends turns discovering what it may.
     */
    mounts = clawt_computer_get_mounts(computer);

    for (i = 0; mounts != NULL && i < mounts->len; i++) {
        ClawtMount *mount = g_ptr_array_index(mounts, i);

        if (i == 0)
            g_string_append(out, "\n\nYou can also reach:");

        g_string_append_printf(out, "\n  %s (%s on this machine)",
                               clawt_mount_get_target(mount),
                               clawt_mount_get_source(mount));
    }

    return g_string_free(g_steal_pointer(&out), FALSE);
}

/*
 * The host is not clawtilla's to destroy.
 *
 * Removing an agent that had the run of this machine takes away its
 * access and nothing else: the filesystem it was working in belongs to
 * the person, not to the agent. Spelled out rather than left to the
 * default, which is now a refusal.
 */
static gboolean
host_teardown(ClawtComputer *computer, GError **error)
{
    return TRUE;
}

static ClawtComputerType
host_get_computer_type(ClawtComputer *computer)
{
    (void)computer;
    return CLAWT_COMPUTER_HOST;
}

static void
clawt_host_computer_dispose(GObject *object)
{
    ClawtHostComputer *self = CLAWT_HOST_COMPUTER(object);

    g_clear_pointer(&self->environment, g_hash_table_unref);
    g_clear_object(&self->sandbox);
    g_clear_object(&self->desktop);

    G_OBJECT_CLASS(clawt_host_computer_parent_class)->dispose(object);
}

static void
clawt_host_computer_class_init(ClawtHostComputerClass *klass)
{
    GObjectClass *object_class = G_OBJECT_CLASS(klass);
    ClawtComputerClass *computer_class = CLAWT_COMPUTER_CLASS(klass);

    object_class->dispose = clawt_host_computer_dispose;

    computer_class->provision = host_provision;
    computer_class->start = host_start;
    computer_class->stop = host_stop;
    computer_class->teardown = host_teardown;
    computer_class->exec = host_exec;
    computer_class->exec_input = host_exec_input;
    computer_class->put_file = host_put_file;
    computer_class->get_file = host_get_file;
    computer_class->describe = host_describe;
    computer_class->get_computer_type = host_get_computer_type;
}

static void
clawt_host_computer_init(ClawtHostComputer *self)
{
    self->nice_level = 0;
}
