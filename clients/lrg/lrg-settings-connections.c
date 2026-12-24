/*
 * lrg-settings-connections.c - Settings: Connections
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * Which daemon this window is looking at, the others it could look at,
 * and whether each is up.  Mirrors the connection menu and the
 * Connections dialog of clients/gtk/clawt-window.c, as one page: the
 * current daemon and its version, the saved profiles with their
 * reachability, adding and removing one, and switching.
 *
 * The profiles live in the *client's* config (connections.yaml, 0600),
 * not in clawtilla.yaml: a laptop reaching a workstation may have no
 * fleet of its own.  Local is synthesised rather than stored -- it is
 * where the client points with no configuration at all -- and carries
 * whatever socket this process started on, so a second local daemon
 * stays reachable after a trip to a remote one.
 *
 * Reachability is asked with clawt_connection_probe(), which blocks for
 * as long as the far end takes (a sleeping laptop fails only when its
 * route times out).  So each probe runs on a worker thread through
 * g_task_run_in_thread(); the probe brings its own GMainContext and
 * never touches ours, and the GTask -- created with our context pushed
 * -- delivers the answer back on the loop that draws.  Nothing iterates
 * a context on the worker, which is the mistake clawt_connection_probe()
 * itself was once fixed for.
 */

#include "clawt-lrg.h"
#include "clawt-lrg-settings-model.h"

typedef struct {
    ClawtLrgApp *app;
    GPtrArray   *connections;   /* ClawtConnection*, Local first */
    GHashTable  *status;        /* name -> ClawtConnectionStatus* */
    gchar       *local_socket;
    gboolean     local_known;
    guint        generation;    /* bumped on every reload */
    guint        asked;         /* bumped on every control.status */

    LrgWidget   *current;
    LrgWidget   *list;
    LrgWidget   *name;
    LrgWidget   *host;
    LrgWidget   *port;
    LrgWidget   *token;
    LrgWidget   *tls;
    LrgWidget   *insecure;

    /* "Pair with a code", the easy path beside pasting a token */
    LrgWidget   *pair_name;
    LrgWidget   *pair_host;
    LrgWidget   *pair_port;
    LrgWidget   *pair_code;
    LrgWidget   *pair_tls;
    gboolean     pairing;       /* one exchange at a time */
} Connections;

static Connections links;

static void rebuild_list(ClawtLrgApp *app);

/* ── Probing, off the loop ────────────────────────────────────────── */

typedef enum {
    PROBE_SHOW,         /* draw the answer */
    PROBE_SWITCH        /* and switch to it if it answered */
} ProbePurpose;

typedef struct {
    ClawtLrgApp     *app;
    gchar           *name;
    ClawtConnection *connection;   /* our own copy: the list is rebuilt */
    guint            generation;
    ProbePurpose     purpose;
} ProbeJob;

static void
probe_job_free(gpointer data)
{
    ProbeJob *job = data;

    g_clear_pointer(&job->connection, clawt_connection_free);
    g_free(job->name);
    g_free(job);
}

static void
probe_worker(GTask *task, gpointer source, gpointer data,
             GCancellable *cancellable)
{
    ProbeJob *job = data;

    g_task_return_pointer(task, clawt_connection_probe(job->connection),
                          (GDestroyNotify)clawt_connection_status_free);
}

static void ask_status(ClawtLrgApp *app);

static void
switch_to(ClawtLrgApp *app, ClawtConnection *connection)
{
    g_autofree gchar *where = clawt_connection_describe(connection);
    g_autofree gchar *text = g_strdup_printf(
        "Connected to %s (%s).", clawt_connection_get_name(connection),
        where);

    g_autoptr(GError) remember_error = NULL;

    clawt_lrg_app_switch_connection(app, connection);
    clawt_lrg_toast(app, text);
    rebuild_list(app);

    /*
     * Remembered for the next start, by name -- after the probe this
     * switch waited on said it answers.  Failing to write is a line on
     * stderr; the switch itself worked.
     */
    if (!clawt_connection_last_save(NULL, connection, &remember_error))
        g_warning("could not remember the connection: %s",
                  remember_error->message);

    /*
     * The version belongs to the daemon, not to the window: a version
     * kept from the machine somebody just left is worse than none.
     */
    ask_status(app);
}

