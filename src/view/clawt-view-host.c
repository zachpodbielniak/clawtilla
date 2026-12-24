/*
 * clawt-view-host.c - remote view: the client's side
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 */

#include "clawtilla.h"
#include "view/clawt-view-host.h"

#include <glib/gstdio.h>
#include <string.h>
#include <fcntl.h>
#include <signal.h>
#include <errno.h>

/* How long one passthrough call to gowl or cmacs may take. */
#define PASSTHROUGH_TIMEOUT_SECONDS (20)

/* How long probing an endpoint's tool list may take when offering. */
#define PROBE_TIMEOUT_SECONDS (2)

/* A lease this host offered: where its passthrough endpoints are. */
typedef struct {
    ClawtViewLease *lease;
    gchar          *gowl_socket;    /* NULL: gowl not offered */
    gchar          *cmacs_socket;   /* NULL: cmacs not offered */
} Mine;

struct _ClawtViewHost {
    GObject parent_instance;

    ClawtClient        *client;
    gulong              call_handler;
    gulong              event_handler;
    gulong              connected_handler;
    gulong              disconnected_handler;
    ClawtPointSettings *settings;
    gboolean            settings_given;
    gchar              *log_path;

    GHashTable *rooms;   /* room -> ClawtViewLease*, every lease known */
    GHashTable *mine;    /* lease id -> Mine*, the ones served here */
};

enum {
    SIGNAL_CHANGED,
    N_SIGNALS
};

static guint signals[N_SIGNALS];

G_DEFINE_FINAL_TYPE(ClawtViewHost, clawt_view_host, G_TYPE_OBJECT)

static void
mine_free(gpointer data)
{
    Mine *mine = data;

    clawt_view_lease_unref(mine->lease);
    g_free(mine->gowl_socket);
    g_free(mine->cmacs_socket);
    g_free(mine);
}

/* ── Sockets on this machine ─────────────────────────────────────── */

gchar *
clawt_view_host_gowl_mcp_socket(void)
{
    const gchar *env = g_getenv("GOWL_MCP_SOCKET");

    if (env != NULL && *env != '\0')
        return g_strdup(env);
    return g_build_filename(g_get_user_runtime_dir(), "gowl-mcp.sock", NULL);
}

gchar *
clawt_view_host_find_cmacs_socket(void)
{
    g_autoptr(GDir) dir = NULL;
    const gchar *name;
    gchar *best = NULL;
    gint64 best_time = -1;

    dir = g_dir_open(g_get_user_runtime_dir(), 0, NULL);
    if (dir == NULL)
        return NULL;

    /*
     * cmacs names its socket by pid, so a crashed one leaves a socket
     * behind: a pid that no longer exists is passed over, and of the
     * live ones the newest is taken -- the one most likely on screen.
     */
    while ((name = g_dir_read_name(dir)) != NULL) {
        g_autofree gchar *path = NULL;
        gint64 pid = 0;
        GStatBuf st;
        const gchar *digits;
        g_autofree gchar *pid_text = NULL;

        if (!g_str_has_prefix(name, "cmacs-mcp-") ||
            !g_str_has_suffix(name, ".sock"))
            continue;
        digits = name + strlen("cmacs-mcp-");
        pid_text = g_strndup(digits, strlen(digits) - strlen(".sock"));
        if (!g_ascii_string_to_signed(pid_text, 10, 1, G_MAXINT32, &pid, NULL))
            continue;
        if (kill((pid_t)pid, 0) != 0 && errno == ESRCH)
            continue;

        path = g_build_filename(g_get_user_runtime_dir(), name, NULL);
        if (g_stat(path, &st) != 0)
            continue;
        if ((gint64)st.st_mtime > best_time) {
            best_time = (gint64)st.st_mtime;
            g_free(best);
            best = g_steal_pointer(&path);
        }
    }
    return best;
}

/* ── The call log ────────────────────────────────────────────────── */

static gchar *
default_log_path(void)
{
    return g_build_filename(g_get_user_state_dir(), "clawtilla", "view.log",
                            NULL);
}

typedef struct {
    gchar *path;
    gchar *line;
} LogJob;

static void
log_job_free(gpointer data)
{
    LogJob *job = data;

    g_free(job->path);
    g_free(job->line);
    g_free(job);
}

static void
log_thread(GTask *task, gpointer source, gpointer data,
           GCancellable *cancellable)
{
    LogJob *job = data;
    g_autofree gchar *dir = g_path_get_dirname(job->path);
    gint fd;

    (void)source;
    (void)cancellable;
    g_mkdir_with_parents(dir, 0700);

    /* 0600 and appended, O_NOFOLLOW: what an agent did on this screen
       is the operator's to read and nobody else's. */
    fd = g_open(job->path, O_WRONLY | O_CREAT | O_APPEND | O_NOFOLLOW, 0600);
    if (fd >= 0) {
        if (write(fd, job->line, strlen(job->line)) < 0)
            g_debug("view: could not log a call: %s", g_strerror(errno));
        g_close(fd, NULL);
    }
    g_task_return_boolean(task, TRUE);
}

/*
 * One line per call, written on a worker: when, which agent and room,
 * which tool, and how it ended.  Never the arguments or the answer.
 */
static void
log_call(ClawtViewHost *self, ClawtViewLease *lease, const gchar *endpoint,
         const gchar *tool, const gchar *outcome)
{
    g_autoptr(GTask) task = g_task_new(NULL, NULL, NULL, NULL);
    g_autoptr(GDateTime) now = g_date_time_new_now_local();
    g_autofree gchar *stamp = g_date_time_format_iso8601(now);
    LogJob *job = g_new0(LogJob, 1);

    job->path = self->log_path != NULL ? g_strdup(self->log_path)
                                       : default_log_path();
    job->line = g_strdup_printf("%s %s %s %s.%s %s\n", stamp,
                                lease != NULL ? clawt_view_lease_get_agent(lease) : "-",
                                lease != NULL ? clawt_view_lease_get_room(lease) : "-",
                                endpoint, tool, outcome);
    g_task_set_task_data(task, job, log_job_free);
    g_task_run_in_thread(task, log_thread);
}

/* ── MCP results ─────────────────────────────────────────────────── */

