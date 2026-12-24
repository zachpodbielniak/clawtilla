/*
 * daemon-matrix-sso.c - Matrix SSO and OIDC sign-in, and token refresh
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * matrix-glib is not linked. Decision 0b6f1393 keeps SQLCipher and
 * matrix-glib in the libreclaw executable only, never in clawtillad.
 * The HTTP here is clawtilla's own (clawt_http_session_new), and the
 * PKCE primitives are the ones connectors already use.
 *
 * Discovery, registration, the code exchange and whoami run as soup
 * async callbacks on the daemon context. auth_session() in
 * clawt-matrix-auth.c is a process-lifetime session created on the
 * first thread-default it sees; calling it from a worker would bind
 * that session to the worker. The refresh pass does not use it. It
 * copies secrets.dir and the margin, then a worker with a private
 * context and its own session renews each sidecar.
 *
 * The access-token file and the refresh sidecar are written on a
 * worker (g_task_run_in_thread). Password login uses that same worker.
 * The config update that names the file runs back on the daemon
 * context, in the GTask callback. The loopback bind stays a single
 * non-blocking syscall in the handler, the same bounded cost as
 * connector.begin. The page written to the browser is async.
 */

#include "clawtilla.h"
#include "clawt-http.h"

#include <json-glib/json-glib.h>
#include <libsoup/soup.h>

#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#include <glib/gstdio.h>

#include "core/clawt-daemon.h"
#include "core/clawt-daemon-private.h"

/* A finished sign-in nobody collected, dropped after this many seconds. */
#define MATRIX_FLOW_KEEP_SECONDS (600)

/* How long the loopback listener waits for the browser. */
#define MATRIX_REDIRECT_TIMEOUT_SECONDS (600)

/*
 * One browser sign-in. The access token and the refresh token live here
 * only until they are on disk; both are wiped before the config save
 * returns to the client.
 */
typedef struct {
    gchar           *id;
    ClawtDaemon     *daemon;                 /* unowned; the table owns us */
    gchar           *name;
    gchar           *agent_id;
    gchar           *homeserver;
    gchar           *method;                 /* "sso" or "oidc" */
    gchar           *idp;
    gchar           *state;
    gchar           *verifier;
    gchar           *redirect_uri;
    gchar           *authorization_endpoint;
    gchar           *token_endpoint;
    gchar           *registration_endpoint;
    gchar           *client_id;
    gchar           *issuer;
    gchar           *device_id;              /* ours, for the scope */
    gchar           *device_id_out;          /* the server's, for the reply */
    gchar           *access_token;
    gchar           *refresh_token;
    gint64           expires_at;
    gchar           *user_id;
    gchar           *token_file;
    gchar           *error;
    GCancellable    *redirect_cancel;
    ClawtIpcPending *begin_pending;
    ClawtIpcPending *waiter;
    gboolean         published;
    gboolean         settled;
    gboolean         ok;
    gint64           settled_at;
} MatrixFlow;

/* A weak daemon plus the flow id. Never a raw MatrixFlow*: shutdown would use it after free. */
typedef struct {
    GWeakRef  daemon;
    gchar    *id;
} MatrixRef;

typedef struct {
    GWeakRef         daemon;
    ClawtIpcPending *pending;
} FlowsJob;

typedef struct {
    gchar  *secrets_dir;
    gint64  margin;
    gchar **access_paths; /* canonical access-file paths the config names */
} MatrixRefreshJob;

/*
 * Store, refresh and forget all rewrite the same token files. The HTTP
 * POST stays outside this lock. The re-check after it drops a result
 * whose sidecar changed while the request was in flight.
 */
static GMutex matrix_file_lock;

/*
 * Everything the worker needs, copied on the daemon context. The worker
 * never touches the daemon or its config. The tokens are wiped when the
 * task drops this.
 */
typedef struct {
    gchar *secrets_dir;
    gchar *file_name;
    gchar *token_path;
    gchar *access_token;
    gchar *refresh_token;
    gchar *token_endpoint;
    gchar *client_id;
    gchar *issuer;
    gchar *homeserver;
    gchar *user_id;
    gchar *device_id;
    gchar *name;
    gchar *agent_id;
    gchar *previous_path;
    gint64 expires_at;
} MatrixStoreJob;

/* Test hook: the worker sleeps this many milliseconds. Production is 0. */
static gint matrix_store_delay_ms;

typedef struct {
    GMainLoop *loop;
    GBytes    *body;
    GError    *error;
    gboolean   done;
} RefreshHttp;

static void on_redirected(GObject *source, GAsyncResult *result,
                          gpointer user_data);
static void on_oidc_discovered(GObject *source, GAsyncResult *result,
                               gpointer user_data);
static void on_registered(GObject *source, GAsyncResult *result,
                          gpointer user_data);
static void on_sso_logged_in(GObject *source, GAsyncResult *result,
                             gpointer user_data);
static void on_exchanged(GObject *source, GAsyncResult *result,
                         gpointer user_data);
static void on_whoami(GObject *source, GAsyncResult *result,
                      gpointer user_data);
static void on_matrix_saved(ClawtDaemon *self, const GError *refused,
                            gpointer data);
static void on_matrix_store_done(GObject *source, GAsyncResult *result,
                                 gpointer user_data);
static gboolean matrix_bind_listener(MatrixFlow *flow,
                                     const gchar *code_query,
                                     GError **error);

static void matrix_flow_fail(MatrixFlow *flow, const gchar *message);
static void matrix_schedule_save(MatrixFlow *flow);

/* ── Wiping ──────────────────────────────────────────────────────── */

static void
wipe_clear(gchar **text)
{
    if (text == NULL || *text == NULL)
        return;

    memset((void *volatile)*text, 0, strlen(*text));
    g_free(*text);
    *text = NULL;
}

static void
wipe_text(gchar *text)
{
    if (text == NULL)
        return;

    memset((void *volatile)text, 0, strlen(text));
}

/*
 * A string that is wiped as well as freed when it goes out of scope, so
 * a secret is not left in the heap on an early return. g_auto(WipedText)
 * in place of g_autofree gchar *. A wipe_text() on it earlier is
 * harmless: that only zeroes the bytes, and this frees them.
 */
typedef gchar *WipedText;

static void
wiped_text_free(WipedText text)
{
    if (text == NULL)
        return;

    memset((void *volatile)text, 0, strlen(text));
    g_free(text);
}

G_DEFINE_AUTO_CLEANUP_FREE_FUNC(WipedText, wiped_text_free, NULL)

/* ── Flow table ──────────────────────────────────────────────────── */

static MatrixRef *
matrix_ref_new(ClawtDaemon *self, const gchar *id)
{
    MatrixRef *ref = g_new0(MatrixRef, 1);

    g_weak_ref_init(&ref->daemon, self);
    ref->id = g_strdup(id);

    return ref;
}

static void
matrix_ref_free(MatrixRef *ref)
{
    if (ref == NULL)
        return;

    g_weak_ref_clear(&ref->daemon);
    g_free(ref->id);
    g_free(ref);
}

/*
 * Does not answer a pending. Dispose has already cleared the IPC server
 * by the time finalize drops this table, and a respond there would touch
 * a client whose server pointer is gone. An in-flight sign-in that
 * nobody is waiting on is dropped the way a connector flow is.
 */
static void
matrix_flow_free(MatrixFlow *flow)
{
    if (flow == NULL)
        return;

    wipe_clear(&flow->state);
    wipe_clear(&flow->verifier);
    wipe_clear(&flow->access_token);
    wipe_clear(&flow->refresh_token);

    if (flow->redirect_cancel != NULL) {
        g_cancellable_cancel(flow->redirect_cancel);
        g_clear_object(&flow->redirect_cancel);
    }

    g_free(flow->id);
    g_free(flow->name);
    g_free(flow->agent_id);
    g_free(flow->homeserver);
    g_free(flow->method);
    g_free(flow->idp);
    g_free(flow->redirect_uri);
    g_free(flow->authorization_endpoint);
    g_free(flow->token_endpoint);
    g_free(flow->registration_endpoint);
    g_free(flow->client_id);
    g_free(flow->issuer);
    g_free(flow->device_id);
    g_free(flow->device_id_out);
    g_free(flow->user_id);
    g_free(flow->token_file);
    g_free(flow->error);
    g_free(flow);
}

static void
matrix_flows_ensure(ClawtDaemon *self)
{
    if (self->matrix_flows != NULL)
        return;

    self->matrix_flows = g_hash_table_new_full(
        g_str_hash, g_str_equal, g_free, (GDestroyNotify)matrix_flow_free);
}

static void
matrix_sweep(ClawtDaemon *self)
{
    GHashTableIter iter;
    gpointer value;
    gint64 now;

    if (self->matrix_flows == NULL)
        return;

    now = g_get_real_time() / G_USEC_PER_SEC;
    g_hash_table_iter_init(&iter, self->matrix_flows);

    while (g_hash_table_iter_next(&iter, NULL, &value)) {
        MatrixFlow *flow = value;

        if (flow->settled && now - flow->settled_at > MATRIX_FLOW_KEEP_SECONDS)
            g_hash_table_iter_remove(&iter);
    }
}

static MatrixFlow *
matrix_flow_lookup(ClawtDaemon *self, const gchar *id)
{
    if (self == NULL || self->matrix_flows == NULL || id == NULL)
        return NULL;

    return g_hash_table_lookup(self->matrix_flows, id);
}

/*
 * Answers whoever is waiting and drops the flow, unless the URL was
 * already handed out and nobody has asked for the result yet. That case
 * stays, failed, so a later await can still report it.
 *
 * Unpublished and with no pending: nothing here answers the IPC. The
 * SSO handler returns that error itself. A failed bind does not reach
 * this function on the bind's stack. The redirect task completes from
 * an idle, and that idle is what fails the flow. The randomness failure
 * is the one call that runs inline, before a listener exists.
 */
static void
matrix_flow_fail(MatrixFlow *flow, const gchar *message)
{
    ClawtDaemon *daemon;
    ClawtIpcPending *begin;
    ClawtIpcPending *waiter;
    g_autofree gchar *id = NULL;
    g_autofree gchar *text = NULL;
    gboolean published;

    if (flow == NULL)
        return;

    daemon = flow->daemon;
    id = g_strdup(flow->id);
    text = g_strdup(message != NULL ? message : "the sign-in failed");
    g_free(flow->error);
    flow->error = g_strdup(text);
    begin = g_steal_pointer(&flow->begin_pending);
    waiter = g_steal_pointer(&flow->waiter);
    published = flow->published;

    if (begin != NULL)
        clawt_ipc_pending_respond(
            begin,
            clawt_ipc_error_new(clawt_ipc_pending_get_request(begin),
                                CLAWT_ERROR_AUTH, text));

    if (waiter != NULL)
        clawt_ipc_pending_respond(
            waiter,
            clawt_ipc_error_new(clawt_ipc_pending_get_request(waiter),
                                CLAWT_ERROR_AUTH, text));

    if (begin != NULL || waiter != NULL || !published) {
        if (daemon->matrix_flows != NULL)
            g_hash_table_remove(daemon->matrix_flows, id);
        return;
    }

    flow->settled = TRUE;
    flow->ok = FALSE;
    flow->settled_at = g_get_real_time() / G_USEC_PER_SEC;
}

static JsonNode *
matrix_result_node(MatrixFlow *flow, JsonNode *request)
{
    g_autoptr(JsonBuilder) builder = json_builder_new();

    json_builder_begin_object(builder);

    /*
     * Only the fields a client needs to show. The access token and the
     * refresh token are files on the daemon; a reply that carried either
     * would put a live credential in every client and in its log.
     */
    if (flow->user_id != NULL)
        clawt_daemon_add_string_member(builder, "user_id", flow->user_id);

    if (flow->device_id_out != NULL)
        clawt_daemon_add_string_member(builder, "device_id",
                                       flow->device_id_out);

    if (flow->token_file != NULL)
        clawt_daemon_add_string_member(builder, "token_file",
                                       flow->token_file);

    if (flow->method != NULL)
        clawt_daemon_add_string_member(builder, "method", flow->method);

    json_builder_end_object(builder);

    return clawt_ipc_response_new(request, json_builder_get_root(builder));
}

