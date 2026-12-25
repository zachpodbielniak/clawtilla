/*
 * daemon-ephemeral.c - Ephemeral agents: spawned for a piece of work, reaped after
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * An ephemeral agent is a helper an agent makes for itself: a copy of
 * how the parent runs, with a silly name, on the team tagged
 * `ephemeral`, there until the parent says the work is done and reaps
 * it.  Three rules hold it together:
 *
 * - It never does more than its parent.  The copy is made by
 *   clawt_config_add_ephemeral_agent(), which drops identities and
 *   turns off spawning and agent creation; the computer chosen here is
 *   never stronger than the parent's; confinement is copied, not asked.
 * - It is the parent's to end, and nobody else's but the operator's.
 *   Not on a timer and not when a task finishes: a parent that batches
 *   work hands a helper a second piece after the first, and a helper
 *   reaped under it is a turn talking to nobody.  A finished, idle
 *   helper earns its parent one reminder, and that is all.
 * - It outlives a restart.  The store (`<state_dir>/ephemeral.yaml`) is
 *   written on every change and read back at start and after every
 *   config reload, because clawtilla.yaml -- which never holds one --
 *   is what a reload reads.
 */

#include "clawtilla.h"
#include "core/clawt-daemon-private.h"
#include "clawt-store-writer.h"

#include <glib/gstdio.h>
#include <string.h>

/* How often finished helpers are looked at for a reminder. */
#define EPHEMERAL_SWEEP_SECONDS (600)

static gchar *
store_path(ClawtDaemon *self)
{
    return g_build_filename(self->state_dir, "ephemeral.yaml", NULL);
}

/*
 * ephemeral.yaml, written on the store writer (VENTURE #416): it was
 * rewritten here, on the daemon's context, at every spawn, retire and
 * prune.  Serialised now, so a later change is a later write, and the
 * writer keeps them in order.
 */
typedef struct {
    gchar *path;
    gchar *text;
} EphemeralWrite;

static void
ephemeral_write_free(gpointer data)
{
    EphemeralWrite *write = data;

    g_free(write->path);
    g_free(write->text);
    g_free(write);
}

static void
ephemeral_write_run(gpointer data)
{
    EphemeralWrite *write = data;
    g_autoptr(GError) error = NULL;

    /* the entries copy their parent's settings, so the file is the operator's alone */
    if (!g_file_set_contents_full(write->path, write->text, -1,
                                  G_FILE_SET_CONTENTS_CONSISTENT, 0600,
                                  &error))
        g_warning("ephemeral agents: %s not written: %s", write->path,
                  error->message);
}

gboolean
clawt_daemon_ephemeral_save(ClawtDaemon *self, GError **error)
{
    EphemeralWrite *write;

    (void)error;

    if (self->state_dir == NULL || self->config == NULL)
        return TRUE;

    write = g_new0(EphemeralWrite, 1);
    write->path = store_path(self);
    write->text = clawt_config_ephemeral_to_string(self->config);
    clawt_store_writer_push(ephemeral_write_run, write, ephemeral_write_free);
    return TRUE;
}

void
clawt_daemon_ephemeral_load(ClawtDaemon *self)
{
    g_autofree gchar *path = NULL;
    g_autofree gchar *text = NULL;
    g_autoptr(GPtrArray) skipped = g_ptr_array_new_with_free_func(g_free);
    g_autoptr(GError) error = NULL;
    guint added;
    guint i;

    if (self->state_dir == NULL || self->config == NULL)
        return;

    path = store_path(self);
    if (!g_file_get_contents(path, &text, NULL, &error)) {
        if (!g_error_matches(error, G_FILE_ERROR, G_FILE_ERROR_NOENT))
            g_warning("ephemeral agents: %s could not be read, so none were "
                      "restored: %s", path, error->message);
        return;
    }

    added = clawt_config_ephemeral_load(self->config, text, skipped);
    for (i = 0; i < skipped->len; i++)
        g_warning("ephemeral agents: an entry in %s was not restored: %s",
                  path, (const gchar *)g_ptr_array_index(skipped, i));
    if (added > 0)
        g_debug("ephemeral agents: %u restored from %s", added, path);
}

/*
 * A reload's ephemeral agents come from the configuration it replaces,
 * not from the store on disk.  The store is written on the store writer
 * (VENTURE #416), so a reload straight after a spawn read the file before
 * the spawn's write had landed: the new agent was missing from the
 * running configuration, and the next save of the store wrote it out of
 * existence (VENTURE #426, /ephemeral/persists-and-reparents under load).
 * What the old configuration holds is what the store will say once its
 * write lands -- clawt_daemon_ephemeral_save() writes exactly this text --
 * so it is parsed here instead, with the same refusals for an entry the
 * new file no longer allows (a parent removed by hand, say).
 */
void
clawt_daemon_ephemeral_carry(ClawtDaemon *self, ClawtConfig *previous)
{
    g_autofree gchar *text = NULL;
    g_autoptr(GPtrArray) skipped = g_ptr_array_new_with_free_func(g_free);
    guint i;

    if (self->config == NULL || previous == NULL)
        return;

    text = clawt_config_ephemeral_to_string(previous);
    (void)clawt_config_ephemeral_load(self->config, text, skipped);
    for (i = 0; i < skipped->len; i++)
        g_warning("ephemeral agents: an agent was not carried across the "
                  "reload: %s", (const gchar *)g_ptr_array_index(skipped, i));
}

/* ── Who is whose ───────────────────────────────────────────────── */

static gchar *fail_open_tasks(ClawtDaemon *self, const gchar *agent_id,
                              const gchar *reason);
static void tell_parent(ClawtDaemon *self, const gchar *parent,
                        const gchar *body);

static GPtrArray *
children_of(ClawtDaemon *self, const gchar *parent_id)
{
    GPtrArray *agents = clawt_config_get_agents(self->config);
    GPtrArray *out = g_ptr_array_new();
    guint i;

    for (i = 0; agents != NULL && i < agents->len; i++) {
        ClawtAgentConfig *agent = g_ptr_array_index(agents, i);

        if (!clawt_agent_config_is_ephemeral(agent))
            continue;
        if (parent_id == NULL ||
            g_strcmp0(clawt_agent_config_get_ephemeral_string(agent, "parent"),
                      parent_id) == 0)
            g_ptr_array_add(out, agent);
    }
    return out;
}

gboolean
clawt_daemon_ephemeral_has_children(ClawtDaemon *self, const gchar *parent_id)
{
    g_autoptr(GPtrArray) children = children_of(self, parent_id);

    return children->len > 0;
}

/*
 * The team helpers go on: the one tagged `ephemeral`, or one made now,
 * called Ephemeral, the first time it is needed -- declared in the file
 * like any team, so it can be renamed, recoloured or replaced by tagging
 * another.
 */
static gchar *
ensure_team(ClawtDaemon *self, GError **error)
{
    g_autofree gchar *team = clawt_team_find_by_tag(self->config,
                                                    CLAWT_TEAM_TAG_EPHEMERAL);
    const gchar *const tags[] = { CLAWT_TEAM_TAG_EPHEMERAL, NULL };
    const gchar *id = "ephemeral";
    g_autoptr(ClawtTeamSpec) existing = NULL;

    if (team != NULL)
        return g_steal_pointer(&team);

    /* an untagged team of that id is somebody else's; take another */
    existing = clawt_config_get_team(self->config, id);
    if (existing != NULL)
        id = "ephemeral-agents";
    if (!clawt_config_add_team(self->config, id, error))
        return NULL;
    clawt_config_set_team_string(self->config, id, "name", "Ephemeral");
    clawt_config_set_team_string(self->config, id, "description",
        "Temporary helpers agents spawn for one piece of work and reap when "
        "it is done. Assign work here only through the agent that spawned "
        "each one.");
    clawt_config_set_team_string_list(self->config, id, "tags", tags);
    if (!clawt_config_save(self->config, error))
        return NULL;
    clawt_event_bus_emit(self->bus, "team.changed", id);
    return g_strdup(id);
}