static JsonObject *
text_result(const gchar *text, gboolean is_error)
{
    JsonObject *result = json_object_new();
    JsonArray *content = json_array_new();
    JsonObject *item = json_object_new();

    json_object_set_string_member(item, "type", "text");
    json_object_set_string_member(item, "text", text);
    json_array_add_object_element(content, item);
    json_object_set_array_member(result, "content", content);
    json_object_set_boolean_member(result, "isError", is_error);
    return result;
}

/* Sends the call's JSON-RPC answer back as `view.result`. */
static void
on_result_sent(GObject *source, GAsyncResult *result, gpointer data)
{
    g_autoptr(GError) error = NULL;
    g_autoptr(JsonNode) reply = clawt_client_request_finish(
        CLAWT_CLIENT(source), result, &error);

    if (reply == NULL)
        g_debug("view: an answer did not reach the daemon: %s",
                error != NULL ? error->message : "no reply");
}

static void
send_result(ClawtViewHost *self, const gchar *call_id, JsonObject *result)
{
    JsonObject *payload = json_object_new();
    JsonObject *response = json_object_new();
    JsonNode *node = json_node_new(JSON_NODE_OBJECT);

    json_object_set_string_member(response, "jsonrpc", "2.0");
    json_object_set_string_member(response, "id", call_id);
    json_object_set_object_member(response, "result", result);
    json_object_set_string_member(payload, "call_id", call_id);
    json_object_set_object_member(payload, "response", response);
    json_node_take_object(node, payload);

    clawt_client_request_async(self->client, "view.result", node, NULL,
                               on_result_sent, NULL);
}

/* ── One call ────────────────────────────────────────────────────── */

typedef struct {
    ClawtViewHost      *host;        /* reffed */
    ClawtViewLease     *lease;       /* reffed */
    gchar              *call_id;
    gchar              *endpoint;
    gchar              *tool;
    JsonObject         *arguments;   /* nullable */
    gchar              *socket;      /* passthrough only */
    ClawtPointSettings *settings;    /* a copy */
} Call;

static void
call_free(Call *call)
{
    g_object_unref(call->host);
    clawt_view_lease_unref(call->lease);
    g_free(call->call_id);
    g_free(call->endpoint);
    g_free(call->tool);
    g_clear_pointer(&call->arguments, json_object_unref);
    g_free(call->socket);
    clawt_point_settings_free(call->settings);
    g_free(call);
}

/* Answers, logs, frees. */
static void
call_answer(Call *call, JsonObject *result, const gchar *outcome)
{
    send_result(call->host, call->call_id, result);
    log_call(call->host, call->lease, call->endpoint, call->tool, outcome);
    call_free(call);
}

static void
call_fail(Call *call, const gchar *text, const gchar *outcome)
{
    call_answer(call, text_result(text, TRUE), outcome);
}

/* The curated endpoint's answers, from a Point and Chat context. */
static JsonObject *
context_result(ClawtPointContext *context, gboolean with_image)
{
    g_autofree gchar *block = clawt_point_context_render_block(context, NULL);
    JsonObject *result = text_result(block, FALSE);
    GBytes *image = clawt_point_context_get_image(context);

    if (with_image && image != NULL) {
        JsonArray *content = json_object_get_array_member(result, "content");
        JsonObject *item = json_object_new();
        g_autofree gchar *data = g_base64_encode(
            g_bytes_get_data(image, NULL), g_bytes_get_size(image));

        json_object_set_string_member(item, "type", "image");
        json_object_set_string_member(item, "mimeType", "image/png");
        json_object_set_string_member(item, "data", data);
        json_array_add_object_element(content, item);
    }
    return result;
}

static void
on_screen_captured(GObject *source, GAsyncResult *result, gpointer data)
{
    Call *call = data;
    g_autoptr(GError) error = NULL;
    g_autoptr(ClawtPointContext) context =
        clawt_point_capture_finish(result, &error);

    if (context == NULL) {
        call_fail(call, error->message,
                  g_error_matches(error, CLAWT_ERROR,
                                  CLAWT_ERROR_PERMISSION_DENIED)
                      ? "denied" : "failed");
        return;
    }

    if (g_strcmp0(call->tool, "selection") == 0) {
        const gchar *text = clawt_point_context_get_selected_text(context);

        call_answer(call, text_result(text != NULL ? text
                                                   : "Nothing is selected in "
                                                     "the focused window.",
                                      FALSE),
                    "ok");
        return;
    }

    call_answer(call, context_result(context,
                                     g_strcmp0(call->tool, "screenshot") == 0),
                "ok");
}

static void
on_windows_listed(GObject *source, GAsyncResult *result, gpointer data)
{
    Call *call = data;
    g_autoptr(GError) error = NULL;
    g_autoptr(JsonNode) listed = clawt_point_list_windows_finish(result, &error);
    g_autoptr(JsonGenerator) generator = NULL;
    g_autofree gchar *text = NULL;

    if (listed == NULL) {
        call_fail(call, error->message, "failed");
        return;
    }

    generator = json_generator_new();
    json_generator_set_pretty(generator, TRUE);
    json_generator_set_root(generator, listed);
    text = json_generator_to_data(generator, NULL);
    call_answer(call, text_result(text, FALSE), "ok");
}

static ClawtPointScope
screenshot_scope(JsonObject *arguments)
{
    const gchar *target = arguments != NULL
        ? json_object_get_string_member_with_default(arguments, "target",
                                                     "screen")
        : "screen";

    if (g_strcmp0(target, "focused") == 0)
        return CLAWT_POINT_SCOPE_FOCUSED;
    if (g_strcmp0(target, "window") == 0)
        return CLAWT_POINT_SCOPE_WINDOW;
    if (g_strcmp0(target, "pointer") == 0)
        return CLAWT_POINT_SCOPE_POINTER;
    return CLAWT_POINT_SCOPE_SCREEN;
}

/* An argument that may be written as a number or a string. */
static gchar *
argument_text(JsonObject *arguments, const gchar *name)
{
    JsonNode *node = arguments != NULL
        ? json_object_get_member(arguments, name) : NULL;

    if (node == NULL || !JSON_NODE_HOLDS_VALUE(node))
        return NULL;
    if (json_node_get_value_type(node) == G_TYPE_STRING)
        return g_strdup(json_node_get_string(node));
    if (json_node_get_value_type(node) == G_TYPE_INT64)
        return g_strdup_printf("%" G_GINT64_FORMAT, json_node_get_int(node));
    return NULL;
}