static void
matrix_flow_succeed(MatrixFlow *flow)
{
    ClawtIpcPending *waiter = g_steal_pointer(&flow->waiter);
    g_autofree gchar *id = g_strdup(flow->id);

    if (waiter != NULL) {
        JsonNode *reply = matrix_result_node(
            flow, clawt_ipc_pending_get_request(waiter));

        clawt_ipc_pending_respond(waiter, reply);
        g_hash_table_remove(flow->daemon->matrix_flows, id);
        return;
    }

    flow->settled = TRUE;
    flow->ok = TRUE;
    flow->settled_at = g_get_real_time() / G_USEC_PER_SEC;
}

static JsonNode *
matrix_begin_node(MatrixFlow *flow, JsonNode *request, const gchar *url)
{
    g_autoptr(JsonBuilder) builder = json_builder_new();

    json_builder_begin_object(builder);
    clawt_daemon_add_string_member(builder, "flow", flow->id);
    clawt_daemon_add_string_member(builder, "method", flow->method);
    clawt_daemon_add_string_member(builder, "authorize_url", url);
    json_builder_end_object(builder);

    return clawt_ipc_response_new(request, json_builder_get_root(builder));
}

/* ── Storing the credential ──────────────────────────────────────── */

/*
 * One JSON string, escaped, appended to @out. The refresh token goes
 * into the caller's buffer, which is wiped, and never into a JsonNode:
 * json-glib would keep its own copy and free it without wiping.
 */
static void
json_quote_into(GString *out, const gchar *text)
{
    const gchar *p;

    g_string_append_c(out, '"');

    if (text != NULL) {
        for (p = text; *p != '\0'; p++) {
            guchar c;

            c = (guchar)*p;

            if (c == '\\' || c == '"') {
                g_string_append_c(out, '\\');
                g_string_append_c(out, (gchar)c);
            } else if (c == '\n') {
                g_string_append(out, "\\n");
            } else if (c == '\r') {
                g_string_append(out, "\\r");
            } else if (c == '\t') {
                g_string_append(out, "\\t");
            } else if (c < 0x20) {
                g_string_append_printf(out, "\\u%04x", c);
            } else {
                g_string_append_c(out, (gchar)c);
            }
        }
    }

    g_string_append_c(out, '"');
}

/*
 * The whole sidecar in one buffer, sized up front for the worst case (a
 * \uXXXX escape is six bytes for one), so it never grows. A GString that
 * grows frees its old block without wiping it, and that block would hold
 * part of the refresh token. The caller wipes the result.
 */
static gchar *
sidecar_json(const gchar *refresh, gint64 expires_at,
             const gchar *endpoint, const gchar *client_id,
             const gchar *issuer)
{
    GString *out;
    gsize worst;

    worst = 6 * ((refresh != NULL ? strlen(refresh) : 0) +
                 (endpoint != NULL ? strlen(endpoint) : 0) +
                 (client_id != NULL ? strlen(client_id) : 0) +
                 (issuer != NULL ? strlen(issuer) : 0)) + 160;
    out = g_string_sized_new(worst);

    g_string_append(out, "{\"refresh_token\":");
    json_quote_into(out, refresh);
    g_string_append_printf(out, ",\"expires_at\":%" G_GINT64_FORMAT,
                           expires_at);
    g_string_append(out, ",\"token_endpoint\":");
    json_quote_into(out, endpoint);
    g_string_append(out, ",\"client_id\":");
    json_quote_into(out, client_id);
    g_string_append(out, ",\"issuer\":");
    json_quote_into(out, issuer);
    g_string_append_c(out, '}');

    return g_string_free(out, FALSE);
}

static void
matrix_store_job_free(gpointer data)
{
    MatrixStoreJob *job = data;

    if (job == NULL)
        return;

    wipe_clear(&job->access_token);
    wipe_clear(&job->refresh_token);
    g_free(job->secrets_dir);
    g_free(job->file_name);
    g_free(job->token_path);
    g_free(job->token_endpoint);
    g_free(job->client_id);
    g_free(job->issuer);
    g_free(job->homeserver);
    g_free(job->user_id);
    g_free(job->device_id);
    g_free(job->name);
    g_free(job->agent_id);
    g_free(job->previous_path);
    g_free(job);
}

/* Zeroes @len bytes and frees them. NULL is fine. */
static void
matrix_wipe_buffer(gchar *data, gsize len)
{
    if (data == NULL)
        return;

    memset((void *volatile)data, 0, len);
    g_free(data);
}

/*
 * Puts the access file back after a later step of the store failed:
 * the previous bytes, or no file. Called with matrix_file_lock held.
 * A failure here is logged; the store already reports its own error.
 */
static void
matrix_store_roll_back(const gchar *token_path, gboolean had_previous,
                       const gchar *previous, gsize previous_len)
{
    g_autoptr(GError) error = NULL;
    g_autofree gchar *base = g_path_get_basename(token_path);

    if (had_previous) {
        if (!clawt_write_file_atomic(token_path, previous,
                                     (gssize)previous_len, 0600, FALSE,
                                     &error))
            g_warning("matrix store: %s could not be put back (%s)", base,
                      error->message);
        return;
    }

    if (g_unlink(token_path) != 0 && errno != ENOENT)
        g_warning("matrix store: %s could not be removed (%s)", base,
                  g_strerror(errno));
}

/* Files only. secrets.dir and the names were copied before this ran. */
static void
matrix_store_thread(GTask *task, gpointer source, gpointer data,
                    GCancellable *cancellable)
{
    MatrixStoreJob *job = data;
    GError *error = NULL;
    gint delay;

    (void)source;
    (void)cancellable;

    delay = g_atomic_int_get(&matrix_store_delay_ms);

    if (delay > 0)
        g_usleep((gulong)delay * (G_USEC_PER_SEC / 1000));

    if (!clawt_ensure_dir(job->secrets_dir, 0700, &error)) {
        g_task_return_error(task, error);
        return;
    }

    /*
     * The sidecar is written before the callback names the access file.
     * A failure here leaves the config pointing at the previous login,
     * not at a token whose refresh half never landed. A password
     * response can carry a refresh token; without a token endpoint
     * there is nothing to refresh it with, so it is not stored, and the
     * previous sidecar is removed. Leaving it would let the next refresh
     * write the old account back over this login.
     *
     * Every failure after the access file is written puts that file back
     * the way it was: the previous bytes when there were some, nothing
     * when there were none. The config still names this file for the
     * previous login, so leaving the new account's token in it would
     * hand that login somebody else's credential.
     */
    g_mutex_lock(&matrix_file_lock);

    {
        g_autofree gchar *side_path = NULL;
        gchar *previous = NULL;
        gsize previous_len = 0;
        gboolean had_previous;
        GError *step_error = NULL;
        gboolean stored = TRUE;

        side_path = g_strdup_printf("%s.refresh", job->token_path);
        had_previous = g_file_get_contents(job->token_path, &previous,
                                           &previous_len, &step_error);

        /*
         * Only a file that is not there is "no previous file". Any other
         * failure to read it (EACCES, EIO) was taken for that too, and a
         * later failure then rolled back by unlinking a credential that
         * was never read: the previous login, gone. Nothing is written
         * when what would be put back is unknown.
         */
        if (!had_previous &&
            !g_error_matches(step_error, G_FILE_ERROR, G_FILE_ERROR_NOENT)) {
            g_autofree gchar *base = g_path_get_basename(job->token_path);

            g_mutex_unlock(&matrix_file_lock);
            g_task_return_new_error(task, CLAWT_ERROR, CLAWT_ERROR_FAILED,
                                    "%s could not be read (%s), so the new "
                                    "login was not stored", base,
                                    step_error->message);
            g_clear_error(&step_error);
            return;
        }

        g_clear_error(&step_error);

        if (!clawt_write_file_atomic(job->token_path, job->access_token, -1,
                                     0600, FALSE, &error)) {
            matrix_wipe_buffer(previous, previous_len);
            g_mutex_unlock(&matrix_file_lock);
            g_task_return_error(task, error);
            return;
        }

        if (job->refresh_token != NULL && job->refresh_token[0] != '\0' &&
            job->token_endpoint != NULL && job->token_endpoint[0] != '\0') {
            g_auto(WipedText) json = NULL;

            json = sidecar_json(job->refresh_token, job->expires_at,
                                job->token_endpoint, job->client_id,
                                job->issuer);

            if (!clawt_write_file_atomic(side_path, json, -1, 0600, FALSE,
                                         &step_error)) {
                stored = FALSE;

                if (step_error == NULL)
                    step_error = g_error_new_literal(
                        CLAWT_ERROR, CLAWT_ERROR_FAILED,
                        "the refresh token was not written");
            }

            wipe_text(json);
        } else if (g_unlink(side_path) != 0 && errno != ENOENT) {
            g_autofree gchar *base = g_path_get_basename(side_path);
            gint saved = errno;

            /*
             * The old sidecar is still there and would renew the old
             * account over this login, so this login is not stored.
             */
            stored = FALSE;
            step_error = g_error_new(CLAWT_ERROR, CLAWT_ERROR_FAILED,
                                     "%s could not be removed (%s), so the "
                                     "new login was not stored", base,
                                     g_strerror(saved));
        }

        if (!stored)
            matrix_store_roll_back(job->token_path, had_previous, previous,
                                   previous_len);

        matrix_wipe_buffer(previous, previous_len);
        g_mutex_unlock(&matrix_file_lock);

        if (!stored) {
            g_task_return_error(task, step_error);
            return;
        }
    }

    g_task_return_boolean(task, TRUE);
}

static gchar *matrix_token_path(ClawtConfig *config, ClawtSecretRef *ref);

/*
 * One part of a token file name. Lower-case letters, digits, '.' and
 * '_' stand for themselves; every other byte is %XX in upper-case hex.
 * '-' is escaped because it joins the parts, '%' because it starts an
 * escape, '/' and a backslash because they would leave the 0700 directory,
 * and upper case so two names that differ only in case cannot meet on a
 * case-folding secrets.dir.
 */
static void
token_part_escape(GString *out, const gchar *part)
{
    const guchar *p;

    for (p = (const guchar *)part; *p != '\0'; p++) {
        if ((*p >= 'a' && *p <= 'z') || (*p >= '0' && *p <= '9') ||
            *p == '.' || *p == '_')
            g_string_append_c(out, (gchar)*p);
        else
            g_string_append_printf(out, "%%%02X", (guint)*p);
    }
}

gchar *
clawt_daemon_matrix_token_file_name(const gchar *name, const gchar *agent_id)
{
    GString *out;

    /*
     * The parts were joined with '-' and only separators folded to '_',
     * so integration ops with agent team-a and integration ops-team with
     * agent a were one file, ops-team-a-matrix-token: one sign-in wrote
     * over the other's token and its .refresh sidecar, and an agent
     * acted as the wrong Matrix account (VENTURE #604). Escaped, a '-'
     * in the name can only be the join. A name with nothing to escape
     * keeps the file name it always had.
     */
    out = g_string_new(NULL);
    token_part_escape(out, name != NULL ? name : "");

    if (agent_id != NULL) {
        g_string_append_c(out, '-');
        token_part_escape(out, agent_id);
    }

    g_string_append(out, "-matrix-token");

    return g_string_free(out, FALSE);
}