static void
on_probed(GObject *source, GAsyncResult *result, gpointer user_data)
{
    ProbeJob *job = g_task_get_task_data(G_TASK(result));
    ClawtConnectionStatus *status =
        g_task_propagate_pointer(G_TASK(result), NULL);
    ClawtLrgApp *app = job->app;

    if (status == NULL)
        return;

    /*
     * A switch asked first, the way GTK connects the new client before
     * letting go of the old: a remote that is down or a token that is
     * wrong is the ordinary case, and dropping the working connection
     * first would leave the window connected to nowhere over a typo.
     */
    if (job->purpose == PROBE_SWITCH) {
        if (status->reach == CLAWT_REACH_REACHABLE) {
            if (links.status != NULL)
                g_hash_table_replace(links.status, g_strdup(job->name),
                                     status);
            else
                clawt_connection_status_free(status);

            switch_to(app, job->connection);
            return;
        }

        {
            g_autofree gchar *where =
                clawt_connection_describe(job->connection);
            g_autofree gchar *text = g_strdup_printf(
                "%s (%s): %s — %s", job->name, where,
                clawt_reachability_word(status->reach),
                (status->detail != NULL) ? status->detail : "no answer");

            clawt_lrg_toast(app, text);
        }
    }

    /*
     * An answer about a list that has since been reloaded is still true.
     * No table at all is a switch asked for before the page was ever
     * built -- the banner's Use Local -- and has no list to keep it for.
     */
    if (links.status == NULL) {
        clawt_connection_status_free(status);
        return;
    }

    g_hash_table_replace(links.status, g_strdup(job->name), status);

    if (job->generation == links.generation)
        rebuild_list(app);
}

static void
probe(ClawtLrgApp *app, ClawtConnection *connection, ProbePurpose purpose)
{
    ProbeJob *job = g_new0(ProbeJob, 1);
    g_autoptr(GTask) task = NULL;

    job->app = app;
    job->name = g_strdup(clawt_connection_get_name(connection));
    job->connection = clawt_connection_copy(connection);
    job->generation = links.generation;
    job->purpose = purpose;

    /*
     * Pushed so the GTask returns on our context: g_task_new() takes the
     * thread-default, and this process has no other loop running.
     */
    g_main_context_push_thread_default(app->context);
    task = g_task_new(NULL, NULL, on_probed, NULL);
    g_main_context_pop_thread_default(app->context);

    g_task_set_task_data(task, job, probe_job_free);
    g_task_run_in_thread(task, probe_worker);
}

/*
 * Every saved connection, once each time the page is shown: a probe
 * nobody is looking at is a network call nobody asked for, and the
 * answer only matters while somebody is deciding where to go.
 */
static void
probe_all(ClawtLrgApp *app)
{
    guint i;

    for (i = 0; i < links.connections->len; i++)
        probe(app, g_ptr_array_index(links.connections, i), PROBE_SHOW);
}

static void
on_probe_all_clicked(LrgButton *button, gpointer user_data)
{
    probe_all(user_data);
}

/* ── The saved list ───────────────────────────────────────────────── */

static gboolean
is_current(ClawtLrgApp *app, ClawtConnection *connection)
{
    return app->connection != NULL &&
           g_strcmp0(clawt_connection_get_name(app->connection),
                     clawt_connection_get_name(connection)) == 0;
}

static void
reload_connections(ClawtLrgApp *app)
{
    g_autoptr(GError) error = NULL;
    g_autoptr(GPtrArray) saved = clawt_connection_list_load(NULL, &error);
    guint i;

    /*
     * The socket this process started on, remembered the first time it
     * is known: after a switch to a remote, app->connection no longer
     * says, and Local must still lead back to it.
     */
    if (!links.local_known && app->connection != NULL &&
        clawt_connection_is_local(app->connection)) {
        links.local_socket = g_strdup(
            clawt_connection_get_socket_path(app->connection));
        links.local_known = TRUE;
    }

    /* a file that cannot be read is said once, not as a missing list */
    if (saved == NULL) {
        clawt_lrg_toast(app, error->message);
        saved = g_ptr_array_new_with_free_func(
            (GDestroyNotify)clawt_connection_free);
    }

    g_ptr_array_set_size(links.connections, 0);
    g_ptr_array_add(links.connections,
                    clawt_connection_new_local("Local", links.local_socket));

    for (i = 0; i < saved->len; i++) {
        ClawtConnection *connection = g_ptr_array_index(saved, i);

        /* the synthesised Local covers a file's own local entry */
        if (clawt_connection_is_local(connection))
            continue;

        g_ptr_array_add(links.connections, clawt_connection_copy(connection));
    }

    links.generation++;
}

