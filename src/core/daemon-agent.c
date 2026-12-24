/*
 * daemon-agent.c - The client surface: agent.*
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 */

#include "clawtilla.h"

#include <errno.h>
#include <glib/gstdio.h>
#include <string.h>

#include "core/clawt-daemon.h"
#include "core/clawt-daemon-private.h"
#include "clawt-store-writer.h"

gboolean
clawt_daemon_is_limit_key(
	const gchar *key
){
	return clawt_container_limit_key_is(key);
}

/* The worker half: one podman inspect, and an update when it differs. */
static void
apply_limits_worker(
	GTask        *task,
	gpointer      source,
	gpointer      data,
	GCancellable *cancellable
){
	ClawtComputer *computer;
	g_autoptr(GError) error = NULL;
	gboolean ok;

	(void)source;
	(void)cancellable;

	computer = CLAWT_COMPUTER(data);

	ok = CLAWT_IS_CONTAINER_COMPUTER(computer)
	     ? clawt_container_computer_apply_limits(
	           CLAWT_CONTAINER_COMPUTER(computer), &error)
	     : clawt_distrobox_computer_apply_limits(
	           CLAWT_DISTROBOX_COMPUTER(computer), &error);

	/*
	 * Logged, not raised: the setting is saved either way and the next
	 * start applies it again, failing loudly then if podman still says
	 * no. Nobody is waiting on this answer.
	 */
	if (!ok)
		g_warning("agent %s: the new limits did not reach its running "
		          "machine (%s); the next start applies them again",
		          clawt_computer_get_agent_id(computer), error->message);

	g_task_return_boolean(task, ok);
}

void
clawt_daemon_apply_limits_in_place(
	ClawtDaemon *self,
	const gchar *agent_id
){
	ClawtAgent *agent;
	ClawtAgentConfig *config;
	ClawtComputer *computer;
	ClawtComputerType type;
	g_autoptr(GTask) task = NULL;
	g_autoptr(GError) error = NULL;

	agent = clawt_agent_manager_get(self->agents, agent_id);
	config = clawt_config_get_agent(self->config, agent_id);
	computer = (agent != NULL) ? clawt_agent_get_computer(agent) : NULL;

	if (computer == NULL || config == NULL ||
	    clawt_computer_get_state(computer) != CLAWT_COMPUTER_STATE_RUNNING)
		return;

	type = clawt_computer_get_computer_type(computer);

	if (type != CLAWT_COMPUTER_CONTAINER && type != CLAWT_COMPUTER_DISTROBOX)
		return;

	/* The object takes the new value first, so the start after agrees. */
	if (!clawt_computer_factory_refresh(config, computer, &error)) {
		g_warning("agent %s: %s", agent_id, error->message);
		return;
	}

	/*
	 * Created under the daemon's context, though nothing reads the
	 * answer: a task must complete on a loop somebody runs.
	 */
	if (self->main_context != NULL)
		g_main_context_push_thread_default(self->main_context);

	task = g_task_new(NULL, NULL, NULL, NULL);

	if (self->main_context != NULL)
		g_main_context_pop_thread_default(self->main_context);

	g_task_set_task_data(task, g_object_ref(computer), g_object_unref);
	g_task_run_in_thread(task, apply_limits_worker);
}

void
clawt_daemon_apply_limits_everywhere(
	ClawtDaemon *self
){
	GPtrArray *agents;
	g_autoptr(GHashTable) seen = NULL;
	guint i;

	g_return_if_fail(CLAWT_IS_DAEMON(self));

	if (self->agents == NULL)
		return;

	agents = clawt_agent_manager_list(self->agents);
	seen = g_hash_table_new(g_direct_hash, g_direct_equal);

	/*
	 * Every running machine, once -- a shared one is on several agents.
	 * An unchanged machine costs one inspect on a worker and no update,
	 * so asking all of them is cheaper than working out which a fleet
	 * or team default reaches.
	 */
	for (i = 0; agents != NULL && i < agents->len; i++) {
		ClawtAgent *agent = g_ptr_array_index(agents, i);
		ClawtComputer *computer = clawt_agent_get_computer(agent);

		if (computer == NULL || !g_hash_table_add(seen, computer))
			continue;

		clawt_daemon_apply_limits_in_place(self, clawt_agent_get_id(agent));
	}
}

/*
 * Puts the sidebar in the order @entries gives.
 *
 * @typed says whether each entry carries its kind -- `a:<agent>` or
 * `r:<room>` -- or is a bare agent id, which is what agent.reorder has
 * always sent and what the CLI still sends.  One function either way,
 * because the numbering is the part a person editing the file by hand
 * depends on and two copies of it would drift.
 *
 * Numbered from one in steps of ten.  The gap is not decoration: it
 * leaves room to place something between two others by setting a single
 * number, which is the only way to do it in a text editor without
 * renumbering the whole file.
 *
 * An id that is not there is skipped rather than refused.  The list
 * comes from a client's view of the fleet, which may be a moment behind
 * one that has just been removed -- and failing the whole reorder over
 * that would lose the arrangement somebody had just made.
 *
 * Returns: %TRUE if the config was saved
 */
/*
 * appearance_setting_refusal:
 * @key: an agent setting, without the `agents.` prefix
 * @value: (nullable): what someone wants to store in it
 *
 * Why @value may not be written to @key, for the two settings that
 * decide how an agent's face looks -- or %NULL if it may.
 *
 * `face` takes a shape name, `initials`, or empty for the automatic
 * face.  `color` takes a hex colour or empty for the derived tone; it
 * is written into the web client's markup and GTK's stylesheet, so
 * nothing that clawt_color_ink() would not accept is stored at all.
 * Both agent.create and agent.set ask here, so the two cannot disagree
 * about what a face may be.
 *
 * Returns: (transfer full) (nullable): the message to refuse with
 */
static gchar *
appearance_setting_refusal(const gchar *key, const gchar *value)
{
    if (g_strcmp0(key, "face") == 0 && !clawt_face_value_is_valid(value)) {
        g_autofree gchar *allowed = clawt_face_valid_values();

        return g_strdup_printf("'%s' is not a face: it takes one of %s, "
                               "or empty for one picked automatically",
                               value, allowed);
    }

    if (g_strcmp0(key, "color") == 0 && value != NULL && *value != '\0' &&
        clawt_color_ink(value) == NULL)
        return g_strdup_printf("'%s' is not a colour: it takes a hex "
                               "colour such as #22b573 or #2b7, or empty "
                               "for one derived from the agent's id",
                               value);

    return NULL;
}

static gboolean
renumber_fleet(ClawtDaemon  *self,
               const gchar  *entries,
               gboolean      typed,
               GError      **error)
{
    g_auto(GStrv) wanted = g_strsplit(entries, ",", -1);
    guint placed = 0;
    gsize i;

    for (i = 0; wanted[i] != NULL; i++) {
        const gchar *entry = g_strstrip(wanted[i]);
        gboolean is_room = FALSE;
        guint position;

        if (*entry == '\0')
            continue;

        if (typed) {
            if (g_str_has_prefix(entry, "r:")) {
                is_room = TRUE;
                entry += 2;
            } else if (g_str_has_prefix(entry, "a:")) {
                entry += 2;
            } else {
                /*
                 * An untyped entry in a typed list is a client that has
                 * not been taught the prefix.  Read as an agent, which
                 * is what it would have meant before there was anything
                 * else in the list.
                 */
                is_room = FALSE;
            }
        }

        position = (guint)((i + 1) * 10);

        if (is_room) {
            ClawtRoom *room = (self->rooms != NULL)
                ? clawt_room_manager_get(self->rooms, entry) : NULL;

            if (room != NULL)
                placed++;

            clawt_config_set_room_int(self->config, entry, "order",
                                      (gint64)position);

            /*
             * And on the live room, because that is what room.list
             * sorts on.  Writing only the config left the reorder
             * invisible until a restart: the daemon answered OK, both
             * clients refetched, and the row snapped back to where it
             * was -- then silently jumped on the next start.  An agent
             * does not need this because agent.list reads `order`
             * straight from the config node.
             */
            if (room != NULL)
                clawt_room_set_order(room, (gint)position);

            continue;
        }

        {
            ClawtAgentConfig *config =
                clawt_config_get_agent(self->config, entry);
            g_autofree gchar *text = NULL;

            if (config == NULL)
                continue;

            text = g_strdup_printf("%u", position);
            clawt_agent_config_set_string(config, "order", text);
            placed++;
        }
    }

    /*
     * One stale id among the others is skipped above: a client's view may
     * be a moment old.  A list that placed nothing changed nothing, and
     * "ok" to it is a typo reported as an arrangement.
     */
    if (placed == 0) {
        g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_NOT_FOUND,
                    "'%s' names nothing this fleet has, so nothing was "
                    "moved", entries);
        return FALSE;
    }

    return clawt_config_save(self->config, error);
}

/*
 * The program a codex-cli agent runs (VENTURE #226).  ai-glib looks
 * `codex` up on the agent's PATH, which is the daemon's, not the login
 * shell's, so a codex in ~/.local/bin or under npm's prefix was missed
 * and the agent failed its first turn.  A configured runtime.cli_path
 * must be an absolute executable; an agent's env: CODEX_PATH is the
 * operator's own answer; otherwise codex is looked up now
 * (clawt_find_cli()) and stored, or the agent is refused, naming it.
 */
gboolean
clawt_daemon_agent_resolve_cli(ClawtDaemon      *self,
                               ClawtAgentConfig *config,
                               GError          **error)
{
    const gchar *provider;
    const gchar *configured;
    g_autoptr(GHashTable) env = NULL;
    g_autofree gchar *found = NULL;

    (void)self;

    provider = clawt_agent_config_get_string(config, "model.provider");
    configured = clawt_agent_config_get_string(config, "runtime.cli_path");

    if (configured != NULL && *configured != '\0') {
        if (!g_path_is_absolute(configured) ||
            !g_file_test(configured, G_FILE_TEST_IS_EXECUTABLE) ||
            g_file_test(configured, G_FILE_TEST_IS_DIR)) {
            g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_CONFIG_INVALID,
                        "runtime.cli_path %s is not an executable file, "
                        "given as an absolute path", configured);
            return FALSE;
        }
        return TRUE;
    }

    if (g_strcmp0(provider, "codex-cli") != 0)
        return TRUE;

    env = clawt_agent_config_get_env(config);
    if (env != NULL && g_hash_table_contains(env, "CODEX_PATH"))
        return TRUE;

    found = clawt_find_cli("codex");
    if (found == NULL) {
        g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_CONFIG_INVALID,
                    "a codex-cli agent runs the codex program, and codex is "
                    "not on the daemon's PATH, in ~/.local/bin, "
                    "~/.npm-global/bin, ~/.local/share/npm/bin or "
                    "/usr/local/bin. Install it, or set runtime.cli_path "
                    "to where it is");
        return FALSE;
    }

    clawt_agent_config_set_from_string(config, "runtime.cli_path", found);
    return TRUE;
}

/*
 * agent set's change, once its save has landed (VENTURE #243): kept when
 * written, put back when the file had been edited by hand and the save
 * was refused.
 */
static void
settle_agent_change(ClawtDaemon *self, const GError *refused, gpointer data)
{
    ClawtAgentConfig *config = data;

    (void)self;

    if (refused != NULL)
        clawt_agent_config_rollback_change(config);
    else
        clawt_agent_config_commit_change(config);
}

/* ── agent.reset's disk work, off the main loop (VENTURE #244) ───── */

typedef struct {
    ClawtDaemon     *daemon;      /* owned */
    gchar           *agent_id;
    gchar           *sessions;
    gchar           *db_path;
    gchar           *aside;       /* set by the worker */
    guint            cleared;     /* set by the worker */
    gboolean         was_running;
    guint            delay_ms;    /* tests: a slow disk */
    ClawtIpcPending *pending;     /* nullable */
} ResetJob;

static void
reset_job_free(ResetJob *job)
{
    g_object_unref(job->daemon);
    g_free(job->agent_id);
    g_free(job->sessions);
    g_free(job->db_path);
    g_free(job->aside);
    g_free(job);
}

/*
 * The sessions moved aside and their rows cleared.  Disk only, and
 * nothing of the daemon's: run on a worker thread, or in-process waited
 * for.
 */
static void
reset_files(ResetJob *job)
{
    if (job->delay_ms > 0)
        g_usleep((gulong)job->delay_ms * 1000);

    /*
     * The tags still queued for this agent's ledger are written first,
     * into the ledger they describe.  The ledger is renamed with the
     * directory below, and its writer reopens a ledger by path: a tag
     * queued before the rename and written after it landed in the new
     * sessions' ledger, whose row ids start again at 1, so the next
     * turn inherited the old turn's label and the old row stayed
     * untagged (VENTURE #907).  On this worker, so the wait holds no
     * loop.
     */
    clawt_usage_ledger_flush();

    /*
     * Moved aside rather than deleted. A reset is what you reach for
     * when something is wedged, which is exactly when you might want
     * to look at what it was doing.
     */
    if (g_file_test(job->sessions, G_FILE_TEST_IS_DIR)) {
        job->aside = g_strdup_printf("%s.reset-%" G_GINT64_FORMAT,
                                     job->sessions,
                                     g_get_real_time() / G_USEC_PER_SEC);

        if (g_rename(job->sessions, job->aside) != 0) {
            g_clear_pointer(&job->aside, g_free);
        } else {
            g_autoptr(GError) ledger_error = NULL;

            /* Its rows' labels go with them, wherever the two are kept. */
            if (!clawt_agent_store_ledger_follow(job->sessions, job->aside,
                                                 &ledger_error))
                g_warning("agent %s: its usage labels did not go with its "
                          "sessions: %s", job->agent_id,
                          ledger_error->message);
        }
    }

    /*
     * And the database rows, because libreclaw restores a session from
     * either place -- clearing only the files leaves the agent resuming
     * the same CLI session from sqlite and looking like the reset did
     * nothing.  Through libreclaw's own API rather than by opening its
     * schema: the agent is stopped, so this is the code it would run.
     * The path is clawt_usage_database_path(), where libreclaw's sqlite
     * backend puts it.
     *
     * Where the database is now (VENTURE #215).  The rename above has
     * just taken it into the aside directory, so asking at db_path found
     * no file and reported 0 cleared every time.  The rows are cleared,
     * and counted, where they went; the agent's next database is a new
     * one anyway.
     */
    {
        g_autoptr(GError) db_error = NULL;
        g_autofree gchar *base = g_path_get_basename(job->db_path);
        g_autofree gchar *moved_db = job->aside != NULL
            ? g_build_filename(job->aside, base, NULL) : NULL;

        job->cleared = clawt_session_clear_rows(
            moved_db != NULL ? moved_db : job->db_path, &db_error);

        if (db_error != NULL)
            g_message("agent %s: could not clear its session rows: %s",
                      job->agent_id, db_error->message);
    }
}

/*
 * The answer, the agent as it was: @start_error says why a restart did
 * not happen, when it was asked for.
 */
static JsonNode *
reset_reply(ResetJob *job, JsonNode *request, const GError *start_error)
{
    g_autoptr(JsonBuilder) builder = json_builder_new();

    if (start_error != NULL)
        return clawt_ipc_error_new(request, start_error->code,
                                   start_error->message);

    json_builder_begin_object(builder);
    json_builder_set_member_name(builder, "sessions_cleared");
    json_builder_add_int_value(builder, job->cleared);
    json_builder_set_member_name(builder, "moved");
    json_builder_add_string_value(builder,
                                  job->aside != NULL ? job->aside : "");
    json_builder_set_member_name(builder, "restarted");
    json_builder_add_boolean_value(builder, job->was_running);
    json_builder_end_object(builder);

    return clawt_ipc_response_new(request, json_builder_get_root(builder));
}

/*
 * The database that comes back is a new one, numbering its rows from 1
 * again.  A watermark from the old one would suppress every row in it,
 * so the agent would appear to spend nothing ever again.
 */
static void
reset_forget_usage(ResetJob *job)
{
    if (job->daemon->usage != NULL)
        clawt_usage_forget(job->daemon->usage, job->agent_id);
}

/* In-process: the agent restarted here, waited for. */
static JsonNode *
reset_answer(ResetJob *job, JsonNode *request)
{
    g_autoptr(GError) error = NULL;

    reset_forget_usage(job);

    if (job->was_running &&
        !clawt_daemon_start_agent(job->daemon, job->agent_id, &error))
        return reset_reply(job, request, error);

    return reset_reply(job, request, NULL);
}

/* Over a connection: answered once the restart is over (VENTURE #358). */
static void
on_reset_restarted(ClawtDaemon  *self,
                   const gchar  *agent_id,
                   const GError *error,
                   gpointer      data)
{
    ResetJob *job = data;
    JsonNode *request = clawt_ipc_pending_get_request(job->pending);

    (void)self;
    (void)agent_id;

    clawt_ipc_pending_respond(g_steal_pointer(&job->pending),
                              reset_reply(job, request, error));
}

static void
reset_job_release(gpointer data)
{
    ResetJob *job = data;

    if (job->pending != NULL) {
        ClawtIpcPending *pending = g_steal_pointer(&job->pending);

        clawt_ipc_pending_respond(pending,
            clawt_ipc_error_new(clawt_ipc_pending_get_request(pending),
                                CLAWT_ERROR_FAILED,
                                "the daemon stopped before the agent "
                                "restarted"));
    }
    reset_job_free(job);
}

static void
reset_thread(GTask *task, gpointer source, gpointer data,
             GCancellable *cancellable)
{
    (void)source;
    (void)cancellable;

    reset_files(data);
    g_task_return_boolean(task, TRUE);
}

static void
on_reset_done(GObject *source, GAsyncResult *result, gpointer data)
{
    ResetJob *job = data;
    JsonNode *answer;

    (void)source;
    (void)result;

    reset_forget_usage(job);

    if (!job->was_running) {
        answer = reset_reply(job, clawt_ipc_pending_get_request(job->pending),
                             NULL);
        clawt_ipc_pending_respond(g_steal_pointer(&job->pending), answer);
        reset_job_free(job);
        return;
    }

    /* Started again without holding the loop, and answered from there. */
    clawt_daemon_start_agent_then(job->daemon, job->agent_id,
                                  on_reset_restarted, job, reset_job_release);
}