void
clawt_daemon_matrix_store_set_delay_ms(gint delay_ms)
{
    g_atomic_int_set(&matrix_store_delay_ms, delay_ms);
}

void
clawt_daemon_matrix_store_async(ClawtDaemon *self, const gchar *name,
                                const gchar *agent_id,
                                const gchar *homeserver,
                                ClawtMatrixLogin *session,
                                const gchar *token_endpoint,
                                const gchar *client_id,
                                const gchar *issuer,
                                GAsyncReadyCallback callback,
                                gpointer user_data)
{
    MatrixStoreJob *job;
    GTask *task;
    ClawtIntegrationConfig *instance;

    task = g_task_new(self, NULL, callback, user_data);
    g_task_set_source_tag(task, clawt_daemon_matrix_store_async);

    if (session == NULL || session->access_token == NULL ||
        session->access_token[0] == '\0') {
        g_task_return_new_error(task, CLAWT_ERROR, CLAWT_ERROR_AUTH,
                                "the homeserver returned no access token");
        g_object_unref(task);
        return;
    }

    /*
     * The instance has to exist before the worker starts. The callback
     * looks it up again by name: a pointer captured here would dangle
     * if a reload freed it while the worker was in the write.
     */
    instance = clawt_config_get_integration(self->config, name);

    if (instance == NULL) {
        g_task_return_new_error(task, CLAWT_ERROR, CLAWT_ERROR_NOT_FOUND,
                                "that integration was removed while "
                                "signing in");
        g_object_unref(task);
        return;
    }

    job = g_new0(MatrixStoreJob, 1);
    job->secrets_dir = clawt_config_get_path_value(self->config,
                                                   "secrets.dir");
    job->name = g_strdup(name);
    job->agent_id = g_strdup(agent_id);
    job->homeserver = g_strdup(homeserver);
    job->user_id = g_strdup(session->user_id);
    job->device_id = g_strdup(session->device_id);
    job->access_token = g_strdup(session->access_token);
    job->refresh_token = g_strdup(session->refresh_token);
    job->token_endpoint = g_strdup(token_endpoint);
    job->client_id = g_strdup(client_id);
    job->issuer = g_strdup(issuer);
    job->expires_at = session->expires_at;
    job->file_name = clawt_daemon_matrix_token_file_name(name, agent_id);
    job->token_path = g_build_filename(job->secrets_dir, job->file_name,
                                       NULL);
    g_task_set_task_data(task, job, matrix_store_job_free);

    if (job->secrets_dir == NULL || job->secrets_dir[0] == '\0') {
        g_task_return_new_error(task, CLAWT_ERROR, CLAWT_ERROR_FAILED,
                                "secrets.dir is not set");
        g_object_unref(task);
        return;
    }

    g_task_run_in_thread(task, matrix_store_thread);
    g_object_unref(task);
}

static gboolean
matrix_store_apply(ClawtDaemon *self, MatrixStoreJob *job, GError **error)
{
    ClawtIntegrationConfig *instance;
    g_autoptr(ClawtSecretRef) previous = NULL;

    instance = clawt_config_get_integration(self->config, job->name);

    if (instance == NULL) {
        g_set_error_literal(error, CLAWT_ERROR, CLAWT_ERROR_NOT_FOUND,
                            "that integration was removed while signing in");
        return FALSE;
    }

    /*
     * The same for the agent. Removing it while its sign-in was being
     * written ran the agent's forget before these files existed; naming
     * them now left a token on disk and an override for an agent that
     * is gone. Failing here sends the files the same way as above. The
     * config is asked, not the manager: it is what the forget and the
     * refresh read to decide whose file is whose.
     */
    if (job->agent_id != NULL &&
        clawt_config_get_agent(self->config, job->agent_id) == NULL) {
        g_set_error_literal(error, CLAWT_ERROR, CLAWT_ERROR_NOT_FOUND,
                            "that agent was removed while signing in");
        return FALSE;
    }

    /*
     * What this pair named before. A file from an older name scheme
     * (VENTURE #604) is not this login's any more once the config names
     * the new one; the caller forgets it unless something still names it.
     */
    previous = clawt_integration_config_get_secret(instance, job->agent_id,
                                                   "access_token");
    g_free(job->previous_path);
    job->previous_path = matrix_token_path(self->config, previous);

    clawt_integration_config_set_string(instance, job->agent_id, "homeserver",
                                        job->homeserver);

    if (job->user_id != NULL)
        clawt_integration_config_set_string(instance, job->agent_id, "user_id",
                                            job->user_id);

    clawt_integration_config_set_secret(instance, job->agent_id, "access_token",
                                        CLAWT_SECRET_BACKEND_FILE,
                                        job->file_name);

    return TRUE;
}

gboolean
clawt_daemon_matrix_store_finish(GAsyncResult *result, gchar **user_id_out,
                                 gchar **device_id_out,
                                 gchar **token_path_out, GError **error)
{
    ClawtDaemon *self;
    MatrixStoreJob *job;

    if (user_id_out != NULL)
        *user_id_out = NULL;

    if (device_id_out != NULL)
        *device_id_out = NULL;

    if (token_path_out != NULL)
        *token_path_out = NULL;

    /*
     * NULL is not a wildcard. g_task_is_valid() requires the object
     * passed here to be the task's source, and NULL means the task was
     * created with no source. This task's source is the daemon.
     */
    g_return_val_if_fail(G_IS_TASK(result), FALSE);

    self = (ClawtDaemon *)g_task_get_source_object(G_TASK(result));

    g_return_val_if_fail(g_task_is_valid(result, self), FALSE);
    g_return_val_if_fail(CLAWT_IS_DAEMON(self), FALSE);

    if (!g_task_propagate_boolean(G_TASK(result), error))
        return FALSE;

    job = g_task_get_task_data(G_TASK(result));

    /*
     * This is the GTask callback, on the context that was current when
     * the task was created. The worker has finished. Naming the file in
     * the config happens here, not in the worker.
     */
    if (!matrix_store_apply(self, job, error)) {
        g_autofree gchar *side = g_strdup_printf("%s.refresh",
                                                 job->token_path);
        const gchar *written[3];

        /*
         * The integration went while the worker wrote: a remove that ran
         * its forget before these files existed. Nothing names them now,
         * and nothing ever will, so they go the same way, on a worker
         * and under the file lock.
         */
        written[0] = job->token_path;
        written[1] = side;
        written[2] = NULL;
        clawt_daemon_matrix_forget_async(self, written);
        return FALSE;
    }

    /*
     * The file this pair named before, when it is not the one just
     * written: forget it, and the forget keeps it if anything else in
     * the config still names it. An agent with no override reads the
     * integration's own file, which the integration still names.
     */
    if (job->previous_path != NULL) {
        g_autofree gchar *was = g_canonicalize_filename(job->previous_path,
                                                        NULL);
        g_autofree gchar *now = g_canonicalize_filename(job->token_path,
                                                        NULL);

        if (g_strcmp0(was, now) != 0) {
            g_autofree gchar *side = g_strdup_printf("%s.refresh", was);
            const gchar *stale[3];

            stale[0] = was;
            stale[1] = side;
            stale[2] = NULL;
            clawt_daemon_matrix_forget_async(self, stale);
        }
    }

    if (user_id_out != NULL)
        *user_id_out = g_strdup(job->user_id);

    if (device_id_out != NULL)
        *device_id_out = g_strdup(job->device_id);

    if (token_path_out != NULL)
        *token_path_out = g_strdup(job->token_path);

    return TRUE;
}

/* ── After the browser comes back ────────────────────────────────── */

static void
matrix_schedule_save(MatrixFlow *flow)
{
    ClawtDaemon *daemon = flow->daemon;
    ClawtDaemonSaving *saving;
    GError *error = NULL;
    MatrixRef *ref;

    saving = clawt_daemon_saving_begin(daemon);

    if (!clawt_config_save(daemon->config, &error)) {
        clawt_daemon_saving_end(daemon, saving, NULL, NULL, NULL);
        matrix_flow_fail(flow, error->message);
        g_clear_error(&error);
        return;
    }

    clawt_daemon_reload_after_save_emit(daemon, "integration.changed",
                                        flow->name, NULL);
    ref = matrix_ref_new(daemon, flow->id);
    clawt_daemon_saving_end(daemon, saving, on_matrix_saved, ref,
                            (GDestroyNotify)matrix_ref_free);
}

static void
on_matrix_saved(ClawtDaemon *self, const GError *refused, gpointer data)
{
    MatrixRef *ref = data;
    MatrixFlow *flow = matrix_flow_lookup(self, ref->id);

    if (flow == NULL)
        return;

    if (refused != NULL) {
        matrix_flow_fail(flow, refused->message);
        return;
    }

    matrix_flow_succeed(flow);
}

static void
on_matrix_store_done(GObject *source, GAsyncResult *result, gpointer user_data)
{
    MatrixRef *ref = user_data;
    g_autoptr(ClawtDaemon) self = g_weak_ref_get(&ref->daemon);
    g_autofree gchar *id = g_strdup(ref->id);
    MatrixFlow *flow;
    g_autofree gchar *user_id = NULL;
    g_autofree gchar *device_id = NULL;
    g_autofree gchar *token_path = NULL;
    g_autoptr(GError) error = NULL;

    (void)source;
    matrix_ref_free(ref);

    flow = (self != NULL) ? matrix_flow_lookup(self, id) : NULL;

    if (!clawt_daemon_matrix_store_finish(result, &user_id, &device_id,
                                          &token_path, &error)) {
        if (flow != NULL)
            matrix_flow_fail(flow, error != NULL ? error->message
                                                : "the token was not stored");
        return;
    }

    if (flow == NULL)
        return;

    g_free(flow->user_id);
    flow->user_id = g_steal_pointer(&user_id);
    g_free(flow->device_id_out);
    flow->device_id_out = g_steal_pointer(&device_id);
    g_free(flow->token_file);
    flow->token_file = g_steal_pointer(&token_path);

    /*
     * The save callback only needs the reply fields. The secrets are
     * already on disk. matrix_schedule_save() is the existing config
     * save, and it still runs on this context.
     */
    wipe_clear(&flow->access_token);
    wipe_clear(&flow->refresh_token);
    wipe_clear(&flow->verifier);
    wipe_clear(&flow->state);
    matrix_schedule_save(flow);
}

static void
matrix_stored(MatrixFlow *flow, ClawtMatrixLogin *session,
              const gchar *token_endpoint, const gchar *client_id)
{
    clawt_daemon_matrix_store_async(flow->daemon, flow->name, flow->agent_id,
                                    flow->homeserver, session, token_endpoint,
                                    client_id, flow->issuer,
                                    on_matrix_store_done,
                                    matrix_ref_new(flow->daemon, flow->id));
    clawt_matrix_login_free(session);
}

static void
on_whoami(GObject *source, GAsyncResult *result, gpointer user_data)
{
    MatrixRef *ref = user_data;
    g_autoptr(ClawtDaemon) self = g_weak_ref_get(&ref->daemon);
    g_autofree gchar *id = g_strdup(ref->id);
    MatrixFlow *flow;
    g_autoptr(ClawtMatrixLogin) who = NULL;
    g_autoptr(GError) error = NULL;
    ClawtMatrixLogin *session;

    (void)source;
    matrix_ref_free(ref);

    who = clawt_matrix_whoami_finish(result, &error);
    flow = matrix_flow_lookup(self, id);

    if (flow == NULL)
        return;

    if (who == NULL) {
        matrix_flow_fail(flow, error != NULL ? error->message
                                            : "whoami failed");
        return;
    }

    /*
     * The token response has no Matrix user id. whoami does. The device
     * id in the reply is the server's when it sent one, otherwise the
     * one we put in the scope.
     */
    session = g_new0(ClawtMatrixLogin, 1);
    session->access_token = g_strdup(flow->access_token);
    session->refresh_token = g_strdup(flow->refresh_token);
    session->expires_at = flow->expires_at;
    session->user_id = g_strdup(who->user_id);
    session->device_id = g_strdup(
        (who->device_id != NULL && who->device_id[0] != '\0')
            ? who->device_id : flow->device_id);
    matrix_stored(flow, session, flow->token_endpoint, flow->client_id);
}