/* Whether @agent's own commands run here with no network at all. */
static gboolean
is_offline(ClawtAgentConfig *agent)
{
    return clawt_agent_config_get_enum(agent, "computer.host.confine") ==
               CLAWT_CONFINE_BWRAP &&
           !clawt_agent_config_get_boolean(agent,
                                           "computer.host.allow_network");
}

/*
 * Whether a container gives a helper of @parent's, which is on the host, no
 * more network than @parent has.  Every container is on podman's own, so a
 * parent whose commands and CLI have only the gate, or nothing, would give
 * its helper a road out that it does not have itself (#1034).
 */
static gboolean
container_keeps_the_network(ClawtAgentConfig *parent, GError **error)
{
    gboolean gated = clawt_agent_config_get_enum(parent, "runtime.network") !=
                     CLAWT_RUNTIME_NETWORK_OPEN;

    if (!gated && !is_offline(parent))
        return TRUE;

    g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_PERMISSION_DENIED,
                "a helper cannot have a container here: a container "
                "is on podman's network, and %s, so it could reach "
                "what you cannot. Leave 'computer' out for the same "
                "computer as yours, or ask for 'none'.",
                gated ? "your runtime.network is not open"
                      : "your commands have no network "
                        "(computer.host.allow_network)");
    return FALSE;
}

/*
 * The computer a helper may have, never stronger than its parent's: the
 * same as the parent's own when that is none or the host, chat-only for
 * a parent in a machine (a second VM per helper is a machine built for
 * an errand), and a container only when the parent could run one.
 */
static gboolean
pick_computer(ClawtAgentConfig *parent,
              const gchar      *asked,
              const gchar     **out_type,
              GError          **error)
{
    const gchar *own = clawt_agent_config_get_string(parent, "computer.type");
    gboolean parent_on_host = g_strcmp0(own, "host") == 0 ||
                              g_strcmp0(own, "display") == 0;
    gboolean parent_in_box = g_strcmp0(own, "container") == 0 ||
                             g_strcmp0(own, "distrobox") == 0;

    if (asked == NULL || *asked == '\0') {
        *out_type = (own == NULL || g_strcmp0(own, "none") == 0 ||
                     g_strcmp0(own, "host") == 0) ? NULL : "none";
        return TRUE;
    }
    if (g_strcmp0(asked, "none") == 0) {
        *out_type = "none";
        return TRUE;
    }
    if (g_strcmp0(asked, "host") == 0 && g_strcmp0(own, "host") == 0) {
        *out_type = NULL;
        return TRUE;
    }
    if (g_strcmp0(asked, "container") == 0 && parent_on_host &&
        !container_keeps_the_network(parent, error))
        return FALSE;
    if (g_strcmp0(asked, "container") == 0 && (parent_on_host || parent_in_box)) {
        *out_type = "container";
        return TRUE;
    }

    g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_PERMISSION_DENIED,
                "a helper cannot have a '%s' computer when you have '%s': it "
                "may have none, the same as yours on the host, or a container "
                "if you are on the host or in one. VMs are never spawned.",
                asked, own != NULL ? own : "none");
    return FALSE;
}

/*
 * Whether a helper of @parent's may run on @asked.
 *
 * It copies the parent's action rules, and those reach a CLI's own shell
 * and file tools through a hook only Claude Code takes.  On any other CLI
 * the copied rules stop nothing, so the helper did unasked what its parent
 * is refused (#1030).
 */
static gboolean
provider_keeps_the_rules(ClawtAgentConfig *parent, const gchar *asked,
                         GError **error)
{
    const gchar *own = clawt_agent_config_get_string(parent, "model.provider");
    g_autofree gchar *rule = NULL;

    if (asked == NULL || *asked == '\0' ||
        clawt_policy_provider_gates_native_tools(asked) ||
        !clawt_policy_provider_gates_native_tools(own))
        return TRUE;

    rule = clawt_policy_native_rule(parent);
    if (rule == NULL)
        return TRUE;

    g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_PERMISSION_DENIED,
                "a helper of yours cannot run on '%s': your action rule '%s' "
                "holds for a CLI's own tools only on claude-code and "
                "claude-tmux, so there the helper would do what you may not. "
                "Leave 'provider' out, or name one of those two.",
                asked, rule);
    return FALSE;
}

/*
 * Whether @agent_id is a helper that may do what its parent may not.
 *
 * What a spawn refuses, asked of a helper there is: one that an older
 * release made, or one whose parent has had its rules or its network
 * tightened since (#1030, #1034).  Asked at every start and after every
 * change of the configuration.
 */
gboolean
clawt_daemon_ephemeral_refusal(ClawtDaemon *self, const gchar *agent_id,
                               GError **error)
{
    ClawtAgentConfig *helper = clawt_config_get_agent(self->config, agent_id);
    ClawtAgentConfig *parent;
    const gchar *type;
    const gchar *own;
    gboolean parent_here;
    gboolean gate_lost;
    gboolean online;

    if (helper == NULL || !clawt_agent_config_is_ephemeral(helper))
        return FALSE;
    parent = clawt_config_get_agent(self->config,
        clawt_agent_config_get_ephemeral_string(helper, "parent"));
    if (parent == NULL)
        return FALSE;

    if (!provider_keeps_the_rules(
            parent, clawt_agent_config_get_string(helper, "model.provider"),
            error))
        return TRUE;

    type = clawt_agent_config_get_string(helper, "computer.type");
    own = clawt_agent_config_get_string(parent, "computer.type");
    parent_here = g_strcmp0(own, "host") == 0 || g_strcmp0(own, "display") == 0;
    if (g_strcmp0(type, "container") == 0 && parent_here &&
        !container_keeps_the_network(parent, error))
        return TRUE;

    /* The copy it was made with is older than the parent's settings. */
    gate_lost = clawt_agent_config_get_enum(parent, "runtime.network") !=
                    CLAWT_RUNTIME_NETWORK_OPEN &&
                clawt_agent_config_get_enum(helper, "runtime.network") ==
                    CLAWT_RUNTIME_NETWORK_OPEN;
    online = parent_here && is_offline(parent) &&
             g_strcmp0(type, "host") == 0 && !is_offline(helper);
    if (!gate_lost && !online)
        return FALSE;

    g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_PERMISSION_DENIED,
                "a helper of yours has more of the network than you: your "
                "%s was changed after it was made",
                gate_lost ? "runtime.network" : "computer.host.allow_network");
    return TRUE;
}

/* Nothing waits for it: the parent was told as the stop began. */
static void
on_refused_helper_stopped(ClawtDaemon *self, const gchar *agent_id,
                          gboolean was_running, gpointer data)
{
    (void)self;
    (void)data;

    g_debug("ephemeral agent %s: %s", agent_id,
            was_running ? "stopped, as refused" : "was not running");
}