/* agent.create's answer, made once the agent exists (VENTURE #251). */
typedef struct {
    JsonNode *request;
    gboolean  start;
    JsonNode *reply;   /* made at once, outside a request */
} AgentCreateAnswer;

static void
agent_create_answer_clear(gpointer data)
{
    AgentCreateAnswer *answer = data;

    json_node_unref(answer->request);
    g_clear_pointer(&answer->reply, json_node_unref);
}

static void
agent_create_answer_release(gpointer data)
{
    g_rc_box_release_full(data, agent_create_answer_clear);
}

/*
 * The agent exists: started if asked, and the answer made.  On an error
 * the request's held answer is already the refusal or the reload's
 * failure; only outside a request is it made here.
 */
static void
on_agent_create_settled(
    ClawtDaemon  *self,
    const gchar  *agent_id,
    const GError *error,
    gpointer      data
)
{
    AgentCreateAnswer *answer = data;
    JsonNode *request = answer->request;
    g_autoptr(JsonBuilder) builder = NULL;
    JsonNode *reply;

    if (error != NULL) {
        if (self->settle_reply == NULL)
            answer->reply = clawt_ipc_error_new(request, error->code,
                                                error->message);
        return;
    }

    builder = json_builder_new();
    json_builder_begin_object(builder);
    json_builder_set_member_name(builder, "id");
    json_builder_add_string_value(builder, agent_id);

    /*
     * ...and started, because creating an agent and building the
     * thing it works in were two steps and only one of them had a
     * button.
     *
     * A computer is built at *start*, not at create: a VM agent
     * created and left alone has a config file and no machine.
     * `defaults.autostart` does not cover it either -- it is false
     * by default and means "comes back with the daemon", which is a
     * different question from whether the thing somebody just asked
     * for exists.
     */

    json_builder_end_object(builder);

    reply = clawt_ipc_response_new(request, json_builder_get_root(builder));

    /*
     * The start runs without holding the loop (VENTURE #358): a render
     * hold keeps the reply from going until the start is over -- over a
     * connection through the reply gate, in-process through the flush --
     * and the start's outcome is written into it then.
     */
    if (answer->start)
        clawt_daemon_start_agent_into_reply(self, agent_id, reply);

    if (!clawt_daemon_settle_reply(self, reply))
        answer->reply = reply;
}

/*
 * An imported agent's reload has run (VENTURE #249: once its save
 * landed): the manager builds it from the reloaded config, and it is
 * announced.
 */
static void
on_imported_reloaded(ClawtDaemon *self, gpointer data)
{
    const gchar *agent_id = data;

    clawt_agent_manager_load(self->agents, NULL);
    clawt_event_bus_emit(self->bus, "agent.created", agent_id);
}

static gchar *
agent_setting_key(const gchar *key, GError **error)
{
    ClawtSchemaAgentPath kind;
    g_auto(GStrv) candidates = NULL;
    g_autofree gchar *listed = NULL;

    /*
     * A scalar, or one member of a free-form mapping (env.TOKEN).
     * A section (runtime) and the mapping itself (env) are not values
     * a string can replace: that would turn the whole block into one
     * line.
     */
    kind = clawt_config_schema_agent_path(key);
    if (kind == CLAWT_SCHEMA_AGENT_PATH_SETTING ||
        kind == CLAWT_SCHEMA_AGENT_PATH_FREE)
        return g_strdup(key);

    candidates = clawt_config_schema_agent_path_candidates(key);

    if (strchr(key, '.') == NULL && g_strv_length(candidates) == 1)
        return g_strdup(candidates[0]);

    listed = g_strjoinv(", ", candidates);
    if (*listed != '\0')
        g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_INVALID_ARGUMENT,
                    "'%s' is not an agent setting; it could be %s",
                    key, listed);
    else
        g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_INVALID_ARGUMENT,
                    "'%s' is not an agent setting", key);

    return NULL;
}


/* ── agent.file_write, answered once the file is written ─────────── */

typedef struct {
    JsonNode        *request;
    gchar           *agent_id;
    gchar           *name;
    gchar           *path;
    gint64           bytes;
    ClawtIpcPending *pending;  /* NULL in-process */
    JsonNode        *reply;    /* in-process: the answer */
} FileWriteAnswer;

static void
file_write_answer_free(gpointer data)
{
    FileWriteAnswer *answer = data;

    if (answer->pending != NULL)
        clawt_ipc_pending_respond(g_steal_pointer(&answer->pending),
            clawt_ipc_error_new(answer->request, CLAWT_ERROR_FAILED,
                                "the daemon stopped before the file was "
                                "written"));
    g_clear_pointer(&answer->request, json_node_unref);
    g_clear_pointer(&answer->reply, json_node_unref);
    g_free(answer->agent_id);
    g_free(answer->name);
    g_free(answer->path);
    g_free(answer);
}

static void
on_file_written(ClawtDaemon                *self,
                const gchar                *agent_id,
                const ClawtFilePlanOutcome *outcome,
                gpointer                    data)
{
    FileWriteAnswer *answer = data;
    JsonNode *reply;

    (void)agent_id;

    if (outcome->failures != NULL && outcome->failures->len > 0) {
        ClawtFilePlanFailure *failure =
            g_ptr_array_index(outcome->failures, 0);

        reply = clawt_ipc_error_new(answer->request, CLAWT_ERROR_FAILED,
                                    failure->error->message);
    } else {
        g_autoptr(JsonBuilder) builder = json_builder_new();
        ClawtAgentConfig *config = clawt_config_get_agent(self->config,
                                                          answer->agent_id);

        /* the version the operator just saved, for its history */
        if (config != NULL)
            clawt_daemon_revisions_record_persona(self, config, answer->name,
                                                  "user");

        clawt_event_bus_emit(self->bus, "agent.changed", answer->agent_id);

        json_builder_begin_object(builder);
        json_builder_set_member_name(builder, "path");
        json_builder_add_string_value(builder, answer->path);
        json_builder_set_member_name(builder, "bytes");
        json_builder_add_int_value(builder, answer->bytes);
        json_builder_end_object(builder);

        reply = clawt_ipc_response_new(answer->request,
                                       json_builder_get_root(builder));
    }

    if (answer->pending != NULL)
        clawt_ipc_pending_respond(g_steal_pointer(&answer->pending), reply);
    else
        answer->reply = reply;
}

/* ── agent.files, answered once its files are written ────────────── */

typedef struct {
    JsonNode        *request;
    ClawtConfig     *config;
    gchar           *agent_id;
    ClawtIpcPending *pending;  /* NULL in-process */
    JsonNode        *reply;    /* in-process: the answer, for the caller */
} AgentFilesAnswer;

static void
agent_files_answer_free(gpointer data)
{
    AgentFilesAnswer *answer = data;

    /* Never answered (the daemon stopped first): said, not dropped. */
    if (answer->pending != NULL)
        clawt_ipc_pending_respond(g_steal_pointer(&answer->pending),
            clawt_ipc_error_new(answer->request, CLAWT_ERROR_FAILED,
                                "the daemon stopped before the files were "
                                "written"));
    g_clear_pointer(&answer->request, json_node_unref);
    g_clear_pointer(&answer->reply, json_node_unref);
    g_clear_object(&answer->config);
    g_free(answer->agent_id);
    g_free(answer);
}

static void
on_agent_files_rendered(ClawtDaemon                *self,
                        const gchar                *agent_id,
                        const ClawtFilePlanOutcome *outcome,
                        gpointer                    data)
{
    AgentFilesAnswer *answer = data;
    g_autoptr(JsonBuilder) builder = json_builder_new();
    ClawtAgentConfig *agent_config;
    const ClawtWorkspaceFile *files;
    JsonNode *reply = NULL;
    guint n_files = 0;
    guint i;

    (void)self;
    (void)agent_id;

    agent_config = clawt_config_get_agent(answer->config, answer->agent_id);

    if (outcome->failures != NULL && outcome->failures->len > 0) {
        ClawtFilePlanFailure *failure =
            g_ptr_array_index(outcome->failures, 0);

        reply = clawt_ipc_error_new(answer->request, failure->error->code,
                                    failure->error->message);
    } else if (agent_config == NULL) {
        reply = clawt_ipc_error_new(answer->request, CLAWT_ERROR_NOT_FOUND,
                                    "no such agent");
    } else {
        files = clawt_workspace_files(&n_files);

        json_builder_begin_object(builder);
        json_builder_set_member_name(builder, "workspace");

        {
            g_autofree gchar *workspace =
                clawt_agent_config_get_workspace(agent_config);

            json_builder_add_string_value(builder, workspace);
        }

        json_builder_set_member_name(builder, "files");
        json_builder_begin_array(builder);

        for (i = 0; i < n_files; i++) {
            g_autofree gchar *path =
                clawt_workspace_file_path(agent_config, files[i].name);

            json_builder_begin_object(builder);
            json_builder_set_member_name(builder, "name");
            json_builder_add_string_value(builder, files[i].name);
            json_builder_set_member_name(builder, "path");
            json_builder_add_string_value(builder, path != NULL ? path : "");
            json_builder_set_member_name(builder, "title");
            json_builder_add_string_value(builder, files[i].title);
            json_builder_set_member_name(builder, "identity");
            json_builder_add_boolean_value(builder, files[i].identity);
            json_builder_set_member_name(builder, "generated");
            json_builder_add_boolean_value(builder, files[i].generated);
            /* Probed by the worker, after the writes. */
            json_builder_set_member_name(builder, "exists");
            json_builder_add_boolean_value(
                builder,
                path != NULL && outcome->present != NULL &&
                g_hash_table_contains(outcome->present, path));
            json_builder_end_object(builder);
        }

        json_builder_end_array(builder);
        json_builder_end_object(builder);

        reply = clawt_ipc_response_new(answer->request,
                                       json_builder_get_root(builder));
    }

    if (answer->pending != NULL)
        clawt_ipc_pending_respond(g_steal_pointer(&answer->pending), reply);
    else
        answer->reply = reply;
}

/* ── Reads answered later (VENTURE #416) ─────────────────────────── */

/* What agent.show says about the persona's size, as one member. */
static void
add_identity(JsonBuilder *builder, ClawtIdentitySize *size)
{
    g_autofree gchar *verdict = clawt_workspace_identity_verdict(size);
    guint i;

    json_builder_set_member_name(builder, "identity");
    json_builder_begin_object(builder);

    json_builder_set_member_name(builder, "bytes");
    json_builder_add_int_value(builder, (gint64)size->total);
    json_builder_set_member_name(builder, "limit");
    json_builder_add_int_value(builder, (gint64)size->limit);

    if (verdict != NULL) {
        json_builder_set_member_name(builder, "verdict");
        json_builder_add_string_value(builder, verdict);
    }

    json_builder_set_member_name(builder, "files");
    json_builder_begin_array(builder);

    for (i = 0; i < size->files->len; i++) {
        ClawtIdentityFile *file = g_ptr_array_index(size->files, i);

        json_builder_begin_object(builder);
        json_builder_set_member_name(builder, "name");
        json_builder_add_string_value(builder, file->name);
        json_builder_set_member_name(builder, "bytes");
        json_builder_add_int_value(builder, (gint64)file->bytes);
        json_builder_set_member_name(builder, "present");
        json_builder_add_boolean_value(builder, file->present);
        json_builder_end_object(builder);
    }

    json_builder_end_array(builder);
    json_builder_end_object(builder);
}

/*
 * A read whose answer goes out once a pool thread has done it.  The
 * paths are copied here, on the daemon's context; the thread touches
 * nothing else.
 */
typedef struct {
    ClawtIpcPending *pending;
    JsonNode        *reply;      /* agent.show: the rest of the answer */
    gchar           *name;       /* agent.file_read */
    gchar           *path;
    gchar           *workspace;
    gboolean         follow;     /* clawt_agent_config_follows_links() */
    GStrv            names;      /* agent.show */
} DeferredRead;

static void
deferred_read_free(gpointer data)
{
    DeferredRead *read = data;

    /* never answered (the daemon went first): released, not leaked */
    if (read->pending != NULL)
        clawt_ipc_pending_respond(read->pending, NULL);
    g_clear_pointer(&read->reply, json_node_unref);
    g_free(read->name);
    g_free(read->path);
    g_free(read->workspace);
    g_strfreev(read->names);
    g_free(read);
}

static guint persona_read_delay_ms;      /* atomic */

void
clawt_daemon_persona_set_read_delay(guint milliseconds)
{
    g_atomic_int_set(&persona_read_delay_ms, milliseconds);
}

/* A test's slow disk, on the thread that reads. */
static void
persona_read_wait(void)
{
    guint delay = (guint)g_atomic_int_get(&persona_read_delay_ms);

    if (delay > 0)
        g_usleep((gulong)delay * 1000);
}

/* Takes @read; runs @thread and lands @done on the daemon's context. */
static void
deferred_read_start(ClawtDaemon *self, DeferredRead *read,
                    GTaskThreadFunc thread, GAsyncReadyCallback done)
{
    g_autoptr(GTask) task = NULL;

    if (self->main_context != NULL)
        g_main_context_push_thread_default(self->main_context);
    task = g_task_new(NULL, NULL, done, NULL);
    if (self->main_context != NULL)
        g_main_context_pop_thread_default(self->main_context);

    g_task_set_task_data(task, read, deferred_read_free);
    g_task_run_in_thread(task, thread);
}

static void
measure_thread(GTask *task, gpointer source, gpointer data,
               GCancellable *cancellable)
{
    DeferredRead *read = data;

    (void)source;
    (void)cancellable;

    persona_read_wait();
    g_task_return_pointer(task,
        clawt_workspace_measure_identity_files(
            read->workspace, read->follow,
            (const gchar * const *)read->names),
        (GDestroyNotify)clawt_identity_size_free);
}

static void
on_measured(GObject *source, GAsyncResult *result, gpointer user_data)
{
    DeferredRead *read = g_task_get_task_data(G_TASK(result));
    g_autoptr(ClawtIdentitySize) size = NULL;
    g_autoptr(JsonBuilder) builder = json_builder_new();
    g_autoptr(JsonNode) built = NULL;
    JsonObject *payload;

    (void)source;
    (void)user_data;

    size = g_task_propagate_pointer(G_TASK(result), NULL);
    payload = clawt_ipc_frame_get_payload(read->reply);

    if (size != NULL && payload != NULL) {
        JsonObject *object;

        json_builder_begin_object(builder);
        add_identity(builder, size);
        json_builder_end_object(builder);
        built = json_builder_get_root(builder);
        object = json_node_get_object(built);
        json_object_set_member(payload, "identity",
                               json_node_ref(json_object_get_member(object,
                                                                    "identity")));
    }

    clawt_ipc_pending_respond(g_steal_pointer(&read->pending),
                              g_steal_pointer(&read->reply));
}

static void
measure_identity_into_reply(ClawtDaemon *self, JsonNode *request,
                            JsonNode *reply, ClawtAgentConfig *config)
{
    DeferredRead *read = g_new0(DeferredRead, 1);

    read->reply = reply;
    read->workspace = clawt_agent_config_get_workspace(config);
    read->follow = clawt_agent_config_follows_links(config);
    read->names = clawt_workspace_effective_identity_files(config);
    read->pending = clawt_ipc_server_defer(self->ipc_server, request);
    deferred_read_start(self, read, measure_thread, on_measured);
}

/*
 * One workspace file for agent.file_read.  Not there yet is empty; one
 * that is there and is not to be read is an error, or an editor would
 * open it empty and offer to save that.
 */
static gchar *
read_workspace_file(const gchar *workspace, const gchar *path,
                    gboolean follow, GError **error)
{
    g_autoptr(GError) local = NULL;
    gchar *content = NULL;

    if (clawt_beneath_read(workspace, path, follow, CLAWT_BENEATH_TEXT_MAX,
                           &content, NULL, &local))
        return content;

    if (g_error_matches(local, G_IO_ERROR, G_IO_ERROR_NOT_FOUND))
        return g_strdup("");

    g_set_error_literal(error, CLAWT_ERROR,
                        local->domain == CLAWT_ERROR ? local->code
                                                     : CLAWT_ERROR_FAILED,
                        local->message);
    return NULL;
}

static void
file_read_thread(GTask *task, gpointer source, gpointer data,
                 GCancellable *cancellable)
{
    DeferredRead *read = data;
    GError *error = NULL;
    gchar *content;

    (void)source;
    (void)cancellable;

    persona_read_wait();
    content = read_workspace_file(read->workspace, read->path, read->follow,
                                  &error);
    if (content == NULL)
        g_task_return_error(task, error);
    else
        g_task_return_pointer(task, content, g_free);
}

static void
on_file_read(GObject *source, GAsyncResult *result, gpointer user_data)
{
    DeferredRead *read = g_task_get_task_data(G_TASK(result));
    g_autoptr(JsonBuilder) builder = json_builder_new();
    g_autoptr(GError) error = NULL;
    g_autofree gchar *content = NULL;
    JsonNode *request = clawt_ipc_pending_get_request(read->pending);

    (void)source;
    (void)user_data;

    content = g_task_propagate_pointer(G_TASK(result), &error);

    if (error != NULL) {
        clawt_ipc_pending_respond(g_steal_pointer(&read->pending),
            clawt_ipc_error_new(request, error->code, error->message));
        return;
    }

    json_builder_begin_object(builder);
    json_builder_set_member_name(builder, "name");
    json_builder_add_string_value(builder, read->name);
    json_builder_set_member_name(builder, "path");
    json_builder_add_string_value(builder, read->path);
    json_builder_set_member_name(builder, "content");
    json_builder_add_string_value(builder, content != NULL ? content : "");
    json_builder_end_object(builder);

    clawt_ipc_pending_respond(g_steal_pointer(&read->pending),
        clawt_ipc_response_new(request, json_builder_get_root(builder)));
}

static void
read_file_into_reply(ClawtDaemon *self, JsonNode *request,
                     ClawtAgentConfig *config, const gchar *name,
                     const gchar *path)
{
    DeferredRead *read = g_new0(DeferredRead, 1);

    read->workspace = clawt_agent_config_get_workspace(config);
    read->follow = clawt_agent_config_follows_links(config);
    read->name = g_strdup(name);
    read->path = g_strdup(path);
    read->pending = clawt_ipc_server_defer(self->ipc_server, request);
    deferred_read_start(self, read, file_read_thread, on_file_read);
}

/* ── A profile picture's bytes, on a pool thread (VENTURE #416) ──── */