/*
 * The remotes only: Local is synthesised at load, and writing it back
 * would add a line the next load skips.
 */
static gboolean
save_connections(ClawtLrgApp *app)
{
    g_autoptr(GPtrArray) remotes = g_ptr_array_new_with_free_func(
        (GDestroyNotify)clawt_connection_free);
    g_autoptr(GError) error = NULL;
    guint i;

    for (i = 0; i < links.connections->len; i++) {
        ClawtConnection *connection =
            g_ptr_array_index(links.connections, i);

        if (!clawt_connection_is_local(connection))
            g_ptr_array_add(remotes, clawt_connection_copy(connection));
    }

    if (!clawt_connection_list_save(NULL, remotes, &error)) {
        clawt_lrg_toast(app, error->message);
        return FALSE;
    }

    return TRUE;
}

static void
on_switch_clicked(LrgButton *button, gpointer user_data)
{
    ClawtLrgApp *app = user_data;
    ClawtConnection *connection =
        g_object_get_data(G_OBJECT(button), "clawt-connection");

    if (connection == NULL)
        return;

    /* already there: reconnecting would be a visible no-op */
    if (is_current(app, connection) && clawt_client_is_connected(app->client)) {
        clawt_lrg_toast(app, "Already connected there.");
        return;
    }

    clawt_lrg_toast(app, "Checking it answers first…");
    probe(app, connection, PROBE_SWITCH);
}

/*
 * The list as the file has it now, before it is changed and written back
 * whole.  The page keeps the one it read when it was opened, and that was
 * empty if the file had an error in it: correcting the file and trying
 * again, which is what the refusal says to do, wrote the empty one over it.
 */
static gboolean
connections_as_saved(ClawtLrgApp *app)
{
    g_autoptr(GError) error = NULL;

    if (!clawt_connection_list_check(NULL, &error)) {
        clawt_lrg_toast(app, error->message);
        return FALSE;
    }

    reload_connections(app);
    rebuild_list(app);
    return TRUE;
}

static void
on_remove_clicked(LrgButton *button, gpointer user_data)
{
    ClawtLrgApp *app = user_data;
    /* ours: the button goes when the list is drawn again */
    g_autofree gchar *name = g_strdup(g_object_get_data(
        G_OBJECT(button), "clawt-connection-name"));
    guint i;

    if (!connections_as_saved(app))
        return;

    for (i = 0; name != NULL && i < links.connections->len; i++) {
        ClawtConnection *connection =
            g_ptr_array_index(links.connections, i);

        if (clawt_connection_is_local(connection) ||
            g_strcmp0(clawt_connection_get_name(connection), name) != 0)
            continue;

        g_ptr_array_remove_index(links.connections, i);
        break;
    }

    /* not saved is not removed: the list goes back to what the file says */
    if (!save_connections(app)) {
        reload_connections(app);
        rebuild_list(app);
        return;
    }

    clawt_lrg_toast(app, "Removed.");
    reload_connections(app);
    rebuild_list(app);
}