static void
serve_screen(Call *call)
{
    g_autofree gchar *window_id = NULL;
    g_autofree gchar *monitor = NULL;

    if (g_strcmp0(call->tool, "windows") == 0) {
        clawt_point_list_windows_async(call->settings, NULL,
                                       on_windows_listed, call);
        return;
    }

    if (g_strcmp0(call->tool, "screenshot") == 0) {
        window_id = argument_text(call->arguments, "window_id");
        monitor = argument_text(call->arguments, "monitor");
        clawt_point_settings_set_scope(call->settings,
                                       screenshot_scope(call->arguments),
                                       window_id, monitor);
        /* A screenshot is asked for by name: the picture goes, whatever
           Point and Chat's send_image says about pointing. */
        clawt_point_settings_set_text(call->settings, "send_image", "true",
                                      NULL);
    } else if (g_strcmp0(call->tool, "context") == 0 ||
               g_strcmp0(call->tool, "selection") == 0) {
        clawt_point_settings_set_scope(call->settings,
                                       CLAWT_POINT_SCOPE_FOCUSED, NULL, NULL);
        clawt_point_settings_set_text(call->settings, "send_image", "false",
                                      NULL);
    } else {
        call_fail(call, "the screen endpoint has no such tool", "unknown");
        return;
    }

    clawt_point_capture_async(call->settings, NULL, on_screen_captured, call);
}

/*
 * Whether a passthrough tool takes a picture, and so must be asked of
 * the deny list first.  gowl's and cmacs's own tools know nothing of
 * point.yaml, and a screenshot through them must not be the way round
 * it.  Named by what they do, not listed: a tool whose name says
 * "screenshot" or "screen_text" is one.
 */
static gboolean
tool_takes_picture(const gchar *tool)
{
    return tool != NULL &&
           (strstr(tool, "screenshot") != NULL ||
            strstr(tool, "screen_text") != NULL ||
            g_strcmp0(tool, "pick_color") == 0);
}

/*
 * Whether a passthrough tool answers with windows' names or titles, and
 * so must not run while a window on the deny list is open.
 *
 * gowl's and cmacs's listings are observing tools, so they run with
 * Drive off, and they know nothing of point.yaml: list_clients returned
 * "bank.kdbx - KeePassXC" to an agent that view_windows would have told
 * only that something private was open (VENTURE #865).  Listed by name,
 * gowl's and cmacs's spellings both, because the names that disclose a
 * title do not share a word the way the picture tools do.
 */
static const gchar *const window_naming_tools[] = {
    /* gowl, and gnome-desktop-mcp's spellings of the same */
    "describe_desktop", "list_clients", "list_windows", "get_focused_client",
    "get_window", "find_window", "get_tag_state", "get_client_process_info",
    "list_workspaces",
    /* cmacs's wrappers: gowl's clients and gsurf's pages are windows too */
    "gowl_list_clients", "gowl_focused_client", "gowl_workspace_list",
    "list_frames", "gsurf_current", "gsurf_get_title", "gsurf_list",
    NULL
};

static gboolean
tool_names_windows(const gchar *tool)
{
    return tool != NULL && g_strv_contains(window_naming_tools, tool);
}

typedef struct {
    gchar      *socket;
    gchar      *endpoint;
    gchar      *tool;
    JsonObject *arguments;
    ClawtPointSettings *settings;
} PassJob;

static void
pass_job_free(gpointer data)
{
    PassJob *job = data;

    g_free(job->socket);
    g_free(job->endpoint);
    g_free(job->tool);
    g_clear_pointer(&job->arguments, json_object_unref);
    clawt_point_settings_free(job->settings);
    g_free(job);
}

/* How much of the screen a passthrough picture can show. */
typedef enum {
    PICTURE_SCREEN,     /* whatever is visible */
    PICTURE_WINDOW,     /* one window, by id */
    PICTURE_PATTERN     /* one window, by a pattern only the server reads */
} PictureReach;

/*
 * Decided by the tool, and only then by its arguments (VENTURE #996): the
 * one window a call names says nothing about a tool that pictures a
 * whole monitor.  A tool not named here is the widest.
 */
static PictureReach
picture_reach(PassJob *job)
{
    if (job->arguments == NULL)
        return PICTURE_SCREEN;
    if (g_strcmp0(job->endpoint, CLAWT_VIEW_ENDPOINT_GOWL) == 0 &&
        g_strcmp0(job->tool, "screenshot_client") == 0 &&
        json_object_has_member(job->arguments, "id"))
        return PICTURE_WINDOW;
    if (g_strcmp0(job->endpoint, CLAWT_VIEW_ENDPOINT_CMACS) == 0 &&
        g_strcmp0(job->tool, "gowl_screenshot") == 0 &&
        json_object_has_member(job->arguments, "client"))
        return PICTURE_PATTERN;
    return PICTURE_SCREEN;
}

/*
 * The deny list, before a passthrough picture: a window by id is refused
 * when it is private; anything wider (a monitor, a region) is refused
 * while any private window is visible; and one picked by a pattern while
 * any is open at all, because which window it matches is cmacs's to say
 * and a hidden one can match.  Asked of gowl's own window list; with no
 * gowl to ask, refused -- not knowing is not permission.
 */
static gboolean
passthrough_picture_allowed(PassJob *job, GError **error)
{
    g_autoptr(JsonNode) listed = NULL;
    PictureReach reach = picture_reach(job);
    gint64 wanted = reach == PICTURE_WINDOW
        ? json_object_get_int_member(job->arguments, "id") : -1;
    JsonArray *windows;
    guint i;

    listed = clawt_point_gowl_list_windows(NULL, job->settings, error);
    if (listed == NULL) {
        g_prefix_error(error, "the deny list could not be checked, so no "
                              "picture was taken: ");
        return FALSE;
    }
    windows = json_object_get_array_member(json_node_get_object(listed),
                                           "windows");
    for (i = 0; windows != NULL && i < json_array_get_length(windows); i++) {
        JsonObject *w = json_array_get_object_element(windows, i);
        gboolean shown;

        if (w == NULL ||
            !json_object_get_boolean_member_with_default(w, "private", FALSE))
            continue;

        if (reach == PICTURE_WINDOW)
            shown = json_object_get_int_member_with_default(w, "id", -1) ==
                    wanted;
        else if (reach == PICTURE_PATTERN)
            shown = TRUE;
        else
            shown = json_object_get_boolean_member_with_default(w, "visible",
                                                                TRUE);

        if (shown) {
            g_set_error_literal(error, CLAWT_ERROR,
                                CLAWT_ERROR_PERMISSION_DENIED,
                                reach == PICTURE_PATTERN
                                    ? "a window on the operator's deny list "
                                      "is open and a pattern could match it; "
                                      "nothing was captured"
                                    : "a window on the operator's deny list "
                                      "is in that picture; nothing was "
                                      "captured");
            return FALSE;
        }
    }
    return TRUE;
}