static void
on_exchanged(GObject *source, GAsyncResult *result, gpointer user_data)
{
    MatrixRef *ref = user_data;
    g_autoptr(ClawtDaemon) self = g_weak_ref_get(&ref->daemon);
    g_autofree gchar *id = g_strdup(ref->id);
    MatrixFlow *flow;
    g_autoptr(ClawtOauthToken) token = NULL;
    g_autoptr(GError) error = NULL;

    (void)source;
    matrix_ref_free(ref);

    token = clawt_oauth_exchange_finish(result, &error);
    flow = matrix_flow_lookup(self, id);

    if (flow == NULL)
        return;

    if (token == NULL) {
        matrix_flow_fail(flow, error != NULL ? error->message
                                            : "the token endpoint refused");
        return;
    }

    wipe_clear(&flow->access_token);
    wipe_clear(&flow->refresh_token);
    flow->access_token = g_strdup(token->access_token);
    flow->refresh_token = g_strdup(token->refresh_token);
    flow->expires_at = token->expires_at;

    clawt_matrix_whoami_async(flow->homeserver, flow->access_token, NULL,
                              on_whoami, matrix_ref_new(self, flow->id));
}

static void
on_sso_logged_in(GObject *source, GAsyncResult *result, gpointer user_data)
{
    MatrixRef *ref = user_data;
    g_autoptr(ClawtDaemon) self = g_weak_ref_get(&ref->daemon);
    g_autofree gchar *id = g_strdup(ref->id);
    MatrixFlow *flow;
    ClawtMatrixLogin *session;
    g_autoptr(GError) error = NULL;

    (void)source;
    matrix_ref_free(ref);

    session = clawt_matrix_login_finish(result, &error);
    flow = matrix_flow_lookup(self, id);

    if (flow == NULL) {
        clawt_matrix_login_free(session);
        return;
    }

    if (session == NULL) {
        matrix_flow_fail(flow, error != NULL ? error->message
                                            : "the homeserver refused the "
                                              "login token");
        return;
    }

    /* No token endpoint: a Matrix refresh token from SSO is not renewed. */
    matrix_stored(flow, session, NULL, NULL);
}

static void
on_registered(GObject *source, GAsyncResult *result, gpointer user_data)
{
    MatrixRef *ref = user_data;
    g_autoptr(ClawtDaemon) self = g_weak_ref_get(&ref->daemon);
    g_autofree gchar *id = g_strdup(ref->id);
    MatrixFlow *flow;
    g_autofree gchar *client_id = NULL;
    g_autoptr(GError) error = NULL;
    g_autofree gchar *challenge = NULL;
    g_autofree gchar *scope = NULL;
    g_autofree gchar *nonce = NULL;
    g_autofree gchar *url = NULL;
    g_autofree gchar *full = NULL;
    ClawtIpcPending *begin;
    JsonNode *request;

    (void)source;
    matrix_ref_free(ref);

    client_id = clawt_matrix_register_finish(result, &error);
    flow = matrix_flow_lookup(self, id);

    if (flow == NULL)
        return;

    if (client_id == NULL) {
        matrix_flow_fail(flow, error != NULL ? error->message
                                            : "registration failed");
        return;
    }

    flow->client_id = g_steal_pointer(&client_id);
    nonce = clawt_oauth_pkce_verifier();
    challenge = clawt_oauth_pkce_challenge(flow->verifier);

    if (nonce == NULL || challenge == NULL) {
        matrix_flow_fail(flow, "this machine has no usable randomness, and "
                               "a guessable verifier is no protection at all");
        return;
    }

    scope = g_strdup_printf("urn:matrix:client:api:* "
                            "urn:matrix:client:device:%s",
                            flow->device_id);
    url = clawt_oauth_authorize_url(flow->authorization_endpoint,
                                    flow->client_id, flow->redirect_uri,
                                    scope, flow->state, challenge, NULL);

    if (url == NULL) {
        matrix_flow_fail(flow, "the authorization endpoint is not a URL");
        return;
    }

    /*
     * The verifier alphabet is unreserved, so the nonce needs no
     * escaping. authorize_url already opened the query.
     */
    full = g_strdup_printf("%s&nonce=%s&response_mode=query", url, nonce);
    wipe_text(nonce);

    begin = g_steal_pointer(&flow->begin_pending);
    request = clawt_ipc_pending_get_request(begin);
    flow->published = TRUE;
    clawt_ipc_pending_respond(begin, matrix_begin_node(flow, request, full));
}

static void
on_oidc_discovered(GObject *source, GAsyncResult *result, gpointer user_data)
{
    MatrixRef *ref = user_data;
    g_autoptr(ClawtDaemon) self = g_weak_ref_get(&ref->daemon);
    g_autofree gchar *id = g_strdup(ref->id);
    MatrixFlow *flow;
    g_autoptr(ClawtMatrixDiscovery) found = NULL;
    g_autoptr(GError) error = NULL;
    g_autofree gchar *registered = NULL;

    (void)source;
    matrix_ref_free(ref);

    found = clawt_matrix_discover_finish(result, &error);
    flow = matrix_flow_lookup(self, id);

    if (flow == NULL)
        return;

    if (found == NULL) {
        matrix_flow_fail(flow, error != NULL ? error->message
                                            : "the homeserver published no "
                                              "sign-in flows");
        return;
    }

    flow->authorization_endpoint = g_strdup(found->authorization_endpoint);
    flow->token_endpoint = g_strdup(found->token_endpoint);
    flow->registration_endpoint = g_strdup(found->registration_endpoint);
    flow->issuer = g_strdup(found->issuer);

    if (flow->authorization_endpoint == NULL ||
        flow->token_endpoint == NULL) {
        matrix_flow_fail(flow, "this server published no OIDC authorization "
                               "and token endpoints");
        return;
    }

    /*
     * Bind before registration so the URI we register is the one the
     * listener actually has, with the port stripped for loopback.
     * Port 0 means the bind failed. The flow is still here: the failure
     * is delivered from an idle, and only that idle may touch the flow.
     */
    if (!matrix_bind_listener(flow, NULL, NULL))
        return;

    registered = clawt_matrix_registration_redirect(flow->redirect_uri);

    if (flow->registration_endpoint == NULL ||
        flow->registration_endpoint[0] == '\0') {
        matrix_flow_fail(flow, "this server publishes no registration "
                               "endpoint, and clawtilla has no client id "
                               "to reuse");
        return;
    }

    clawt_matrix_register_async(flow->registration_endpoint, registered,
                                NULL, on_registered,
                                matrix_ref_new(self, flow->id));
}

static void
on_redirected(GObject *source, GAsyncResult *result, gpointer user_data)
{
    MatrixRef *ref = user_data;
    g_autoptr(ClawtDaemon) self = g_weak_ref_get(&ref->daemon);
    g_autofree gchar *id = g_strdup(ref->id);
    MatrixFlow *flow;
    g_autofree gchar *code = NULL;
    g_autoptr(GError) error = NULL;
    g_autofree gchar *device = NULL;

    (void)source;
    code = clawt_oauth_await_redirect_finish(result, &error);
    flow = matrix_flow_lookup(self, id);
    matrix_ref_free(ref);

    if (flow == NULL)
        return;

    /*
     * Unref, do not cancel. The wait already finished; cancelling it
     * from its own callback would re-enter the failure path.
     */
    g_clear_object(&flow->redirect_cancel);

    if (code == NULL) {
        matrix_flow_fail(flow, error != NULL ? error->message
                                            : "the browser did not come back");
        return;
    }

    if (g_strcmp0(flow->method, "sso") == 0) {
        device = g_strdup_printf("clawtilla (%s)",
                                 flow->agent_id != NULL ? flow->agent_id
                                                        : flow->name);
        clawt_matrix_login_token_async(flow->homeserver, code, device, NULL,
                                       on_sso_logged_in,
                                       matrix_ref_new(self, flow->id));
        wipe_text(code);
        return;
    }

    clawt_oauth_exchange_async(flow->token_endpoint, flow->client_id, NULL,
                               code, flow->redirect_uri, flow->verifier,
                               NULL, FALSE, NULL, on_exchanged,
                               matrix_ref_new(self, flow->id));
    wipe_text(code);
}

/*
 * Listens on 127.0.0.1:<kernel port>. On a bind failure the flow is
 * still alive: g_task_return runs the callback from an idle, and that
 * idle is what fails and removes the flow. The caller must not touch
 * the flow after a failed bind, other than returning its own IPC error
 * when it has not deferred one (SSO). A randomness failure is the
 * exception and fails the flow inline, before any listener exists.
 *
 * @code_query NULL reads `code` (OIDC). "loginToken" is the SSO redirect.
 */
static gboolean
matrix_bind_listener(MatrixFlow *flow, const gchar *code_query,
                     GError **error)
{
    guint port = 0;

    flow->state = clawt_oauth_pkce_verifier();

    if (g_strcmp0(flow->method, "oidc") == 0)
        flow->verifier = clawt_oauth_pkce_verifier();

    if (flow->state == NULL ||
        (g_strcmp0(flow->method, "oidc") == 0 && flow->verifier == NULL)) {
        g_set_error_literal(error, CLAWT_ERROR, CLAWT_ERROR_FAILED,
                            "this machine has no usable randomness, and a "
                            "guessable verifier is no protection at all");
        matrix_flow_fail(flow, "this machine has no usable randomness, and "
                               "a guessable verifier is no protection at all");
        return FALSE;
    }

    flow->redirect_cancel = g_cancellable_new();
    clawt_oauth_await_redirect_ex_async(
        &port, flow->state, code_query, MATRIX_REDIRECT_TIMEOUT_SECONDS,
        flow->redirect_cancel, on_redirected,
        matrix_ref_new(flow->daemon, flow->id));

    /*
     * The bind failed and the error was returned onto an idle. The flow
     * is still in the table. Do not fail it again here.
     */
    if (port == 0) {
        g_set_error_literal(error, CLAWT_ERROR, CLAWT_ERROR_FAILED,
                            "cannot listen on 127.0.0.1 for the browser "
                            "redirect");
        return FALSE;
    }

    flow->redirect_uri = g_strdup_printf("http://127.0.0.1:%u/callback",
                                         port);

    return TRUE;
}

/* ── IPC ─────────────────────────────────────────────────────────── */

static void
flows_job_free(FlowsJob *job)
{
    if (job == NULL)
        return;

    g_weak_ref_clear(&job->daemon);
    g_free(job);
}

static void
add_flow_json(JsonBuilder *builder, const gchar *type, const gchar *id,
              const gchar *name, const gchar *brand)
{
    json_builder_begin_object(builder);

    if (type != NULL)
        clawt_daemon_add_string_member(builder, "type", type);

    if (id != NULL)
        clawt_daemon_add_string_member(builder, "id", id);

    if (name != NULL)
        clawt_daemon_add_string_member(builder, "name", name);

    if (brand != NULL)
        clawt_daemon_add_string_member(builder, "brand", brand);

    json_builder_end_object(builder);
}

static void
add_password_flow(JsonBuilder *builder)
{
    add_flow_json(builder, "password", NULL, "Password", NULL);
}