/*
 * agent.avatar, agent.avatar_set and agent.avatar_clear read, write or
 * unlink a file in the agent's workspace -- a picture up to
 * defaults.avatar_max_bytes, which a client asks for whenever it draws a
 * list.  On the daemon's context that is every other agent, timer and
 * client waiting on the disk.  Over a connection that can be answered
 * later the file work runs on a pool thread and the reply is built back
 * here; in-process callers keep the synchronous form.
 */
typedef enum {
    AVATAR_READ,
    AVATAR_WRITE,
    AVATAR_CLEAR
} AvatarOp;

typedef struct {
    ClawtDaemon     *daemon;     /* owned */
    ClawtIpcPending *pending;
    AvatarOp         op;
    gchar           *agent_id;
    gchar           *configured; /* agents.avatar, for a read */
    gchar           *workspace;
    gboolean         follow;     /* clawt_agent_config_follows_links() */
    gint64           max_bytes;
    guchar          *bytes;      /* a write's input, a read's output */
    gsize            length;
    gchar           *mime;
    gchar           *etag;
    gboolean         removed;
    gboolean         present;    /* after the work: is there a picture */
    GError          *error;
} AvatarJob;

static guint avatar_io_delay_ms;

void
clawt_daemon_avatar_set_io_delay(guint milliseconds)
{
    g_atomic_int_set(&avatar_io_delay_ms, milliseconds);
}

static void
avatar_job_free(gpointer data)
{
    AvatarJob *job = data;

    /* never answered (the daemon went first): released, not leaked */
    if (job->pending != NULL)
        clawt_ipc_pending_respond(job->pending, NULL);
    g_clear_object(&job->daemon);
    g_free(job->agent_id);
    g_free(job->configured);
    g_free(job->workspace);
    g_free(job->bytes);
    g_free(job->mime);
    g_free(job->etag);
    g_clear_error(&job->error);
    g_free(job);
}

/*
 * The file work, and nothing of the daemon's: on the pool thread, or
 * inline for a caller that cannot be answered later.
 */
static void
avatar_run(AvatarJob *job)
{
    guint delay = (guint)g_atomic_int_get(&avatar_io_delay_ms);

    /* the test hook's slow disk */
    if (delay > 0)
        g_usleep((gulong)delay * 1000);

    switch (job->op) {
    case AVATAR_READ: {
        guchar *bytes = NULL;

        if (clawt_avatar_read(job->configured, job->workspace, job->follow,
                              job->max_bytes, &bytes, &job->length,
                              &job->mime, &job->etag, &job->error))
            job->bytes = bytes;
        break;
    }
    case AVATAR_WRITE:
        clawt_avatar_write(job->workspace, job->bytes, job->length,
                           &job->mime, &job->error);
        break;
    case AVATAR_CLEAR: {
        g_autofree gchar *left = NULL;

        job->removed = clawt_avatar_clear(job->workspace);

        /* agents.avatar can still name a picture the clear left alone */
        left = clawt_avatar_resolve_path(job->configured, job->workspace);
        job->present = left != NULL;
        break;
    }
    }
}

static void
avatar_thread(GTask *task, gpointer source, gpointer data,
              GCancellable *cancellable)
{
    (void)source;
    (void)cancellable;

    avatar_run(data);
    g_task_return_boolean(task, TRUE);
}

/* On the daemon's context: the reply, and the event a change makes. */
static JsonNode *
avatar_reply(ClawtDaemon *self, AvatarJob *job, JsonNode *request)
{
    g_autoptr(JsonBuilder) builder = json_builder_new();

    if (job->error != NULL)
        return clawt_ipc_error_new(request, job->error->code,
                                   job->error->message);

    json_builder_begin_object(builder);
    switch (job->op) {
    case AVATAR_READ: {
        g_autofree gchar *encoded = g_base64_encode(job->bytes, job->length);

        json_builder_set_member_name(builder, "mime");
        json_builder_add_string_value(builder, job->mime);
        json_builder_set_member_name(builder, "bytes");
        json_builder_add_int_value(builder, (gint64)job->length);
        json_builder_set_member_name(builder, "base64");
        json_builder_add_string_value(builder, encoded);
        json_builder_set_member_name(builder, "etag");
        json_builder_add_string_value(builder, job->etag);
        break;
    }
    case AVATAR_WRITE:
        /* the listing's has_avatar, before anybody is told to redraw */
        clawt_daemon_avatar_note(self, job->agent_id, job->configured,
                                 job->workspace, TRUE);
        clawt_event_bus_emit(self->bus, "agent.changed", job->agent_id);
        json_builder_set_member_name(builder, "mime");
        json_builder_add_string_value(builder, job->mime);
        json_builder_set_member_name(builder, "bytes");
        json_builder_add_int_value(builder, (gint64)job->length);
        break;
    case AVATAR_CLEAR:
        clawt_daemon_avatar_note(self, job->agent_id, job->configured,
                                 job->workspace, job->present);
        if (job->removed)
            clawt_event_bus_emit(self->bus, "agent.changed",
                                 job->agent_id);
        json_builder_set_member_name(builder, "removed");
        json_builder_add_boolean_value(builder, job->removed);
        break;
    }
    json_builder_end_object(builder);

    return clawt_ipc_response_new(request, json_builder_get_root(builder));
}

static void
on_avatar_done(GObject *source, GAsyncResult *result, gpointer user_data)
{
    AvatarJob *job = g_task_get_task_data(G_TASK(result));
    JsonNode *request = clawt_ipc_pending_get_request(job->pending);

    (void)source;
    (void)user_data;

    clawt_ipc_pending_respond(g_steal_pointer(&job->pending),
                              avatar_reply(job->daemon, job, request));
}

/*
 * Takes @job.  Over a connection that can be answered later the work is
 * the pool thread's and %NULL comes back, the request deferred; an
 * in-process caller gets the reply here, the work done inline.
 */
static JsonNode *
avatar_answer(ClawtDaemon *self, JsonNode *request, AvatarJob *job)
{
    g_autoptr(GTask) task = NULL;

    if (self->ipc_server == NULL ||
        !clawt_ipc_server_can_defer(self->ipc_server)) {
        JsonNode *reply;

        avatar_run(job);
        reply = avatar_reply(self, job, request);
        avatar_job_free(job);
        return reply;
    }

    job->daemon = g_object_ref(self);
    job->pending = clawt_ipc_server_defer(self->ipc_server, request);

    if (self->main_context != NULL)
        g_main_context_push_thread_default(self->main_context);
    task = g_task_new(NULL, NULL, on_avatar_done, NULL);
    if (self->main_context != NULL)
        g_main_context_pop_thread_default(self->main_context);

    g_task_set_task_data(task, job, avatar_job_free);
    g_task_run_in_thread(task, avatar_thread);
    return NULL;
}

/* ── Whether an agent has a picture, without a stat on the loop ─── */

/*
 * An agent listing says has_avatar for every agent, and answering it is
 * clawt_avatar_resolve_path() -- a handful of stat()s and an access() in
 * the workspace, per agent, every time a client draws a list.  On the
 * daemon's context that is every other agent and client waiting on the
 * disk (VENTURE #416).  So the answer is kept here, keyed on what it was
 * worked out from (agents.avatar and the workspace): set where the
 * daemon itself writes or clears a picture, and otherwise found by a
 * probe on the store writer -- at daemon start for every agent, and for an
 * agent the cache has no answer for, a changed agents.avatar or
 * workspace, or after a reload.  Until a probe answers, a listing gives
 * the last answer (FALSE for an agent never probed), and agent.changed
 * goes out when the probe says something different, so a client draws
 * the picture as soon as it is known.
 */
typedef struct {
    gchar    *key;       /* agents.avatar "\n" workspace */
    gboolean  present;
    gboolean  probing;
    gboolean  stale;     /* a reload: probe again, keep the answer */
} AvatarKnown;

typedef struct {
    GWeakRef      daemon;   /* resolved only back on its context */
    GMainContext *context;  /* owned: where the answer goes */
    gchar        *agent_id;
    gchar        *key;
    gchar        *configured;
    gchar        *workspace;
    gboolean      present;
} AvatarProbe;

static guint avatar_probe_delay_ms;

void
clawt_daemon_avatar_set_probe_delay(guint milliseconds)
{
    g_atomic_int_set(&avatar_probe_delay_ms, milliseconds);
}

static void
avatar_known_free(gpointer data)
{
    AvatarKnown *known = data;

    g_free(known->key);
    g_free(known);
}

static void
avatar_probe_free(gpointer data)
{
    AvatarProbe *probe = data;

    g_weak_ref_clear(&probe->daemon);
    g_clear_pointer(&probe->context, g_main_context_unref);
    g_free(probe->agent_id);
    g_free(probe->key);
    g_free(probe->configured);
    g_free(probe->workspace);
    g_free(probe);
}

static gchar *
avatar_key(const gchar *configured, const gchar *workspace)
{
    return g_strconcat(configured != NULL ? configured : "", "\n",
                       workspace != NULL ? workspace : "", NULL);
}

/* The table, made on first use.  The daemon's context only. */
static GHashTable *
avatar_table(ClawtDaemon *self)
{
    if (self->avatar_known == NULL)
        self->avatar_known = g_hash_table_new_full(g_str_hash, g_str_equal,
                                                   g_free, avatar_known_free);
    return self->avatar_known;
}

void
clawt_daemon_avatar_note(ClawtDaemon *self, const gchar *agent_id,
                         const gchar *configured, const gchar *workspace,
                         gboolean present)
{
    AvatarKnown *known;

    g_return_if_fail(CLAWT_IS_DAEMON(self));

    if (agent_id == NULL || workspace == NULL)
        return;

    known = g_new0(AvatarKnown, 1);
    known->key = avatar_key(configured, workspace);
    known->present = present;
    g_hash_table_replace(avatar_table(self), g_strdup(agent_id), known);
}

void
clawt_daemon_avatar_forget_all(ClawtDaemon *self)
{
    GHashTableIter iter;
    gpointer value;

    g_return_if_fail(CLAWT_IS_DAEMON(self));

    if (self->avatar_known == NULL)
        return;

    g_hash_table_iter_init(&iter, self->avatar_known);
    while (g_hash_table_iter_next(&iter, NULL, &value))
        ((AvatarKnown *)value)->stale = TRUE;
}

/*
 * Back on the daemon's context.  Kept only when the entry still describes
 * what was probed: a picture set meanwhile, or agents.avatar changed, has
 * already put a newer answer there.  The daemon is looked up here, on its
 * own thread, so the last reference is never dropped on the writer.
 */
static gboolean
on_avatar_probed(gpointer data)
{
    AvatarProbe *probe = data;
    g_autoptr(ClawtDaemon) self = g_weak_ref_get(&probe->daemon);
    AvatarKnown *known;
    gboolean was;

    if (self == NULL || self->avatar_known == NULL)
        return G_SOURCE_REMOVE;

    known = g_hash_table_lookup(self->avatar_known, probe->agent_id);

    if (known == NULL || !known->probing ||
        g_strcmp0(known->key, probe->key) != 0)
        return G_SOURCE_REMOVE;

    was = known->present;
    known->present = probe->present;
    known->probing = FALSE;

    /* a listing has said otherwise: tell the clients to ask again */
    if (was != probe->present && self->bus != NULL)
        clawt_event_bus_emit(self->bus, "agent.changed", probe->agent_id);

    return G_SOURCE_REMOVE;
}

/*
 * On the store writer: a handful of stat()s.  The writer rather than a
 * pool thread because clawt_daemon_stop() flushes it -- every probe the
 * daemon started has handed its answer to the context by then, so a
 * stopped daemon leaves no probe running behind it.
 */
static void
avatar_probe_run(gpointer data)
{
    AvatarProbe *probe = data;
    g_autofree gchar *resolved = NULL;
    guint delay = (guint)g_atomic_int_get(&avatar_probe_delay_ms);

    /* the test hook's slow disk */
    if (delay > 0)
        g_usleep((gulong)delay * 1000);

    resolved = clawt_avatar_resolve_path(probe->configured, probe->workspace);
    probe->present = resolved != NULL;

    clawt_store_writer_return(probe->context, on_avatar_probed, probe,
                              avatar_probe_free);
}

static void
avatar_probe_start(ClawtDaemon *self, const gchar *agent_id,
                   AvatarKnown *known, const gchar *configured,
                   const gchar *workspace)
{
    AvatarProbe *probe = g_new0(AvatarProbe, 1);

    known->probing = TRUE;
    known->stale = FALSE;

    g_weak_ref_init(&probe->daemon, self);
    probe->context = (self->main_context != NULL)
        ? g_main_context_ref(self->main_context)
        : g_main_context_ref_thread_default();
    probe->agent_id = g_strdup(agent_id);
    probe->key = g_strdup(known->key);
    probe->configured = g_strdup(configured);
    probe->workspace = g_strdup(workspace);

    clawt_store_writer_push(avatar_probe_run, probe, NULL);
}

gboolean
clawt_daemon_avatar_known(ClawtDaemon *self, const gchar *agent_id,
                          ClawtAgentConfig *config)
{
    g_autofree gchar *workspace = NULL;
    g_autofree gchar *key = NULL;
    const gchar *configured;
    AvatarKnown *known;

    g_return_val_if_fail(CLAWT_IS_DAEMON(self), FALSE);

    if (agent_id == NULL || config == NULL)
        return FALSE;

    workspace = clawt_agent_config_get_workspace(config);
    if (workspace == NULL)
        return FALSE;

    configured = clawt_agent_config_get_string(config, "avatar");
    key = avatar_key(configured, workspace);
    known = g_hash_table_lookup(avatar_table(self), agent_id);

    if (known != NULL && g_strcmp0(known->key, key) == 0) {
        if (known->stale && !known->probing)
            avatar_probe_start(self, agent_id, known, configured, workspace);
        return known->present;
    }

    /*
     * Never asked, or asked about another setting or workspace: the
     * last answer stands until the probe says otherwise.
     */
    if (known == NULL) {
        known = g_new0(AvatarKnown, 1);
        g_hash_table_replace(self->avatar_known, g_strdup(agent_id), known);
    }
    g_free(known->key);
    known->key = g_steal_pointer(&key);
    avatar_probe_start(self, agent_id, known, configured, workspace);

    return known->present;
}

void
clawt_daemon_avatar_prime(ClawtDaemon *self)
{
    GPtrArray *agents;
    guint i;

    g_return_if_fail(CLAWT_IS_DAEMON(self));

    agents = (self->config != NULL)
        ? clawt_config_get_agents(self->config) : NULL;

    for (i = 0; agents != NULL && i < agents->len; i++) {
        ClawtAgentConfig *config = g_ptr_array_index(agents, i);

        (void)clawt_daemon_avatar_known(self,
                                        clawt_agent_config_get_id(config),
                                        config);
    }
}

/* ── agent.import, off the daemon's context ──────────────────────── */

/*
 * An import copies (or clones) a whole workspace, and it did that inside
 * the handler on the daemon's context: a 24 GB agent directory held the
 * loop past the unit's 60 s watchdog, systemd killed the daemon, every
 * agent restarted, and each attempt left a partial copy behind (VENTURE
 * #441).  The handler now answers from here: the work on a pool thread,
 * the config entry and the reply back on the context when it is done.
 */
typedef struct {
    ClawtDaemon     *daemon;
    ClawtIpcPending *pending;
    gchar           *agent_id;
    gchar           *source;
    gchar           *workspace;
    ClawtImportMode  mode;
    gboolean         keep_git;
    gboolean         done;
    guint            copied;
    gchar           *detail;
    GError          *error;
} ImportJob;

static guint import_delay_ms;

void
clawt_daemon_import_set_delay(guint milliseconds)
{
    g_atomic_int_set(&import_delay_ms, milliseconds);
}

static void
import_job_free(gpointer data)
{
    ImportJob *job = data;

    g_clear_object(&job->daemon);
    g_free(job->agent_id);
    g_free(job->source);
    g_free(job->workspace);
    g_free(job->detail);
    g_clear_error(&job->error);
    g_free(job);
}

/* The file work, on the pool thread or inline; nothing of the daemon's. */
static void
import_run(ImportJob *job)
{
    guint delay = (guint)g_atomic_int_get(&import_delay_ms);

    if (delay > 0)
        g_usleep((gulong)delay * 1000);

    job->done = clawt_workspace_adopt(job->mode, job->source, job->workspace,
                                      job->keep_git, &job->copied,
                                      &job->detail, &job->error);
}

static void
import_thread(GTask *task, gpointer source, gpointer data,
              GCancellable *cancellable)
{
    (void)source;
    (void)cancellable;

    import_run(data);
    g_task_return_boolean(task, TRUE);
}

/*
 * Back on the daemon's context, with the workspace in place or not: the
 * config entry, what the source said about itself, the save, the reload
 * and the answer.
 */