/*
 * The deny list, before a passthrough that names windows: refused while
 * any window on it is open, visible or not, since a listing names every
 * window.  With an empty deny list there is nothing to withhold; with
 * one and no gowl to ask, refused -- not knowing is not permission.
 */
static gboolean
passthrough_listing_allowed(PassJob *job, GError **error)
{
    const gchar *const *deny = clawt_point_settings_get_deny_apps(
        job->settings);
    g_autoptr(JsonNode) listed = NULL;
    JsonArray *windows;
    guint i;

    if (deny == NULL || deny[0] == NULL)
        return TRUE;

    listed = clawt_point_gowl_list_windows(NULL, job->settings, error);
    if (listed == NULL) {
        g_prefix_error(error, "the deny list could not be checked, so "
                              "nothing was listed: ");
        return FALSE;
    }

    windows = json_object_get_array_member(json_node_get_object(listed),
                                           "windows");
    for (i = 0; windows != NULL && i < json_array_get_length(windows); i++) {
        JsonObject *w = json_array_get_object_element(windows, i);

        if (w != NULL &&
            json_object_get_boolean_member_with_default(w, "private", FALSE)) {
            g_set_error_literal(error, CLAWT_ERROR,
                                CLAWT_ERROR_PERMISSION_DENIED,
                                "a window on the operator's deny list is "
                                "open, and this tool would name it; nothing "
                                "was listed. view_windows lists the windows "
                                "with that one marked private");
            return FALSE;
        }
    }
    return TRUE;
}

static void
passthrough_thread(GTask *task, gpointer source, gpointer data,
                   GCancellable *cancellable)
{
    PassJob *job = data;
    g_autoptr(JsonNode) arguments = NULL;
    GError *error = NULL;
    JsonNode *result;

    (void)source;
    (void)cancellable;

    if (tool_takes_picture(job->tool) &&
        !passthrough_picture_allowed(job, &error)) {
        g_task_return_error(task, error);
        return;
    }

    if (tool_names_windows(job->tool) &&
        !passthrough_listing_allowed(job, &error)) {
        g_task_return_error(task, error);
        return;
    }

    if (job->arguments != NULL) {
        arguments = json_node_new(JSON_NODE_OBJECT);
        json_node_set_object(arguments, job->arguments);
    }
    result = clawt_mcp_socket_call(job->socket, job->tool, arguments,
                                   PASSTHROUGH_TIMEOUT_SECONDS, &error);
    if (result == NULL)
        g_task_return_error(task, error);
    else
        g_task_return_pointer(task, result, (GDestroyNotify)json_node_unref);
}

static void
on_passthrough_done(GObject *source, GAsyncResult *result, gpointer data)
{
    Call *call = data;
    g_autoptr(GError) error = NULL;
    g_autoptr(JsonNode) answer = g_task_propagate_pointer(G_TASK(result),
                                                          &error);

    if (answer == NULL || !JSON_NODE_HOLDS_OBJECT(answer)) {
        call_fail(call, error != NULL ? error->message
                                      : "the endpoint gave no answer",
                  error != NULL && g_error_matches(error, CLAWT_ERROR,
                                                   CLAWT_ERROR_PERMISSION_DENIED)
                      ? "denied" : "failed");
        return;
    }
    call_answer(call, json_object_ref(json_node_get_object(answer)), "ok");
}

static void
serve_passthrough(Call *call)
{
    g_autoptr(GTask) task = g_task_new(NULL, NULL, on_passthrough_done, call);
    PassJob *job = g_new0(PassJob, 1);

    job->socket = g_strdup(call->socket);
    job->endpoint = g_strdup(call->endpoint);
    job->tool = g_strdup(call->tool);
    job->arguments = call->arguments != NULL ? json_object_ref(call->arguments)
                                             : NULL;
    job->settings = clawt_point_settings_copy(call->settings);
    g_task_set_task_data(task, job, pass_job_free);
    g_task_run_in_thread(task, passthrough_thread);
}

/*
 * A `view.call` from the daemon.  Checked again here, though the daemon
 * already decided: the lease must be one this host made, the endpoint
 * one it offered, and a drive tool needs the lease's Drive.  A client
 * that trusted every frame would be one bug in the daemon away from
 * typing on its operator's screen.
 */
static void
on_view_call(ClawtClient *client, JsonObject *payload, gpointer data)
{
    ClawtViewHost *self = data;
    const gchar *lease_id;
    const gchar *call_id;
    const gchar *endpoint;
    JsonNode *request_node;
    JsonObject *params = NULL;
    JsonNode *arguments_node;
    g_autoptr(GError) refused = NULL;
    Mine *mine;
    Call *call;

    if (payload == NULL)
        return;
    lease_id = json_object_get_string_member_with_default(payload, "lease", NULL);
    call_id = json_object_get_string_member_with_default(payload, "call_id", NULL);
    endpoint = json_object_get_string_member_with_default(payload, "endpoint", NULL);
    if (call_id == NULL)
        return;

    request_node = json_object_get_member(payload, "request");
    if (request_node != NULL && JSON_NODE_HOLDS_OBJECT(request_node)) {
        JsonNode *p = json_object_get_member(json_node_get_object(request_node),
                                             "params");

        if (p != NULL && JSON_NODE_HOLDS_OBJECT(p))
            params = json_node_get_object(p);
    }

    mine = lease_id != NULL ? g_hash_table_lookup(self->mine, lease_id) : NULL;
    if (mine == NULL) {
        send_result(self, call_id, text_result(
            "This client did not turn remote view on for that conversation.",
            TRUE));
        return;
    }

    call = g_new0(Call, 1);
    call->host = g_object_ref(self);
    call->lease = clawt_view_lease_ref(mine->lease);
    call->call_id = g_strdup(call_id);
    call->endpoint = g_strdup(endpoint);
    call->tool = g_strdup(params != NULL
                              ? json_object_get_string_member_with_default(params, "name", "")
                              : "");
    arguments_node = params != NULL ? json_object_get_member(params, "arguments")
                                    : NULL;
    if (arguments_node != NULL && JSON_NODE_HOLDS_OBJECT(arguments_node))
        call->arguments = json_object_ref(json_node_get_object(arguments_node));
    call->settings = self->settings != NULL
                         ? clawt_point_settings_copy(self->settings)
                         : clawt_point_settings_new();

    if (!clawt_view_lease_has_endpoint(mine->lease, endpoint)) {
        call_fail(call, "That endpoint was not offered.", "refused");
        return;
    }

    if (clawt_view_tool_class(endpoint, call->tool) == CLAWT_VIEW_CLASS_DRIVE &&
        !clawt_view_lease_get_drive(mine->lease)) {
        call_fail(call, "Driving is off on this machine; only observing "
                        "tools work.", "refused");
        return;
    }

    /* The daemon's other half of the same rule, again: an older one, or
       a wrong one, passes on whatever the agent wrote. */
    if (!clawt_view_check_observe_arguments(endpoint, call->tool,
                                            call->arguments, &refused)) {
        call_fail(call, refused->message, "refused");
        return;
    }

    if (g_strcmp0(endpoint, CLAWT_VIEW_ENDPOINT_SCREEN) == 0) {
        serve_screen(call);
        return;
    }

    call->socket = g_strdup(g_strcmp0(endpoint, CLAWT_VIEW_ENDPOINT_GOWL) == 0
                                ? mine->gowl_socket : mine->cmacs_socket);
    if (call->socket == NULL) {
        call_fail(call, "That endpoint is not running here any more.",
                  "failed");
        return;
    }
    serve_passthrough(call);
}