static void
on_flows(GObject *source, GAsyncResult *result, gpointer user_data)
{
    FlowsJob *job = user_data;
    g_autoptr(ClawtDaemon) self = g_weak_ref_get(&job->daemon);
    g_autoptr(ClawtMatrixDiscovery) found = NULL;
    g_autoptr(GError) error = NULL;
    g_autoptr(JsonBuilder) builder = json_builder_new();
    ClawtIpcPending *pending;
    JsonNode *request;
    guint i;

    (void)source;
    found = clawt_matrix_discover_finish(result, &error);

    /*
     * Dispose clears the IPC server before finalize. A discovery that
     * lands after that has nobody to answer.
     */
    if (self == NULL || self->ipc_server == NULL) {
        flows_job_free(job);
        return;
    }

    json_builder_begin_object(builder);
    json_builder_set_member_name(builder, "flows");
    json_builder_begin_array(builder);

    if (found != NULL) {
        for (i = 0; i < found->flows->len; i++) {
            ClawtMatrixFlow *item = g_ptr_array_index(found->flows, i);

            add_flow_json(builder, item->type, item->id, item->name,
                          item->brand);
        }
    } else {
        /*
         * Discovery failed. The form still offers password; the password
         * login itself does not repeat these GETs.
         */
        add_password_flow(builder);
    }

    json_builder_end_array(builder);
    json_builder_end_object(builder);

    pending = g_steal_pointer(&job->pending);
    request = clawt_ipc_pending_get_request(pending);
    clawt_ipc_pending_respond(
        pending,
        clawt_ipc_response_new(request, json_builder_get_root(builder)));
    flows_job_free(job);
}

/*
 * The integration, the homeserver and the agent, or an error node.
 * The string outs point at the payload or the config; the caller copies
 * them before returning to the loop.
 */
static JsonNode *
matrix_target(ClawtDaemon *self, JsonNode *request, JsonObject *payload,
              const gchar **name_out, const gchar **homeserver_out,
              const gchar **agent_out)
{
    const gchar *name = clawt_ipc_payload_string(payload, "integration");
    const gchar *homeserver = clawt_ipc_payload_string(payload, "homeserver");
    const gchar *agent_id = clawt_ipc_payload_string(payload, "agent");
    ClawtIntegrationConfig *instance = (name != NULL)
        ? clawt_config_get_integration(self->config, name) : NULL;

    if (instance == NULL)
        return clawt_ipc_error_new(request, CLAWT_ERROR_NOT_FOUND,
                                   "there is no integration called that");

    if (homeserver == NULL)
        homeserver = clawt_integration_config_get_string(instance, agent_id,
                                                         "homeserver");

    if (agent_id != NULL) {
        if (!clawt_is_valid_id(agent_id))
            return clawt_ipc_error_new(request, CLAWT_ERROR_INVALID_ARGUMENT,
                                       "that is not an agent id");

        if (clawt_agent_manager_get(self->agents, agent_id) == NULL)
            return clawt_ipc_error_new(request, CLAWT_ERROR_NOT_FOUND,
                                       "there is no agent called that");
    }

    if (homeserver == NULL || homeserver[0] == '\0')
        return clawt_ipc_error_new(request, CLAWT_ERROR_INVALID_ARGUMENT,
                                   "a homeserver is needed");

    *name_out = name;
    *homeserver_out = homeserver;
    *agent_out = agent_id;

    return NULL;
}

static MatrixFlow *
matrix_flow_start(ClawtDaemon *self, const gchar *name,
                  const gchar *agent_id, const gchar *homeserver,
                  const gchar *method, const gchar *idp)
{
    MatrixFlow *flow = g_new0(MatrixFlow, 1);

    flow->id = g_uuid_string_random();
    flow->daemon = self;
    flow->name = g_strdup(name);
    flow->agent_id = g_strdup(agent_id);
    flow->homeserver = g_strdup(homeserver);
    flow->method = g_strdup(method);
    flow->idp = g_strdup(idp);
    flow->device_id = clawt_matrix_device_id();

    if (flow->id == NULL || flow->device_id == NULL) {
        matrix_flow_free(flow);
        return NULL;
    }

    matrix_flows_ensure(self);
    g_hash_table_insert(self->matrix_flows, g_strdup(flow->id), flow);

    return flow;
}

JsonNode *
clawt_daemon_matrix_flows(ClawtDaemon *self, JsonNode *request,
                          JsonObject *payload)
{
    const gchar *name = NULL;
    const gchar *homeserver = NULL;
    const gchar *agent_id = NULL;
    JsonNode *refused;
    ClawtIpcPending *pending;
    FlowsJob *job;

    matrix_sweep(self);
    refused = matrix_target(self, request, payload, &name, &homeserver,
                            &agent_id);

    if (refused != NULL)
        return refused;

    pending = clawt_ipc_server_defer(self->ipc_server, request);

    if (pending == NULL)
        return clawt_ipc_error_new(request, CLAWT_ERROR_FAILED,
                                   "this request cannot be answered later");

    job = g_new0(FlowsJob, 1);
    g_weak_ref_init(&job->daemon, self);
    job->pending = pending;
    clawt_matrix_discover_async(homeserver, NULL, on_flows, job);

    return NULL;
}

JsonNode *
clawt_daemon_matrix_browser_login(ClawtDaemon *self, JsonNode *request,
                                  JsonObject *payload)
{
    const gchar *name = NULL;
    const gchar *homeserver = NULL;
    const gchar *agent_id = NULL;
    const gchar *method = clawt_ipc_payload_string(payload, "flow");
    const gchar *idp = clawt_ipc_payload_string(payload, "idp");
    JsonNode *refused;
    MatrixFlow *flow;
    g_autoptr(GError) error = NULL;

    matrix_sweep(self);

    if (g_strcmp0(method, "sso") != 0 && g_strcmp0(method, "oidc") != 0)
        return clawt_ipc_error_new(request, CLAWT_ERROR_INVALID_ARGUMENT,
                                   "flow is sso or oidc");

    refused = matrix_target(self, request, payload, &name, &homeserver,
                            &agent_id);

    if (refused != NULL)
        return refused;

    /*
     * Before a listener exists. A remote http homeserver would carry the
     * login token in the clear, and failing here leaves no flow behind.
     */
    {
        const gchar *problem = clawt_matrix_cleartext_problem(homeserver);

        if (problem != NULL)
            return clawt_ipc_error_new(request, CLAWT_ERROR_INVALID_ARGUMENT,
                                       problem);
    }

    flow = matrix_flow_start(self, name, agent_id, homeserver, method, idp);

    if (flow == NULL)
        return clawt_ipc_error_new(
            request, CLAWT_ERROR_FAILED,
            "this machine has no usable randomness, and a guessable "
            "verifier is no protection at all");

    if (g_strcmp0(method, "sso") == 0) {
        g_autofree gchar *base = NULL;
        g_autofree gchar *callback = NULL;
        g_autofree gchar *url = NULL;

        /*
         * Not deferred. The listener is up before the URL is returned,
         * so a fast browser is not redirected at a closed port.
         */
        if (!matrix_bind_listener(flow, "loginToken", &error))
            return clawt_ipc_error_new(request, error->code, error->message);

        base = clawt_matrix_base_url(flow->homeserver);
        callback = g_strdup_printf("%s?state=%s", flow->redirect_uri,
                                   flow->state);
        url = (base != NULL)
            ? clawt_matrix_sso_redirect_url(base, flow->idp, callback)
            : NULL;

        if (url == NULL) {
            matrix_flow_fail(flow, "that homeserver is not an address");
            return clawt_ipc_error_new(request, CLAWT_ERROR_INVALID_ARGUMENT,
                                       "that homeserver is not an address");
        }

        flow->published = TRUE;

        return matrix_begin_node(flow, request, url);
    }

    flow->begin_pending = clawt_ipc_server_defer(self->ipc_server, request);

    if (flow->begin_pending == NULL) {
        g_hash_table_remove(self->matrix_flows, flow->id);
        return clawt_ipc_error_new(request, CLAWT_ERROR_FAILED,
                                   "this request cannot be answered later");
    }

    clawt_matrix_discover_async(flow->homeserver, NULL, on_oidc_discovered,
                                matrix_ref_new(self, flow->id));

    return NULL;
}

JsonNode *
clawt_daemon_matrix_await(ClawtDaemon *self, JsonNode *request,
                          JsonObject *payload)
{
    const gchar *id = clawt_ipc_payload_string(payload, "flow");
    MatrixFlow *flow;
    g_autofree gchar *user_id = NULL;
    g_autofree gchar *device_id = NULL;
    g_autofree gchar *token_file = NULL;
    g_autofree gchar *method = NULL;
    g_autofree gchar *message = NULL;
    gboolean ok;

    matrix_sweep(self);
    flow = matrix_flow_lookup(self, id);

    if (flow == NULL)
        return clawt_ipc_error_new(request, CLAWT_ERROR_NOT_FOUND,
                                   "there is no sign-in with that id");

    if (flow->settled) {
        ok = flow->ok;
        user_id = g_strdup(flow->user_id);
        device_id = g_strdup(flow->device_id_out);
        token_file = g_strdup(flow->token_file);
        method = g_strdup(flow->method);
        message = g_strdup(flow->error);
        g_hash_table_remove(self->matrix_flows, id);

        if (!ok)
            return clawt_ipc_error_new(request, CLAWT_ERROR_AUTH,
                                       message != NULL
                                           ? message
                                           : "the sign-in failed");

        flow = NULL;
        {
            g_autoptr(JsonBuilder) builder = json_builder_new();

            json_builder_begin_object(builder);

            if (user_id != NULL)
                clawt_daemon_add_string_member(builder, "user_id", user_id);

            if (device_id != NULL)
                clawt_daemon_add_string_member(builder, "device_id",
                                               device_id);

            if (token_file != NULL)
                clawt_daemon_add_string_member(builder, "token_file",
                                               token_file);

            if (method != NULL)
                clawt_daemon_add_string_member(builder, "method", method);

            json_builder_end_object(builder);

            return clawt_ipc_response_new(request,
                                          json_builder_get_root(builder));
        }
    }

    if (flow->waiter != NULL)
        return clawt_ipc_error_new(request, CLAWT_ERROR_FAILED,
                                   "a client is already waiting on this "
                                   "sign-in");

    flow->waiter = clawt_ipc_server_defer(self->ipc_server, request);

    if (flow->waiter == NULL)
        return clawt_ipc_error_new(request, CLAWT_ERROR_FAILED,
                                   "this request cannot be answered later");

    return NULL;
}

void
clawt_daemon_matrix_shutdown(ClawtDaemon *self)
{
    g_clear_pointer(&self->matrix_flows, g_hash_table_unref);
}

/* ── Refresh, off the daemon thread ──────────────────────────────── */

/*
 * json-glib copies the document into its own strings while parsing.
 * Those copies are freed with the parser and cannot be wiped. The file
 * text is wiped here, and the caller wipes the refresh buffer this
 * returns. That leftover parser copy is a known limit.
 */