static JsonNode *
import_finish(ClawtDaemon *self, ImportJob *job, JsonNode *request)
{
    g_autoptr(JsonBuilder) builder = json_builder_new();
    g_autoptr(GError) error = NULL;
    ClawtAgentConfig *created;

    if (self->importing != NULL)
        g_hash_table_remove(self->importing, job->agent_id);

    if (!job->done)
        return clawt_ipc_error_new(request,
                                   job->error != NULL ? job->error->code
                                                      : CLAWT_ERROR_FAILED,
                                   job->error != NULL ? job->error->message
                                                      : "the import failed");

    /*
     * The id was free when the import began; something may have taken
     * it while the copy ran.  The workspace stays where it is, said so,
     * rather than being removed under whoever has it now.
     */
    if (clawt_agent_manager_get(self->agents, job->agent_id) != NULL) {
        g_autofree gchar *why = g_strdup_printf(
            "an agent called '%s' was created while the import ran; the "
            "imported workspace is at %s", job->agent_id, job->workspace);

        return clawt_ipc_error_new(request, CLAWT_ERROR_ALREADY_EXISTS, why);
    }

    created = clawt_config_add_agent(self->config, job->agent_id, &error);

    if (created == NULL)
        return clawt_ipc_error_new(request, error->code, error->message);

    /*
     * Anything the source said about itself that clawtilla owns
     * too. A standalone libreclaw instance keeps its provider and
     * model in its own config.yaml, and an import that dropped them
     * would quietly move the agent onto the fleet defaults.
     */
    {
        g_autofree gchar *imported = g_build_filename(job->workspace,
                                                      "config.yaml", NULL);

        clawt_config_adopt_libreclaw(created, imported);
    }

    /*
     * And the persona it already had.
     *
     * clawtilla names its identity files in org, a workspace from
     * anywhere else names them in markdown, and the two sets do not
     * collide -- so the copy above brought a complete persona across
     * and the scaffolder then wrote a blank .org beside every file
     * of it. The agent loaded the blanks: an import that succeeded,
     * reported every file copied, and produced something wearing the
     * right name with "/(fill in)/" where its character should be.
     *
     * Only when nothing was configured. An id and a persona given on
     * the import frame are the caller's, not ours to overrule.
     */
    if (!clawt_agent_config_has_key(created, "persona.identity_files")) {
        g_auto(GStrv) adopted =
            clawt_workspace_detect_identity_files(job->workspace);

        if (adopted != NULL && adopted[0] != NULL) {
            g_autofree gchar *joined = g_strjoinv(", ", adopted);

            clawt_agent_config_set_string_list(
                created, "persona.identity_files",
                (const gchar *const *)adopted);

            g_message("import: '%s' already had a persona; loading %s "
                      "rather than scaffolding blanks beside it",
                      job->agent_id, joined);
        }
    }

    if (!clawt_config_save(self->config, &error))
        return clawt_ipc_error_new(request, error->code, error->message);

    /*
     * The same two steps agent.create takes.  Saving the config is
     * not enough to make an agent exist: the manager builds its
     * agents from a reloaded config, and without this the import
     * succeeded, wrote everything correctly, and then did not
     * appear in `agent list`.
     */
    if (!clawt_daemon_reload_after_save(self, on_imported_reloaded,
                                        g_strdup(job->agent_id), g_free,
                                        &error))
        return clawt_ipc_error_new(request, error->code, error->message);

    json_builder_begin_object(builder);
    json_builder_set_member_name(builder, "id");
    json_builder_add_string_value(builder, job->agent_id);
    json_builder_set_member_name(builder, "workspace");
    json_builder_add_string_value(builder, job->workspace);
    json_builder_set_member_name(builder, "files");
    json_builder_add_int_value(builder, job->copied);
    json_builder_set_member_name(builder, "mode");
    json_builder_add_string_value(builder,
                                  clawt_import_mode_nth_nick(job->mode));

    /*
     * What actually happened, in a sentence.
     *
     * Two of the three modes have an outcome the client could not
     * predict -- a git import is a submodule only where the
     * workspace root is inside a repository -- and the difference
     * between a workspace somebody's `git status` tracks and one it
     * does not is worth saying rather than leaving to be discovered.
     */
    if (job->detail != NULL) {
        json_builder_set_member_name(builder, "detail");
        json_builder_add_string_value(builder, job->detail);
    }

    json_builder_end_object(builder);

    return clawt_ipc_response_new(request, json_builder_get_root(builder));
}

static void
on_import_done(GObject *source, GAsyncResult *result, gpointer user_data)
{
    ImportJob *job = g_task_get_task_data(G_TASK(result));
    JsonNode *request = clawt_ipc_pending_get_request(job->pending);

    (void)source;
    (void)user_data;

    clawt_ipc_pending_respond(g_steal_pointer(&job->pending),
                              import_finish(job->daemon, job, request));
}

/*
 * Takes @job.  Over a connection that can be answered later the work is
 * a pool thread's and %NULL comes back, the request deferred; an
 * in-process caller gets the reply here, the work done inline.
 */
static JsonNode *
import_answer(ClawtDaemon *self, JsonNode *request, ImportJob *job)
{
    g_autoptr(GTask) task = NULL;

    if (self->importing == NULL)
        self->importing = g_hash_table_new_full(g_str_hash, g_str_equal,
                                                g_free, NULL);
    g_hash_table_add(self->importing, g_strdup(job->agent_id));

    if (self->ipc_server == NULL ||
        !clawt_ipc_server_can_defer(self->ipc_server)) {
        JsonNode *reply;

        import_run(job);
        reply = import_finish(self, job, request);
        import_job_free(job);
        return reply;
    }

    job->daemon = g_object_ref(self);
    job->pending = clawt_ipc_server_defer(self->ipc_server, request);

    if (self->main_context != NULL)
        g_main_context_push_thread_default(self->main_context);
    task = g_task_new(NULL, NULL, on_import_done, NULL);
    if (self->main_context != NULL)
        g_main_context_pop_thread_default(self->main_context);

    g_task_set_task_data(task, job, import_job_free);
    g_task_run_in_thread(task, import_thread);
    return NULL;
}

typedef struct {
    ClawtIpcPending *pending;
    JsonNode        *request;          /* owned */
    gchar           *agent_id;
    gchar          **matrix_paths;     /* unlinked after a successful reap */
    GWeakRef         daemon;           /* for the forget's config check */
} AgentRemoveAnswer;

static void
agent_remove_answer_free(gpointer data)
{
    AgentRemoveAnswer *answer = data;

    if (answer->pending != NULL)
        clawt_ipc_pending_respond(
            answer->pending,
            clawt_ipc_error_new(answer->request, CLAWT_ERROR_FAILED,
                                "the daemon stopped before the agent's "
                                "files were removed"));
    g_clear_pointer(&answer->request, json_node_unref);
    g_free(answer->agent_id);
    g_strfreev(answer->matrix_paths);
    g_weak_ref_clear(&answer->daemon);
    g_free(answer);
}

static JsonNode *
agent_remove_frame(JsonNode    *request,
                   const gchar *agent_id,
                   const gchar *computer_detail,
                   const gchar *files_detail,
                   gboolean     linked_workspace)
{
    g_autoptr(JsonBuilder) builder = json_builder_new();

    json_builder_begin_object(builder);
    json_builder_set_member_name(builder, "id");
    json_builder_add_string_value(builder, agent_id);

    if (computer_detail != NULL) {
        json_builder_set_member_name(builder, "computer");
        json_builder_add_string_value(builder, computer_detail);
    }

    if (files_detail != NULL) {
        json_builder_set_member_name(builder, "files");
        json_builder_add_string_value(builder, files_detail);
    }

    if (linked_workspace) {
        json_builder_set_member_name(builder, "linked_workspace");
        json_builder_add_boolean_value(builder, TRUE);
    }

    json_builder_end_object(builder);
    return clawt_ipc_response_new(request, json_builder_get_root(builder));
}

static void
on_agent_files_purged(gboolean      ok,
                      gboolean      was_linked,
                      const GError *error,
                      gpointer      data)
{
    AgentRemoveAnswer *answer = data;
    const gchar *files;

    if (ok)
        files = "removed";
    else if (error != NULL && error->message != NULL)
        files = error->message;
    else
        files = "not removed";

    /*
     * The Matrix token paths of a reaped helper. A failed reap leaves
     * the agent, so the tokens stay.
     */
    if (ok) {
        g_autoptr(ClawtDaemon) self = g_weak_ref_get(&answer->daemon);

        if (self != NULL)
            clawt_daemon_matrix_forget_async(
                self, (const gchar *const *)answer->matrix_paths);
    }

    clawt_ipc_pending_respond(
        g_steal_pointer(&answer->pending),
        agent_remove_frame(answer->request, answer->agent_id, NULL, files,
                           was_linked));
}

/*
 * One agent.remove, from the config entry gone to its answer.
 *
 * Nothing is destroyed until the save that takes the agent out of the
 * file has landed: the file may have been edited by hand meanwhile, and
 * then the save is refused and the agent stays (VENTURE #1001, #1002).
 * It used to be stopped, and its container and files deleted, first.
 */
typedef struct {
    ClawtDaemon     *daemon;           /* owned */
    ClawtIpcPending *pending;          /* NULL in-process */
    JsonNode        *request;          /* owned */
    JsonNode        *reply;            /* settled before remove returned */
    gchar           *agent_id;
    ClawtComputer   *computer;         /* owned: to destroy, or NULL */
    gchar           *computer_detail;
    ClawtAgentPurge *purge;            /* its files, or NULL */
    gchar           *files_detail;
    gboolean         linked_workspace;
    gchar          **matrix_paths;
} AgentRemoval;

static void
agent_removal_clear(gpointer data)
{
    AgentRemoval *removal = data;

    if (removal->purge != NULL)
        clawt_daemon_agent_purge_cancel(removal->daemon, removal->purge);
    if (removal->pending != NULL)
        clawt_ipc_pending_respond(
            removal->pending,
            clawt_ipc_error_new(removal->request, CLAWT_ERROR_FAILED,
                                "the daemon stopped before the agent was "
                                "removed"));
    if (removal->daemon->removing != NULL)
        g_hash_table_remove(removal->daemon->removing, removal->agent_id);
    g_clear_pointer(&removal->request, json_node_unref);
    g_clear_pointer(&removal->reply, json_node_unref);
    g_clear_object(&removal->computer);
    g_free(removal->agent_id);
    g_free(removal->computer_detail);
    g_free(removal->files_detail);
    g_strfreev(removal->matrix_paths);
    g_clear_object(&removal->daemon);
}

static void
agent_removal_release(gpointer data)
{
    g_rc_box_release_full(data, agent_removal_clear);
}

/* Over: the id is free again, and whoever asked is answered. */
static void
agent_removal_answer(AgentRemoval *removal)
{
    JsonNode *reply = agent_remove_frame(
        removal->request, removal->agent_id, removal->computer_detail,
        removal->files_detail, removal->linked_workspace);

    if (removal->daemon->removing != NULL)
        g_hash_table_remove(removal->daemon->removing, removal->agent_id);

    if (removal->pending != NULL)
        clawt_ipc_pending_respond(g_steal_pointer(&removal->pending), reply);
    else if (!clawt_daemon_settle_reply(removal->daemon, reply))
        removal->reply = reply;
}

static void
agent_removal_note_files(AgentRemoval *removal, gboolean ok,
                         gboolean was_linked, const GError *error)
{
    g_free(removal->files_detail);
    removal->files_detail = g_strdup(
        ok ? "removed"
           : (error != NULL && error->message != NULL) ? error->message
                                                       : "not removed");
    removal->linked_workspace = was_linked;
}

static void
on_removal_purged(gboolean ok, gboolean was_linked, const GError *error,
                  gpointer data)
{
    AgentRemoval *removal = data;

    clawt_daemon_teardown_files_done(removal->daemon, removal->agent_id);
    agent_removal_note_files(removal, ok, was_linked, error);
    agent_removal_answer(removal);
}

/* The files, after the machine that may have had them mounted. */
static void
agent_removal_files(AgentRemoval *removal)
{
    ClawtAgentPurge *purge = g_steal_pointer(&removal->purge);

    if (purge == NULL) {
        agent_removal_answer(removal);
        return;
    }

    /*
     * Over a connection the reply waits until the trees are gone, so
     * `files: removed` is not sent first.  In-process there is nobody to
     * answer later, and the caller checks the directory when this
     * returns, so the removal is waited for here.
     */
    if (removal->pending != NULL) {
        clawt_daemon_agent_purge_finish_then(
            removal->daemon, purge, on_removal_purged,
            g_rc_box_acquire(removal), agent_removal_release);
        return;
    }

    {
        g_autoptr(GError) error = NULL;
        gboolean linked = FALSE;
        gboolean ok = clawt_daemon_agent_purge_finish(removal->daemon, purge,
                                                      &linked, &error);

        on_removal_purged(ok, linked, error, removal);
    }
}

static void
on_removal_computer_down(ClawtDaemon *self, const GError *error,
                         gpointer data)
{
    AgentRemoval *removal = data;

    clawt_daemon_teardown_computer_done(self, removal->agent_id, error);

    /*
     * Reported, not fatal.  The agent is gone, and failing its removal
     * because its container had already been deleted by hand would be
     * absurd.
     */
    g_free(removal->computer_detail);
    removal->computer_detail = g_strdup(error != NULL ? error->message
                                                      : "removed");
    if (error != NULL)
        g_warning("agent %s: computer not removed: %s", removal->agent_id,
                  error->message);

    agent_removal_files(removal);
}

static void
on_removal_saved(ClawtDaemon *self, const GError *refused, gpointer data)
{
    AgentRemoval *removal = data;

    if (refused != NULL) {
        g_autoptr(GError) error = NULL;

        /*
         * The agent stays, exactly as it was -- it was never stopped --
         * and memory goes back to what the file says.
         */
        clawt_daemon_agent_purge_cancel(self,
                                        g_steal_pointer(&removal->purge));
        clawt_daemon_teardown_forget(self, removal->agent_id);
        g_hash_table_remove(self->removing, removal->agent_id);

        if (!clawt_daemon_reload(self, &error))
            g_warning("config: reload after a refused save failed: %s",
                      error->message);

        /* In-process the refusal is the request's answer already. */
        if (removal->pending != NULL)
            clawt_ipc_pending_respond(
                g_steal_pointer(&removal->pending),
                clawt_ipc_error_new(removal->request, refused->code,
                                    refused->message));
        return;
    }

    /*
     * Even when remove_files is false. A per-agent Matrix token left
     * behind is renewed by the sidecar. The shared integration file is
     * not in this list.
     */
    clawt_daemon_matrix_forget_async(
        self, (const gchar *const *)removal->matrix_paths);

    clawt_daemon_stop_agent_for_good(self, removal->agent_id, FALSE,
                                     "the agent handling this was removed");

    /* A start still on its way brings no machine up behind this. */
    if (removal->computer != NULL)
        clawt_daemon_starts_teardown(self, removal->agent_id);

    /*
     * The screen goes with the agent.
     *
     * A watch is a timer holding a reference to a computer, and a lease
     * outlives every client on purpose -- so an agent removed while
     * somebody was watching it would leave both behind, grabbing a
     * machine that no longer belongs to anybody.
     */
    clawt_observer_drop_agent(self->observer, removal->agent_id);
    clawt_takeover_clear_agent(self->takeover, removal->agent_id);

    /* agent.removed: on_agent_removed_announce(), for every removal */
    clawt_agent_manager_load(self->agents, NULL);

    /* its helpers are the chief's now, with a notice, not reaped */
    clawt_daemon_ephemeral_reparent(self, removal->agent_id);

    if (removal->computer == NULL) {
        agent_removal_files(removal);
        return;
    }

    /*
     * Podman and libvirt answer when they answer, so over a connection
     * the machine goes on a worker and every other client is served
     * meanwhile (VENTURE #1001).
     */
    if (removal->pending != NULL) {
        clawt_daemon_computer_down_then(
            self, removal->agent_id, removal->computer, TRUE,
            on_removal_computer_down,
            g_rc_box_acquire(removal), agent_removal_release);
        return;
    }

    {
        g_autoptr(GError) error = NULL;

        if (!clawt_computer_teardown(removal->computer, &error) &&
            error == NULL)
            g_set_error_literal(&error, CLAWT_ERROR, CLAWT_ERROR_FAILED,
                                "could not be removed");
        on_removal_computer_down(self, error, removal);
    }
}

/* agent.remove of an agent the file has. */
static JsonNode *
agent_remove(ClawtDaemon *self, JsonNode *request, const gchar *agent_id,
             gboolean with_computer, gboolean with_files)
{
    ClawtAgentConfig *config = clawt_config_get_agent(self->config, agent_id);
    const gchar *shared;
    AgentRemoval *removal;
    JsonNode *reply;
    g_autoptr(GError) error = NULL;

    if (config == NULL)
        return clawt_ipc_error_new(request, CLAWT_ERROR_NOT_FOUND,
                                   "no such agent");

    /* Being renamed: which id has its files is not settled. */
    if (clawt_daemon_id_refusal(self, agent_id, &error))
        return clawt_ipc_error_new(request, error->code, error->message);

    removal = g_rc_box_new0(AgentRemoval);
    removal->daemon = g_object_ref(self);
    removal->request = json_node_ref(request);
    removal->agent_id = g_strdup(agent_id);
    removal->matrix_paths = clawt_daemon_matrix_agent_token_paths(self,
                                                                  agent_id);

    /*
     * The container or VM goes with the agent only when asked, because
     * it may hold work that was never anywhere else.  Looked up now: it
     * is built from the config entry, and afterwards there is nothing
     * left to build it from.
     *
     * Never a shared machine: it belongs to the computers: entry, and
     * the other agents on it are still using it.  Said in the reply
     * rather than done quietly or refused -- the agent is still removed,
     * its machine stays.
     */
    shared = clawt_daemon_shared_computer_id(self, agent_id);
    if (with_computer && shared != NULL)
        removal->computer_detail = g_strdup_printf(
            "kept: it is the shared computer '%s'; remove it from computers: "
            "and rebuild to delete it", shared);
    else if (with_computer)
        removal->computer = clawt_daemon_agent_own_computer(self, agent_id);

    /*
     * Paths off the config entry before it goes, and the render skip
     * with them.  The trees themselves wait until the agent has been
     * dropped, so the mailbox close is already queued ahead of the
     * removal (VENTURE #465).
     *
     * Without remove_files the agent's state directory -- its mailbox,
     * its transcripts, its rendered config -- is left on disk.  Removing
     * an agent from the fleet is reversible; deleting its history is
     * not, so it is asked for rather than assumed.
     */
    if (with_files) {
        g_autoptr(GError) purge_error = NULL;

        removal->purge = clawt_daemon_agent_purge_begin(self, config,
                                                        &purge_error);
        if (removal->purge == NULL)
            removal->files_detail = g_strdup(
                purge_error != NULL ? purge_error->message : "not removed");
    }

    /*
     * Before the entry goes, which is all that points at either: a daemon
     * that stops in between finishes from this (VENTURE #1014).
     */
    if (!clawt_daemon_teardown_record(self, config, removal->computer,
                                      removal->purge != NULL, &error)) {
        reply = clawt_ipc_error_new(request, error->code, error->message);
        agent_removal_release(removal);
        return reply;
    }

    /* The id is not free until its machine and its files have gone. */
    if (self->removing == NULL)
        self->removing = g_hash_table_new_full(g_str_hash, g_str_equal,
                                               g_free, NULL);
    g_hash_table_add(self->removing, g_strdup(agent_id));

    clawt_config_remove_agent(self->config, agent_id);

    if (!clawt_config_save(self->config, &error)) {
        g_autoptr(GError) reload_error = NULL;

        if (!clawt_daemon_reload(self, &reload_error))
            g_warning("config: reload after a refused save failed: %s",
                      reload_error->message);
        clawt_daemon_teardown_forget(self, agent_id);
        reply = clawt_ipc_error_new(request, error->code, error->message);
        agent_removal_release(removal);
        return reply;
    }

    if (self->ipc_server != NULL &&
        clawt_ipc_server_can_defer(self->ipc_server))
        removal->pending = clawt_ipc_server_defer(self->ipc_server, request);

    if (removal->pending != NULL) {
        clawt_daemon_after_save(self, on_removal_saved, removal,
                                agent_removal_release);
        return NULL;
    }

    clawt_daemon_after_save(self, on_removal_saved,
                            g_rc_box_acquire(removal), agent_removal_release);

    /* Answered already outside a request; else as the saves settle. */
    reply = g_steal_pointer(&removal->reply);
    if (reply == NULL)
        reply = agent_remove_frame(request, agent_id, NULL, NULL, FALSE);
    agent_removal_release(removal);
    return reply;
}