void
clawt_daemon_ephemeral_judge(ClawtDaemon *self, JsonBuilder *stopped)
{
    g_autoptr(GPtrArray) helpers = NULL;
    guint i;

    if (self->config == NULL || self->agents == NULL)
        return;

    helpers = children_of(self, NULL);
    for (i = 0; i < helpers->len; i++) {
        ClawtAgentConfig *helper = g_ptr_array_index(helpers, i);
        g_autofree gchar *id = g_strdup(clawt_agent_config_get_id(helper));
        g_autofree gchar *body = NULL;
        g_autofree gchar *failed = NULL;
        g_autoptr(GError) refusal = NULL;
        ClawtAgent *agent = clawt_agent_manager_get(self->agents, id);

        /* One that is not up is refused by its next start. */
        if (agent == NULL ||
            (clawt_agent_get_state(agent) != CLAWT_AGENT_STATE_RUNNING &&
             clawt_agent_get_state(agent) != CLAWT_AGENT_STATE_STARTING) ||
            !clawt_daemon_ephemeral_refusal(self, id, &refusal))
            continue;

        g_warning("ephemeral agent %s is stopped: %s", id, refusal->message);
        if (stopped != NULL) {
            json_builder_begin_object(stopped);
            json_builder_set_member_name(stopped, "agent");
            json_builder_add_string_value(stopped, id);
            json_builder_set_member_name(stopped, "message");
            json_builder_add_string_value(stopped, refusal->message);
            json_builder_end_object(stopped);
        }
        failed = fail_open_tasks(self, id, refusal->message);
        body = g_strdup_printf(
            "Your ephemeral agent %s was stopped: %s. %s%s%sReap it with "
            "clawtilla_ephemeral_reap, and spawn another if you need one.",
            id, refusal->message,
            failed != NULL ? "Its open tasks were failed: " : "",
            failed != NULL ? failed : "", failed != NULL ? ". " : "");
        tell_parent(self,
                    clawt_agent_config_get_ephemeral_string(helper, "parent"),
                    body);
        clawt_daemon_stop_agent_for_good_then(self, id, refusal->message,
                                              on_refused_helper_stopped, NULL,
                                              NULL);
    }
}

static gboolean
name_taken(const gchar *name, gpointer user_data)
{
    ClawtDaemon *self = user_data;

    return clawt_config_get_agent(self->config, name) != NULL ||
           clawt_agent_id_is_reserved(name) ||
           clawt_daemon_id_refusal(self, name, NULL);
}

/* ── Starting, and starting again (VENTURE #721) ───────────────── */

/*
 * A helper whose start failed was said in the journal and left: nothing
 * retried it, ephemeral agents are never in the autostart set, and the
 * task delegated to it stayed pending through six daemon restarts while
 * its container sat in Created.  Now a failed start is tried again with
 * a doubling delay, the parent is told the first time and the last, and
 * a helper that still will not start after EPHEMERAL_START_ATTEMPTS has
 * its open tasks failed -- which settles them back to whoever delegated
 * them -- rather than holding them for ever.  The failure is not sorted
 * into transient and permanent: "Socket I/O timed out" and a missing
 * binary look alike from here, and a bounded number of tries is right
 * for both.
 */
#define EPHEMERAL_START_ATTEMPTS        (6)
#define EPHEMERAL_RETRY_FIRST_SECONDS   (5)
#define EPHEMERAL_RETRY_MAX_SECONDS     (300)

typedef struct {
    ClawtDaemon *daemon;    /* not a ref: the table is the daemon's */
    gchar       *agent_id;
    guint        attempts;  /* starts that failed so far */
    GSource     *timer;     /* the next try, while one is waiting */
} EphemeralRetry;

static void
ephemeral_retry_free(gpointer data)
{
    EphemeralRetry *retry = data;

    if (retry->timer != NULL) {
        g_source_destroy(retry->timer);
        g_source_unref(retry->timer);
    }
    g_free(retry->agent_id);
    g_free(retry);
}

static GHashTable *
ensure_retries(ClawtDaemon *self)
{
    if (self->ephemeral_retries == NULL)
        self->ephemeral_retries = g_hash_table_new_full(
            g_str_hash, g_str_equal, NULL, ephemeral_retry_free);

    return self->ephemeral_retries;
}

/* Forgets @agent_id's retries: it started, it was reaped, or it gave up. */
static void
ephemeral_retry_forget(ClawtDaemon *self, const gchar *agent_id)
{
    if (self->ephemeral_retries != NULL)
        g_hash_table_remove(self->ephemeral_retries, agent_id);
}

/*
 * A word to a helper's parent in its direct room, from the system: it
 * invites no reply, and nobody but the parent is woken by it.
 */
static void
tell_parent(ClawtDaemon *self, const gchar *parent, const gchar *body)
{
    ClawtRoom *room;
    g_autoptr(ClawtMessage) message = NULL;

    if (parent == NULL || self->rooms == NULL || self->router == NULL)
        return;

    room = clawt_room_manager_get_direct(self->rooms, "user", parent);
    if (room == NULL)
        return;

    message = clawt_message_new(clawt_room_get_id(room), CLAWT_SYSTEM_SENDER,
                                body);
    clawt_message_set_depth(message, 0);
    clawt_message_set_invites_reply(message, FALSE);
    clawt_message_set_only_for(message, parent);
    clawt_mailbox_router_send(self->router, message, NULL);
}

/* The delay before try number @attempts + 1: 5, 10, 20 ... 300 s. */
static guint
retry_delay_ms(ClawtDaemon *self, guint attempts)
{
    guint64 delay = (self->ephemeral_retry_ms > 0)
        ? self->ephemeral_retry_ms
        : (guint64)EPHEMERAL_RETRY_FIRST_SECONDS * 1000;
    guint i;

    for (i = 1; i < attempts; i++)
        delay *= 2;

    return (guint)MIN(delay, (guint64)EPHEMERAL_RETRY_MAX_SECONDS * 1000);
}

static void ephemeral_start(ClawtDaemon *self, const gchar *agent_id);

static gboolean
on_retry_due(gpointer data)
{
    EphemeralRetry *retry = data;
    ClawtDaemon *self = retry->daemon;
    g_autofree gchar *agent_id = g_strdup(retry->agent_id);

    g_clear_pointer(&retry->timer, g_source_unref);

    if (!self->running)
        return G_SOURCE_REMOVE;

    ephemeral_start(self, agent_id);
    return G_SOURCE_REMOVE;
}

/*
 * The open tasks on @agent_id, failed with @reason.  Returns their ids,
 * for the parent's notice, or NULL when there were none.
 */
static gchar *
fail_open_tasks(ClawtDaemon *self, const gchar *agent_id, const gchar *reason)
{
    g_autoptr(GPtrArray) tasks = NULL;
    GString *ids = NULL;
    guint i;

    if (self->tasks == NULL)
        return NULL;

    tasks = clawt_task_manager_list(self->tasks, agent_id, FALSE);
    for (i = 0; tasks != NULL && i < tasks->len; i++) {
        ClawtTask *task = g_ptr_array_index(tasks, i);
        const gchar *id = clawt_task_get_id(task);

        if (clawt_task_state_is_finished(clawt_task_get_state(task)))
            continue;
        if (!clawt_task_manager_fail(self->tasks, id, reason))
            continue;
        if (ids == NULL)
            ids = g_string_new(NULL);
        else
            g_string_append(ids, ", ");
        g_string_append(ids, id);
    }

    return ids != NULL ? g_string_free(ids, FALSE) : NULL;
}