/* ── Leases, as the daemon reports them ──────────────────────────── */

static void
set_room(ClawtViewHost *self, const gchar *room, ClawtViewLease *lease)
{
    if (lease != NULL)
        g_hash_table_replace(self->rooms, g_strdup(room),
                             clawt_view_lease_ref(lease));
    else if (!g_hash_table_remove(self->rooms, room))
        return;

    g_signal_emit(self, signals[SIGNAL_CHANGED], 0, room);
}

static ClawtViewLease *
lease_from_event(ClawtEvent *event)
{
    const gchar *names = clawt_event_get_detail(event, "endpoints");
    g_autoptr(JsonArray) endpoints = json_array_new();
    g_auto(GStrv) parts = g_strsplit(names != NULL ? names : "", ",", -1);
    guint i;

    if (clawt_event_get_detail(event, "lease") == NULL ||
        clawt_event_get_detail(event, "room") == NULL ||
        clawt_event_get_detail(event, "agent") == NULL)
        return NULL;

    for (i = 0; parts[i] != NULL; i++) {
        JsonObject *endpoint;

        if (*parts[i] == '\0')
            continue;
        endpoint = json_object_new();
        json_object_set_string_member(endpoint, "name", parts[i]);
        json_array_add_object_element(endpoints, endpoint);
    }

    return clawt_view_lease_new(clawt_event_get_detail(event, "lease"),
                                clawt_event_get_detail(event, "room"),
                                clawt_event_get_detail(event, "agent"),
                                endpoints,
                                g_strcmp0(clawt_event_get_detail(event, "drive"),
                                          "true") == 0,
                                clawt_event_get_detail_int(event, "expires_at"));
}

static void
on_event(ClawtClient *client, ClawtEvent *event, gpointer data)
{
    ClawtViewHost *self = data;
    const gchar *kind = clawt_event_get_kind(event);

    if (g_strcmp0(kind, "view.offered") == 0) {
        g_autoptr(ClawtViewLease) lease = lease_from_event(event);

        if (lease != NULL)
            set_room(self, clawt_view_lease_get_room(lease), lease);
    } else if (g_strcmp0(kind, "view.withdrawn") == 0) {
        const gchar *room = clawt_event_get_detail(event, "room");
        const gchar *lease_id = clawt_event_get_detail(event, "lease");
        ClawtViewLease *known = room != NULL
            ? g_hash_table_lookup(self->rooms, room) : NULL;

        if (lease_id != NULL)
            g_hash_table_remove(self->mine, lease_id);

        /* Only that lease: a replacement may already hold the room. */
        if (known != NULL &&
            g_strcmp0(clawt_view_lease_get_id(known), lease_id) == 0)
            set_room(self, room, NULL);
    }
}

static void
on_list(GObject *source, GAsyncResult *result, gpointer data)
{
    g_autoptr(ClawtViewHost) self = data;
    g_autoptr(GError) error = NULL;
    g_autoptr(JsonNode) reply = clawt_client_request_finish(
        CLAWT_CLIENT(source), result, &error);
    g_autoptr(GPtrArray) gone = NULL;
    JsonArray *leases;
    GHashTableIter iter;
    gpointer key;
    guint i;

    if (reply == NULL || !JSON_NODE_HOLDS_OBJECT(reply))
        return;
    leases = json_object_get_array_member(json_node_get_object(reply), "leases");

    /* What the daemon no longer has is off. */
    gone = g_ptr_array_new_with_free_func(g_free);
    g_hash_table_iter_init(&iter, self->rooms);
    while (g_hash_table_iter_next(&iter, &key, NULL))
        g_ptr_array_add(gone, g_strdup(key));

    for (i = 0; leases != NULL && i < json_array_get_length(leases); i++) {
        g_autoptr(ClawtViewLease) lease = clawt_view_lease_new_from_json(
            json_array_get_object_element(leases, i), NULL);
        guint j;

        if (lease == NULL)
            continue;
        for (j = 0; j < gone->len; j++) {
            if (g_strcmp0(g_ptr_array_index(gone, j),
                          clawt_view_lease_get_room(lease)) == 0) {
                g_ptr_array_remove_index(gone, j);
                break;
            }
        }
        set_room(self, clawt_view_lease_get_room(lease), lease);
    }
    for (i = 0; i < gone->len; i++)
        set_room(self, g_ptr_array_index(gone, i), NULL);
}

void
clawt_view_host_refresh(ClawtViewHost *self)
{
    g_return_if_fail(CLAWT_IS_VIEW_HOST(self));

    clawt_client_request_async(self->client, "view.list", NULL, NULL, on_list,
                               g_object_ref(self));
}

static void
on_connected(ClawtClient *client, gpointer data)
{
    clawt_view_host_refresh(CLAWT_VIEW_HOST(data));
}