static void
rebuild_list(ClawtLrgApp *app)
{
    guint i;

    if (links.list == NULL)
        return;

    clawt_lrg_clear(links.list);

    for (i = 0; i < links.connections->len; i++) {
        ClawtConnection *connection =
            g_ptr_array_index(links.connections, i);
        const gchar *name = clawt_connection_get_name(connection);
        g_autofree gchar *where = clawt_connection_describe(connection);
        ClawtConnectionStatus *status =
            g_hash_table_lookup(links.status, name);
        ClawtReachability reach =
            (status != NULL) ? status->reach : CLAWT_REACH_UNKNOWN;
        g_autofree gchar *detail = clawt_lrg_settings_reach_detail(status);
        g_autofree gchar *subtitle = (detail != NULL)
            ? g_strdup_printf("%s \302\267 %s", where, detail)
            : g_strdup(where);
        LrgWidget *row = clawt_lrg_row(name, subtitle);
        gboolean current = is_current(app, connection);

        /*
         * Refused and unreachable are different words for a reason: one
         * is a credential problem and the other a network one, and
         * sending somebody to check the wrong one costs far more than
         * the probe did.
         */
        clawt_lrg_row_add_suffix(row, clawt_lrg_badge(
            clawt_reachability_word(reach),
            clawt_lrg_settings_reach_tone(reach)));

        if (current) {
            clawt_lrg_row_add_prefix(row, clawt_lrg_badge("current",
                                                          "info"));
            lrg_widget_add_class(row, "clawt-row-selected");
        } else {
            LrgWidget *go = clawt_lrg_button("Switch", "primary",
                                             G_CALLBACK(on_switch_clicked),
                                             app);

            /* a copy: the list is rebuilt under a click that outlives it */
            g_object_set_data_full(G_OBJECT(go), "clawt-connection",
                                   clawt_connection_copy(connection),
                                   (GDestroyNotify)clawt_connection_free);
            clawt_lrg_row_add_suffix(row, go);
        }

        if (!clawt_connection_is_local(connection)) {
            LrgWidget *remove = clawt_lrg_button(
                "Remove", "flat", G_CALLBACK(on_remove_clicked), app);

            g_object_set_data_full(G_OBJECT(remove), "clawt-connection-name",
                                   g_strdup(name), g_free);
            clawt_lrg_row_add_suffix(row, remove);
        }

        clawt_lrg_take(links.list, row);
    }

    if (links.connections->len < 2)
        clawt_lrg_take(links.list, clawt_lrg_row(
            "No remote daemons yet",
            "clawtillad listens on its tailnet address by default, so a "
            "machine on your tailnet usually needs nothing set up."));

    clawt_lrg_app_wake(app);
}

/* ── The current daemon ───────────────────────────────────────────── */

static void
on_status(ClawtLrgApp *app, JsonNode *reply, const GError *error,
          gpointer user_data)
{
    g_autofree gchar *update = NULL;
    g_autofree gchar *version = NULL;
    g_autofree gchar *mismatch = NULL;
    g_autofree gchar *where = NULL;
    g_autofree gchar *line = NULL;
    gboolean connected = clawt_client_is_connected(app->client);

    if (GPOINTER_TO_UINT(user_data) != links.asked)
        return;

    /* asked by a switch from the banner, with the page never built */
    if (links.current == NULL)
        return;

    version = clawt_lrg_settings_daemon_version(reply, &update);
    mismatch = clawt_version_mismatch_text(version);
    where = (app->connection != NULL)
        ? clawt_connection_describe(app->connection) : g_strdup("?");

    clawt_lrg_clear(links.current);
    clawt_lrg_take(links.current, clawt_lrg_label(
        (app->connection != NULL)
            ? clawt_connection_get_name(app->connection) : "Local",
        "heading"));

    line = g_strdup_printf("%s \302\267 %s", where,
                           connected
                               ? ((version != NULL) ? version
                                                    : "version unknown")
                               : "not connected");
    clawt_lrg_take(links.current, clawt_lrg_paragraph(line, "muted"));

    /*
     * Said here plainly, rather than discovered as a frame kind refused
     * in whichever feature somebody opened next.  Which way round it is
     * matters: the remedies are on different machines.
     */
    if (mismatch != NULL) {
        LrgWidget *note = clawt_lrg_row(mismatch, NULL);

        clawt_lrg_row_add_prefix(note, clawt_lrg_badge("version", "warn"));
        clawt_lrg_take(links.current, note);
    }

    if (update != NULL) {
        g_autofree gchar *text = g_strdup_printf(
            "clawtilla %s is available.", update);
        LrgWidget *note = clawt_lrg_row(text, NULL);

        clawt_lrg_row_add_prefix(note, clawt_lrg_badge("update", "info"));
        clawt_lrg_take(links.current, note);
    }

    clawt_lrg_app_wake(app);
}