/* A helper's start, said when it did not happen, and tried again. */
static void
on_ephemeral_started(ClawtDaemon  *self,
                     const gchar  *agent_id,
                     const GError *error,
                     gpointer      data)
{
    ClawtAgentConfig *config;
    ClawtAgent *agent;
    EphemeralRetry *retry;
    const gchar *parent;

    (void)data;

    if (agent_id == NULL)
        return;

    retry = self->ephemeral_retries != NULL
        ? g_hash_table_lookup(self->ephemeral_retries, agent_id) : NULL;
    config = self->config != NULL
        ? clawt_config_get_agent(self->config, agent_id) : NULL;
    parent = config != NULL
        ? clawt_agent_config_get_ephemeral_string(config, "parent") : NULL;

    /*
     * Up -- or up anyway, because somebody started it by hand while this
     * start was failing ("already running").  The parent was told it
     * would not start, so it is told it did.
     */
    agent = self->agents != NULL
        ? clawt_agent_manager_get(self->agents, agent_id) : NULL;
    if (error == NULL ||
        (agent != NULL &&
         (clawt_agent_get_state(agent) == CLAWT_AGENT_STATE_RUNNING ||
          clawt_agent_get_state(agent) == CLAWT_AGENT_STATE_STARTING))) {
        if (retry != NULL && retry->attempts > 0) {
            g_autofree gchar *body = g_strdup_printf(
                "Your ephemeral agent %s started after %u failed "
                "attempt%s. Work you handed it is being delivered now.",
                agent_id, retry->attempts, retry->attempts == 1 ? "" : "s");

            tell_parent(self, parent, body);
        }
        ephemeral_retry_forget(self, agent_id);
        return;
    }

    /*
     * Reaped meanwhile, or the daemon is on its way down: nothing to do.
     * Nor when somebody stopped it as it came up: that is a decision, and
     * trying again would start it behind them (VENTURE #1001).
     */
    if (g_error_matches(error, CLAWT_ERROR, CLAWT_ERROR_CANCELLED) ||
        config == NULL || !clawt_agent_config_is_ephemeral(config) ||
        !self->running) {
        ephemeral_retry_forget(self, agent_id);
        return;
    }

    if (retry == NULL) {
        retry = g_new0(EphemeralRetry, 1);
        retry->daemon = self;
        retry->agent_id = g_strdup(agent_id);
        g_hash_table_replace(ensure_retries(self), retry->agent_id, retry);
    }
    retry->attempts++;

    /* No later try will find it otherwise: what it is has been refused. */
    if (clawt_daemon_ephemeral_refusal(self, agent_id, NULL))
        retry->attempts = EPHEMERAL_START_ATTEMPTS;

    if (retry->attempts >= EPHEMERAL_START_ATTEMPTS) {
        g_autofree gchar *reason = g_strdup_printf(
            "the ephemeral agent %s could not be started (%u attempts; the "
            "last said: %s)", agent_id, retry->attempts, error->message);
        g_autofree gchar *failed = fail_open_tasks(self, agent_id, reason);
        g_autofree gchar *body = g_strdup_printf(
            "Your ephemeral agent %s could not be started after %u attempts; "
            "the last said: %s. %s%s%sReap it with clawtilla_ephemeral_reap, "
            "or spawn another for the work.", agent_id, retry->attempts,
            error->message,
            failed != NULL ? "Its open tasks were failed: " : "",
            failed != NULL ? failed : "",
            failed != NULL ? ". " : "");

        g_warning("ephemeral agent %s (for %s) did not start after %u "
                  "attempts, giving up: %s", agent_id,
                  parent != NULL ? parent : "nobody", retry->attempts,
                  error->message);
        tell_parent(self, parent, body);
        ephemeral_retry_forget(self, agent_id);
        return;
    }

    {
        guint delay = retry_delay_ms(self, retry->attempts);

        g_warning("ephemeral agent %s (for %s) did not start (attempt %u of "
                  "%u), trying again in %u s: %s", agent_id,
                  parent != NULL ? parent : "nobody", retry->attempts,
                  EPHEMERAL_START_ATTEMPTS, (delay + 999) / 1000,
                  error->message);

        /* the first failure only: the parent is told the end either way */
        if (retry->attempts == 1) {
            g_autofree gchar *body = g_strdup_printf(
                "Your ephemeral agent %s did not start: %s. It will be tried "
                "again, up to %u more times over the next few minutes; work "
                "you hand it waits in its mailbox meanwhile. If it never "
                "starts, its open tasks are failed and you are told.",
                agent_id, error->message, EPHEMERAL_START_ATTEMPTS - 1);

            tell_parent(self, parent, body);
        }

        if (retry->timer != NULL) {
            g_source_destroy(retry->timer);
            g_clear_pointer(&retry->timer, g_source_unref);
        }
        /* the daemon's own context, named where it is attached */
        retry->timer = g_timeout_source_new(delay);
        g_source_set_static_name(retry->timer, "clawt-ephemeral-retry");
        g_source_set_callback(retry->timer, on_retry_due, retry, NULL);
        g_source_attach(retry->timer, self->main_context);
    }
}

/* One start of a helper, with its failure handled as above. */
static void
ephemeral_start(ClawtDaemon *self, const gchar *agent_id)
{
    if (self->ephemeral_no_start)
        return;

    clawt_daemon_start_agent_then(self, agent_id, on_ephemeral_started,
                                  NULL, NULL);
}

void
clawt_daemon_ephemeral_start(ClawtDaemon *self, const gchar *agent_id)
{
    g_return_if_fail(agent_id != NULL);

    ephemeral_start(self, agent_id);
}