static gboolean
sidecar_read(const gchar *path, gchar **refresh, gint64 *expires,
             gchar **endpoint, gchar **client_id, gchar **issuer,
             GError **error)
{
    g_autofree gchar *text = NULL;
    g_autoptr(JsonParser) parser = json_parser_new();
    JsonNode *root;
    JsonObject *object;

    *refresh = NULL;
    *expires = 0;
    *endpoint = NULL;
    *client_id = NULL;
    *issuer = NULL;

    if (!g_file_get_contents(path, &text, NULL, error))
        return FALSE;

    if (!json_parser_load_from_data(parser, text, -1, error)) {
        wipe_text(text);
        return FALSE;
    }

    wipe_text(text);
    root = json_parser_get_root(parser);

    if (root == NULL || !JSON_NODE_HOLDS_OBJECT(root)) {
        g_set_error_literal(error, CLAWT_ERROR, CLAWT_ERROR_PROTOCOL,
                            "the refresh file is not an object");
        return FALSE;
    }

    object = json_node_get_object(root);

    if (json_object_has_member(object, "refresh_token") &&
        json_object_get_member(object, "refresh_token") != NULL &&
        json_node_get_value_type(
            json_object_get_member(object, "refresh_token")) == G_TYPE_STRING)
        *refresh = g_strdup(json_object_get_string_member(object,
                                                          "refresh_token"));

    if (json_object_has_member(object, "expires_at")) {
        JsonNode *node = json_object_get_member(object, "expires_at");

        /*
         * A string or an object is not a time. Reading it with
         * get_int_member would be a critical on a json-glib that checks.
         */
        if (node != NULL && JSON_NODE_HOLDS_VALUE(node) &&
            json_node_get_value_type(node) == G_TYPE_INT64)
            *expires = json_node_get_int(node);
    }

    if (json_object_has_member(object, "token_endpoint") &&
        json_object_get_member(object, "token_endpoint") != NULL &&
        json_node_get_value_type(
            json_object_get_member(object, "token_endpoint")) == G_TYPE_STRING)
        *endpoint = g_strdup(json_object_get_string_member(object,
                                                           "token_endpoint"));

    if (json_object_has_member(object, "client_id") &&
        json_object_get_member(object, "client_id") != NULL &&
        json_node_get_value_type(
            json_object_get_member(object, "client_id")) == G_TYPE_STRING)
        *client_id = g_strdup(json_object_get_string_member(object,
                                                            "client_id"));

    if (json_object_has_member(object, "issuer") &&
        json_object_get_member(object, "issuer") != NULL &&
        json_node_get_value_type(
            json_object_get_member(object, "issuer")) == G_TYPE_STRING)
        *issuer = g_strdup(json_object_get_string_member(object, "issuer"));

    return TRUE;
}

static void
on_refresh_body(GObject *source, GAsyncResult *result, gpointer user_data)
{
    RefreshHttp *http = user_data;

    (void)source;
    http->body = clawt_http_send_and_read_bounded_finish(result, &http->error);
    http->done = TRUE;

    if (g_main_loop_is_running(http->loop))
        g_main_loop_quit(http->loop);
}

/* The form copy soup holds. Wiped when the last GBytes ref drops, after the POST. */
static GBytes *
secret_bytes(gchar *data)
{
    return clawt_http_secret_bytes_new_take(data,
                                            data != NULL ? strlen(data) : 0);
}

/*
 * One POST on the worker's own session. The body is the caller's; this
 * does not log it. A non-200 is a status, not a body: a token endpoint
 * can echo the refresh token in an error document.
 *
 * The stored token endpoint is checked against the stored issuer before
 * anything is sent. A sidecar with no issuer, or one whose endpoint is
 * a different origin, is refused here.
 */
static gboolean
refresh_post(SoupSession *session, GMainLoop *loop, const gchar *url,
             const gchar *issuer, const gchar *form, guint *status,
             gchar **text, GError **error)
{
    SoupMessage *message;
    g_autoptr(GBytes) bytes = NULL;
    RefreshHttp http;
    gsize length = 0;
    const gchar *data;
    const gchar *problem;
    g_autofree gchar *owned = NULL;

    *status = 0;
    *text = NULL;

    if (issuer == NULL || issuer[0] == '\0' ||
        !clawt_matrix_same_origin(url, issuer)) {
        g_set_error_literal(error, CLAWT_ERROR, CLAWT_ERROR_CONFIG_INVALID,
                            "the stored token endpoint is not on the "
                            "issuer's origin");
        return FALSE;
    }

    /*
     * The refresh token is the credential. A remote http endpoint would
     * send it in the clear. Loopback is the mock and a local homeserver.
     */
    problem = clawt_matrix_cleartext_problem(url);

    if (problem != NULL) {
        g_set_error_literal(error, CLAWT_ERROR, CLAWT_ERROR_CONFIG_INVALID,
                            problem);
        return FALSE;
    }

    message = clawt_http_message_new("POST", url,
                                     CLAWT_HTTP_CARRIES_CREDENTIALS);

    if (message == NULL) {
        g_set_error_literal(error, CLAWT_ERROR, CLAWT_ERROR_CONFIG_INVALID,
                            "the token endpoint is not a URL");
        return FALSE;
    }

    owned = g_strndup(form != NULL ? form : "",
                      form != NULL ? strlen(form) : 0);
    bytes = secret_bytes(g_steal_pointer(&owned));
    soup_message_set_request_body_from_bytes(
        message, "application/x-www-form-urlencoded", bytes);

    memset(&http, 0, sizeof(http));
    http.loop = loop;
    /*
     * Bounded: an endpoint that answers with more than
     * CLAWT_MATRIX_HTTP_BODY_MAX is refused before the body is held.
     */
    clawt_http_send_and_read_bounded_async(session, message,
                                           CLAWT_MATRIX_HTTP_BODY_MAX,
                                           G_PRIORITY_DEFAULT, NULL,
                                           on_refresh_body, &http);

    if (!http.done)
        g_main_loop_run(loop);

    *status = soup_message_get_status(message);
    g_object_unref(message);

    if (http.error != NULL) {
        g_propagate_error(error, http.error);
        g_bytes_unref(http.body);
        return FALSE;
    }

    if (http.body == NULL) {
        g_set_error_literal(error, CLAWT_ERROR, CLAWT_ERROR_PROTOCOL,
                            "the token endpoint returned no body");
        return FALSE;
    }

    data = g_bytes_get_data(http.body, &length);
    *text = g_strndup(data != NULL ? data : "", length);
    g_bytes_unref(http.body);

    return TRUE;
}

/*
 * NULL or an empty list names nothing, so nothing is refreshed. Both
 * sides are compared in canonical form (g_canonicalize_filename(): no
 * "..", no doubled separators), and as whole paths: a basename match
 * would let a config that names /elsewhere/home-matrix-token renew the
 * unrelated secrets.dir/home-matrix-token beside it.
 */
static gboolean
access_path_listed(const gchar *path, const gchar *const *paths)
{
    g_autofree gchar *canonical = NULL;
    guint i;

    if (path == NULL || paths == NULL)
        return FALSE;

    canonical = g_canonicalize_filename(path, NULL);

    for (i = 0; paths[i] != NULL; i++) {
        g_autofree gchar *listed = g_canonicalize_filename(paths[i], NULL);

        if (g_strcmp0(listed, canonical) == 0)
            return TRUE;
    }

    return FALSE;
}

static void
refresh_one(SoupSession *session, GMainLoop *loop, const gchar *side_path,
            gint64 margin, gint64 now, const gchar *const *access_paths)
{
    g_auto(WipedText) refresh = NULL;
    g_autofree gchar *endpoint = NULL;
    g_autofree gchar *client_id = NULL;
    g_autofree gchar *issuer = NULL;
    g_autofree gchar *access_path = NULL;
    g_auto(WipedText) form = NULL;
    g_auto(WipedText) text = NULL;
    g_auto(WipedText) json = NULL;
    g_autoptr(ClawtOauthToken) token = NULL;
    g_autoptr(GError) error = NULL;
    g_autofree gchar *base = NULL;
    g_autofree gchar *side_base = NULL;
    g_autofree gchar *access_whole = NULL;
    const gchar *next_refresh;
    gint64 expires = 0;
    guint status = 0;
    gsize side_len;
    gsize suffix;

    side_base = g_path_get_basename(side_path);
    suffix = strlen(".refresh");

    /*
     * A sidecar whose access file the config does not name is a login
     * that was removed. Refreshing it would put that account back.
     */
    if (strlen(side_base) > suffix &&
        g_str_has_suffix(side_base, ".refresh"))
        access_whole = g_strndup(side_path, strlen(side_path) - suffix);

    if (!access_path_listed(access_whole, access_paths))
        return;

    base = g_strdup(side_base);

    if (!sidecar_read(side_path, &refresh, &expires, &endpoint, &client_id,
                      &issuer, &error)) {
        g_warning("matrix refresh: %s could not be read", base);
        return;
    }

    /* 0 means the access token does not expire. Leave it. */
    if (expires == 0 || refresh == NULL || refresh[0] == '\0')
        return;

    if (now + margin < expires)
        return;

    if (endpoint == NULL || endpoint[0] == '\0' || client_id == NULL ||
        client_id[0] == '\0') {
        g_warning("matrix refresh: %s has no client id or token endpoint",
                  base);
        return;
    }

    /*
     * Refuse before the form is built. refresh_post checks again, so a
     * sidecar whose token endpoint is not the stored issuer is never
     * sent. The basename is what gets logged, not the token.
     */
    if (issuer == NULL || issuer[0] == '\0' ||
        !clawt_matrix_same_origin(endpoint, issuer)) {
        g_warning("matrix refresh: %s token endpoint does not match its "
                  "issuer", base);
        wipe_text(refresh);
        return;
    }

    form = clawt_oauth_refresh_body(client_id, NULL, refresh, NULL);

    if (!refresh_post(session, loop, endpoint, issuer, form, &status, &text,
                      &error) ||
        status != SOUP_STATUS_OK) {
        /*
         * The previous files stay. Logging the body would log the
         * refresh token when a server echoes it.
         */
        if (error != NULL)
            g_warning("matrix refresh: %s failed (%s)", base,
                      error->message);
        else
            g_warning("matrix refresh: %s answered %u", base, status);

        wipe_text(form);
        wipe_text(text);
        return;
    }

    wipe_text(form);
    token = clawt_oauth_token_parse(text, -1, now, &error);
    wipe_text(text);

    if (token == NULL || token->access_token == NULL) {
        g_warning("matrix refresh: %s answer had no access token", base);
        return;
    }

    side_len = strlen(side_path);

    if (side_len <= strlen(".refresh"))
        return;

    access_path = g_strndup(side_path, side_len - strlen(".refresh"));
    next_refresh = (token->refresh_token != NULL &&
                    token->refresh_token[0] != '\0')
        ? token->refresh_token : refresh;

    /*
     * The POST ran without the lock. A sign-in that finished during it
     * replaced this sidecar, or removed it. Writing now would put the
     * old account back. Re-read under the lock and drop the result when
     * the refresh token is no longer the one we sent.
     */
    g_mutex_lock(&matrix_file_lock);
    {
        g_auto(WipedText) current = NULL;
        g_autofree gchar *current_endpoint = NULL;
        g_autofree gchar *current_client = NULL;
        g_autofree gchar *current_issuer = NULL;
        g_auto(WipedText) previous = NULL;
        gsize previous_length = 0;
        gint64 current_expires = 0;

        if (!sidecar_read(side_path, &current, &current_expires,
                          &current_endpoint, &current_client, &current_issuer,
                          NULL) ||
            g_strcmp0(current, refresh) != 0 ||
            g_strcmp0(current_endpoint, endpoint) != 0 ||
            g_strcmp0(current_issuer, issuer) != 0) {
            g_mutex_unlock(&matrix_file_lock);
            wipe_text(current);
            return;
        }

        wipe_text(current);
        json = sidecar_json(next_refresh, token->expires_at, endpoint,
                            client_id, issuer);

        /*
         * Sidecar first. If this write fails, the old refresh token and
         * the old access token are still the pair the server issued.
         * The sidecar as it was is kept, so a failed access write can
         * put it back: left new beside the old access token, it said the
         * token was good until the new expiry, so nothing renewed it
         * while the agent used a token the refresh had replaced
         * (VENTURE #828).
         */
        if (!g_file_get_contents(side_path, &previous, &previous_length,
                                 NULL))
            previous = NULL;

        if (!clawt_write_file_atomic(side_path, json, -1, 0600, FALSE,
                                    &error)) {
            g_mutex_unlock(&matrix_file_lock);
            g_warning("matrix refresh: %s sidecar was not replaced", base);
            wipe_text(json);
            wipe_text(previous);
            return;
        }

        wipe_text(json);

        if (!clawt_write_file_atomic(access_path, token->access_token, -1,
                                     0600, FALSE, &error)) {
            g_clear_error(&error);
            if (previous != NULL &&
                clawt_write_file_atomic(side_path, previous,
                                        (gssize)previous_length, 0600, FALSE,
                                        &error))
                g_warning("matrix refresh: %s access token was not replaced; "
                          "its sidecar was put back", base);
            else
                g_warning("matrix refresh: %s access token was not replaced",
                          base);
        }
        wipe_text(previous);
    }
    g_mutex_unlock(&matrix_file_lock);
}