/* The version belongs to the daemon, so it is asked every time. */
static void
ask_status(ClawtLrgApp *app)
{
    links.asked++;
    clawt_lrg_request(app, "control.status", NULL, CLAWT_LRG_QUIET,
                      on_status, GUINT_TO_POINTER(links.asked), NULL);
}

/* ── Adding ───────────────────────────────────────────────────────── */

static void
on_save_clicked(LrgButton *button, gpointer user_data)
{
    ClawtLrgApp *app = user_data;
    g_autoptr(GError) error = NULL;
    ClawtConnection *connection;

    if (!connections_as_saved(app))
        return;

    connection = clawt_lrg_settings_connection_from_form(
        links.connections, clawt_lrg_entry_text(links.name),
        clawt_lrg_entry_text(links.host), clawt_lrg_entry_text(links.port),
        clawt_lrg_entry_text(links.token),
        clawt_lrg_switch_active(links.tls),
        clawt_lrg_switch_active(links.insecure), &error);

    if (connection == NULL) {
        clawt_lrg_toast(app, error->message);
        return;
    }

    g_ptr_array_add(links.connections, connection);

    if (!save_connections(app)) {
        g_ptr_array_remove(links.connections, connection);
        return;
    }

    /* the token leaves the widget as soon as it is saved */
    lrg_text_input_set_text(LRG_TEXT_INPUT(links.name), "");
    lrg_text_input_set_text(LRG_TEXT_INPUT(links.host), "");
    lrg_text_input_set_text(LRG_TEXT_INPUT(links.token), "");

    clawt_lrg_toast(app, "Saved.");
    reload_connections(app);
    rebuild_list(app);
    probe_all(app);
}

static LrgWidget *
build_add_card(ClawtLrgApp *app)
{
    LrgWidget *box = clawt_lrg_vbox(10.0f);
    LrgWidget *form = clawt_lrg_form_new();
    g_autofree gchar *port = g_strdup_printf("%d", CLAWT_DEFAULT_TCP_PORT);
    LrgWidget *save;

    clawt_lrg_take(box, clawt_lrg_label("Or paste a token", "heading"));
    clawt_lrg_take(box, clawt_lrg_paragraph(
        "The address the daemon reports at startup, and the token from "
        "`clawtilla daemon token` on that machine -- the owner's token, "
        "which revoking devices never touches.", "muted"));

    links.name = clawt_lrg_entry(NULL, "workstation");
    links.host = clawt_lrg_entry(NULL, "100.64.0.7 or a name");
    links.port = clawt_lrg_entry(port, NULL);
    links.token = clawt_lrg_entry(NULL, "Token");
    lrg_text_input_set_password_mode(LRG_TEXT_INPUT(links.token), TRUE);
    links.tls = clawt_lrg_switch("TLS", FALSE);
    links.insecure = clawt_lrg_switch("Accept an unknown certificate", FALSE);

    clawt_lrg_form_add(form, "Name", links.name, NULL);
    clawt_lrg_form_add(form, "Host", links.host, NULL);
    clawt_lrg_form_add(form, "Port", links.port, NULL);
    clawt_lrg_form_add(form, "Token", links.token, NULL);
    clawt_lrg_form_add(form, NULL, links.tls,
                       "Only if that daemon has a certificate. Without one "
                       "the token crosses the network in the clear -- inside "
                       "a tailnet, WireGuard is already encrypting it.");
    clawt_lrg_form_add(form, NULL, links.insecure,
                       "For a self-signed certificate on a machine you "
                       "control. It turns off the check that would notice "
                       "somebody else answering.");

    save = clawt_lrg_button("Save", "primary", G_CALLBACK(on_save_clicked),
                            app);
    lrg_widget_set_halign(save, LRG_ALIGN_START);
    clawt_lrg_take(form, save);
    clawt_lrg_take(box, form);

    return clawt_lrg_card(box);
}

/* ── Pairing with a code ──────────────────────────────────────────── */

typedef struct {
    ClawtConnection *connection;   /* validated by the form model */
    gchar           *code;
} PairJob;