gchar *
clawt_daemon_ephemeral_spawn(ClawtDaemon  *self,
                             const gchar  *parent_id,
                             JsonObject   *args,
                             GError      **error)
{
    ClawtAgentConfig *parent;
    ClawtAgentConfig *created;
    const gchar *name = clawt_ipc_payload_string(args, "name");
    const gchar *description = clawt_ipc_payload_string(args, "description");
    const gchar *purpose = clawt_ipc_payload_string(args, "purpose");
    const gchar *provider = clawt_ipc_payload_string(args, "provider");
    const gchar *model = clawt_ipc_payload_string(args, "model");
    const gchar *image = clawt_ipc_payload_string(args, "container_image");
    const gchar *computer = NULL;
    g_autoptr(GPtrArray) mine = NULL;
    g_autoptr(GPtrArray) all = NULL;
    g_autofree gchar *team = NULL;
    g_autofree gchar *id = NULL;
    g_autofree gchar *stamp = NULL;
    gint64 per_parent;
    gint64 fleet;

    parent = clawt_config_get_agent(self->config, parent_id);
    if (parent == NULL) {
        g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_NOT_FOUND,
                    "no agent '%s'", parent_id);
        return NULL;
    }
    if (clawt_agent_config_is_ephemeral(parent) ||
        !clawt_agent_config_get_boolean(parent, "tools.ephemeral")) {
        g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_PERMISSION_DENIED,
                    "%s may not spawn ephemeral agents (tools.ephemeral)",
                    parent_id);
        return NULL;
    }
    if (description == NULL || *description == '\0') {
        g_set_error_literal(error, CLAWT_ERROR, CLAWT_ERROR_INVALID_ARGUMENT,
                            "description is required: one line saying what "
                            "this helper is for");
        return NULL;
    }
    if (!clawt_daemon_text_ok(args, error))
        return NULL;

    /* the limits, each naming what is holding the room */
    per_parent = clawt_config_get_int(self->config,
                                      "orchestration.ephemeral_max_per_parent");
    fleet = clawt_config_get_int(self->config, "orchestration.ephemeral_max_fleet");
    mine = children_of(self, parent_id);
    all = children_of(self, NULL);
    if ((gint64)mine->len >= per_parent) {
        GString *names = g_string_new(NULL);
        guint i;

        for (i = 0; i < mine->len; i++)
            g_string_append_printf(names, "%s%s", i > 0 ? ", " : "",
                clawt_agent_config_get_id(g_ptr_array_index(mine, i)));
        g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_LOOP_LIMIT,
                    "you already have %u ephemeral agent%s, the most "
                    "orchestration.ephemeral_max_per_parent allows (%s); reap "
                    "one that is done with clawtilla_ephemeral_reap first",
                    mine->len, mine->len == 1 ? "" : "s",
                    names->len > 0 ? names->str : "none");
        g_string_free(names, TRUE);
        return NULL;
    }
    if ((gint64)all->len >= fleet) {
        g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_LOOP_LIMIT,
                    "the fleet already has %u ephemeral agents, the most "
                    "orchestration.ephemeral_max_fleet allows", all->len);
        return NULL;
    }

    if (!pick_computer(parent, clawt_ipc_payload_string(args, "computer"),
                       &computer, error) ||
        !provider_keeps_the_rules(parent, provider, error))
        return NULL;

    /* a name the parent chose, else one of ours */
    if (name != NULL && *name != '\0') {
        if (!clawt_is_valid_id(name) || name_taken(name, self)) {
            g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_ALREADY_EXISTS,
                        "'%s' cannot be the name: it is taken or not usable "
                        "as an id (lowercase letters, digits, '-' and '_')",
                        name);
            return NULL;
        }
        id = g_strdup(name);
    } else {
        id = clawt_ephemeral_name_generate(NULL, name_taken, self);
    }

    team = ensure_team(self, error);
    if (team == NULL)
        return NULL;

    created = clawt_config_add_ephemeral_agent(self->config, id, parent_id, error);
    if (created == NULL)
        return NULL;

    stamp = g_strdup_printf("%" G_GINT64_FORMAT, g_get_real_time() / G_USEC_PER_SEC);
    clawt_agent_config_set_ephemeral_string(created, "parent", parent_id);
    clawt_agent_config_set_ephemeral_string(created, "created_at", stamp);
    clawt_agent_config_set_ephemeral_string(created, "brief", description);
    clawt_agent_config_set_from_string(created, "description", description);
    clawt_agent_config_set_from_string(created, "team", team);
    clawt_agent_config_set_from_string(created, "team_role", "member");
    if (provider != NULL && *provider != '\0' &&
        !clawt_agent_config_set_from_string(created, "model.provider",
                                            provider)) {
        clawt_config_remove_ephemeral_agent(self->config, id);
        clawt_agent_config_check_text("model.provider", provider, error);
        return NULL;
    }
    if (model != NULL && *model != '\0')
        clawt_agent_config_set_from_string(created, "model.model", model);
    if (computer != NULL)
        clawt_agent_config_set_from_string(created, "computer.type", computer);
    if (g_strcmp0(computer, "container") == 0 && image != NULL && *image != '\0')
        clawt_agent_config_set_from_string(created, "computer.container.image", image);

    {
        gint shape;
        const gchar *color;

        clawt_face_pick_random(&shape, &color);
        clawt_agent_config_set_from_string(created, "face",
                                           clawt_face_shape_name(shape));
        clawt_agent_config_set_from_string(created, "color", color);
    }

    /* rolled back, not kept, when it could not work: see create_agent */
    if (!clawt_agent_config_validate_computer(created, error)) {
        clawt_config_remove_ephemeral_agent(self->config, id);
        return NULL;
    }

    /*
     * The workspace with its purpose, planned here and written by the
     * render worker ahead of the start's own render (VENTURE #416); it
     * used to be scaffolded on the daemon's context.
     */
    {
        ClawtFilePlan *plan = clawt_file_plan_new(id);

        if (!clawt_workspace_plan_scaffold(created, purpose, plan, error)) {
            clawt_file_plan_free(plan);
            clawt_config_remove_ephemeral_agent(self->config, id);
            return NULL;
        }
        clawt_daemon_render_enqueue(self, plan, NULL, NULL, NULL);
    }
    if (!clawt_daemon_ephemeral_save(self, error)) {
        clawt_config_remove_ephemeral_agent(self->config, id);
        return NULL;
    }

    clawt_agent_manager_load(self->agents, NULL);
    clawt_event_bus_emit(self->bus, "agent.created", id);

    /*
     * It exists either way; a start that failed is said, not undone.
     * Started without holding the loop (VENTURE #358): its files are
     * written by the render worker and its computer comes up on a thread.
     */
    ephemeral_start(self, id);
    return g_steal_pointer(&id);
}

/* The tasks still open on @agent_id, as a list of ids for a refusal. */
static gchar *
open_tasks(ClawtDaemon *self, const gchar *agent_id)
{
    g_autoptr(GPtrArray) tasks = clawt_task_manager_list(self->tasks, agent_id, FALSE);
    GString *out = NULL;
    guint i;

    for (i = 0; tasks != NULL && i < tasks->len; i++) {
        ClawtTask *task = g_ptr_array_index(tasks, i);

        if (clawt_task_state_is_finished(clawt_task_get_state(task)))
            continue;
        if (out == NULL)
            out = g_string_new(NULL);
        else
            g_string_append(out, ", ");
        g_string_append(out, clawt_task_get_id(task));
    }
    return out != NULL ? g_string_free(out, FALSE) : NULL;
}

/* A helper that is gone from the fleet, its machine and files not yet. */
typedef struct {
    ClawtDaemon         *daemon;       /* owned */
    gchar               *agent_id;
    ClawtAgentPurge     *purge;        /* NULL when it could not begin */
    GError              *purge_error;
    gboolean             wait;
    ClawtAgentPurgeDone  done;
    gpointer             data;
    GDestroyNotify       destroy;
} Reaping;

static void
reaping_free(gpointer data)
{
    Reaping *reap = data;

    if (reap->destroy != NULL)
        reap->destroy(reap->data);
    g_clear_error(&reap->purge_error);
    g_free(reap->agent_id);
    g_object_unref(reap->daemon);
    g_free(reap);
}

static void
on_reaping_purged(gboolean ok, gboolean was_linked, const GError *error,
                  gpointer data)
{
    Reaping *reap = data;

    clawt_daemon_teardown_files_done(reap->daemon, reap->agent_id,
                                     error);
    g_hash_table_remove(reap->daemon->removing, reap->agent_id);

    if (reap->done != NULL)
        reap->done(ok, was_linked, error, reap->data);
    else if (!ok)
        g_warning("ephemeral agent %s: files not removed: %s",
                  reap->agent_id, error != NULL ? error->message : "?");
}

/* Its files, after the machine that had them mounted. */
static void
reaping_files(Reaping *reap)
{
    ClawtAgentPurge *purge = g_steal_pointer(&reap->purge);
    Reaping *rest;

    /* Nothing to remove: told now, or @done would wait for ever. */
    if (purge == NULL) {
        on_reaping_purged(FALSE, FALSE, reap->purge_error, reap);
        return;
    }

    if (reap->wait) {
        g_autoptr(GError) error = NULL;
        gboolean ok = clawt_daemon_agent_purge_finish(reap->daemon, purge,
                                                      NULL, &error);

        on_reaping_purged(ok, FALSE, error, reap);
        return;
    }

    /* The caller frees @reap; the purge outlives it. */
    rest = g_new0(Reaping, 1);
    rest->daemon = g_object_ref(reap->daemon);
    rest->agent_id = g_strdup(reap->agent_id);
    rest->done = reap->done;
    rest->data = g_steal_pointer(&reap->data);
    rest->destroy = reap->destroy;
    reap->destroy = NULL;
    clawt_daemon_agent_purge_finish_then(reap->daemon, purge,
                                         on_reaping_purged, rest,
                                         reaping_free);
}