/*
 * A lost connection ends every lease this host made -- the daemon ends
 * them when it sees the close -- and leaves nothing it can vouch for,
 * so every room is drawn off until the next listing says otherwise.
 */
static void
on_disconnected(ClawtClient *client, gpointer data)
{
    ClawtViewHost *self = data;
    g_autoptr(GPtrArray) rooms = g_ptr_array_new_with_free_func(g_free);
    GHashTableIter iter;
    gpointer key;
    guint i;

    g_hash_table_remove_all(self->mine);
    g_hash_table_iter_init(&iter, self->rooms);
    while (g_hash_table_iter_next(&iter, &key, NULL))
        g_ptr_array_add(rooms, g_strdup(key));
    for (i = 0; i < rooms->len; i++)
        set_room(self, g_ptr_array_index(rooms, i), NULL);
}

/* ── Public API ──────────────────────────────────────────────────── */

ClawtViewHost *
clawt_view_host_new(ClawtClient *client)
{
    ClawtViewHost *self;

    g_return_val_if_fail(CLAWT_IS_CLIENT(client), NULL);

    self = g_object_new(CLAWT_TYPE_VIEW_HOST, NULL);
    self->client = g_object_ref(client);
    self->call_handler = g_signal_connect(client, "view-call",
                                          G_CALLBACK(on_view_call), self);
    self->event_handler = g_signal_connect(client, "event",
                                           G_CALLBACK(on_event), self);
    self->connected_handler = g_signal_connect(client, "connected",
                                               G_CALLBACK(on_connected), self);
    self->disconnected_handler = g_signal_connect(client, "disconnected",
                                                  G_CALLBACK(on_disconnected),
                                                  self);
    if (clawt_client_is_connected(client))
        clawt_view_host_refresh(self);
    return self;
}

void
clawt_view_host_set_settings(ClawtViewHost *self, ClawtPointSettings *settings)
{
    g_return_if_fail(CLAWT_IS_VIEW_HOST(self));

    g_clear_pointer(&self->settings, clawt_point_settings_free);
    self->settings_given = settings != NULL;
    if (settings != NULL)
        self->settings = clawt_point_settings_copy(settings);
}

void
clawt_view_host_set_log_path(ClawtViewHost *self, const gchar *path)
{
    g_return_if_fail(CLAWT_IS_VIEW_HOST(self));

    g_free(self->log_path);
    self->log_path = g_strdup(path);
}

ClawtViewLease *
clawt_view_host_get_lease(ClawtViewHost *self, const gchar *room)
{
    g_return_val_if_fail(CLAWT_IS_VIEW_HOST(self), NULL);

    return room != NULL ? g_hash_table_lookup(self->rooms, room) : NULL;
}

ClawtViewLease *
clawt_view_host_get_agent_lease(ClawtViewHost *self, const gchar *agent)
{
    g_autofree gchar *room = NULL;

    g_return_val_if_fail(CLAWT_IS_VIEW_HOST(self), NULL);

    if (agent == NULL)
        return NULL;
    room = clawt_room_manager_direct_id("user", agent);
    return g_hash_table_lookup(self->rooms, room);
}

gboolean
clawt_view_host_is_mine(ClawtViewHost *self, ClawtViewLease *lease)
{
    g_return_val_if_fail(CLAWT_IS_VIEW_HOST(self), FALSE);

    return lease != NULL &&
           g_hash_table_contains(self->mine, clawt_view_lease_get_id(lease));
}

/* ── Offering ────────────────────────────────────────────────────── */

typedef struct {
    gchar              *room;
    gchar              *agent;
    gboolean            drive;
    ClawtPointSettings *settings;   /* NULL until the worker reads it */
    /* Filled on the worker: */
    JsonArray          *endpoints;
    gchar              *gowl_socket;
    gchar              *cmacs_socket;
} OfferJob;

static void
offer_job_free(gpointer data)
{
    OfferJob *job = data;

    g_free(job->room);
    g_free(job->agent);
    clawt_point_settings_free(job->settings);
    g_clear_pointer(&job->endpoints, json_array_unref);
    g_free(job->gowl_socket);
    g_free(job->cmacs_socket);
    g_free(job);
}

static void
add_endpoint(JsonArray *endpoints, const gchar *name, JsonNode *tools)
{
    JsonObject *endpoint = json_object_new();

    json_object_set_string_member(endpoint, "name", name);
    json_object_set_member(endpoint, "tools",
                           tools != NULL ? json_node_copy(tools)
                                         : json_node_new(JSON_NODE_NULL));
    json_array_add_object_element(endpoints, endpoint);
}

/*
 * Which endpoints this machine has now: each named in view_endpoints is
 * asked for its tool list, and one that does not answer is left out
 * rather than offered and failing every call.
 */
static void
offer_probe_thread(GTask *task, gpointer source, gpointer data,
                   GCancellable *cancellable)
{
    OfferJob *job = data;
    const gchar *const *names;
    guint i;

    (void)source;
    (void)cancellable;
    job->endpoints = json_array_new();

    /*
     * point.yaml read afresh at every offer, here on the worker, so an
     * edit to the deny list or the endpoints applies the next time the
     * eye is turned on.  A host given settings by its client keeps them.
     */
    if (job->settings == NULL) {
        g_autoptr(GError) error = NULL;

        job->settings = clawt_point_settings_load(NULL, &error);
        if (job->settings == NULL) {
            g_warning("view: point.yaml could not be read (%s); offering "
                      "with the defaults", error->message);
            job->settings = clawt_point_settings_new();
        }
    }
    names = clawt_point_settings_get_view_endpoints(job->settings);

    for (i = 0; names != NULL && names[i] != NULL; i++) {
        if (g_strcmp0(names[i], CLAWT_VIEW_ENDPOINT_SCREEN) == 0) {
            g_autoptr(JsonNode) list = clawt_view_screen_tools_list();

            add_endpoint(job->endpoints, names[i],
                         json_object_get_member(json_node_get_object(list),
                                                "tools"));
        } else {
            gboolean gowl = g_strcmp0(names[i], CLAWT_VIEW_ENDPOINT_GOWL) == 0;
            g_autofree gchar *path = gowl
                ? clawt_view_host_gowl_mcp_socket()
                : (clawt_point_settings_get_view_cmacs_socket(job->settings) != NULL
                       ? g_strdup(clawt_point_settings_get_view_cmacs_socket(job->settings))
                       : clawt_view_host_find_cmacs_socket());
            g_autoptr(JsonNode) tools = NULL;

            if (path != NULL)
                tools = clawt_mcp_socket_list_tools(path, PROBE_TIMEOUT_SECONDS,
                                                    NULL);
            if (tools == NULL)
                continue;

            add_endpoint(job->endpoints, names[i], tools);
            if (gowl)
                job->gowl_socket = g_steal_pointer(&path);
            else
                job->cmacs_socket = g_steal_pointer(&path);
        }
    }
    g_task_return_boolean(task, TRUE);
}