gboolean
clawt_daemon_matrix_refresh_dir(const gchar *secrets_dir, gint64 margin,
                                const gchar *const *access_paths,
                                GError **error)
{
    GMainContext *context;
    GMainLoop *loop;
    SoupSession *session;
    GDir *dir;
    const gchar *name;
    gint64 now;

    if (secrets_dir == NULL || secrets_dir[0] == '\0')
        return TRUE;

    if (!g_file_test(secrets_dir, G_FILE_TEST_IS_DIR))
        return TRUE;

    dir = g_dir_open(secrets_dir, 0, error);

    if (dir == NULL)
        return FALSE;

    /*
     * A context this thread owns, pushed before the session exists, so
     * the static Matrix session on the daemon stays on the daemon.
     */
    context = g_main_context_new();
    loop = g_main_loop_new(context, FALSE);
    g_main_context_push_thread_default(context);
    session = clawt_http_session_new_with_options(
        "user-agent", "clawtilla-matrix-refresh", "timeout", 20, NULL);
    now = g_get_real_time() / G_USEC_PER_SEC;

    if (margin <= 0)
        margin = 120;

    while ((name = g_dir_read_name(dir)) != NULL) {
        g_autofree gchar *path = NULL;

        if (!g_str_has_suffix(name, "-matrix-token.refresh"))
            continue;

        path = g_build_filename(secrets_dir, name, NULL);
        refresh_one(session, loop, path, margin, now, access_paths);
    }

    g_dir_close(dir);
    g_object_unref(session);
    g_main_context_pop_thread_default(context);
    g_main_loop_unref(loop);
    g_main_context_unref(context);

    return TRUE;
}

static void
refresh_job_free(gpointer data)
{
    MatrixRefreshJob *job = data;

    g_free(job->secrets_dir);
    g_strfreev(job->access_paths);
    g_free(job);
}

static void
refresh_thread(GTask *task, gpointer source, gpointer data,
               GCancellable *cancellable)
{
    MatrixRefreshJob *job = data;
    GError *error = NULL;

    (void)source;
    (void)cancellable;

    if (!clawt_daemon_matrix_refresh_dir(job->secrets_dir, job->margin,
                                         (const gchar *const *)job->access_paths,
                                         &error))
        g_task_return_error(task, error);
    else
        g_task_return_boolean(task, TRUE);
}

static void
on_refresh_done(GObject *source, GAsyncResult *result, gpointer user_data)
{
    ClawtDaemon *self = user_data;

    (void)source;
    (void)g_task_propagate_boolean(G_TASK(result), NULL);
    self->matrix_refreshing = FALSE;
    g_object_unref(self);
}

/* A FILE locator, joined to secrets.dir when it is not already absolute. */
static gchar *
matrix_token_path(ClawtConfig *config, ClawtSecretRef *ref)
{
    const gchar *locator;
    g_autofree gchar *secrets = NULL;

    if (ref == NULL)
        return NULL;

    if (clawt_secret_ref_get_backend(ref) != CLAWT_SECRET_BACKEND_FILE)
        return NULL;

    locator = clawt_secret_ref_get_locator(ref);

    if (locator == NULL || locator[0] == '\0')
        return NULL;

    if (g_path_is_absolute(locator))
        return g_strdup(locator);

    secrets = clawt_config_get_path_value(config, "secrets.dir");

    if (secrets == NULL || secrets[0] == '\0')
        return NULL;

    return g_build_filename(secrets, locator, NULL);
}

static void
matrix_add_pair(GPtrArray *out, GHashTable *seen, const gchar *path)
{
    g_autofree gchar *side = NULL;

    if (path == NULL || g_hash_table_contains(seen, path))
        return;

    g_hash_table_add(seen, g_strdup(path));
    g_ptr_array_add(out, g_strdup(path));
    side = g_strdup_printf("%s.refresh", path);

    if (g_hash_table_contains(seen, side))
        return;

    g_hash_table_add(seen, g_strdup(side));
    g_ptr_array_add(out, g_strdup(side));
}

/*
 * An agent with no override falls through to the instance secret. That
 * shared file belongs to the integration, not to this agent, so removing
 * the agent must not delete it.
 */
static void
matrix_consider_agent(ClawtConfig *config, ClawtIntegrationConfig *instance,
                      const gchar *agent_id, const gchar *instance_path,
                      GPtrArray *out, GHashTable *seen)
{
    g_autoptr(ClawtSecretRef) ref = NULL;
    g_autofree gchar *path = NULL;

    if (agent_id == NULL || agent_id[0] == '\0')
        return;

    ref = clawt_integration_config_get_secret(instance, agent_id,
                                              "access_token");
    path = matrix_token_path(config, ref);

    if (path == NULL)
        return;

    if (instance_path != NULL && g_strcmp0(path, instance_path) == 0)
        return;

    matrix_add_pair(out, seen, path);
}

static void
matrix_visit_agents(ClawtConfig *config, ClawtIntegrationConfig *instance,
                    const gchar *instance_path, GPtrArray *out,
                    GHashTable *seen)
{
    GPtrArray *agents;
    g_auto(GStrv) named = NULL;
    guint i;

    agents = clawt_config_get_agents(config);

    if (agents != NULL) {
        for (i = 0; i < agents->len; i++) {
            ClawtAgentConfig *agent = g_ptr_array_index(agents, i);

            matrix_consider_agent(config, instance,
                                  clawt_agent_config_get_id(agent),
                                  instance_path, out, seen);
        }
    }

    named = clawt_integration_config_get_agents(instance);

    if (named == NULL)
        return;

    for (i = 0; named[i] != NULL; i++)
        matrix_consider_agent(config, instance, named[i], instance_path,
                              out, seen);
}

static gboolean
matrix_integration_is(ClawtIntegrationConfig *instance)
{
    return instance != NULL &&
           g_strcmp0(clawt_integration_config_get_type_id(instance),
                     "matrix") == 0;
}

static gchar **
matrix_paths_finish(GPtrArray *out, GHashTable *seen)
{
    gchar **paths;

    g_hash_table_unref(seen);

    if (out->len == 0) {
        g_ptr_array_unref(out);
        return NULL;
    }

    g_ptr_array_add(out, NULL);
    paths = (gchar **)g_ptr_array_free(out, FALSE);

    return paths;
}

gchar **
clawt_daemon_matrix_integration_token_paths(ClawtDaemon *self,
                                            const gchar *name)
{
    ClawtIntegrationConfig *instance;
    g_autoptr(ClawtSecretRef) ref = NULL;
    g_autofree gchar *instance_path = NULL;
    GPtrArray *out;
    GHashTable *seen;

    if (self == NULL || self->config == NULL || name == NULL)
        return NULL;

    instance = clawt_config_get_integration(self->config, name);

    if (!matrix_integration_is(instance))
        return NULL;

    out = g_ptr_array_new();
    seen = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
    ref = clawt_integration_config_get_secret(instance, NULL, "access_token");
    instance_path = matrix_token_path(self->config, ref);
    matrix_add_pair(out, seen, instance_path);
    matrix_visit_agents(self->config, instance, instance_path, out, seen);

    return matrix_paths_finish(out, seen);
}

gchar **
clawt_daemon_matrix_agent_token_paths(ClawtDaemon *self, const gchar *agent_id)
{
    GPtrArray *integrations;
    GPtrArray *out;
    GHashTable *seen;
    guint i;

    if (self == NULL || self->config == NULL || agent_id == NULL)
        return NULL;

    integrations = clawt_config_get_integrations(self->config);
    out = g_ptr_array_new();
    seen = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);

    if (integrations != NULL) {
        for (i = 0; i < integrations->len; i++) {
            ClawtIntegrationConfig *instance =
                g_ptr_array_index(integrations, i);
            g_autoptr(ClawtSecretRef) ref = NULL;
            g_autofree gchar *instance_path = NULL;

            if (!matrix_integration_is(instance))
                continue;

            ref = clawt_integration_config_get_secret(instance, NULL,
                                                      "access_token");
            instance_path = matrix_token_path(self->config, ref);
            matrix_consider_agent(self->config, instance, agent_id,
                                  instance_path, out, seen);
        }
    }

    return matrix_paths_finish(out, seen);
}

/*
 * Adds @path, canonical, to @set. NULL is skipped.
 */
static void
named_add(GHashTable *set, const gchar *path)
{
    if (path == NULL || path[0] == '\0')
        return;

    g_hash_table_add(set, g_canonicalize_filename(path, NULL));
}

/*
 * Every access-token FILE the config names, canonical: each
 * integration's own, and the override of each agent that still exists.
 * @matrix_only keeps Matrix integrations alone (what the refresh worker
 * may renew); otherwise every integration counts (what remove must not
 * delete, because somebody still names it). An agent named in an
 * integration's list but gone from the config does not keep a file.
 * Reads the config only: no I/O. (transfer full)
 */
static GHashTable *
matrix_named_paths(ClawtConfig *config, gboolean matrix_only)
{
    GHashTable *set;
    GPtrArray *integrations;
    GPtrArray *agents;
    guint i;
    guint a;

    set = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);

    if (config == NULL)
        return set;

    integrations = clawt_config_get_integrations(config);
    agents = clawt_config_get_agents(config);

    for (i = 0; integrations != NULL && i < integrations->len; i++) {
        ClawtIntegrationConfig *instance = g_ptr_array_index(integrations, i);
        g_autoptr(ClawtSecretRef) ref = NULL;
        g_autofree gchar *path = NULL;

        if (matrix_only && !matrix_integration_is(instance))
            continue;

        ref = clawt_integration_config_get_secret(instance, NULL,
                                                  "access_token");
        path = matrix_token_path(config, ref);
        named_add(set, path);

        for (a = 0; agents != NULL && a < agents->len; a++) {
            ClawtAgentConfig *agent = g_ptr_array_index(agents, a);
            g_autoptr(ClawtSecretRef) agent_ref = NULL;
            g_autofree gchar *agent_path = NULL;

            agent_ref = clawt_integration_config_get_secret(
                instance, clawt_agent_config_get_id(agent), "access_token");
            agent_path = matrix_token_path(config, agent_ref);
            named_add(set, agent_path);
        }
    }

    return set;
}

/* Access-file paths the refresh worker may renew. Copied here, on the daemon context. */
static gchar **
matrix_configured_access_paths(ClawtDaemon *self)
{
    g_autoptr(GHashTable) set = NULL;
    GHashTableIter iter;
    gpointer key;
    gchar **paths;
    guint n = 0;

    set = matrix_named_paths(self != NULL ? self->config : NULL, TRUE);
    paths = g_new0(gchar *, g_hash_table_size(set) + 1);
    g_hash_table_iter_init(&iter, set);

    while (g_hash_table_iter_next(&iter, &key, NULL))
        paths[n++] = g_strdup((const gchar *)key);

    return paths;
}

typedef struct {
    gchar  *secrets_dir;
    gchar **paths;
    gchar **keep;
} MatrixForgetJob;

static void
forget_job_free(gpointer data)
{
    MatrixForgetJob *job = data;

    g_free(job->secrets_dir);
    g_strfreev(job->paths);
    g_strfreev(job->keep);
    g_free(job);
}