/*
 * A container is the helper's own and goes with it: only stopping one
 * left it on the host, named for an agent that no longer existed
 * (VENTURE #1001).  What has no machine is only let go of.
 */
static gboolean
reaping_destroys(ClawtComputer *computer)
{
    return clawt_computer_type_has_machine(
        clawt_computer_get_computer_type(computer));
}

static void
reaping_computer_down(ClawtComputer *computer, GError **error)
{
    if (reaping_destroys(computer))
        clawt_computer_teardown(computer, error);
    else
        clawt_computer_stop(computer, error);
}

static void
on_reaping_computer_down(ClawtDaemon *self, const GError *error,
                         gpointer data)
{
    Reaping *reap = data;

    clawt_daemon_teardown_computer_done(self, reap->agent_id, error);

    /* podman's "no such container": never started, or already gone */
    if (error != NULL && strstr(error->message, "HTTP 404") == NULL)
        g_warning("ephemeral agent %s: its computer was not removed: %s",
                  reap->agent_id, error->message);

    reaping_files(reap);
}

/*
 * @wait: in-process only.  A serving caller passes %FALSE and either
 * @done or a detach, so this loop does not block in the removal.
 * On %FALSE before the job is queued, @data is not taken.
 */
static gboolean
ephemeral_reap(ClawtDaemon         *self,
               const gchar         *caller_id,
               const gchar         *agent_id,
               gboolean             force,
               gboolean             wait,
               ClawtAgentPurgeDone  done,
               gpointer             data,
               GDestroyNotify       destroy,
               GError             **error)
{
    ClawtAgentConfig *agent = clawt_config_get_agent(self->config, agent_id);
    const gchar *parent;
    g_autofree gchar *busy = NULL;
    ClawtAgentPurge *purge = NULL;
    g_autoptr(GError) purge_error = NULL;
    g_autoptr(ClawtComputer) computer = NULL;
    Reaping *reap;

    if (agent == NULL || !clawt_agent_config_is_ephemeral(agent)) {
        g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_NOT_FOUND,
                    "'%s' is not an ephemeral agent", agent_id);
        return FALSE;
    }
    parent = clawt_agent_config_get_ephemeral_string(agent, "parent");

    /* the parent, or the operator (no caller); never a sibling */
    if (caller_id != NULL && g_strcmp0(caller_id, parent) != 0) {
        g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_PERMISSION_DENIED,
                    "%s is %s's to reap, not yours", agent_id,
                    parent != NULL ? parent : "nobody's");
        return FALSE;
    }

    busy = open_tasks(self, agent_id);
    if (busy != NULL && !force) {
        g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_AGENT_STATE,
                    "%s still has work open (%s); wait for it, cancel it, or "
                    "reap with force to drop it", agent_id, busy);
        return FALSE;
    }

    /*
     * Paths first, while the config entry still exists, and the render
     * skip with them.  The trees go after load() has queued the
     * mailbox close (VENTURE #465).
     */
    purge = clawt_daemon_agent_purge_begin(self, agent, &purge_error);
    if (purge == NULL)
        g_warning("ephemeral agent %s: files not removed: %s", agent_id,
                  purge_error != NULL ? purge_error->message : "?");

    /* Off its config entry as well, while there is one. */
    computer = clawt_daemon_agent_own_computer(self, agent_id);

    /* Before anything is undone, as in agent_remove() (VENTURE #1014). */
    if (!clawt_daemon_teardown_record(self, agent, computer, purge != NULL,
                                      error)) {
        clawt_daemon_agent_purge_cancel(self, purge);
        return FALSE;
    }

    /*
     * A machine of its own is destroyed below, off this thread; a shared
     * one is only stopped, and only when nobody else is on it.
     */
    clawt_daemon_stop_agent_for_good(self, agent_id, computer == NULL,
                                     "the helper agent handling this was "
                                     "reaped");
    if (computer != NULL)
        clawt_daemon_starts_teardown(self, agent_id);

    clawt_observer_drop_agent(self->observer, agent_id);
    clawt_takeover_clear_agent(self->takeover, agent_id);
    ephemeral_retry_forget(self, agent_id);
    clawt_config_remove_ephemeral_agent(self->config, agent_id);
    if (!clawt_daemon_ephemeral_save(self, error)) {
        clawt_daemon_agent_purge_cancel(self, purge);
        clawt_daemon_teardown_forget(self, agent_id);
        /* Still in the file, so a later reload may only miss it. */
        if (self->gone_for_good != NULL)
            g_hash_table_remove(self->gone_for_good, agent_id);
        return FALSE;
    }
    /* agent.removed: on_agent_removed_announce(), for every removal */
    clawt_agent_manager_load(self->agents, NULL);

    /* The name is free again once its machine and files have gone. */
    if (self->removing == NULL)
        self->removing = g_hash_table_new_full(g_str_hash, g_str_equal,
                                               g_free, NULL);
    g_hash_table_add(self->removing, g_strdup(agent_id));

    reap = g_new0(Reaping, 1);
    reap->daemon = g_object_ref(self);
    reap->agent_id = g_strdup(agent_id);
    reap->purge = purge;
    reap->purge_error = g_steal_pointer(&purge_error);
    reap->wait = wait;
    reap->done = done;
    reap->data = data;
    reap->destroy = destroy;

    if (computer == NULL) {
        reaping_files(reap);
        reaping_free(reap);
        return TRUE;
    }

    if (wait) {
        g_autoptr(GError) local = NULL;

        reaping_computer_down(computer, &local);
        on_reaping_computer_down(self, local, reap);
        reaping_free(reap);
        return TRUE;
    }

    clawt_daemon_computer_down_then(
        self, agent_id, computer, reaping_destroys(computer),
        on_reaping_computer_down, reap, reaping_free);

    return TRUE;
}

gboolean
clawt_daemon_ephemeral_reap(ClawtDaemon  *self,
                            const gchar  *caller_id,
                            const gchar  *agent_id,
                            gboolean      force,
                            GError      **error)
{
    /* In-process: the caller checks the directory when this returns. */
    return ephemeral_reap(self, caller_id, agent_id, force, TRUE,
                          NULL, NULL, NULL, error);
}

gboolean
clawt_daemon_ephemeral_reap_later(ClawtDaemon         *self,
                                  const gchar         *caller_id,
                                  const gchar         *agent_id,
                                  gboolean             force,
                                  ClawtAgentPurgeDone  done,
                                  gpointer             data,
                                  GDestroyNotify       destroy,
                                  GError             **error)
{
    return ephemeral_reap(self, caller_id, agent_id, force, FALSE,
                          done, data, destroy, error);
}

/* Its helpers are still its own once it is called something else. */
void
clawt_daemon_ephemeral_rename_parent(ClawtDaemon *self, const gchar *from,
                                     const gchar *to)
{
    g_autoptr(GPtrArray) helpers = children_of(self, from);
    g_autoptr(GError) error = NULL;
    guint i;

    if (helpers->len == 0)
        return;

    for (i = 0; i < helpers->len; i++)
        clawt_agent_config_set_ephemeral_string(g_ptr_array_index(helpers, i),
                                                "parent", to);

    if (!clawt_daemon_ephemeral_save(self, &error))
        g_warning("ephemeral agents: %s's helpers are not saved as %s's: %s",
                  from, to, error->message);
}

/*
 * A parent removed from the fleet leaves its helpers to the chief of
 * staff, with a notice -- not reaped, because whatever they were doing
 * may be the reason somebody removed the parent in a hurry.
 */