/*
 * Where a forgotten directory goes: the first free name ending in
 * `.discarded`, which agent.discover leaves out.  The plain one may be
 * taken by an earlier agent of the same name, and rename() then refuses.
 */
static gchar *
discarded_path(const gchar *path)
{
    gchar *aside = g_strconcat(path, ".discarded", NULL);
    guint n;

    for (n = 2; g_file_test(aside, G_FILE_TEST_EXISTS) ||
                g_file_test(aside, G_FILE_TEST_IS_SYMLINK); n++) {
        g_free(aside);
        aside = g_strdup_printf("%s.%u.discarded", path, n);
    }

    return aside;
}

JsonNode *
clawt_daemon_handle_agent(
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

    if (g_strcmp0(kind, "agent.rename") == 0)
        return clawt_daemon_agent_rename(self, request, payload);

    /* ── agents ── */
    if (g_strcmp0(kind, "agent.list") == 0) {
        GPtrArray *agents = clawt_agent_manager_list(self->agents);
        guint i;

        json_builder_begin_object(builder);
        json_builder_set_member_name(builder, "agents");
        json_builder_begin_array(builder);

        {
            /*
             * Sorted here rather than in the manager, which keeps the
             * fleet in the order the file has it -- that order is what a
             * tie falls back to, so it has to survive.
             */
            g_autoptr(GPtrArray) ordered = g_ptr_array_new();

            for (i = 0; i < agents->len; i++)
                g_ptr_array_add(ordered, g_ptr_array_index(agents, i));

            {
                g_autoptr(GPtrArray) teams =
                    clawt_config_get_teams(self->config);

                g_ptr_array_sort_with_data(ordered,
                                           clawt_daemon_compare_by_order,
                                           teams);
            }

            for (i = 0; i < ordered->len; i++)
                clawt_daemon_add_agent_object(self, builder,
                                              g_ptr_array_index(ordered, i));
        }

        /* Configured Grok bots, with no start or stop. */
        clawt_daemon_grok_append_externals(self, builder);

        json_builder_end_array(builder);

        /*
         * Linked fleets and the agents each lets this one see
         * (docs/federation.org): grouped and ordered here, so every
         * client draws the same sections from one reply.
         */
        json_builder_set_member_name(builder, "fleets");
        json_builder_add_value(builder, clawt_daemon_federation_fleets(self));

        /*
         * The chief of staff as the daemon resolves it -- an agent's own
         * flag, or `orchestration.chief_of_staff` -- because the second
         * is on no agent's entry, and a client choosing "the chief"
         * from the entries alone missed a fleet that names it in one
         * place (Point and Chat, clawt_point_resolve_target()).
         */
        {
            ClawtAgent *chief =
                clawt_agent_manager_get_chief_of_staff(self->agents);

            json_builder_set_member_name(builder, "chief_of_staff");
            if (chief != NULL)
                json_builder_add_string_value(builder,
                                              clawt_agent_get_id(chief));
            else
                json_builder_add_null_value(builder);
        }
        json_builder_end_object(builder);

        return clawt_ipc_response_new(request, json_builder_get_root(builder));
    }

    if (g_strcmp0(kind, "agent.show") == 0) {
        const gchar *agent_id = clawt_ipc_payload_string(payload, "agent");
        ClawtAgent *agent = (agent_id != NULL)
                            ? clawt_agent_manager_get(self->agents, agent_id)
                            : NULL;
        ClawtComputer *computer;

        if (agent == NULL) {
            if (clawt_daemon_grok_is_external(self, agent_id)) {
                json_builder_begin_object(builder);
                json_builder_set_member_name(builder, "agent");
                clawt_daemon_grok_describe(self, builder, agent_id);
                json_builder_end_object(builder);

                return clawt_ipc_response_new(request,
                                              json_builder_get_root(builder));
            }

            return clawt_ipc_error_new(request, CLAWT_ERROR_NOT_FOUND,
                                       "no such agent");
        }

        json_builder_begin_object(builder);
        json_builder_set_member_name(builder, "agent");
        clawt_daemon_add_agent_object(self, builder, agent);

        /*
         * Every settable key, so a client can build an editor from the
         * schema instead of from a list of its own. The GTK inspector
         * predates this and names its rows by hand, which is why a
         * setting added to the schema shows up there only when somebody
         * remembers to add a row for it.
         */
        clawt_daemon_add_agent_settings(builder, agent);

        /*
         * Where it may connect, what the gate has refused it, and which
         * of its keys the broker holds -- the view's "egress: gated (3
         * refused today)" and the list under it.
         */
        clawt_daemon_egress_add_status(self, builder, agent);

        computer = clawt_agent_get_computer(agent);

        if (computer != NULL) {
            g_autofree gchar *described =
                clawt_agent_describe_computer(agent);

            json_builder_set_member_name(builder, "computer_detail");
            json_builder_add_string_value(builder, described);
        }

        /*
         * What the persona costs, and where the cost is.
         *
         * Always reported, so a client never has to decide whether to
         * ask; `verdict` is what decides whether there is anything to
         * *say*, and it is absent below the threshold.  A byte count on
         * every agent is noise, and noise is what stops the one that
         * matters from being read.
         */
        if (self->ipc_server != NULL &&
            clawt_ipc_server_can_defer(self->ipc_server)) {
            JsonNode *reply;

            /*
             * Measured on a thread and added to the reply there
             * (VENTURE #416): it reads every identity file, and this is
             * the daemon's context answering a client's click.
             */
            json_builder_end_object(builder);
            reply = clawt_ipc_response_new(request,
                                           json_builder_get_root(builder));
            measure_identity_into_reply(self, request, reply,
                                        clawt_agent_get_config(agent));
            return NULL;
        }

        {
            g_autoptr(ClawtIdentitySize) size =
                clawt_workspace_measure_identity(clawt_agent_get_config(agent));

            add_identity(builder, size);
        }

        json_builder_end_object(builder);

        return clawt_ipc_response_new(request, json_builder_get_root(builder));
    }

    if (g_strcmp0(kind, "agent.start") == 0) {
        const gchar *agent_id = clawt_ipc_payload_string(payload, "agent");
        g_autofree gchar *external = NULL;

        if (clawt_daemon_grok_is_external(self, agent_id)) {
            external = g_strdup_printf(
                "%s is an external bot; it has no start or stop", agent_id);
            return clawt_ipc_error_new(request, CLAWT_ERROR_NOT_SUPPORTED,
                                       external);
        }

        /* Answered once it is up, without holding the loop (#358). */
        return clawt_daemon_start_agent_answering(self, request, agent_id,
                                                  NULL);
    }

    if (g_strcmp0(kind, "agent.stop") == 0) {
        const gchar *agent_id = clawt_ipc_payload_string(payload, "agent");
        g_autofree gchar *external = NULL;

        if (clawt_daemon_grok_is_external(self, agent_id)) {
            external = g_strdup_printf(
                "%s is an external bot; it has no start or stop", agent_id);
            return clawt_ipc_error_new(request, CLAWT_ERROR_NOT_SUPPORTED,
                                       external);
        }

        if (!clawt_daemon_agent_known(self, agent_id, &error))
            return clawt_ipc_error_new(request, error->code, error->message);

        /*
         * A stop somebody asked for is not a crash: the turn it cuts
         * ends as interrupted and is never rerun behind their back.
         * Before the stop, since the stop's own state change is what
         * would otherwise read the records as a restart's.  A restart
         * (agent.restart) is the other kind and reruns as usual.
         */
        clawt_daemon_turns_abandon(self, agent_id,
                                   "its operator stopped it");

        return clawt_daemon_stop_agent_answering(self, request, agent_id,
                                                 FALSE);
    }

    if (g_strcmp0(kind, "agent.interrupt") == 0) {
        const gchar *agent_id = clawt_ipc_payload_string(payload, "agent");
        g_autofree gchar *external = NULL;
        guint killed = 0;

        if (clawt_daemon_grok_is_external(self, agent_id)) {
            external = g_strdup_printf(
                "%s is an external bot; it has no start or stop", agent_id);
            return clawt_ipc_error_new(request, CLAWT_ERROR_NOT_SUPPORTED,
                                       external);
        }

        if (!clawt_daemon_interrupt_agent(self, agent_id, &killed, &error))
            return clawt_ipc_error_new(request, error->code, error->message);

        json_builder_begin_object(builder);
        json_builder_set_member_name(builder, "interrupted");
        json_builder_add_boolean_value(builder, TRUE);

        /*
         * The count, because zero and several mean different things to
         * whoever pressed the button: nothing was running, or that much
         * was. A bare "done" reads the same either way, and the client
         * has to say which.
         */
        json_builder_set_member_name(builder, "killed");
        json_builder_add_int_value(builder, (gint64)killed);
        json_builder_end_object(builder);

        return clawt_ipc_response_new(request, json_builder_get_root(builder));
    }

    if (g_strcmp0(kind, "agent.restart") == 0) {
        const gchar *agent_id = clawt_ipc_payload_string(payload, "agent");
        g_autofree gchar *external = NULL;

        if (clawt_daemon_grok_is_external(self, agent_id)) {
            external = g_strdup_printf(
                "%s is an external bot; it has no start or stop", agent_id);
            return clawt_ipc_error_new(request, CLAWT_ERROR_NOT_SUPPORTED,
                                       external);
        }

        /*
         * The machine goes down with it and comes back up with the
         * start -- answered once it has, without holding the loop while
         * the agent's files are written or its computer comes up
         * (VENTURE #358).
         */
        return clawt_daemon_stop_agent_answering(self, request, agent_id,
                                                 TRUE);
    }

    /*
     * Reading and writing one workspace file.
     *
     * The GTK client opens these in $EDITOR, which is a local program on
     * the machine a person is sitting at -- so a client reached over the
     * network has no way to offer the same thing without a wire path.
     * These are that path, and nothing else uses them.
     *
     * The name goes through clawt_workspace_file_path(), which refuses
     * anything containing a separator or "..": this is reached from an
     * IPC request, and a client that could name "../../secrets" would be
     * reading another agent's credentials.
     */
    if (g_strcmp0(kind, "agent.file_read") == 0 ||
        g_strcmp0(kind, "agent.file_write") == 0) {
        const gchar *agent_id = clawt_ipc_payload_string(payload, "agent");
        const gchar *name = clawt_ipc_payload_string(payload, "name");
        ClawtAgentConfig *config = (agent_id != NULL)
            ? clawt_config_get_agent(self->config, agent_id) : NULL;
        g_autofree gchar *path = NULL;

        if (config == NULL)
            return clawt_ipc_error_new(request, CLAWT_ERROR_NOT_FOUND,
                                       "no such agent");

        if (name == NULL)
            return clawt_ipc_error_new(request, CLAWT_ERROR_INVALID_ARGUMENT,
                                       "name is required");

        path = clawt_workspace_file_path(config, name);

        if (path == NULL)
            return clawt_ipc_error_new(
                request, CLAWT_ERROR_INVALID_ARGUMENT,
                "that is not a plain file name inside the workspace");

        if (g_strcmp0(kind, "agent.file_write") == 0) {
            const gchar *content = clawt_ipc_payload_string(payload,
                                                            "content");

            if (content == NULL)
                return clawt_ipc_error_new(request,
                                           CLAWT_ERROR_INVALID_ARGUMENT,
                                           "content is required");

            /*
             * Through the render queue like every other write to these
             * files (VENTURE #358): off the loop, and in order with the
             * regions clawtilla splices into the same file, so neither
             * write can lose the other.
             */
            {
                ClawtFilePlan *plan = clawt_file_plan_new(agent_id);
                FileWriteAnswer *answer = g_new0(FileWriteAnswer, 1);

                clawt_file_plan_begin_group(plan,
                                            CLAWT_FILE_PLAN_REPORT_RETURN,
                                            NULL);
                clawt_workspace_plan_roots(config, plan);
                clawt_file_plan_write(plan, path, content, 0600, FALSE, 0);

                answer->request = json_node_ref(request);
                answer->agent_id = g_strdup(agent_id);
                answer->name = g_strdup(name);
                answer->path = g_strdup(path);
                answer->bytes = (gint64)strlen(content);

                if (self->ipc_server != NULL &&
                    clawt_ipc_server_can_defer(self->ipc_server)) {
                    answer->pending = clawt_ipc_server_defer(
                        self->ipc_server, request);
                    clawt_daemon_render_enqueue(self, plan,
                                                on_file_written, answer,
                                                file_write_answer_free);
                    return NULL;
                }

                /* In-process: nobody to answer later; written here. */
                clawt_daemon_render_run_now(self, plan, on_file_written,
                                            answer, NULL);
                {
                    JsonNode *reply = g_steal_pointer(&answer->reply);

                    file_write_answer_free(answer);
                    return reply;
                }
            }
        }

        if (self->ipc_server != NULL &&
            clawt_ipc_server_can_defer(self->ipc_server)) {
            read_file_into_reply(self, request, config, name, path);
            return NULL;
        }

        {
            g_autofree gchar *workspace =
                clawt_agent_config_get_workspace(config);
            g_autofree gchar *content = NULL;

            /*
             * A file that is not there yet is empty rather than an
             * error. The standard set is scaffolded at first start, so
             * asking for one before then is an ordinary thing to do --
             * and an editor that refused to open a file it is about to
             * create would be a strange editor.
             */
            content = read_workspace_file(
                workspace, path, clawt_agent_config_follows_links(config),
                &error);
            if (content == NULL)
                return clawt_ipc_error_new(request, error->code,
                                           error->message);

            json_builder_begin_object(builder);
            json_builder_set_member_name(builder, "name");
            json_builder_add_string_value(builder, name);
            json_builder_set_member_name(builder, "path");
            json_builder_add_string_value(builder, path);
            json_builder_set_member_name(builder, "content");
            json_builder_add_string_value(builder, content);
            json_builder_end_object(builder);

            return clawt_ipc_response_new(request,
                                          json_builder_get_root(builder));
        }
    }

    if (g_strcmp0(kind, "agent.avatar") == 0) {
        const gchar *agent_id = clawt_ipc_payload_string(payload, "agent");
        ClawtAgentConfig *config = (agent_id != NULL)
            ? clawt_config_get_agent(self->config, agent_id) : NULL;
        AvatarJob *job;

        /*
         * Bytes, never a path -- attachment.get already wrote down why:
         * a client may be on another machine entirely, so a filename
         * would work on this host and show nothing anywhere else, which
         * reads as a broken image rather than as an unsupported setup.
         */
        if (config == NULL)
            return clawt_ipc_error_new(request, CLAWT_ERROR_NOT_FOUND,
                                       "no such agent");

        job = g_new0(AvatarJob, 1);
        job->op = AVATAR_READ;
        job->agent_id = g_strdup(agent_id);
        job->follow = clawt_agent_config_follows_links(config);
        job->workspace = clawt_agent_config_get_workspace(config);

        if (job->workspace == NULL) {
            avatar_job_free(job);
            return clawt_ipc_error_new(request, CLAWT_ERROR_NOT_FOUND,
                                       "this agent has no workspace");
        }

        job->configured = g_strdup(
            clawt_agent_config_get_string(config, "avatar"));
        job->max_bytes = clawt_config_get_int(self->config,
                                              "defaults.avatar_max_bytes");

        /* the read on a pool thread when the answer can wait for it */
        return avatar_answer(self, request, job);
    }

    if (g_strcmp0(kind, "agent.avatar_set") == 0) {
        const gchar *agent_id = clawt_ipc_payload_string(payload, "agent");
        const gchar *encoded = clawt_ipc_payload_string(payload, "data");
        ClawtAgentConfig *config = (agent_id != NULL)
            ? clawt_config_get_agent(self->config, agent_id) : NULL;
        g_autofree gchar *workspace = NULL;
        g_autofree guchar *bytes = NULL;
        gsize length = 0;
        gint64 max_bytes;
        AvatarJob *job;

        /*
         * Bytes and never a path -- deliberately.  A "path" parameter
         * here would let a client ask the daemon to read any file it
         * likes off its own disk and hand the bytes back as this
         * agent's face; there is no such parameter to read, so there is
         * nothing for a future edit to wire up by accident.
         */
        if (config == NULL)
            return clawt_ipc_error_new(request, CLAWT_ERROR_NOT_FOUND,
                                       "no such agent");

        if (encoded == NULL)
            return clawt_ipc_error_new(request, CLAWT_ERROR_INVALID_ARGUMENT,
                                       "data is required");

        workspace = clawt_agent_config_get_workspace(config);

        if (workspace == NULL)
            return clawt_ipc_error_new(request, CLAWT_ERROR_NOT_FOUND,
                                       "this agent has no workspace");

        bytes = g_base64_decode(encoded, &length);

        if (bytes == NULL || length == 0)
            return clawt_ipc_error_new(request, CLAWT_ERROR_INVALID_ARGUMENT,
                                       "the picture is empty");

        max_bytes = clawt_config_get_int(self->config,
                                         "defaults.avatar_max_bytes");

        if (max_bytes > 0 && (gint64)length > max_bytes) {
            g_autofree gchar *message = g_strdup_printf(
                "that picture is %" G_GSIZE_FORMAT " bytes, over "
                "defaults.avatar_max_bytes (%" G_GINT64_FORMAT ")",
                length, max_bytes);

            return clawt_ipc_error_new(request, CLAWT_ERROR_INVALID_ARGUMENT,
                                       message);
        }

        /*
         * Copied into the workspace rather than referenced: a path into
         * somebody's ~/Pictures breaks the moment the fleet is reached
         * from a laptop, and this directory is what a client actually
         * has to draw from wherever it is.
         *
         * agents.avatar is left alone (and normally unset): the picture
         * then lives at the auto-detected name, so the zero-config path
         * keeps resolving to it without clawtilla.yaml being touched.
         * agent.changed goes out once it is written.
         */
        job = g_new0(AvatarJob, 1);
        job->op = AVATAR_WRITE;
        job->agent_id = g_strdup(agent_id);
        job->configured = g_strdup(
            clawt_agent_config_get_string(config, "avatar"));
        job->workspace = g_steal_pointer(&workspace);
        job->bytes = g_steal_pointer(&bytes);
        job->length = length;
        return avatar_answer(self, request, job);
    }

    if (g_strcmp0(kind, "agent.avatar_clear") == 0) {
        const gchar *agent_id = clawt_ipc_payload_string(payload, "agent");
        ClawtAgentConfig *config = (agent_id != NULL)
            ? clawt_config_get_agent(self->config, agent_id) : NULL;
        AvatarJob *job;

        if (config == NULL)
            return clawt_ipc_error_new(request, CLAWT_ERROR_NOT_FOUND,
                                       "no such agent");

        job = g_new0(AvatarJob, 1);
        job->op = AVATAR_CLEAR;
        job->agent_id = g_strdup(agent_id);
        job->configured = g_strdup(
            clawt_agent_config_get_string(config, "avatar"));
        job->workspace = clawt_agent_config_get_workspace(config);

        if (job->workspace == NULL) {
            avatar_job_free(job);
            return clawt_ipc_error_new(request, CLAWT_ERROR_NOT_FOUND,
                                       "this agent has no workspace");
        }

        return avatar_answer(self, request, job);
    }

    if (g_strcmp0(kind, "agent.files") == 0) {
        const gchar *agent_id = clawt_ipc_payload_string(payload, "agent");
        ClawtAgent *agent = (agent_id != NULL)
                            ? clawt_agent_manager_get(self->agents, agent_id)
                            : NULL;
        ClawtAgentConfig *agent_config;
        g_autoptr(ClawtFilePlan) plan = NULL;
        const ClawtWorkspaceFile *files;
        guint n_files = 0;
        guint i;
        AgentFilesAnswer *answer;

        if (agent == NULL)
            return clawt_ipc_error_new(request, CLAWT_ERROR_NOT_FOUND,
                                       "no such agent");

        agent_config = clawt_agent_get_config(agent);
        plan = clawt_file_plan_new(agent_id);

        /* A failure is this request's error, as it always was. */
        clawt_file_plan_begin_group(plan, CLAWT_FILE_PLAN_REPORT_RETURN,
                                    NULL);

        /*
         * Scaffolded on the way out, so `agent edit` works on an agent
         * that has never been started.  Nothing is overwritten.
         */
        if (!clawt_workspace_plan_scaffold(agent_config, NULL, plan, &error))
            return clawt_ipc_error_new(request, error->code, error->message);

        /*
         * .mcp.json too, so `agent edit <id> .mcp.json` opens a real
         * file on an agent that has never been started.  Not the full
         * render, which writes credentials; this one's secrets (an `mcp`
         * integration's env) are resolved by the render worker, which
         * writes the file (VENTURE #358) -- never on the main context.
         */
        {
            g_autofree gchar *state_dir = clawt_config_agent_state_dir(
                self->config, clawt_agent_config_get_id(agent_config));
            /* The agent's own socket, as the full render writes it. */
            g_autofree gchar *socket_path = clawt_config_agent_socket_path(
                self->config, clawt_agent_config_get_id(agent_config));

            if (!clawt_workspace_plan_mcp_config(self->config, agent_config,
                                                 socket_path, state_dir,
                                                 plan, &error))
                return clawt_ipc_error_new(request, error->code,
                                           error->message);
        }

        /* And whether each file is there, asked once the writes are done. */
        clawt_file_plan_begin_group(plan, CLAWT_FILE_PLAN_REPORT_WARN, NULL);
        files = clawt_workspace_files(&n_files);

        for (i = 0; i < n_files; i++) {
            g_autofree gchar *path =
                clawt_workspace_file_path(agent_config, files[i].name);

            if (path != NULL)
                clawt_file_plan_probe(plan, path);
        }

        answer = g_new0(AgentFilesAnswer, 1);
        answer->request = json_node_ref(request);
        answer->config = g_object_ref(self->config);
        answer->agent_id = g_strdup(agent_id);

        /*
         * Answered when the worker has written them.  In-process there is
         * nobody to answer later, so the plan is applied here instead.
         */
        if (self->ipc_server != NULL &&
            clawt_ipc_server_can_defer(self->ipc_server)) {
            answer->pending = clawt_ipc_server_defer(self->ipc_server,
                                                     request);
            clawt_daemon_render_enqueue(self, g_steal_pointer(&plan),
                                        on_agent_files_rendered, answer,
                                        agent_files_answer_free);
            return NULL;
        }

        clawt_daemon_render_run_now(self, g_steal_pointer(&plan),
                                    on_agent_files_rendered, answer, NULL);
        {
            JsonNode *reply = g_steal_pointer(&answer->reply);

            agent_files_answer_free(answer);
            return reply;
        }
    }

    if (g_strcmp0(kind, "agent.logs") == 0) {
        const gchar *agent_id = clawt_ipc_payload_string(payload, "agent");
        ClawtAgent *agent = (agent_id != NULL)
                            ? clawt_agent_manager_get(self->agents, agent_id)
                            : NULL;
        ClawtAgentRuntime *runtime;
        g_auto(GStrv) lines = NULL;
        gsize i;

        if (agent == NULL)
            return clawt_ipc_error_new(request, CLAWT_ERROR_NOT_FOUND,
                                       "no such agent");

        runtime = clawt_agent_get_runtime(agent);

        json_builder_begin_object(builder);
        json_builder_set_member_name(builder, "lines");
        json_builder_begin_array(builder);

        if (runtime != NULL) {
            lines = clawt_agent_runtime_get_log_tail(
                runtime,
                (guint)clawt_ipc_payload_int(payload, "limit", 200));

            for (i = 0; lines != NULL && lines[i] != NULL; i++)
                json_builder_add_string_value(builder, lines[i]);
        }

        json_builder_end_array(builder);
        json_builder_end_object(builder);

        return clawt_ipc_response_new(request, json_builder_get_root(builder));
    }

    if (g_strcmp0(kind, "agent.reset") == 0) {
        const gchar *agent_id = clawt_ipc_payload_string(payload, "agent");
        ClawtAgent *agent = (agent_id != NULL)
                            ? clawt_agent_manager_get(self->agents, agent_id)
                            : NULL;
        g_autofree gchar *state_dir = NULL;
        gboolean was_running;

        if (agent == NULL)
            return clawt_ipc_error_new(request, CLAWT_ERROR_NOT_FOUND,
                                       "no such agent");

        /*
         * Stopped first, and not only to be tidy: the agent holds its
         * own session files and its own sqlite connection open, and
         * clearing either underneath a running process is how you get a
         * half-reset session that resumes anyway.  Whatever its state
         * says: a start on its way leaves it STOPPED, and would come up
         * on the sessions being cleared (VENTURE #1001).
         */
        was_running = clawt_daemon_stop_agent(self, agent_id, FALSE);

        /* Every conversation ends here, and so do its directories (#213). */
        clawt_daemon_session_dirs_release_agent(self, agent_id);

        state_dir = clawt_config_agent_state_dir(self->config, agent_id);

        /*
         * The rename and the row clearing are disk work: done on a worker
         * thread (VENTURE #244) while the request is deferred, and the
         * agent started again, and the request answered, once they are.
         * An in-process request has nobody to answer later and waits.
         */
        {
            ResetJob *job = g_new0(ResetJob, 1);
            g_autoptr(GTask) task = NULL;

            job->daemon = g_object_ref(self);
            job->agent_id = g_strdup(agent_id);
            job->sessions = g_build_filename(state_dir, "sessions", NULL);
            job->db_path = clawt_usage_database_path(state_dir);
            job->was_running = was_running;
            job->delay_ms = self->reset_delay_ms;

            if (self->ipc_server != NULL &&
                clawt_ipc_server_can_defer(self->ipc_server))
                job->pending = clawt_ipc_server_defer(self->ipc_server,
                                                      request);

            if (job->pending == NULL) {
                JsonNode *answer;

                reset_files(job);
                answer = reset_answer(job, request);
                reset_job_free(job);
                return answer;
            }

            if (self->main_context != NULL)
                g_main_context_push_thread_default(self->main_context);

            task = g_task_new(NULL, NULL, on_reset_done, job);

            if (self->main_context != NULL)
                g_main_context_pop_thread_default(self->main_context);

            g_task_set_task_data(task, job, NULL);
            g_task_run_in_thread(task, reset_thread);
            return NULL;
        }
    }

    if (g_strcmp0(kind, "agent.discover") == 0) {
        g_autofree gchar *agents_dir = NULL;
        g_autofree gchar *workspace_root = NULL;
        g_autoptr(GHashTable) seen = NULL;
        gsize d;
        static const gchar *interesting[] = {
            "config.yaml", "SOUL.org", "IDENTITY.org", "AGENTS.md", NULL
        };
        static const gchar *stored[] = { "mailbox.db", "memory.db", NULL };

        /*
         * Directories that look like agents but are not in the config.
         *
         * They accumulate: an agent removed from the config keeps its
         * state, a design that was never committed leaves a workspace,
         * and a config restored from a backup leaves everything it did
         * not mention. None of that is visible anywhere, so it just
         * sits on disk and surprises people.
         */
        agents_dir = g_build_filename(self->state_dir, "agents", NULL);
        workspace_root = clawt_config_get_path_value(
            self->config, "defaults.workspace_root");

        seen = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);

        json_builder_begin_object(builder);
        json_builder_set_member_name(builder, "found");
        json_builder_begin_array(builder);

        for (d = 0; d < 2; d++) {
            const gchar *root = (d == 0) ? agents_dir : workspace_root;
            g_autoptr(GDir) dir = NULL;
            const gchar *name;

            if (root == NULL)
                continue;

            /* One root may be inside the other; do not list twice. */
            if (d == 1 && g_strcmp0(root, agents_dir) == 0)
                continue;

            dir = g_dir_open(root, 0, NULL);

            if (dir == NULL)
                continue;

            while ((name = g_dir_read_name(dir)) != NULL) {
                g_autofree gchar *path = g_build_filename(root, name, NULL);
                GStatBuf info;
                gsize i;

                if (!g_file_test(path, G_FILE_TEST_IS_DIR))
                    continue;

                /*
                 * Already put aside once.  Listing it again would ask
                 * the same question a second time, which is the one
                 * thing "forget" was supposed to stop.
                 */
                if (g_str_has_suffix(name, ".discarded"))
                    continue;

                if (clawt_agent_manager_get(self->agents, name) != NULL)
                    continue;

                if (g_hash_table_contains(seen, name))
                    continue;

                json_builder_begin_object(builder);
                json_builder_set_member_name(builder, "id");
                json_builder_add_string_value(builder, name);
                json_builder_set_member_name(builder, "path");
                json_builder_add_string_value(builder, path);
                json_builder_set_member_name(builder, "kind");
                json_builder_add_string_value(builder,
                                              d == 0 ? "state" : "workspace");

                /*
                 * What is actually in there, so a person can tell a
                 * real agent's leftovers from an empty directory
                 * somebody made by hand.
                 */
                json_builder_set_member_name(builder, "holds");
                json_builder_begin_array(builder);

                /* Kept elsewhere since 0.105.0, or still in here. */
                for (i = 0; d == 0 && stored[i] != NULL; i++) {
                    g_autofree gchar *store = clawt_agent_store_dir(
                        self->state_dir, name);
                    g_autofree gchar *kept =
                        g_build_filename(store, stored[i], NULL);
                    g_autofree gchar *old =
                        g_build_filename(path, stored[i], NULL);

                    if (g_file_test(kept, G_FILE_TEST_EXISTS) ||
                        g_file_test(old, G_FILE_TEST_EXISTS))
                        json_builder_add_string_value(builder, stored[i]);
                }

                for (i = 0; interesting[i] != NULL; i++) {
                    g_autofree gchar *file =
                        g_build_filename(path, interesting[i], NULL);

                    if (g_file_test(file, G_FILE_TEST_EXISTS))
                        json_builder_add_string_value(builder, interesting[i]);
                }

                json_builder_end_array(builder);

                json_builder_set_member_name(builder, "modified");
                json_builder_add_int_value(
                    builder, g_stat(path, &info) == 0 ? info.st_mtime : 0);

                json_builder_end_object(builder);

                g_hash_table_add(seen, g_strdup(name));
            }
        }

        json_builder_end_array(builder);
        json_builder_end_object(builder);

        return clawt_ipc_response_new(request, json_builder_get_root(builder));
    }

    if (g_strcmp0(kind, "agent.import") == 0) {
        const gchar *agent_id = clawt_ipc_payload_string(payload, "id");
        const gchar *from = clawt_ipc_payload_string(payload, "from");
        const gchar *mode_nick = clawt_ipc_payload_string(payload, "mode");
        ImportJob *job;
        ClawtAgentConfig *probe;

        if (agent_id == NULL || from == NULL)
            return clawt_ipc_error_new(request, CLAWT_ERROR_INVALID_ARGUMENT,
                                       "id and from are both required");

        /*
         * Refused rather than quietly defaulted. An unrecognised mode
         * would otherwise become a copy, so somebody who typed `--lnik`
         * would get a fork of their workspace instead of a link to it
         * and find out only when their edits stopped reaching the agent.
         */
        if (mode_nick != NULL &&
            g_strcmp0(mode_nick,
                      clawt_import_mode_nth_nick(
                          clawt_import_mode_from_nick(mode_nick))) != 0)
            return clawt_ipc_error_new(request, CLAWT_ERROR_INVALID_ARGUMENT,
                                       "mode must be copy, link or git");

        if (clawt_agent_manager_get(self->agents, agent_id) != NULL)
            return clawt_ipc_error_new(request, CLAWT_ERROR_ALREADY_EXISTS,
                                       "there is already an agent with that "
                                       "id");

        if (clawt_daemon_id_refusal(self, agent_id, &error))
            return clawt_ipc_error_new(request, error->code, error->message);

        if (self->importing != NULL &&
            g_hash_table_contains(self->importing, agent_id))
            return clawt_ipc_error_new(request, CLAWT_ERROR_ALREADY_EXISTS,
                                       "an import of that id is already "
                                       "running");

        /*
         * Where the workspace goes, asked of the config the way the
         * agent will be: the entry is added, read and taken out again.
         * It is added for real only once the workspace is in place
         * (import_finish()), so a copy that takes minutes never leaves
         * a half-imported agent in the config for a save to write out.
         */
        probe = clawt_config_add_agent(self->config, agent_id, &error);

        if (probe == NULL)
            return clawt_ipc_error_new(request, error->code, error->message);

        job = g_new0(ImportJob, 1);
        job->agent_id = g_strdup(agent_id);
        job->source = g_strdup(from);
        job->mode = clawt_import_mode_from_nick(mode_nick);
        job->keep_git = clawt_ipc_payload_boolean(payload, "keep_git", FALSE);
        job->workspace = clawt_agent_config_get_workspace(probe);
        clawt_config_remove_agent(self->config, agent_id);

        if (job->workspace == NULL) {
            import_job_free(job);
            return clawt_ipc_error_new(request, CLAWT_ERROR_FAILED,
                                       "that agent would have no workspace");
        }

        return import_answer(self, request, job);
    }

    if (g_strcmp0(kind, "agent.forget") == 0) {
        const gchar *agent_id = clawt_ipc_payload_string(payload, "id");
        g_autofree gchar *state_path = NULL;
        g_autofree gchar *workspace_root = NULL;
        g_autofree gchar *workspace_path = NULL;

        /*
         * One directory's name and nothing else: an empty one, or ".",
         * is the directory every agent is in (VENTURE #1001).
         */
        if (agent_id == NULL || *agent_id == '\0' ||
            strchr(agent_id, '/') != NULL ||
            g_strcmp0(agent_id, ".") == 0 || g_strcmp0(agent_id, "..") == 0)
            return clawt_ipc_error_new(request, CLAWT_ERROR_INVALID_ARGUMENT,
                                       "not a plain agent id");

        if (clawt_agent_manager_get(self->agents, agent_id) != NULL)
            return clawt_ipc_error_new(
                request, CLAWT_ERROR_AGENT_STATE,
                "that agent is in the config; remove it with agent.remove");

        if (clawt_daemon_id_refusal(self, agent_id, &error))
            return clawt_ipc_error_new(request, error->code, error->message);

        state_path = g_build_filename(self->state_dir, "agents", agent_id,
                                      NULL);
        workspace_root = clawt_config_get_path_value(
            self->config, "defaults.workspace_root");

        if (workspace_root != NULL)
            workspace_path = g_build_filename(workspace_root, agent_id, NULL);

        /*
         * Moved aside rather than deleted.  This is somebody's agent --
         * its transcripts, its memories, whatever it was told about
         * them -- and "I never created this" is a thing people say
         * about directories they later want back.
         */
        {
            g_autoptr(GString) moved = g_string_new(NULL);
            g_autoptr(GString) failed = g_string_new(NULL);
            g_autofree gchar *login_path = clawt_login_private_root(
                self->config, agent_id);
            g_autofree gchar *store_path = clawt_agent_store_dir(
                self->state_dir, agent_id);
            const gchar *paths[] = { state_path, workspace_path,
                                     login_path, store_path };
            gsize i;

            for (i = 0; i < G_N_ELEMENTS(paths); i++) {
                g_autofree gchar *aside = NULL;

                if (paths[i] == NULL ||
                    !g_file_test(paths[i], G_FILE_TEST_IS_DIR))
                    continue;

                aside = discarded_path(paths[i]);

                if (g_rename(paths[i], aside) == 0) {
                    if (moved->len > 0)
                        g_string_append(moved, ", ");

                    g_string_append(moved, aside);
                } else {
                    g_string_append_printf(failed, "%s%s: %s",
                                           failed->len > 0 ? "; " : "",
                                           paths[i], g_strerror(errno));
                }
            }

            /*
             * Said, not answered as success: the listing would go on
             * offering the same directory (VENTURE #1002).
             */
            if (failed->len > 0) {
                g_autofree gchar *text = g_strdup_printf(
                    "not put aside: %s%s%s", failed->str,
                    moved->len > 0 ? " (moved: " : "",
                    moved->len > 0 ? moved->str : "");

                if (moved->len > 0) {
                    g_autofree gchar *closed = g_strconcat(text, ")", NULL);

                    return clawt_ipc_error_new(request, CLAWT_ERROR_FAILED,
                                               closed);
                }
                return clawt_ipc_error_new(request, CLAWT_ERROR_FAILED, text);
            }

            if (moved->len == 0)
                return clawt_ipc_error_new(
                    request, CLAWT_ERROR_NOT_FOUND,
                    "nothing on disk belongs to an agent of that name");

            json_builder_begin_object(builder);
            json_builder_set_member_name(builder, "moved");
            json_builder_add_string_value(builder, moved->str);
            json_builder_end_object(builder);
        }

        return clawt_ipc_response_new(request, json_builder_get_root(builder));
    }

    if (g_strcmp0(kind, "agent.create") == 0) {
        const gchar *agent_id = clawt_ipc_payload_string(payload, "id");
        g_autoptr(GHashTable) fields = NULL;
        AgentCreateAnswer *answer;
        JsonNode *reply;

        if (agent_id == NULL)
            return clawt_ipc_error_new(request, CLAWT_ERROR_INVALID_ARGUMENT,
                                       "an agent needs an id");

        /*
         * The frame's vocabulary, translated into configuration keys
         * here so the shared implementation never has to know it.
         */
        {
            static const struct {
                const gchar *from;
                const gchar *to;
            } names[] = {
                { "name",           "name" },
                { "description",    "description" },
                { "model",          "model.model" },
                { "provider",       "model.provider" },
                { "computer",       "computer.type" },
                { "confine",        "computer.host.confine" },
                { "image",          "computer.container.image" },
                { "vm_image",       "computer.vm.image" },
                { "vm_cpus",        "computer.vm.cpus" },
                { "vm_memory_mb",   "computer.vm.memory_mb" },
                { "vm_disk_gb",     "computer.vm.disk_gb" },
                { "vm_resolution",  "computer.vm.resolution" },
                { "team",           "team" },
                { "team_role",      "team_role" },
                { "workspace",      "workspace" },
                { "color",          "color" },
                { "face",           "face" },
                { NULL, NULL }
            };
            gsize i;

            fields = g_hash_table_new_full(g_str_hash, g_str_equal, NULL,
                                           g_free);

            for (i = 0; names[i].from != NULL; i++) {
                g_autofree gchar *value = NULL;

                /* a JSON number too: read as text only, 4 cpus was none */
                if (!clawt_daemon_payload_text(payload, names[i].from,
                                               &value, &error))
                    return clawt_ipc_error_new(request, error->code,
                                               error->message);

                if (value != NULL) {
                    g_autofree gchar *refusal =
                        appearance_setting_refusal(names[i].to, value);

                    /*
                     * Refused before anything is created: an agent
                     * half-made with a face it cannot wear is worse than
                     * a create that asks again.
                     */
                    if (refusal != NULL)
                        return clawt_ipc_error_new(
                            request, CLAWT_ERROR_INVALID_ARGUMENT, refusal);

                    g_hash_table_insert(fields, (gpointer)names[i].to,
                                        g_steal_pointer(&value));
                }
            }
        }

        /*
         * Answered once the agent exists and has been started, which is
         * after its save has landed and the reload has made it (VENTURE
         * #251): the answer held for the request is replaced then.  A
         * placeholder holds its place until then; outside a request,
         * where it all happens before create returns, the answer is
         * already made.
         */
        answer = g_rc_box_new0(AgentCreateAnswer);
        answer->request = json_node_ref(request);
        answer->start = clawt_ipc_payload_boolean(payload, "start", TRUE);

        if (!clawt_daemon_create_agent(self, agent_id, fields, NULL, NULL,
                                       on_agent_create_settled,
                                       g_rc_box_acquire(answer),
                                       agent_create_answer_release,
                                       &error)) {
            agent_create_answer_release(answer);
            return clawt_ipc_error_new(request, error->code, error->message);
        }

        reply = g_steal_pointer(&answer->reply);
        agent_create_answer_release(answer);

        if (reply != NULL)
            return reply;

        json_builder_begin_object(builder);
        json_builder_set_member_name(builder, "id");
        json_builder_add_string_value(builder, agent_id);
        json_builder_end_object(builder);

        return clawt_ipc_response_new(request, json_builder_get_root(builder));
    }

    if (g_strcmp0(kind, "agent.remove") == 0) {
        const gchar *agent_id = clawt_ipc_payload_string(payload, "agent");
        gboolean with_computer =
            clawt_ipc_payload_boolean(payload, "remove_computer", FALSE);

        if (agent_id == NULL)
            return clawt_ipc_error_new(request, CLAWT_ERROR_INVALID_ARGUMENT,
                                       "which agent?");

        /* The rebuild would make its machine again after it had gone. */
        if (!clawt_daemon_computer_check_not_rebuilding(self, agent_id,
                                                        &error))
            return clawt_ipc_error_new(request, error->code, error->message);

        /*
         * An ephemeral agent is not in the file, so removing it is
         * reaping it -- by the operator, who may reap anybody's, with
         * open work dropped because Remove was pressed on purpose.
         */
        {
            ClawtAgentConfig *maybe = clawt_config_get_agent(self->config, agent_id);

            if (maybe != NULL && clawt_agent_config_is_ephemeral(maybe)) {
                g_auto(GStrv) matrix_paths =
                    clawt_daemon_matrix_agent_token_paths(self, agent_id);

                if (self->ipc_server != NULL &&
                    clawt_ipc_server_can_defer(self->ipc_server)) {
                    AgentRemoveAnswer *answer = g_new0(AgentRemoveAnswer, 1);

                    answer->pending = clawt_ipc_server_defer(self->ipc_server,
                                                             request);
                    answer->request = json_node_ref(request);
                    answer->agent_id = g_strdup(agent_id);
                    answer->matrix_paths = g_steal_pointer(&matrix_paths);
                    g_weak_ref_init(&answer->daemon, self);

                    if (!clawt_daemon_ephemeral_reap_later(
                            self, NULL, agent_id, TRUE, on_agent_files_purged,
                            answer, agent_remove_answer_free, &error)) {
                        clawt_ipc_pending_respond(
                            g_steal_pointer(&answer->pending),
                            clawt_ipc_error_new(request, error->code,
                                                error->message));
                        agent_remove_answer_free(answer);
                        return NULL;
                    }
                    return NULL;
                }

                if (!clawt_daemon_ephemeral_reap(self, NULL, agent_id, TRUE,
                                                 &error))
                    return clawt_ipc_error_new(request, error->code,
                                               error->message);
                clawt_daemon_matrix_forget_async(
                    self, (const gchar *const *)matrix_paths);
                return agent_remove_frame(request, agent_id, NULL, "removed",
                                          FALSE);
            }
        }

        return agent_remove(
            self, request, agent_id, with_computer,
            clawt_ipc_payload_boolean(payload, "remove_files", FALSE));
    }

    if (g_strcmp0(kind, "agent.reorder") == 0) {
        const gchar *ids = clawt_ipc_payload_string(payload, "agents");

        if (ids == NULL)
            return clawt_ipc_error_new(request, CLAWT_ERROR_INVALID_ARGUMENT,
                                       "agents is required: the ids in the "
                                       "order you want them, comma "
                                       "separated");

        /*
         * Through the same renumbering fleet.reorder uses, with every
         * entry read as an agent.  Two implementations of "put these in
         * this order" would differ exactly once, and the case they
         * would differ on is the numbering -- which is what a person
         * hand-editing the file relies on.
         */
        if (!renumber_fleet(self, ids, FALSE, &error))
            return clawt_ipc_error_new(request, error->code, error->message);

        clawt_event_bus_emit(self->bus, "agent.changed", NULL);

        return clawt_ipc_response_new(request, NULL);
    }

    if (g_strcmp0(kind, "fleet.reorder") == 0) {
        const gchar *entries = clawt_ipc_payload_string(payload, "entries");

        if (entries == NULL)
            return clawt_ipc_error_new(
                request, CLAWT_ERROR_INVALID_ARGUMENT,
                "entries is required: the sidebar in the order you want "
                "it, comma separated, each one `a:<agent>` or `r:<room>`");

        /*
         * One frame describes the whole arrangement, exactly as
         * agent.reorder does -- a client whose view was a moment stale
         * cannot produce a half-applied reorder, and a sidebar holding
         * two kinds of row would otherwise need two frames and could
         * land one of them.
         */
        if (!renumber_fleet(self, entries, TRUE, &error))
            return clawt_ipc_error_new(request, error->code, error->message);

        clawt_event_bus_emit(self->bus, "agent.changed", NULL);
        clawt_event_bus_emit(self->bus, "room.changed", NULL);

        return clawt_ipc_response_new(request, NULL);
    }

    if (g_strcmp0(kind, "agent.set") == 0) {
        const gchar *agent_id = clawt_ipc_payload_string(payload, "agent");
        const gchar *key = clawt_ipc_payload_string(payload, "key");
        const gchar *value = NULL;
        g_autofree gchar *resolved = NULL;
        ClawtAgentConfig *config;
        g_autofree gchar *level_before = NULL;
        g_autofree gchar *recreate = NULL;
        g_autofree gchar *value_text = NULL;
        gboolean confine_tools = FALSE;

        if (agent_id == NULL || key == NULL)
            return clawt_ipc_error_new(request, CLAWT_ERROR_INVALID_ARGUMENT,
                                       "agent and key are both required");

        config = clawt_config_get_agent(self->config, agent_id);

        if (config == NULL)
            return clawt_ipc_error_new(request, CLAWT_ERROR_NOT_FOUND,
                                       "no such agent");

        resolved = agent_setting_key(key, &error);
        if (resolved == NULL)
            return clawt_ipc_error_new(request, error->code, error->message);
        key = resolved;

        if (!clawt_daemon_payload_text(payload, "value", &value_text, &error))
            return clawt_ipc_error_new(request, error->code, error->message);
        value = value_text;

        if (!clawt_daemon_value_ok(key, value, &error))
            return clawt_ipc_error_new(request, error->code, error->message);

        /*
         * An enum is checked against the schema before it is written.
         *
         * Nothing did, so `computer.type teleporter` was accepted here,
         * echoed back as saved, and written to clawtilla.yaml. Every
         * reader of it then fell back to the schema default, so the
         * agent went on with the computer it already had while the file
         * said otherwise -- and at the next daemon load the validator
         * caught what this did not and turned the agent into a shadow,
         * a long way from the command that caused it.
         *
         * The allowed values come off the enum's own #GType through
         * clawt_enum_nick_list(), for the same reason the type comes off
         * the schema: a set of values spelled out beside the refusal is
         * the enum written a second time, and the second copy stops
         * being true in silence.
         */
        {
            const ClawtSchemaEntry *entry =
                clawt_daemon_agent_setting_entry(key);
            gint parsed = 0;

            /*
             * An empty value is refused with the rest, deliberately.
             * There is no "unset" here, so clearing an enum writes
             * `key: ""` -- and the loader reads that as an unknown
             * nickname and shadows the agent, which is the very failure
             * this check exists to prevent.
             */
            if (entry != NULL && entry->type == CLAWT_SCHEMA_ENUM &&
                value != NULL &&
                !clawt_enum_from_nick(entry->enum_type(), value, &parsed)) {
                g_autofree gchar *allowed =
                    clawt_enum_nick_list(entry->enum_type());
                g_autofree gchar *message = g_strdup_printf(
                    "'%s' is not a value for %s: it takes one of %s",
                    value, key, allowed);

                return clawt_ipc_error_new(request,
                                           CLAWT_ERROR_INVALID_ARGUMENT,
                                           message);
            }
        }

        /*
         * A number or a flag that is not one, said here with the reason;
         * the setter refuses it too, for every other door.
         */
        if (!clawt_agent_config_check_text(key, value, &error))
            return clawt_ipc_error_new(request, CLAWT_ERROR_INVALID_ARGUMENT,
                                       error->message);

        /* A reviewer nobody is would refuse this agent's next task. */
        if (g_strcmp0(key, "review_by") == 0 &&
            !clawt_daemon_reviewer_known(self, value, agent_id, &error))
            return clawt_ipc_error_new(request, error->code, error->message);

        /* The face and its colour: see appearance_setting_refusal(). */
        {
            g_autofree gchar *refusal =
                appearance_setting_refusal(key, value);

            if (refusal != NULL)
                return clawt_ipc_error_new(request,
                                           CLAWT_ERROR_INVALID_ARGUMENT,
                                           refusal);
        }

        /*
         * A command run as an argv is split where it arrives, by the
         * function that will split it when it is stored -- so a line that
         * leans on a shell is refused with the reason, rather than saved
         * with its pipe as an argument.
         */
        {
            const ClawtSchemaEntry *entry =
                clawt_daemon_agent_setting_entry(key);

            if (entry != NULL && (entry->flags & CLAWT_SCHEMA_FLAG_ARGV)) {
                g_auto(GStrv) words = NULL;
                g_autoptr(GError) why = NULL;

                words = clawt_command_line_split(value, &why);

                if (words == NULL) {
                    g_autofree gchar *message =
                        g_strdup_printf("%s: %s", key, why->message);

                    return clawt_ipc_error_new(
                        request, CLAWT_ERROR_INVALID_ARGUMENT, message);
                }
            }
        }

        /*
         * Limits are checked as the set they will be, with this value in
         * place: memory_swap is only meaningful against memory, and a pair
         * podman refuses would otherwise be saved and found at the next
         * start as a libpod error naming no key.
         */
        if (clawt_daemon_is_limit_key(key)) {
            g_autoptr(ClawtContainerLimits) effective_set =
                clawt_computer_factory_limits(config);
            g_autoptr(ClawtContainerLimits) limits =
                clawt_container_limits_new();
            g_autoptr(GError) why = NULL;

            /*
             * This key as the agent will have it, and -- for memory and
             * memory_swap, the one pair judged together -- the other half
             * as the agent has it now, from whichever level: an agent's
             * own memory is checked against its team's memory_swap as
             * much as against its own. Only those: a team default that is
             * already wrong is config validate's to report, not a reason
             * to refuse an unrelated key. Clearing a key falls back to
             * the level below, which is checked the same way.
             */
            if (g_strcmp0(key, "computer.container.memory") == 0 ||
                g_strcmp0(key, "computer.container.memory_swap") == 0) {
                clawt_container_limits_set_memory(
                    limits, clawt_container_limits_get_memory(effective_set));
                clawt_container_limits_set_memory_swap(
                    limits,
                    clawt_container_limits_get_memory_swap(effective_set));
            }

            {
                const gchar *effective = value;

                /*
                 * Cleared: what the agent will have is whatever its team
                 * or the fleet sets, so that is what is checked.
                 */
                if (effective == NULL || *effective == '\0') {
                    const gchar *team =
                        clawt_agent_config_get_string(config, "team");
                    g_autofree gchar *fleet_key =
                        clawt_container_limit_fleet_key(key);

                    effective = clawt_config_get_team_container_limit(
                        self->config, team, key);

                    if (effective == NULL)
                        effective = clawt_config_get_string(self->config,
                                                            fleet_key);
                }

                if (!clawt_container_limits_set_key(limits, key, effective,
                                                    &why))
                    return clawt_ipc_error_new(request,
                                               CLAWT_ERROR_INVALID_ARGUMENT,
                                               why->message);
            }

            if (!clawt_container_limits_validate(limits, &why))
                return clawt_ipc_error_new(request,
                                           CLAWT_ERROR_INVALID_ARGUMENT,
                                           why->message);
        }

        /*
         * The SELinux level is checked where it arrives, by the parser
         * the loader uses: accepted, a bad one would be saved, echoed,
         * and turn the agent into a shadow at the next revalidation.
         */
        if (g_strcmp0(key, CLAWT_SELINUX_LEVEL_KEY) == 0) {
            g_autoptr(GError) why = NULL;

            if (!clawt_selinux_level_parse(value, NULL, &why))
                return clawt_ipc_error_new(request,
                                           CLAWT_ERROR_INVALID_ARGUMENT,
                                           why->message);
        }

        /* Rules are checked where they arrive, by the parser that applies them. */
        if (g_strcmp0(key, "policy.rules") == 0 && value != NULL) {
            g_auto(GStrv) parts = g_strsplit(value, ",", -1);
            g_autoptr(GError) why = NULL;
            guint p;

            for (p = 0; parts[p] != NULL; p++)
                g_strstrip(parts[p]);
            for (p = 0; parts[p] != NULL; p++) {
                if (*parts[p] == '\0')
                    continue;
                if (!clawt_policy_parse_rule(parts[p], NULL, NULL, &why))
                    return clawt_ipc_error_new(request, CLAWT_ERROR_INVALID_ARGUMENT,
                                               why->message);
            }
        }

        /*
         * A shared machine is checked where it arrives: an undeclared one,
         * or a host computer, would be saved, reported as saved, and turn
         * the agent into a shadow at the next revalidation.
         */
        if (g_strcmp0(key, "computer.use") == 0 && value != NULL && *value != '\0') {
            const gchar *type = clawt_config_get_computer_string(self->config, value, "type");

            if (!clawt_config_has_computer(self->config, value)) {
                g_autofree gchar *message = g_strdup_printf(
                    "there is no computer '%s'; declare it under computers: first", value);

                return clawt_ipc_error_new(request, CLAWT_ERROR_NOT_FOUND, message);
            }
            if (g_strcmp0(type, "host") == 0) {
                g_autofree gchar *message = g_strdup_printf(
                    "'%s' is a host computer, which confines one agent to its own "
                    "workspace and cannot be shared", value);

                return clawt_ipc_error_new(request, CLAWT_ERROR_INVALID_ARGUMENT, message);
            }
        }

        /*
         * Every other computer.* key of an agent on a shared machine is
         * the machine's: it is read from computers:, so writing it onto
         * the agent would be saved, echoed, and never read.
         */
        if (g_str_has_prefix(key, "computer.") && g_strcmp0(key, "computer.use") != 0 &&
            g_strcmp0(key, "computer.confine_tools") != 0) {
            const gchar *use = clawt_agent_config_get_string(config, "computer.use");

            if (use != NULL && *use != '\0') {
                g_autofree gchar *message = g_strdup_printf(
                    "'%s' uses the shared computer '%s', so %s is that machine's; "
                    "change it under computers: (id %s), or clear computer.use first",
                    agent_id, use, key, use);

                return clawt_ipc_error_new(request, CLAWT_ERROR_INVALID_ARGUMENT, message);
            }
        }

        /*
         * An account is checked where it arrives, against the provider
         * the agent will have -- the one being set, or its current one.
         * Accepting it and shadowing the agent at the next revalidation
         * would report "saved" for a login the agent will never use.
         */
        if ((g_strcmp0(key, "model.account") == 0 && value != NULL && *value != '\0') ||
            g_strcmp0(key, "model.provider") == 0) {
            const gchar *account_id = g_strcmp0(key, "model.account") == 0
                ? value : clawt_agent_config_get_string(config, "model.account");
            const gchar *provider = g_strcmp0(key, "model.provider") == 0
                ? value : clawt_agent_config_get_string(config, "model.provider");

            if (account_id != NULL && *account_id != '\0') {
                g_autoptr(ClawtAccountSpec) account =
                    clawt_config_get_account(self->config, account_id);
                g_autoptr(GError) why = NULL;

                if (account == NULL) {
                    g_autofree gchar *message = g_strdup_printf(
                        "there is no account '%s'; declare it under accounts: "
                        "or `clawtilla account add`", account_id);

                    return clawt_ipc_error_new(request, CLAWT_ERROR_NOT_FOUND, message);
                }
                if (!clawt_account_check(account, provider, &why)) {
                    g_autofree gchar *message = g_strdup_printf(
                        "%s%s", why->message,
                        g_strcmp0(key, "model.provider") == 0
                            ? "; clear model.account or pick a matching one first" : "");

                    return clawt_ipc_error_new(request, CLAWT_ERROR_INVALID_ARGUMENT,
                                               message);
                }
            }
        }

        /*
         * Confined tools are refused where they arrive (VENTURE #431):
         * turned on for an agent whose provider, fallbacks or computer
         * cannot carry them, or a provider or computer type set under one
         * that is confined.  The validator would shadow the agent, and
         * the client would have heard "saved" for an agent that can no
         * longer start.  Asked of the one function the shadow decision
         * and the clients' disabled toggle ask.
         */
        if (g_strcmp0(key, "computer.confine_tools") == 0 &&
            clawt_boolean_from_text(value, &confine_tools) &&
            confine_tools) {
            g_autofree gchar *why = clawt_agent_confine_tools_refusal(config);

            if (why != NULL)
                return clawt_ipc_error_new(request, CLAWT_ERROR_INVALID_ARGUMENT,
                                           why);
        }
        if (clawt_agent_confine_tools_wanted(config) &&
            (g_strcmp0(key, "model.provider") == 0 ||
             g_strcmp0(key, "computer.type") == 0) &&
            value != NULL && *value != '\0') {
            g_autofree gchar *why = NULL;

            if (g_strcmp0(key, "model.provider") == 0) {
                why = clawt_confine_tools_provider_refusal(value);
            } else {
                gint type = 0;

                if (clawt_enum_from_nick(CLAWT_TYPE_COMPUTER_TYPE, value, &type))
                    why = g_strdup(clawt_confine_tools_computer_refusal(
                        (ClawtComputerType)type));
            }
            if (why != NULL) {
                g_autofree gchar *message = g_strdup_printf(
                    "this agent has computer.confine_tools on, and %s; turn "
                    "computer.confine_tools off first", why);

                return clawt_ipc_error_new(request, CLAWT_ERROR_INVALID_ARGUMENT,
                                           message);
            }
        }

        /*
         * Confinement and an embedded runtime are refused together where
         * they arrive.  The validator would accept the write and then
         * shadow the agent, so the client heard "saved" for an agent that
         * had just stopped being able to start.  bubblewrap being absent
         * is not refused here: that is this machine today, and the shadow
         * reply below says so with the remedy.
         */
        if (g_strcmp0(key, "runtime.confine") == 0 ||
            g_strcmp0(key, "runtime.type") == 0) {
            gint confine = 0;
            gint type = 0;

            if (g_strcmp0(key, "runtime.confine") == 0)
                clawt_enum_from_nick(CLAWT_TYPE_RUNTIME_CONFINE, value,
                                     &confine);
            else
                confine = clawt_agent_config_get_enum(config,
                                                      "runtime.confine");

            if (g_strcmp0(key, "runtime.type") == 0)
                clawt_enum_from_nick(CLAWT_TYPE_RUNTIME_TYPE, value, &type);
            else
                type = clawt_agent_config_get_enum(config, "runtime.type");

            if (confine == CLAWT_RUNTIME_CONFINE_BWRAP &&
                type == CLAWT_RUNTIME_EMBEDDED)
                return clawt_ipc_error_new(
                    request, CLAWT_ERROR_INVALID_ARGUMENT,
                    g_strcmp0(key, "runtime.type") == 0
                    ? "this agent's runtime.confine is bwrap, and an "
                      "embedded agent runs inside the daemon with no "
                      "process of its own to sandbox; set runtime.confine "
                      "to none first"
                    : "an embedded agent runs inside the daemon with no "
                      "process of its own to sandbox; set runtime.type to "
                      "process first");
        }

        /*
         * A gated or closed network and no sandbox, refused together the
         * same way: the validator would shadow the agent, and the client
         * would have heard "saved".  Checked against the effective
         * values, so an agent that inherits bwrap from defaults.confine
         * can be gated without writing confine itself.
         */
        if (g_strcmp0(key, "runtime.network") == 0 ||
            g_strcmp0(key, "runtime.confine") == 0) {
            gint network = 0;
            gint confine = 0;

            if (g_strcmp0(key, "runtime.network") == 0) {
                if (!clawt_enum_from_nick(CLAWT_TYPE_RUNTIME_NETWORK, value,
                                          &network)) {
                    g_autofree gchar *known =
                        clawt_enum_nick_list(CLAWT_TYPE_RUNTIME_NETWORK);
                    g_autofree gchar *message = g_strdup_printf(
                        "runtime.network is one of %s", known);

                    return clawt_ipc_error_new(
                        request, CLAWT_ERROR_INVALID_ARGUMENT, message);
                }
            } else {
                network = clawt_agent_config_get_enum(config,
                                                      "runtime.network");
            }

            if (g_strcmp0(key, "runtime.confine") == 0)
                clawt_enum_from_nick(CLAWT_TYPE_RUNTIME_CONFINE, value,
                                     &confine);
            else
                confine = clawt_agent_config_get_enum(config,
                                                      "runtime.confine");

            if (network != CLAWT_RUNTIME_NETWORK_OPEN &&
                confine != CLAWT_RUNTIME_CONFINE_BWRAP)
                return clawt_ipc_error_new(
                    request, CLAWT_ERROR_INVALID_ARGUMENT,
                    g_strcmp0(key, "runtime.network") == 0
                    ? "a gated or closed network needs the sandbox "
                      "(runtime.confine: bwrap) -- outside it the agent's "
                      "CLI could ignore the gate; turn sandboxing on first"
                    : "this agent's runtime.network is not open, and only "
                      "the sandbox can enforce that; set runtime.network "
                      "to open first");
        }

        /*
         * Fallbacks are checked where they arrive -- the list being set,
         * or the agent's current one against a provider or account being
         * changed under it.  A list that would rotate subscription
         * accounts past a usage limit, or name an account nobody
         * declared, is refused here with the reason; accepted, it would
         * be saved, echoed, and turn the agent into a shadow at the next
         * revalidation, a long way from the command that caused it.
         */
        if (g_strcmp0(key, "model.fallbacks") == 0 ||
            g_strcmp0(key, "model.provider") == 0 ||
            g_strcmp0(key, "model.account") == 0) {
            g_autoptr(GPtrArray) fallbacks = NULL;
            g_autoptr(GError) why = NULL;

            if (g_strcmp0(key, "model.fallbacks") == 0) {
                fallbacks = clawt_model_fallback_parse_list(value, &why);
                if (fallbacks == NULL)
                    return clawt_ipc_error_new(request,
                                               CLAWT_ERROR_INVALID_ARGUMENT,
                                               why->message);
            } else {
                fallbacks = clawt_agent_config_get_fallbacks(config);
            }

            if (!clawt_config_check_fallbacks(
                    self->config,
                    g_strcmp0(key, "model.provider") == 0
                        ? value
                        : clawt_agent_config_get_string(config, "model.provider"),
                    g_strcmp0(key, "model.account") == 0
                        ? value
                        : clawt_agent_config_get_string(config, "model.account"),
                    fallbacks, &why)) {
                g_autofree gchar *message = g_strdup_printf(
                    "%s%s", why->message,
                    g_strcmp0(key, "model.fallbacks") == 0
                        ? "" : "; change model.fallbacks first");

                return clawt_ipc_error_new(request,
                                           CLAWT_ERROR_INVALID_ARGUMENT,
                                           message);
            }
        }

        /*
         * A secret grant names vault entries, checked where it arrives:
         * an unknown name would be saved, echoed, and refused at every
         * clawtilla_secret_ref -- the agent told it may have a secret
         * the daemon can already prove does not exist.
         */
        if (g_strcmp0(key, "browser.secrets") == 0 && value != NULL) {
            g_auto(GStrv) names = g_strsplit(value, ",", -1);
            guint n;

            for (n = 0; names[n] != NULL; n++) {
                g_autoptr(ClawtVaultEntry) entry = NULL;

                g_strstrip(names[n]);
                if (*names[n] == '\0')
                    continue;
                entry = clawt_config_get_vault_entry(self->config, names[n]);
                if (entry == NULL) {
                    g_autofree gchar *message = g_strdup_printf(
                        "there is no usable vault entry '%s'; declare it under "
                        "vault: with a secret and its sites first", names[n]);

                    return clawt_ipc_error_new(request, CLAWT_ERROR_NOT_FOUND,
                                               message);
                }
            }
        }

        /*
         * Dispatch on what the schema says the key *is*, rather than
         * writing every value as a scalar.
         *
         * A STRING_LIST written as a scalar is not merely ugly: the
         * reader refuses anything that is not a YAML sequence, so the
         * value was accepted here, echoed back to the client, saved to
         * clawtilla.yaml, and then read back as the schema default. The
         * one that exposed it was persona.identity_files -- an agent
         * pointed at its real persona files went on loading the seven
         * generated .org stubs, and every surface agreed the setting
         * had been saved.
         */
        /*
         * Refused here rather than saved and refused at the broker's next
         * start, which would be a setting that looks taken and is not.
         */
        if (!clawt_broker_check_setting(self->config, agent_id, NULL, key,
                                        value, &error))
            return clawt_ipc_error_new(request, error->code, error->message);

        /*
         * The container's SELinux level before the write, so a change to
         * it -- or to the team or computer that decides it under auto --
         * can be reported below.  Asked for every key, since which keys
         * move it is a question about the level's rules, not this one's.
         */
        {
            g_autoptr(GHashTable) levels =
                clawt_daemon_team_selinux_levels(self);

            level_before = clawt_daemon_selinux_agent_level(
                self, self->config, agent_id, levels);
        }

        /*
         * Rendered before it is saved, and put back if the render is
         * refused.
         *
         * Some values are only wrong in the context of the whole agent:
         * a `libreclaw:` passthrough redeclaring `ai:` is refused by the
         * renderer and cannot be judged from the value on its own.  This
         * used to save first and render second, so a refused value was
         * written to clawtilla.yaml and the caller was told -- truthfully
         * -- that it had been refused.  An operator reads an error and
         * concludes nothing happened; what actually happened is that the
         * agent's config.yaml froze at its previous contents, and every
         * later `agent set` on that agent was refused too, for a value
         * nobody knew was still in the file.
         *
         * The question asked is whether *this change* broke the render,
         * not whether the render works: an agent whose config is already
         * refused has to stay editable, or the only way to take a bad
         * passthrough back out would be to hand-edit the file the CLI
         * exists to avoid.
         */
        {
            g_autoptr(GError) render_error = NULL;
            gboolean rendered_before =
                clawt_daemon_agent_renders(self, config, NULL);

            clawt_agent_config_begin_change(config);
            if (!clawt_agent_config_set_from_string(config, key, value)) {
                g_autofree gchar *message = g_strdup_printf(
                    "%s could not be set: the value does not parse, or what "
                    "the configuration of %s has above that key is not a "
                    "section (`clawtilla config edit` shows it). Nothing "
                    "was changed.", key, agent_id);

                clawt_agent_config_rollback_change(config);
                return clawt_ipc_error_new(request,
                                           CLAWT_ERROR_CONFIG_INVALID,
                                           message);
            }

            if (rendered_before &&
                !clawt_daemon_agent_renders(self, config, &render_error)) {
                clawt_agent_config_rollback_change(config);

                return clawt_ipc_error_new(request,
                                           CLAWT_ERROR_CONFIG_INVALID,
                                           render_error->message);
            }

            /* The program it would run must be there (VENTURE #226). */
            if ((g_strcmp0(key, "model.provider") == 0 ||
                 g_strcmp0(key, "runtime.cli_path") == 0) &&
                !clawt_daemon_agent_resolve_cli(self, config, &error)) {
                clawt_agent_config_rollback_change(config);
                return clawt_ipc_error_new(request, error->code,
                                           error->message);
            }

            /*
             * Saved before the change is committed, so a refused save --
             * the file was edited by hand since it was loaded (VENTURE
             * #228) -- puts the value back: memory and file agree, and
             * the operator's reload loses nothing of theirs.  The save
             * lands on the config's own thread (VENTURE #243), and the
             * commit or the undo waits for it.
             */
            if (!clawt_config_save(self->config, &error)) {
                clawt_agent_config_rollback_change(config);
                return clawt_ipc_error_new(request, error->code,
                                           error->message);
            }

            clawt_daemon_after_save(self, settle_agent_change,
                                    clawt_agent_config_ref(config),
                                    (GDestroyNotify)clawt_agent_config_unref);
        }

        /*
         * The integration broker's connectors are derived from this
         * agent's broker_server, its team and its sandbox: made again
         * before the render below, or the agent's .mcp.json and
         * connector.list would describe the value just replaced.
         */
        clawt_config_refresh_broker_connectors(self->config);

        /*
         * A limit changed under a running machine is applied to it now,
         * in place, rather than at its next start -- a memory limit is
         * usually set because something is using too much of it right
         * now. Off this thread, because it is a podman round trip.
         */
        if (clawt_daemon_is_limit_key(key))
            clawt_daemon_apply_limits_in_place(self, agent_id);

        /*
         * ...and the agent's own files, which are derived from what was
         * just changed.
         *
         * Saving used to be the whole of it, so a setting was written to
         * clawtilla.yaml and nothing the agent reads was touched. The
         * one that made that visible was tools.manage_fleet: the gate
         * answers from the live config and was right immediately, while
         * TOOLS.org went on listing the tools as they were at the last
         * daemon start. Two answers to "what do I have", and the file is
         * the one that reaches the agent's prompt.
         */
        {

            clawt_daemon_render_fleet_queue(self);
            clawt_event_bus_emit(self->bus, "agent.changed", agent_id);

            json_builder_begin_object(builder);
            clawt_daemon_add_render_refusals(builder, NULL);
        }

        json_builder_set_member_name(builder, "agent");
        json_builder_add_string_value(builder, agent_id);
        json_builder_set_member_name(builder, "key");
        json_builder_add_string_value(builder, key);

        /*
         * The shadow decision is retaken here, not left to the next load.
         *
         * It is made once, when the config is parsed -- so setting the
         * very key an agent was disabled for wrote the value, answered
         * with the key and its new value, and left the agent shadowed
         * with the old reason.  `agent list` still said `shadow`, which
         * reads as the setting not having worked.  The only remedy was
         * restarting the daemon, and on a remote one there was no way to
         * ask for that at all.
         *
         * Reported either way: still refusing is the interesting answer,
         * and a client that only hears "saved" cannot tell the two apart.
         */
        {
            ClawtAgentConfig *agent_config =
                clawt_config_get_agent(self->config, agent_id);
            gboolean usable = TRUE;

            if (agent_config != NULL) {
                ClawtAgent *agent =
                    clawt_agent_manager_get(self->agents, agent_id);

                usable = clawt_agent_config_revalidate(agent_config);

                /*
                 * And the agent, which keeps its own state.  Revalidating
                 * only the config left `agent list` reporting the old
                 * answer -- the shadow decision reaches a client through
                 * ClawtAgent, not through ClawtAgentConfig.
                 */
                if (agent != NULL)
                    clawt_agent_revalidate(agent);
            }

            json_builder_set_member_name(builder, "shadow");
            json_builder_add_boolean_value(builder, !usable);

            if (!usable && agent_config != NULL) {
                json_builder_set_member_name(builder, "shadow_reason");
                json_builder_add_string_value(
                    builder,
                    clawt_agent_config_get_shadow_reason(agent_config));
            }
        }

        /*
         * Which keys those are is
         * clawt_daemon_setting_needs_a_new_session()'s to say; only a
         * *running* agent is told, because a stopped one will start a
         * fresh session anyway and telling it to restart would be advice
         * about nothing.
         */
        /*
         * And a container whose SELinux level just moved: podman fixes a
         * level at create, so the new one reaches nothing until the
         * container is made again.  A stopped agent's next start does
         * that by itself; a running one has to be stopped first.
         */
        {
            g_autoptr(GHashTable) levels =
                clawt_daemon_team_selinux_levels(self);
            g_autofree gchar *level_after = clawt_daemon_selinux_agent_level(
                self, self->config, agent_id, levels);

            recreate = clawt_daemon_selinux_change_note(agent_id,
                                                        level_before,
                                                        level_after);
        }

        json_builder_set_member_name(builder, "restart_required");
        json_builder_add_boolean_value(
            builder, (clawt_daemon_setting_needs_a_new_session(key) ||
                      recreate != NULL) &&
                     clawt_agent_get_state(
                         clawt_agent_manager_get(self->agents, agent_id)) ==
                     CLAWT_AGENT_STATE_RUNNING);

        if (recreate != NULL) {
            json_builder_set_member_name(builder, "recreate");
            json_builder_add_string_value(builder, recreate);
        }

        json_builder_end_object(builder);

        return clawt_ipc_response_new(request, json_builder_get_root(builder));
    }

    *handled = FALSE;
    return NULL;
}