static void
forget_thread(GTask *task, gpointer source, gpointer data,
              GCancellable *cancellable)
{
    MatrixForgetJob *job = data;

    (void)source;
    (void)cancellable;
    clawt_daemon_matrix_forget_files(job->secrets_dir,
                                     (const gchar *const *)job->paths,
                                     (const gchar *const *)job->keep);
    g_task_return_boolean(task, TRUE);
}

/*
 * A name the store made: "<integration>[-<agent>]-matrix-token", or its
 * ".refresh" sidecar. Nothing else in secrets.dir is ours to delete.
 */
static gboolean
matrix_store_basename(const gchar *base)
{
    if (base == NULL || base[0] == '\0' || strchr(base, '/') != NULL)
        return FALSE;

    if (g_str_has_suffix(base, ".refresh")) {
        g_autofree gchar *access = g_strndup(base, strlen(base) -
                                                   strlen(".refresh"));

        return g_str_has_suffix(access, "-matrix-token") &&
               strlen(access) > strlen("-matrix-token");
    }

    return g_str_has_suffix(base, "-matrix-token") &&
           strlen(base) > strlen("-matrix-token");
}

/*
 * The worker's half of the check. @path's directory, resolved through
 * any symlinks, is secrets.dir resolved the same way, and @path itself
 * is a regular file and not a symlink: a link named home-matrix-token
 * that points at somebody else's file is removed by nobody.
 */
static gboolean
matrix_forget_allowed(const gchar *secrets_real, const gchar *path)
{
    g_autofree gchar *dir = NULL;
    g_autofree gchar *base = NULL;
    gchar *dir_real;
    gboolean same;
    GStatBuf st;

    base = g_path_get_basename(path);

    if (!matrix_store_basename(base))
        return FALSE;

    if (g_lstat(path, &st) != 0 || !S_ISREG(st.st_mode))
        return FALSE;

    dir = g_path_get_dirname(path);
    dir_real = realpath(dir, NULL);

    if (dir_real == NULL)
        return FALSE;

    same = g_strcmp0(dir_real, secrets_real) == 0;
    free(dir_real);

    return same;
}

/*
 * TRUE when @st is the file one of @keep names, by device and inode.
 * The daemon context compared the names as text, and two spellings of
 * one file passed that: /home is a link to /var/home on Immutablue, so
 * a hand-written absolute locator could name the file another way, and
 * on a case-folding secrets.dir Home-matrix-token is home-matrix-token.
 * Remove then deleted a credential that was still in use. A kept path
 * that cannot be stat()ed keeps nothing; there is no file to protect.
 */
static gboolean
matrix_forget_kept(const GStatBuf *st, const gchar *const *keep)
{
    guint i;

    if (keep == NULL)
        return FALSE;

    for (i = 0; keep[i] != NULL; i++) {
        GStatBuf other;

        if (g_stat(keep[i], &other) != 0)
            continue;

        if (other.st_dev == st->st_dev && other.st_ino == st->st_ino)
            return TRUE;
    }

    return FALSE;
}

void
clawt_daemon_matrix_forget_files(const gchar *secrets_dir,
                                 const gchar *const *paths,
                                 const gchar *const *keep)
{
    gchar *secrets_real;
    guint i;

    if (paths == NULL || secrets_dir == NULL || secrets_dir[0] == '\0')
        return;

    secrets_real = realpath(secrets_dir, NULL);

    if (secrets_real == NULL)
        return;

    g_mutex_lock(&matrix_file_lock);

    for (i = 0; paths[i] != NULL; i++) {
        if (paths[i][0] == '\0')
            continue;

        if (!matrix_forget_allowed(secrets_real, paths[i]))
            continue;

        /* A sidecar is judged by its access file, as on the context. */
        {
            g_autofree gchar *access = g_str_has_suffix(paths[i], ".refresh")
                ? g_strndup(paths[i], strlen(paths[i]) - strlen(".refresh"))
                : g_strdup(paths[i]);
            GStatBuf st;

            if (g_lstat(access, &st) == 0 && matrix_forget_kept(&st, keep))
                continue;
        }

        if (g_unlink(paths[i]) != 0 && errno != ENOENT)
            g_warning("matrix forget: %s was not removed (%s)", paths[i],
                      g_strerror(errno));
    }

    g_mutex_unlock(&matrix_file_lock);
    free(secrets_real);
}

/*
 * The daemon-context half: what the config still names stays, and so
 * does anything whose name is not a Matrix token's or whose directory is
 * not secrets.dir as written. Both are config reads and string work. The
 * symlink and realpath checks touch the disk, so the worker does them.
 */
void
clawt_daemon_matrix_forget_async(ClawtDaemon *self, const gchar *const *paths)
{
    MatrixForgetJob *job;
    GTask *task;
    g_autoptr(GHashTable) named = NULL;
    g_autofree gchar *secrets = NULL;
    g_autofree gchar *secrets_canonical = NULL;
    GPtrArray *keep;
    guint i;

    if (self == NULL || self->config == NULL || paths == NULL ||
        paths[0] == NULL)
        return;

    secrets = clawt_config_get_path_value(self->config, "secrets.dir");

    if (secrets == NULL || secrets[0] == '\0')
        return;

    secrets_canonical = g_canonicalize_filename(secrets, NULL);
    named = matrix_named_paths(self->config, FALSE);
    keep = g_ptr_array_new_with_free_func(g_free);

    for (i = 0; paths[i] != NULL; i++) {
        g_autofree gchar *canonical = g_canonicalize_filename(paths[i], NULL);
        g_autofree gchar *dir = g_path_get_dirname(canonical);
        g_autofree gchar *base = g_path_get_basename(canonical);
        g_autofree gchar *access = NULL;

        if (g_strcmp0(dir, secrets_canonical) != 0 ||
            !matrix_store_basename(base))
            continue;

        /* A sidecar goes with its access file: named or not, as that is. */
        access = g_str_has_suffix(canonical, ".refresh")
            ? g_strndup(canonical, strlen(canonical) - strlen(".refresh"))
            : g_strdup(canonical);

        if (g_hash_table_contains(named, access))
            continue;

        g_ptr_array_add(keep, g_steal_pointer(&canonical));
    }

    if (keep->len == 0) {
        g_ptr_array_unref(keep);
        return;
    }

    g_ptr_array_add(keep, NULL);
    job = g_new0(MatrixForgetJob, 1);
    job->secrets_dir = g_steal_pointer(&secrets);
    job->paths = (gchar **)g_ptr_array_free(keep, FALSE);
    job->keep = (gchar **)g_hash_table_get_keys_as_array(named, NULL);

    /* The array borrowed the set's keys; the job owns copies. */
    {
        gchar **borrowed = job->keep;

        job->keep = g_strdupv(borrowed);
        g_free(borrowed);
    }
    task = g_task_new(NULL, NULL, NULL, NULL);
    g_task_set_task_data(task, job, forget_job_free);
    g_task_run_in_thread(task, forget_thread);
    g_object_unref(task);
}

/*
 * "<x>-matrix-token.tmp-XXXXXX" and "<x>-matrix-token.refresh.tmp-XXXXXX":
 * the temporaries clawt_write_file_atomic() names with g_mkstemp(). One
 * survives only when the process died between the write and the rename.
 */
static gboolean
matrix_stray_temporary(const gchar *name)
{
    const gchar *mark;
    g_autofree gchar *owner = NULL;

    mark = g_strrstr(name, ".tmp-");

    if (mark == NULL || strlen(mark + strlen(".tmp-")) != 6)
        return FALSE;

    owner = g_strndup(name, (gsize)(mark - name));

    return matrix_store_basename(owner);
}

guint
clawt_daemon_matrix_sweep_temporaries(const gchar *secrets_dir)
{
    GDir *dir;
    const gchar *name;
    guint removed = 0;

    if (secrets_dir == NULL || secrets_dir[0] == '\0')
        return 0;

    dir = g_dir_open(secrets_dir, 0, NULL);

    if (dir == NULL)
        return 0;

    g_mutex_lock(&matrix_file_lock);

    while ((name = g_dir_read_name(dir)) != NULL) {
        g_autofree gchar *path = NULL;
        GStatBuf st;

        if (!matrix_stray_temporary(name))
            continue;

        path = g_build_filename(secrets_dir, name, NULL);

        /* A regular file of ours, never a link somebody planted there. */
        if (g_lstat(path, &st) != 0 || !S_ISREG(st.st_mode))
            continue;

        if (g_unlink(path) == 0)
            removed++;
        else
            g_warning("matrix: stray %s was not removed (%s)", name,
                      g_strerror(errno));
    }

    g_mutex_unlock(&matrix_file_lock);
    g_dir_close(dir);

    return removed;
}

/* Start's sweeps still on their threads (clawt_daemon_matrix_wait_swept()). */
static GMutex sweeps_lock;
static GCond  sweeps_cond;
static guint  sweeps_running = 0;

/*
 * A thread and not a GTask: nobody wants its answer, and a task's comes
 * back to the daemon's context, which a stopped daemon no longer runs.
 */
static gpointer
sweep_thread(gpointer data)
{
    g_autofree gchar *secrets = data;

    clawt_daemon_matrix_sweep_temporaries(secrets);
    g_clear_pointer(&secrets, g_free);

    g_mutex_lock(&sweeps_lock);
    sweeps_running--;
    g_cond_broadcast(&sweeps_cond);
    g_mutex_unlock(&sweeps_lock);

    return NULL;
}

/* Test only.  See clawt-daemon-private.h. */
gboolean
clawt_daemon_matrix_wait_swept(gint64 timeout_usec)
{
    gint64 deadline = g_get_monotonic_time() + timeout_usec;
    gboolean done;

    g_mutex_lock(&sweeps_lock);

    while (sweeps_running > 0 &&
           g_cond_wait_until(&sweeps_cond, &sweeps_lock, deadline))
        ;

    done = sweeps_running == 0;
    g_mutex_unlock(&sweeps_lock);

    return done;
}

void
clawt_daemon_matrix_start(ClawtDaemon *self)
{
    g_autoptr(GError) error = NULL;
    GThread *thread;
    gchar *secrets;

    if (self == NULL || self->config == NULL)
        return;

    secrets = clawt_config_get_path_value(self->config, "secrets.dir");

    if (secrets == NULL || secrets[0] == '\0') {
        g_free(secrets);
        return;
    }

    g_mutex_lock(&sweeps_lock);
    sweeps_running++;
    g_mutex_unlock(&sweeps_lock);

    thread = g_thread_try_new("clawt-matrix-sweep", sweep_thread, secrets,
                              &error);

    if (thread != NULL) {
        g_thread_unref(thread);
        return;
    }

    /* The next start sweeps them. */
    g_mutex_lock(&sweeps_lock);
    sweeps_running--;
    g_mutex_unlock(&sweeps_lock);
    g_warning("matrix: stray credential files were not looked for: %s",
              error->message);
    g_free(secrets);
}

void
clawt_daemon_matrix_on_tick(ClawtDaemon *self)
{
    MatrixRefreshJob *job;
    GTask *task;
    gint64 margin;

    matrix_sweep(self);

    if (self->matrix_refreshing)
        return;

    job = g_new0(MatrixRefreshJob, 1);
    job->secrets_dir = clawt_config_get_path_value(self->config,
                                                   "secrets.dir");
    job->access_paths = matrix_configured_access_paths(self);
    margin = clawt_config_get_int(self->config,
                                  "connectors.refresh_margin_seconds");
    job->margin = (margin > 0) ? margin : 120;

    self->matrix_refreshing = TRUE;
    g_object_ref(self);
    task = g_task_new(NULL, NULL, on_refresh_done, self);
    g_task_set_task_data(task, job, refresh_job_free);
    g_task_run_in_thread(task, refresh_thread);
    g_object_unref(task);
}