void
clawt_daemon_ephemeral_reparent(ClawtDaemon *self, const gchar *gone_id)
{
    g_autoptr(GPtrArray) orphans = children_of(self, gone_id);
    ClawtAgent *chief_agent;
    const gchar *chief;
    guint i;

    if (orphans->len == 0)
        return;

    chief_agent = clawt_agent_manager_get_chief_of_staff(self->agents);
    chief = chief_agent != NULL ? clawt_agent_get_id(chief_agent) : NULL;

    for (i = 0; i < orphans->len; i++) {
        ClawtAgentConfig *orphan = g_ptr_array_index(orphans, i);

        clawt_agent_config_set_ephemeral_string(orphan, "parent", chief);
        clawt_agent_config_set_ephemeral_string(orphan, "reminded_at", NULL);
    }
    {
        g_autoptr(GError) error = NULL;

        if (!clawt_daemon_ephemeral_save(self, &error))
            g_warning("ephemeral agents: %s's helpers were handed on but not "
                      "saved: %s", gone_id, error->message);
    }

    if (chief != NULL && self->rooms != NULL && self->router != NULL) {
        ClawtRoom *room = clawt_room_manager_get_direct(self->rooms, "user", chief);
        g_autoptr(ClawtMessage) message = NULL;
        GString *body = g_string_new(NULL);

        g_string_append_printf(body, "%s was removed from the fleet, so its "
                               "ephemeral agents are yours now: ", gone_id);
        for (i = 0; i < orphans->len; i++)
            g_string_append_printf(body, "%s%s", i > 0 ? ", " : "",
                clawt_agent_config_get_id(g_ptr_array_index(orphans, i)));
        g_string_append(body, ". Reap each one with clawtilla_ephemeral_reap "
                        "when you are sure nothing it was doing is needed.");
        if (room != NULL) {
            message = clawt_message_new(clawt_room_get_id(room), CLAWT_SYSTEM_SENDER,
                                        body->str);
            clawt_message_set_depth(message, 0);
            clawt_message_set_invites_reply(message, FALSE);
            clawt_message_set_only_for(message, chief);
            clawt_mailbox_router_send(self->router, message, NULL);
        }
        g_string_free(body, TRUE);
    }
    clawt_event_bus_emit(self->bus, "agent.changed", NULL);
}

/* ── The reminder ───────────────────────────────────────────────── */

/*
 * A helper with nothing open and at least one finished task is done as
 * far as anybody can see; after ephemeral_reap_reminder_hours of that,
 * its parent hears about it once.  New work clears both stamps, so a
 * helper given a second job is reminded about afresh when that ends.
 */
void
clawt_daemon_ephemeral_sweep(ClawtDaemon *self, gint64 now)
{
    g_autoptr(GPtrArray) helpers = NULL;
    gint64 hours;
    gboolean changed = FALSE;
    guint i;

    if (self->config == NULL || self->tasks == NULL)
        return;

    hours = clawt_config_get_int(self->config,
                                 "orchestration.ephemeral_reap_reminder_hours");
    helpers = children_of(self, NULL);

    for (i = 0; i < helpers->len; i++) {
        ClawtAgentConfig *helper = g_ptr_array_index(helpers, i);
        const gchar *id = clawt_agent_config_get_id(helper);
        const gchar *done = clawt_agent_config_get_ephemeral_string(helper, "done_at");
        const gchar *parent = clawt_agent_config_get_ephemeral_string(helper, "parent");
        g_autofree gchar *busy = open_tasks(self, id);
        g_autoptr(GPtrArray) all = clawt_task_manager_list(self->tasks, id, TRUE);

        if (busy != NULL || all == NULL || all->len == 0) {
            if (done != NULL) {
                clawt_agent_config_set_ephemeral_string(helper, "done_at", NULL);
                clawt_agent_config_set_ephemeral_string(helper, "reminded_at", NULL);
                changed = TRUE;
            }
            continue;
        }

        if (done == NULL) {
            g_autofree gchar *stamp = g_strdup_printf("%" G_GINT64_FORMAT, now);

            clawt_agent_config_set_ephemeral_string(helper, "done_at", stamp);
            changed = TRUE;
            continue;
        }

        if (hours <= 0 ||
            clawt_agent_config_get_ephemeral_string(helper, "reminded_at") != NULL ||
            now - g_ascii_strtoll(done, NULL, 10) < hours * 3600 || parent == NULL)
            continue;

        {
            g_autofree gchar *body = g_strdup_printf(
                "Your ephemeral agent %s has had nothing open for %" G_GINT64_FORMAT
                " hours. If its work is done, reap it with clawtilla_ephemeral_reap; "
                "if you still need it, give it the next piece. This is the only "
                "reminder.", id, hours);
            g_autofree gchar *stamp = g_strdup_printf("%" G_GINT64_FORMAT, now);

            tell_parent(self, parent, body);
            clawt_agent_config_set_ephemeral_string(helper, "reminded_at", stamp);
            changed = TRUE;
        }
    }

    if (changed) {
        g_autoptr(GError) error = NULL;

        if (!clawt_daemon_ephemeral_save(self, &error))
            g_warning("ephemeral agents: not saved: %s", error->message);
    }
}

static gboolean
on_sweep(gpointer user_data)
{
    clawt_daemon_ephemeral_sweep(user_data, g_get_real_time() / G_USEC_PER_SEC);
    return G_SOURCE_CONTINUE;
}

/* ── The tools' hooks ───────────────────────────────────────────── */

static gchar *
hook_spawn(const gchar *agent_id, JsonObject *arguments, gboolean *is_error,
           gpointer user_data)
{
    ClawtDaemon *self = user_data;
    g_autoptr(GError) error = NULL;
    g_autofree gchar *id = clawt_daemon_ephemeral_spawn(self, agent_id, arguments,
                                                        &error);
    ClawtAgent *agent;

    if (id == NULL) {
        *is_error = TRUE;
        return g_strdup_printf("Not spawned: %s", error->message);
    }
    agent = clawt_agent_manager_get(self->agents, id);
    return g_strdup_printf(
        "Spawned %s (%s). Hand it the work with clawtilla_delegate to %s, and "
        "reap it with clawtilla_ephemeral_reap when that work is done -- it "
        "stays, across restarts, until you do.",
        id, agent != NULL && clawt_agent_get_state(agent) == CLAWT_AGENT_STATE_RUNNING
                ? "running" : "starting",
        id);
}

static gchar *
hook_list(const gchar *agent_id, gpointer user_data)
{
    return clawt_daemon_ephemeral_describe(user_data, agent_id);
}

static gchar *
hook_reap(const gchar *agent_id, JsonObject *arguments, gboolean *is_error,
          gpointer user_data)
{
    g_autoptr(GError) error = NULL;
    const gchar *target = clawt_ipc_payload_string(arguments, "agent_id");

    if (target == NULL) {
        *is_error = TRUE;
        return g_strdup("agent_id is required: which of your helpers?");
    }
    /*
     * Not waited on: this hook runs on the serving loop.  The mailbox
     * close is already queued ahead of the removal.  The sentence can
     * land before the unlink does (VENTURE #465).
     */
    if (!clawt_daemon_ephemeral_reap_later(user_data, agent_id, target,
            clawt_ipc_payload_boolean(arguments, "force", FALSE),
            NULL, NULL, NULL, &error)) {
        *is_error = TRUE;
        return g_strdup_printf("Not reaped: %s", error->message);
    }
    return g_strdup_printf("Reaped %s: stopped, and its workspace removed.", target);
}