static void
on_offer_reply(GObject *source, GAsyncResult *result, gpointer data)
{
    g_autoptr(GTask) task = data;
    ClawtViewHost *self = g_task_get_source_object(task);
    OfferJob *job = g_task_get_task_data(task);
    GError *error = NULL;
    g_autoptr(JsonNode) reply = clawt_client_request_finish(
        CLAWT_CLIENT(source), result, &error);
    ClawtViewLease *lease;
    Mine *mine;

    if (reply == NULL) {
        g_task_return_error(task, error);
        return;
    }

    /* The reply names the endpoints only; the tool lists are ours. */
    lease = clawt_view_lease_new_from_json(json_node_get_object(reply), &error);
    if (lease == NULL) {
        g_task_return_error(task, error);
        return;
    }

    /* What the calls are served with: the settings this offer read. */
    if (!self->settings_given) {
        g_clear_pointer(&self->settings, clawt_point_settings_free);
        self->settings = clawt_point_settings_copy(job->settings);
    }

    mine = g_new0(Mine, 1);
    mine->lease = clawt_view_lease_ref(lease);
    mine->gowl_socket = g_strdup(job->gowl_socket);
    mine->cmacs_socket = g_strdup(job->cmacs_socket);
    g_hash_table_replace(self->mine,
                         g_strdup(clawt_view_lease_get_id(lease)), mine);
    set_room(self, clawt_view_lease_get_room(lease), lease);

    g_task_return_pointer(task, lease, (GDestroyNotify)clawt_view_lease_unref);
}

static void
on_offer_probed(GObject *source, GAsyncResult *result, gpointer data)
{
    g_autoptr(GTask) outer = data;
    ClawtViewHost *self = g_task_get_source_object(outer);
    OfferJob *job = g_task_get_task_data(outer);
    JsonObject *payload = json_object_new();
    JsonNode *node = json_node_new(JSON_NODE_OBJECT);

    (void)source;
    (void)result;

    if (json_array_get_length(job->endpoints) == 0) {
        g_task_return_new_error(outer, CLAWT_ERROR, CLAWT_ERROR_NOT_SUPPORTED,
                                "nothing to offer: no endpoint in "
                                "view_endpoints is running here");
        json_object_unref(payload);
        json_node_unref(node);
        return;
    }

    if (job->room != NULL)
        json_object_set_string_member(payload, "room", job->room);
    if (job->agent != NULL)
        json_object_set_string_member(payload, "agent", job->agent);
    json_object_set_array_member(payload, "endpoints",
                                 json_array_ref(job->endpoints));
    json_object_set_boolean_member(payload, "drive", job->drive);
    json_object_set_int_member(payload, "minutes",
                               clawt_point_settings_get_view_minutes(job->settings));
    json_node_take_object(node, payload);

    /*
     * Two statements: the order a call's arguments are evaluated in is
     * unspecified, and gcc goes right to left -- the steal would run
     * first and the cancellable be read from NULL.
     */
    {
        GCancellable *cancellable = g_task_get_cancellable(outer);

        clawt_client_request_async(self->client, "view.offer", node,
                                   cancellable, on_offer_reply,
                                   g_steal_pointer(&outer));
    }
}

void
clawt_view_host_offer_async(ClawtViewHost       *self,
                            const gchar         *room,
                            const gchar         *agent,
                            gboolean             drive,
                            GCancellable        *cancellable,
                            GAsyncReadyCallback  callback,
                            gpointer             user_data)
{
    GTask *outer;
    g_autoptr(GTask) probe = NULL;
    OfferJob *job;

    g_return_if_fail(CLAWT_IS_VIEW_HOST(self));
    g_return_if_fail(agent != NULL || room != NULL);

    job = g_new0(OfferJob, 1);
    job->room = g_strdup(room);
    job->agent = g_strdup(agent);
    job->drive = drive;
    job->settings = self->settings_given
                        ? clawt_point_settings_copy(self->settings)
                        : NULL;

    /* Both tasks return to the caller's context, taken here. */
    outer = g_task_new(self, cancellable, callback, user_data);
    g_task_set_source_tag(outer, clawt_view_host_offer_async);
    g_task_set_task_data(outer, job, offer_job_free);

    probe = g_task_new(NULL, cancellable, on_offer_probed, outer);
    g_task_set_task_data(probe, job, NULL);
    g_task_run_in_thread(probe, offer_probe_thread);
}

ClawtViewLease *
clawt_view_host_offer_finish(ClawtViewHost  *self,
                             GAsyncResult   *result,
                             GError        **error)
{
    g_return_val_if_fail(g_task_is_valid(result, self), NULL);
    return g_task_propagate_pointer(G_TASK(result), error);
}

static void
on_withdraw_reply(GObject *source, GAsyncResult *result, gpointer data)
{
    g_autoptr(JsonNode) reply = clawt_client_request_finish(
        CLAWT_CLIENT(source), result, NULL);
}

void
clawt_view_host_withdraw(ClawtViewHost *self, ClawtViewLease *lease)
{
    JsonObject *payload;
    JsonNode *node;

    g_return_if_fail(CLAWT_IS_VIEW_HOST(self));

    if (lease == NULL)
        return;

    payload = json_object_new();
    node = json_node_new(JSON_NODE_OBJECT);
    json_object_set_string_member(payload, "lease",
                                  clawt_view_lease_get_id(lease));
    json_node_take_object(node, payload);

    /*
     * Forgotten here at once: a call that arrives between this and the
     * daemon's answer is refused by this host, never served.
     */
    g_hash_table_remove(self->mine, clawt_view_lease_get_id(lease));
    clawt_client_request_async(self->client, "view.withdraw", node, NULL,
                               on_withdraw_reply, NULL);
}