static void
pair_job_free(gpointer data)
{
    PairJob *job = data;

    g_clear_pointer(&job->connection, clawt_connection_free);
    g_free(job->code);
    g_free(job);
}

/*
 * Off the loop, like the probe: clawt_connection_pair() blocks for as
 * long as the far end takes, on a context of its own.
 */
static void
pair_worker(GTask *task, gpointer source, gpointer data,
            GCancellable *cancellable)
{
    PairJob *job = data;
    GError *error = NULL;

    if (!clawt_connection_pair(job->connection, job->code, NULL, &error)) {
        g_task_return_error(task, error);
        return;
    }

    g_task_return_boolean(task, TRUE);
}

static void
on_paired(GObject *source, GAsyncResult *result, gpointer user_data)
{
    ClawtLrgApp *app = user_data;
    PairJob *job = g_task_get_task_data(G_TASK(result));
    g_autoptr(GError) error = NULL;
    g_autofree gchar *text = NULL;

    links.pairing = FALSE;

    if (!g_task_propagate_boolean(G_TASK(result), &error)) {
        clawt_lrg_toast(app, error->message);
        return;
    }

    if (!connections_as_saved(app))
        return;

    g_ptr_array_add(links.connections,
                    clawt_connection_copy(job->connection));

    if (!save_connections(app)) {
        g_ptr_array_set_size(links.connections, links.connections->len - 1);
        return;
    }

    /* the code is spent; nothing of it stays in the form */
    lrg_text_input_set_text(LRG_TEXT_INPUT(links.pair_name), "");
    lrg_text_input_set_text(LRG_TEXT_INPUT(links.pair_host), "");
    lrg_text_input_set_text(LRG_TEXT_INPUT(links.pair_code), "");

    text = g_strdup_printf("Paired with %s. Switch to it below.",
                           clawt_connection_get_name(job->connection));
    clawt_lrg_toast(app, text);
    reload_connections(app);
    rebuild_list(app);
    probe_all(app);
}

static void
on_pair_clicked(LrgButton *button, gpointer user_data)
{
    ClawtLrgApp *app = user_data;
    g_autoptr(GError) error = NULL;
    g_autoptr(GTask) task = NULL;
    g_autofree gchar *digits = NULL;
    ClawtConnection *connection;
    PairJob *job;

    if (links.pairing) {
        clawt_lrg_toast(app, "Already pairing…");
        return;
    }

    /* checked first, so a typo costs nothing against the guess limit */
    digits = clawt_device_code_normalize(clawt_lrg_entry_text(links.pair_code));

    if (digits == NULL) {
        clawt_lrg_toast(app, "A pairing code is six digits.");
        return;
    }

    connection = clawt_lrg_settings_connection_from_form(
        links.connections, clawt_lrg_entry_text(links.pair_name),
        clawt_lrg_entry_text(links.pair_host),
        clawt_lrg_entry_text(links.pair_port), NULL,
        clawt_lrg_switch_active(links.pair_tls), FALSE, &error);

    if (connection == NULL) {
        clawt_lrg_toast(app, error->message);
        return;
    }

    /* a code works once: not spent on a token that could not be saved */
    if (!clawt_connection_list_check(NULL, &error)) {
        clawt_lrg_toast(app, error->message);
        clawt_connection_free(connection);
        return;
    }

    job = g_new0(PairJob, 1);
    job->connection = connection;
    job->code = g_steal_pointer(&digits);
    links.pairing = TRUE;
    clawt_lrg_toast(app, "Pairing…");

    /* pushed so the GTask returns on our context, as probe() does */
    g_main_context_push_thread_default(app->context);
    task = g_task_new(NULL, NULL, on_paired, app);
    g_main_context_pop_thread_default(app->context);

    g_task_set_task_data(task, job, pair_job_free);
    g_task_run_in_thread(task, pair_worker);
}