static gboolean
hook_has_children(const gchar *agent_id, gpointer user_data)
{
    return clawt_daemon_ephemeral_has_children(user_data, agent_id);
}

void
clawt_daemon_ephemeral_setup(ClawtDaemon *self)
{
    static const ClawtMcpEphemeralHooks hooks = {
        hook_spawn, hook_list, hook_reap, hook_has_children
    };

    if (self->mcp_tools != NULL)
        clawt_mcp_tools_set_ephemeral_hooks(self->mcp_tools, &hooks, self, NULL);

    /* attached to the daemon's own context, pushed here, not the ambient one */
    if (self->ephemeral_sweep == NULL) {
        if (self->main_context != NULL)
            g_main_context_push_thread_default(self->main_context);
        self->ephemeral_sweep = clawt_timeout_add_seconds(
            EPHEMERAL_SWEEP_SECONDS, on_sweep, self);
        if (self->main_context != NULL)
            g_main_context_pop_thread_default(self->main_context);
    }
}

void
clawt_daemon_ephemeral_retries_cancel(ClawtDaemon *self)
{
    g_clear_pointer(&self->ephemeral_retries, g_hash_table_unref);
}

gboolean
clawt_daemon_ephemeral_wants_start(ClawtDaemon *self, const gchar *agent_id)
{
    g_autofree gchar *busy = NULL;

    if (self->tasks == NULL)
        return FALSE;

    busy = open_tasks(self, agent_id);
    return busy != NULL;
}

void
clawt_daemon_ephemeral_teardown(ClawtDaemon *self)
{
    clawt_daemon_ephemeral_retries_cancel(self);

    if (self->ephemeral_sweep != NULL) {
        g_source_destroy(self->ephemeral_sweep);
        g_clear_pointer(&self->ephemeral_sweep, g_source_unref);
    }
}

/* ── For the agent and the clients ──────────────────────────────── */

void
clawt_daemon_ephemeral_add_members(ClawtAgentConfig *agent, JsonBuilder *builder)
{
    gboolean ephemeral = clawt_agent_config_is_ephemeral(agent);

    json_builder_set_member_name(builder, "ephemeral");
    json_builder_add_boolean_value(builder, ephemeral);
    if (ephemeral) {
        const gchar *parent = clawt_agent_config_get_ephemeral_string(agent, "parent");
        const gchar *created = clawt_agent_config_get_ephemeral_string(agent, "created_at");
        const gchar *done = clawt_agent_config_get_ephemeral_string(agent, "done_at");

        if (parent != NULL) {
            json_builder_set_member_name(builder, "parent");
            json_builder_add_string_value(builder, parent);
        }
        if (created != NULL) {
            json_builder_set_member_name(builder, "ephemeral_since");
            json_builder_add_int_value(builder, g_ascii_strtoll(created, NULL, 10));
        }
        /* done as far as anybody can see, and waiting to be reaped */
        json_builder_set_member_name(builder, "awaiting_reap");
        json_builder_add_boolean_value(builder, done != NULL);
    }
}

gchar *
clawt_daemon_ephemeral_describe(ClawtDaemon *self, const gchar *parent_id)
{
    g_autoptr(GPtrArray) mine = children_of(self, parent_id);
    GString *out = g_string_new(NULL);
    guint i;

    if (mine->len == 0) {
        g_string_free(out, TRUE);
        return g_strdup(
            "You have no ephemeral agents. Spawn one with "
            "clawtilla_ephemeral_spawn when a piece of work deserves its own "
            "helper.");
    }

    g_string_append_printf(out, "Your ephemeral agents (%u):\n", mine->len);
    for (i = 0; i < mine->len; i++) {
        ClawtAgentConfig *helper = g_ptr_array_index(mine, i);
        const gchar *id = clawt_agent_config_get_id(helper);
        ClawtAgent *agent = clawt_agent_manager_get(self->agents, id);
        g_autofree gchar *busy = open_tasks(self, id);

        g_string_append_printf(out, "- %s: %s. %s; %s.\n", id,
            clawt_agent_config_get_ephemeral_string(helper, "brief"),
            agent != NULL ? clawt_enum_to_nick(CLAWT_TYPE_AGENT_STATE,
                                               clawt_agent_get_state(agent))
                          : "not loaded",
            busy != NULL ? "open work" : "nothing open -- reap it if it is done");
    }
    g_string_append(out, "Delegate to one with clawtilla_delegate; reap it with "
                    "clawtilla_ephemeral_reap when its work is done.");
    return g_string_free(out, FALSE);
}

typedef struct {
    ClawtIpcPending *pending;
    JsonNode        *request;    /* owned */
    gchar           *agent_id;
} ReapAnswer;

static void
reap_answer_free(gpointer data)
{
    ReapAnswer *answer = data;

    if (answer->pending != NULL)
        clawt_ipc_pending_respond(
            answer->pending,
            clawt_ipc_error_new(answer->request, CLAWT_ERROR_FAILED,
                                "the daemon stopped before the helper "
                                "was reaped"));
    g_clear_pointer(&answer->request, json_node_unref);
    g_free(answer->agent_id);
    g_free(answer);
}

static void
on_reap_purged(gboolean      ok,
               gboolean      was_linked,
               const GError *error,
               gpointer      data)
{
    ReapAnswer *answer = data;

    (void)was_linked;

    if (!ok)
        g_warning("ephemeral agent %s: files not removed: %s",
                  answer->agent_id,
                  error != NULL ? error->message : "?");

    /*
     * The reply is the empty success it always was.  A file that would
     * not move is a warning, not a failed reap: the helper is gone.
     */
    clawt_ipc_pending_respond(g_steal_pointer(&answer->pending),
                              clawt_ipc_response_new(answer->request, NULL));
}

JsonNode *
clawt_daemon_handle_ephemeral(ClawtDaemon *self,
                              const gchar *kind,
                              JsonNode    *request,
                              JsonObject  *payload,
                              gboolean    *handled)
{
    g_autoptr(GError) error = NULL;

    if (g_strcmp0(kind, "agent.reap") != 0) {
        *handled = FALSE;
        return NULL;
    }
    *handled = TRUE;

    {
        const gchar *agent_id = clawt_ipc_payload_string(payload, "agent");

        if (agent_id == NULL)
            return clawt_ipc_error_new(request, CLAWT_ERROR_INVALID_ARGUMENT,
                                       "which agent?");

        /*
         * Over a connection the reply waits until the files are gone.
         * In-process there is nobody to answer later, so reap waits.
         */
        if (self->ipc_server != NULL &&
            clawt_ipc_server_can_defer(self->ipc_server)) {
            ReapAnswer *answer = g_new0(ReapAnswer, 1);

            answer->pending = clawt_ipc_server_defer(self->ipc_server, request);
            answer->request = json_node_ref(request);
            answer->agent_id = g_strdup(agent_id);

            if (!clawt_daemon_ephemeral_reap_later(
                    self, NULL, agent_id,
                    clawt_ipc_payload_boolean(payload, "force", FALSE),
                    on_reap_purged, answer, reap_answer_free, &error)) {
                clawt_ipc_pending_respond(
                    g_steal_pointer(&answer->pending),
                    clawt_ipc_error_new(request, error->code, error->message));
                reap_answer_free(answer);
                return NULL;
            }
            return NULL;
        }

        /* the operator may reap anybody's, but open work still needs force */
        if (!clawt_daemon_ephemeral_reap(self, NULL, agent_id,
                clawt_ipc_payload_boolean(payload, "force", FALSE), &error))
            return clawt_ipc_error_new(request, error->code, error->message);
    }
    return clawt_ipc_response_new(request, NULL);
}