void
clawt_view_host_withdraw_all(ClawtViewHost *self)
{
    JsonObject *payload = json_object_new();
    JsonNode *node = json_node_new(JSON_NODE_OBJECT);

    g_return_if_fail(CLAWT_IS_VIEW_HOST(self));

    g_hash_table_remove_all(self->mine);
    json_object_set_boolean_member(payload, "all", TRUE);
    json_node_take_object(node, payload);
    clawt_client_request_async(self->client, "view.withdraw", node, NULL,
                               on_withdraw_reply, NULL);
}

/* ── Per-message context ─────────────────────────────────────────── */

typedef struct {
    GTask        *task;       /* the caller's; NULL once returned */
    GCancellable *capture;    /* cancels the capture on timeout */
    GSource      *timer;
} ContextJob;

static void
context_return(ContextJob *job, gchar *text)
{
    GTask *task = g_steal_pointer(&job->task);

    if (task == NULL) {
        g_free(text);
        return;
    }
    if (job->timer != NULL) {
        g_source_destroy(job->timer);
        g_clear_pointer(&job->timer, g_source_unref);
    }
    g_task_return_pointer(task, text, g_free);
    g_object_unref(task);
}

static void
context_job_unref(ContextJob *job)
{
    g_clear_object(&job->capture);
    g_free(job);
}

static gboolean
on_context_timeout(gpointer data)
{
    ContextJob *job = data;

    g_clear_pointer(&job->timer, g_source_unref);
    g_cancellable_cancel(job->capture);
    context_return(job, NULL);
    return G_SOURCE_REMOVE;
}

static void
on_context_captured(GObject *source, GAsyncResult *result, gpointer data)
{
    ContextJob *job = data;
    g_autoptr(ClawtPointContext) context =
        clawt_point_capture_finish(result, NULL);
    gchar *text = NULL;

    /*
     * One line, labelled as the system's: what is focused, and that the
     * screen tools are there to look closer.  A denied window is named
     * only as private -- the deny list's whole point is that its name
     * does not leave the machine either.
     */
    if (context != NULL) {
        const gchar *app = clawt_point_context_get_app_id(context);
        const gchar *title = clawt_point_context_get_window_title(context);

        text = g_strdup_printf(
            "[Remote view: the operator's focused window is %s%s%s%s. Use "
            "view_screenshot or view_context to look.]",
            app != NULL ? app : "an application",
            title != NULL ? " -- \"" : "",
            title != NULL ? title : "",
            title != NULL ? "\"" : "");
    } else if (job->task != NULL) {
        text = g_strdup("[Remote view: the operator's focused window is "
                        "private or could not be named.]");
    }
    context_return(job, text);
    context_job_unref(job);
}

void
clawt_view_host_context_async(ClawtViewHost       *self,
                              ClawtViewLease      *lease,
                              GCancellable        *cancellable,
                              GAsyncReadyCallback  callback,
                              gpointer             user_data)
{
    g_autoptr(ClawtPointSettings) settings = NULL;
    ContextJob *job;
    GTask *task;

    g_return_if_fail(CLAWT_IS_VIEW_HOST(self));

    task = g_task_new(self, cancellable, callback, user_data);
    g_task_set_source_tag(task, clawt_view_host_context_async);

    if (lease == NULL || !clawt_view_host_is_mine(self, lease)) {
        g_task_return_pointer(task, NULL, NULL);
        g_object_unref(task);
        return;
    }

    settings = self->settings != NULL ? clawt_point_settings_copy(self->settings)
                                      : clawt_point_settings_new();
    clawt_point_settings_set_scope(settings, CLAWT_POINT_SCOPE_FOCUSED, NULL,
                                   NULL);
    clawt_point_settings_set_identify_only(settings, TRUE);

    job = g_new0(ContextJob, 1);
    job->task = task;
    job->capture = g_cancellable_new();

    /* The bound, on the caller's context, armed before the capture. */
    job->timer = g_timeout_source_new(CLAWT_VIEW_CONTEXT_TIMEOUT_MS);
    g_source_set_callback(job->timer, on_context_timeout, job, NULL);
    g_source_attach(job->timer, g_main_context_get_thread_default());

    clawt_point_capture_async(settings, job->capture, on_context_captured, job);
}

gchar *
clawt_view_host_context_finish(ClawtViewHost *self, GAsyncResult *result)
{
    g_return_val_if_fail(g_task_is_valid(result, self), NULL);
    return g_task_propagate_pointer(G_TASK(result), NULL);
}

/* ── GObject ─────────────────────────────────────────────────────── */

static void
clawt_view_host_dispose(GObject *object)
{
    ClawtViewHost *self = CLAWT_VIEW_HOST(object);

    if (self->client != NULL) {
        g_clear_signal_handler(&self->call_handler, self->client);
        g_clear_signal_handler(&self->event_handler, self->client);
        g_clear_signal_handler(&self->connected_handler, self->client);
        g_clear_signal_handler(&self->disconnected_handler, self->client);
        g_clear_object(&self->client);
    }

    G_OBJECT_CLASS(clawt_view_host_parent_class)->dispose(object);
}

static void
clawt_view_host_finalize(GObject *object)
{
    ClawtViewHost *self = CLAWT_VIEW_HOST(object);

    g_clear_pointer(&self->rooms, g_hash_table_unref);
    g_clear_pointer(&self->mine, g_hash_table_unref);
    g_clear_pointer(&self->settings, clawt_point_settings_free);
    g_free(self->log_path);

    G_OBJECT_CLASS(clawt_view_host_parent_class)->finalize(object);
}

static void
clawt_view_host_class_init(ClawtViewHostClass *klass)
{
    GObjectClass *object_class = G_OBJECT_CLASS(klass);

    object_class->dispose = clawt_view_host_dispose;
    object_class->finalize = clawt_view_host_finalize;

    /**
     * ClawtViewHost::changed:
     * @self: the host
     * @room: the room whose remote view turned on, off or changed
     *
     * Redraw that room's eye and banner from
     * clawt_view_host_get_lease().
     */
    signals[SIGNAL_CHANGED] =
        g_signal_new("changed", G_TYPE_FROM_CLASS(klass), G_SIGNAL_RUN_LAST,
                     0, NULL, NULL, NULL, G_TYPE_NONE, 1, G_TYPE_STRING);
}

static void
clawt_view_host_init(ClawtViewHost *self)
{
    self->rooms = g_hash_table_new_full(g_str_hash, g_str_equal, g_free,
                                        (GDestroyNotify)clawt_view_lease_unref);
    self->mine = g_hash_table_new_full(g_str_hash, g_str_equal, g_free,
                                       mine_free);
}