static LrgWidget *
build_pair_card(ClawtLrgApp *app)
{
    LrgWidget *box = clawt_lrg_vbox(10.0f);
    LrgWidget *form = clawt_lrg_form_new();
    g_autofree gchar *port = g_strdup_printf("%d", CLAWT_DEFAULT_TCP_PORT);
    LrgWidget *pair;

    clawt_lrg_take(box, clawt_lrg_label("Pair with a code", "heading"));
    clawt_lrg_take(box, clawt_lrg_paragraph(
        "The easy way. On the daemon's machine run `clawtilla device pair` "
        "(or Settings → Devices → Pair a new device), then enter its "
        "address and the six digits here. This machine gets a token of its "
        "own, saved for you.", "muted"));

    links.pair_name = clawt_lrg_entry(NULL, "workstation");
    links.pair_host = clawt_lrg_entry(NULL, "the address shown beside the "
                                            "code");
    links.pair_port = clawt_lrg_entry(port, NULL);
    links.pair_code = clawt_lrg_entry(NULL, "123 456");
    links.pair_tls = clawt_lrg_switch("TLS", FALSE);

    clawt_lrg_form_add(form, "Name", links.pair_name, NULL);
    clawt_lrg_form_add(form, "Host", links.pair_host, NULL);
    clawt_lrg_form_add(form, "Port", links.pair_port, NULL);
    clawt_lrg_form_add(form, "Code", links.pair_code, NULL);
    clawt_lrg_form_add(form, NULL, links.pair_tls,
                       "Only if that daemon has a certificate.");

    pair = clawt_lrg_button("Pair", "primary", G_CALLBACK(on_pair_clicked),
                            app);
    lrg_widget_set_halign(pair, LRG_ALIGN_START);
    clawt_lrg_take(form, pair);
    clawt_lrg_take(box, form);

    return clawt_lrg_card(box);
}

/* ── The page ─────────────────────────────────────────────────────── */

static void
refresh(ClawtLrgApp *app)
{
    if (links.list == NULL)
        return;

    reload_connections(app);
    rebuild_list(app);

    ask_status(app);
    probe_all(app);
}

static LrgWidget *
build(ClawtLrgApp *app)
{
    LrgWidget *page = clawt_lrg_page_new(
        "Connections", "Which daemon this window is looking at");
    LrgWidget *body = clawt_lrg_page_body(page);
    LrgWidget *saved = clawt_lrg_vbox(10.0f);

    links.app = app;
    links.connections = g_ptr_array_new_with_free_func(
        (GDestroyNotify)clawt_connection_free);
    links.status = g_hash_table_new_full(
        g_str_hash, g_str_equal, g_free,
        (GDestroyNotify)clawt_connection_status_free);

    clawt_lrg_take(clawt_lrg_page_toolbar(page),
                   clawt_lrg_button("Check them all", "flat",
                                    G_CALLBACK(on_probe_all_clicked), app));

    /*
     * Loud about where it is pointed: every destructive verb in the
     * client acts on whichever daemon is connected, and a person who has
     * forgotten they are on another machine finds out afterwards.
     */
    links.current = clawt_lrg_vbox(6.0f);
    clawt_lrg_take(body, clawt_lrg_card(g_object_ref(links.current)));
    g_object_unref(links.current);

    clawt_lrg_take(saved, clawt_lrg_label("Saved", "heading"));
    links.list = clawt_lrg_vbox(6.0f);
    clawt_lrg_add(saved, links.list);
    g_object_unref(links.list);
    clawt_lrg_take(body, clawt_lrg_card(saved));

    clawt_lrg_take(body, build_pair_card(app));
    clawt_lrg_take(body, build_add_card(app));

    return page;
}

static const ClawtLrgSettingsPage page_impl = {
    "connections", "Connections", build, refresh
};

void
clawt_lrg_settings_connections_use_local(ClawtLrgApp *app)
{
    g_autoptr(ClawtConnection) local = NULL;

    g_return_if_fail(app != NULL);

    /*
     * The page's own switch, probe first: a local daemon that is not
     * running either is a toast saying so, not a window dropped from a
     * remote it was still trying onto a socket with nothing behind it.
     * A switch that lands saves Local, which removes the last-connection
     * file -- so the next start is not on the unreachable machine again.
     */
    local = clawt_connection_new_local("Local", links.local_socket);
    clawt_lrg_toast(app, "Checking it answers first…");
    probe(app, local, PROBE_SWITCH);
}

const ClawtLrgSettingsPage *
clawt_lrg_settings_connections_page(void)
{
    return &page_impl;
}
